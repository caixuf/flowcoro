/**
 * @file rt_jitter.h
 * @brief Percentile / distribution helpers for flowcoro::rt latency samples.
 *
 * Not a runtime monitor: callers record tick-to-tick or deadline-tardiness
 * durations themselves, then fold them here. No production SLO is implied.
 *
 * JitterRecorder is the long-run shape: fixed capacity chosen up front
 * (no allocation after construction), samples beyond capacity are counted
 * in dropped() instead of silently overwriting history, and the histogram
 * is maintained incrementally so the distribution shape survives even when
 * raw samples are dropped.
 */

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace flowcoro::rt {

/// Histogram bucket upper edges (ns): <=10us, 25us, 50us, 100us, 250us,
/// 500us, 1ms, 2.5ms, 5ms, 10ms, 25ms, 50ms, and a final overflow bucket.
inline constexpr std::array<std::int64_t, 12> kJitterBucketEdgesNs = {
    10'000,     25'000,     50'000,     100'000,    250'000,   500'000,
    1'000'000,  2'500'000,  5'000'000,  10'000'000, 25'000'000, 50'000'000,
};
inline constexpr std::size_t kJitterBucketCount = kJitterBucketEdgesNs.size() + 1;

inline std::size_t jitter_bucket(std::chrono::nanoseconds v) noexcept {
    for (std::size_t i = 0; i < kJitterBucketEdgesNs.size(); ++i) {
        if (v.count() <= kJitterBucketEdgesNs[i]) return i;
    }
    return kJitterBucketEdgesNs.size();
}

struct JitterReport {
    std::size_t n = 0;
    std::chrono::nanoseconds min{0};
    std::chrono::nanoseconds p50{0};
    std::chrono::nanoseconds p95{0};
    std::chrono::nanoseconds p99{0};
    std::chrono::nanoseconds p999{0};
    std::chrono::nanoseconds max{0};
    std::chrono::nanoseconds mean{0};
    std::chrono::nanoseconds stddev{0};
    std::array<std::uint64_t, kJitterBucketCount> histogram{};
};

/// Sort a copy of `samples` and report percentiles / mean / stddev / histogram.
/// pK uses index `(K/100) * (n-1)` (nearest-rank, no interpolation);
/// p999 is the 99.9th percentile on the same rule.
inline JitterReport jitter_report(std::vector<std::chrono::nanoseconds> samples) {
    JitterReport r;
    r.n = samples.size();
    if (r.n == 0) return r;

    for (auto s : samples) ++r.histogram[jitter_bucket(s)];

    std::sort(samples.begin(), samples.end());
    r.min = samples.front();
    r.max = samples.back();
    const auto at_pct = [&](int pct_x10) {  // per-mille: 500 = p50
        const std::size_t idx =
            (static_cast<std::size_t>(pct_x10) * (r.n - 1)) / 1000;
        return samples[idx];
    };
    r.p50 = at_pct(500);
    r.p95 = at_pct(950);
    r.p99 = at_pct(990);
    r.p999 = at_pct(999);

    long double acc = 0;
    for (auto s : samples) acc += static_cast<long double>(s.count());
    const long double mean = acc / static_cast<long double>(r.n);
    r.mean = std::chrono::nanoseconds{static_cast<std::int64_t>(mean)};

    long double var = 0;
    for (auto s : samples) {
        const long double d = static_cast<long double>(s.count()) - mean;
        var += d * d;
    }
    var /= static_cast<long double>(r.n);
    r.stddev = std::chrono::nanoseconds{
        static_cast<std::int64_t>(std::sqrt(static_cast<double>(var)))};
    return r;
}

/// Bounded long-run recorder. Capacity is fixed at construction; record()
/// never allocates. Samples past capacity increment dropped() (explicit,
/// never silent) but still land in the histogram and running max, so a
/// multi-hour run keeps an honest distribution shape in O(capacity) memory.
class JitterRecorder {
public:
    explicit JitterRecorder(std::size_t capacity) { samples_.reserve(capacity); }

    void record(std::chrono::nanoseconds v) noexcept {
        ++total_;
        ++histogram_[jitter_bucket(v)];
        if (v > max_) max_ = v;
        if (samples_.size() < samples_.capacity()) {
            samples_.push_back(v);
        } else {
            ++dropped_;
        }
    }

    std::size_t capacity() const noexcept { return samples_.capacity(); }
    std::uint64_t total() const noexcept { return total_; }
    std::uint64_t dropped() const noexcept { return dropped_; }
    std::chrono::nanoseconds max() const noexcept { return max_; }
    const std::array<std::uint64_t, kJitterBucketCount>& histogram() const noexcept {
        return histogram_;
    }

    /// Percentiles over the retained samples; histogram / max / n are then
    /// replaced with the full-run values (including dropped samples).
    /// n == total() seen; check dropped() to know how much percentile
    /// coverage the retained prefix represents.
    JitterReport report() const {
        JitterReport r = jitter_report(samples_);
        r.n = static_cast<std::size_t>(total_);
        r.histogram = histogram_;
        r.max = max_;
        return r;
    }

private:
    std::vector<std::chrono::nanoseconds> samples_;
    std::array<std::uint64_t, kJitterBucketCount> histogram_{};
    std::chrono::nanoseconds max_{0};
    std::uint64_t total_ = 0;
    std::uint64_t dropped_ = 0;
};

inline double ns_to_ms(std::chrono::nanoseconds ns) noexcept {
    return static_cast<double>(ns.count()) / 1'000'000.0;
}

} // namespace flowcoro::rt
