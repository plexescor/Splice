#include "media/async_decoder.hpp"

#include <cmath>

namespace splice::media {

AsyncVideoDecoder::~AsyncVideoDecoder() {
    close();
}

bool AsyncVideoDecoder::open(const std::string& path, bool prefer_vaapi) {
    close();
    if (path.empty()) return false;

    path_ = path;
    prefer_vaapi_ = prefer_vaapi;
    stop_.store(false);
    open_.store(true);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++generation_;
        has_pending_seek_ = true;
        pending_seek_sec_ = 0.0;
        pending_seek_exact_ = true;
    }
    worker_ = std::thread(&AsyncVideoDecoder::worker_loop, this);
    return true;
}

void AsyncVideoDecoder::close() {
    if (!open_.load() && !worker_.joinable()) {
        return;
    }
    stop_.store(true);
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clear_queue_locked();
        has_pending_seek_ = false;
    }
    open_.store(false);
    path_.clear();
}

void AsyncVideoDecoder::request_seek(double target_sec, bool exact) {
    if (!open_.load()) return;
    const double clamped = (target_sec < 0.0) ? 0.0 : target_sec;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Coalesce forward scrub requests that are already close to the live stream:
        // don't flush the ring buffer back to a distant keyframe every few pixels!
        if (!exact && !has_pending_seek_ && !queue_.empty() && last_queued_pts_ >= 0.0) {
            const double front_pts = queue_.front().info.pts_seconds;
            if (clamped >= front_pts - 0.04 && clamped <= last_queued_pts_ + 0.35) {
                return;
            }
        }
        // Coalesce stacked seek requests by overwriting the pending target.
        if (has_pending_seek_ && !exact && !pending_seek_exact_) {
            pending_seek_sec_ = clamped;
            return;
        }
        ++generation_;
        clear_queue_locked();
        has_pending_seek_ = true;
        pending_seek_sec_ = clamped;
        pending_seek_exact_ = exact;
        last_queued_pts_ = -1.0;
    }
    cv_.notify_all();
}

bool AsyncVideoDecoder::try_pop_next(AVFrame* out_frame, DecodedFrameInfo* out_info) {
    if (!out_frame) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_.empty()) {
        return false;
    }
    FrameSlot slot = queue_.front();
    queue_.pop_front();
    av_frame_unref(out_frame);
    av_frame_move_ref(out_frame, slot.frame);
    av_frame_free(&slot.frame);
    if (out_info) *out_info = slot.info;
    cv_.notify_all();
    return true;
}

bool AsyncVideoDecoder::try_pop_for_time(double target_sec, double frame_tolerance,
                                         AVFrame* out_frame, DecodedFrameInfo* out_info,
                                         bool allow_future) {
    if (!out_frame) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_.empty()) {
        return false;
    }

    // Discard frames strictly behind target_sec when newer ones are already buffered.
    while (queue_.size() > 1 &&
           queue_.front().info.pts_seconds < target_sec - frame_tolerance) {
        FrameSlot stale = queue_.front();
        queue_.pop_front();
        av_frame_free(&stale.frame);
    }

    // During playback, never pop a frame whose PTS is still in the future —
    // hold it until its scheduled display time to eliminate early/late micro-jitter.
    if (!allow_future && queue_.front().info.pts_seconds > target_sec + frame_tolerance) {
        return false;
    }

    FrameSlot slot = queue_.front();
    queue_.pop_front();
    av_frame_unref(out_frame);
    av_frame_move_ref(out_frame, slot.frame);
    av_frame_free(&slot.frame);
    if (out_info) *out_info = slot.info;
    cv_.notify_all();
    return true;
}

size_t AsyncVideoDecoder::queue_size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

void AsyncVideoDecoder::clear_queue_locked() {
    while (!queue_.empty()) {
        FrameSlot s = queue_.front();
        queue_.pop_front();
        av_frame_free(&s.frame);
    }
}

void AsyncVideoDecoder::worker_loop() {
    MediaDecoder dec;
    if (!dec.open(path_, prefer_vaapi_)) {
        open_.store(false);
        return;
    }

    AVFrame* tmp = av_frame_alloc();
    while (!stop_.load()) {
        bool do_seek = false;
        double seek_t = 0.0;
        bool seek_exact = true;
        uint64_t gen = 0;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [&]() {
                return stop_.load() || has_pending_seek_ ||
                       (queue_.size() < kRingCapacity && !dec.eof());
            });
            if (stop_.load()) break;

            if (has_pending_seek_) {
                do_seek = true;
                seek_t = pending_seek_sec_;
                seek_exact = pending_seek_exact_;
                has_pending_seek_ = false;
                gen = generation_;
            } else {
                gen = generation_;
            }
        }

        if (do_seek) {
            dec.seek_seconds(seek_t, seek_exact, nullptr);
        }

        DecodedFrameInfo info{};
        if (dec.decode_next_video_frame(tmp, &info, false)) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (gen == generation_ && !stop_.load()) {
                FrameSlot slot{};
                slot.frame = av_frame_alloc();
                av_frame_move_ref(slot.frame, tmp);
                slot.info = info;
                slot.generation = gen;
                last_queued_pts_ = info.pts_seconds;
                queue_.push_back(slot);
            } else {
                av_frame_unref(tmp);
            }
        } else {
            // EOF or transient decode error: wait until seek or stop
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [&]() { return stop_.load() || has_pending_seek_; });
        }
    }
    av_frame_free(&tmp);
    dec.close();
}

} // namespace splice::media
