/**
 * @file rt_jitter.h
 * @brief Percentile / distribution helpers for flowcoro::rt latency samples.
 *
 * Not a runtime monitor: callers record tick-to-tick or deadline-tardiness
 * durations themselves, then fold them here. No production SLO is implied.
 *
 * JitterRecorder is the long-run shape: fixed capacity chosen up front
 * (no allocation after construction). Measurement honesty contract
 * (2026-12-22 review fix — the old recorder kept only the first
 * `capacity` samples, so p99/mean froze at the run's healthy prefix
 * while the tail went unmeasured):
 *   - n / histogram / min / max / mean / stddev are exact over EVERY
 *     sample seen (running aggregates, dropped samples included).
 *   - Percentiles come from a uniform reservoir sample (Algorithm R,
 *     deterministic seed) of the full run, so they estimate the whole
 *     run's distribution instead of its prefix. `retained` in the
 *     report says how many samples back the percentiles; `dropped`
 *     says how many were not retained. Percentiles are estimates
 *     whenever dropped > 0 — say so when quoting them.
 */

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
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
    std::size_t n = 0;         // samples seen (full run)
    std::size_t retained = 0;  // samples backing the percentiles
    std::uint64_t dropped = 0; // seen but not retained (percentiles estimated)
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
/// p999 is the 99.9th percentile on the same rule. Exact: retained == n.
inline JitterReport jitter_report(std::vector<std::chrono::nanoseconds> samples) {
    JitterReport r;
    r.n = samples.size();
    r.retained = samples.size();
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
/// never allocates. Retained samples are a uniform reservoir over the
/// whole run (Algorithm R), NOT the first `capacity` samples — a stall
/// in hour two moves the percentiles just as much as one in minute one.
/// Exact full-run aggregates (n/histogram/min/max/mean/stddev) are
/// maintained incrementally; only the percentiles are reservoir estimates
/// once dropped() > 0.
class JitterRecorder {
public:
    explicit JitterRecorder(std::size_t capacity) {
        if (capacity == 0) {
            throw std::invalid_argument(
                "JitterRecorder: capacity must be > 0 (a zero-capacity "
                "recorder would report percentiles over no samples)");
        }
        samples_.reserve(capacity);
    }

    void record(std::chrono::nanoseconds v) noexcept {
        if (v < std::chrono::nanoseconds{0}) v = std::chrono::nanoseconds{0};
        ++total_;
        ++histogram_[jitter_bucket(v)];
        if (total_ == 1 || v < min_) min_ = v;
        if (v > max_) max_ = v;
        // Welford running mean/variance over every sample (exact, no prefix).
        const long double x = static_cast<long double>(v.count());
        const long double delta = x - mean_;
        mean_ += delta / static_cast<long double>(total_);
        m2_ += delta * (x - mean_);

        if (samples_.size() < samples_.capacity()) {
            samples_.push_back(v);
        } else {
            ++dropped_;
            // Algorithm R: the total_-th sample enters the reservoir with
            // probability capacity/total_, replacing a uniform slot.
            const std::uint64_t slot = next_rand() % total_;
            if (slot < samples_.capacity()) {
                samples_[static_cast<std::size_t>(slot)] = v;
            }
        }
    }

    std::size_t capacity() const noexcept { return samples_.capacity(); }
    std::uint64_t total() const noexcept { return total_; }
    std::uint64_t dropped() const noexcept { return dropped_; }
    std::chrono::nanoseconds min() const noexcept { return min_; }
    std::chrono::nanoseconds max() const noexcept { return max_; }
    const std::array<std::uint64_t, kJitterBucketCount>& histogram() const noexcept {
        return histogram_;
    }

    /// Full-run report: n/histogram/min/max/mean/stddev exact over every
    /// sample; percentiles from the uniform reservoir (`retained` samples,
    /// estimates when `dropped` > 0).
    JitterReport report() const {
        JitterReport r = jitter_report(samples_);
        r.n = static_cast<std::size_t>(total_);
        r.retained = samples_.size();
        r.dropped = dropped_;
        r.histogram = histogram_;
        if (total_ > 0) {
            r.min = min_;
            r.max = max_;
            r.mean = std::chrono::nanoseconds{static_cast<std::int64_t>(mean_)};
            const long double var = m2_ / static_cast<long double>(total_);
            r.stddev = std::chrono::nanoseconds{static_cast<std::int64_t>(
                std::sqrt(static_cast<double>(var)))};
        }
        return r;
    }

private:
    // splitmix64: deterministic across runs/platforms so reservoir contents
    // (and therefore reported percentiles) are reproducible in tests.
    std::uint64_t next_rand() noexcept {
        std::uint64_t z = (rng_state_ += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }

    std::vector<std::chrono::nanoseconds> samples_;
    std::array<std::uint64_t, kJitterBucketCount> histogram_{};
    std::chrono::nanoseconds min_{0};
    std::chrono::nanoseconds max_{0};
    long double mean_ = 0;
    long double m2_ = 0;
    std::uint64_t total_ = 0;
    std::uint64_t dropped_ = 0;
    std::uint64_t rng_state_ = 0x243F6A8885A308D3ULL;
};

inline double ns_to_ms(std::chrono::nanoseconds ns) noexcept {
    return static_cast<double>(ns.count()) / 1'000'000.0;
}

} // namespace flowcoro::rt
