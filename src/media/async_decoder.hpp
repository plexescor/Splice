#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "media/decoder.hpp"

namespace splice::media {

// Dedicated background decode thread feeding a bounded ring buffer of decoded
// video frames so the UI/render loop never stalls on FFmpeg decode or seek.
class AsyncVideoDecoder {
public:
    // Keep small so VAAPI's fixed DPB/output surface pool is never starved by queued refs.
    static constexpr size_t kRingCapacity = 4;

    AsyncVideoDecoder() = default;
    ~AsyncVideoDecoder();

    AsyncVideoDecoder(const AsyncVideoDecoder&) = delete;
    AsyncVideoDecoder& operator=(const AsyncVideoDecoder&) = delete;

    bool open(const std::string& path, bool prefer_vaapi = true);
    void close();

    // Non-blocking seek request: bumps generation, clears queued stale frames,
    // and wakes the worker thread.
    void request_seek(double target_sec, bool exact = true);

    // Non-blocking pop of the best ready frame at or after `target_sec`.
    // Returns false immediately if no frame is queued yet.
    bool try_pop_for_time(double target_sec, double frame_tolerance,
                          AVFrame* out_frame, DecodedFrameInfo* out_info = nullptr,
                          bool allow_future = false);

    // Non-blocking pop of the oldest queued frame (if any).
    bool try_pop_next(AVFrame* out_frame, DecodedFrameInfo* out_info = nullptr);

    [[nodiscard]] bool is_open() const noexcept { return open_.load(); }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] size_t queue_size() const;

private:
    struct FrameSlot {
        AVFrame* frame = nullptr;
        DecodedFrameInfo info{};
        uint64_t generation = 0;
    };

    void worker_loop();
    void clear_queue_locked();

    std::string path_;
    bool prefer_vaapi_ = true;
    std::atomic<bool> open_{false};
    std::atomic<bool> stop_{false};

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    std::deque<FrameSlot> queue_;

    bool has_pending_seek_ = false;
    double pending_seek_sec_ = 0.0;
    bool pending_seek_exact_ = true;
    double last_queued_pts_ = -1.0;
    uint64_t generation_ = 0;
};

} // namespace splice::media
