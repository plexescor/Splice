#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace splice::core {

enum class InterpMode {
    Linear,
    CubicBezier,
    Step,
};

template <typename T>
struct Keyframe {
    double time = 0.0;
    T value{};
    InterpMode interp = InterpMode::Linear;

    // Normalized cubic bezier handles in [0, 1] x [0, 1] segment space:
    // P0 = (0, 0), P1 = (out_tx, out_ty), P2 = (in_tx, in_ty), P3 = (1, 1)
    // Wait: for general ease curves, out_ty/in_ty can slightly overshoot outside [0,1].
    float out_tx = 0.33f;
    float out_ty = 0.33f;
    float in_tx = 0.67f;
    float in_ty = 0.67f;
};

namespace detail {

inline double cubic_bezier_1d(double u, double p1, double p2) noexcept {
    const double inv = 1.0 - u;
    return 3.0 * inv * inv * u * p1 + 3.0 * inv * u * u * p2 + u * u * u;
}

inline double cubic_bezier_1d_deriv(double u, double p1, double p2) noexcept {
    const double inv = 1.0 - u;
    return 3.0 * inv * inv * p1 + 6.0 * inv * u * (p2 - p1) + 3.0 * u * u * (1.0 - p2);
}

// Solves x(u) = t for u in [0, 1], then returns y(u).
inline double solve_cubic_bezier(double t, double p1x, double p1y, double p2x, double p2y) noexcept {
    t = std::clamp(t, 0.0, 1.0);
    p1x = std::clamp(p1x, 0.0, 1.0);
    p2x = std::clamp(p2x, 0.0, 1.0);

    double u = t;
    for (int i = 0; i < 8; ++i) {
        const double x = cubic_bezier_1d(u, p1x, p2x) - t;
        if (std::abs(x) < 1e-6) {
            break;
        }
        const double dx = cubic_bezier_1d_deriv(u, p1x, p2x);
        if (std::abs(dx) < 1e-6) {
            break;
        }
        u = std::clamp(u - x / dx, 0.0, 1.0);
    }

    // Bisection refinement fallback for steep tangents
    const double err = std::abs(cubic_bezier_1d(u, p1x, p2x) - t);
    if (err > 1e-5) {
        double lo = 0.0;
        double hi = 1.0;
        for (int i = 0; i < 20; ++i) {
            const double mid = 0.5 * (lo + hi);
            if (cubic_bezier_1d(mid, p1x, p2x) < t) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        u = 0.5 * (lo + hi);
    }

    return cubic_bezier_1d(u, p1y, p2y);
}

} // namespace detail

template <typename T>
class KeyframeTrack {
public:
    KeyframeTrack() = default;
    explicit KeyframeTrack(T default_value) : default_value_(default_value) {}

    void set_default(T value) noexcept { default_value_ = value; }
    [[nodiscard]] T default_value() const noexcept { return default_value_; }
    [[nodiscard]] bool empty() const noexcept { return keyframes_.empty(); }
    [[nodiscard]] size_t size() const noexcept { return keyframes_.size(); }
    [[nodiscard]] const std::vector<Keyframe<T>>& keyframes() const noexcept { return keyframes_; }
    [[nodiscard]] std::vector<Keyframe<T>>& keyframes() noexcept { return keyframes_; }

    void set_keyframe(const Keyframe<T>& kf, double eps = 1e-6) {
        for (auto& existing : keyframes_) {
            if (std::abs(existing.time - kf.time) <= eps) {
                existing = kf;
                return;
            }
        }
        keyframes_.push_back(kf);
        sort();
    }

    bool remove_keyframe(double time, double eps = 1e-6) {
        for (auto it = keyframes_.begin(); it != keyframes_.end(); ++it) {
            if (std::abs(it->time - time) <= eps) {
                keyframes_.erase(it);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] const Keyframe<T>* find_keyframe(double time, double eps = 1e-6) const noexcept {
        for (const auto& kf : keyframes_) {
            if (std::abs(kf.time - time) <= eps) {
                return &kf;
            }
        }
        return nullptr;
    }

    [[nodiscard]] T evaluate(double time) const noexcept {
        if (keyframes_.empty()) {
            return default_value_;
        }
        if (keyframes_.size() == 1 || time <= keyframes_.front().time) {
            return keyframes_.front().value;
        }
        if (time >= keyframes_.back().time) {
            return keyframes_.back().value;
        }

        for (size_t i = 0; i + 1 < keyframes_.size(); ++i) {
            const auto& k0 = keyframes_[i];
            const auto& k1 = keyframes_[i + 1];
            if (time >= k0.time && time <= k1.time) {
                if (k0.interp == InterpMode::Step) {
                    return k0.value;
                }
                const double span = k1.time - k0.time;
                const double t = (span > 1e-9) ? (time - k0.time) / span : 0.0;
                double s = t;
                if (k0.interp == InterpMode::CubicBezier) {
                    s = detail::solve_cubic_bezier(t, k0.out_tx, k0.out_ty, k0.in_tx, k0.in_ty);
                }
                return static_cast<T>(k0.value + (k1.value - k0.value) * s);
            }
        }

        return keyframes_.back().value;
    }

    void sort() {
        std::sort(keyframes_.begin(), keyframes_.end(),
                  [](const Keyframe<T>& a, const Keyframe<T>& b) { return a.time < b.time; });
    }

private:
    T default_value_{};
    std::vector<Keyframe<T>> keyframes_;
};

} // namespace splice::core
