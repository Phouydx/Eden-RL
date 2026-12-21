// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <numeric>
#include <span>
#include <vector>

namespace RL {
using Clock = std::chrono::steady_clock;
struct Frame {
    double elapsed_ms, interval_ms;
    std::uint64_t usage_bytes, soft_bytes;
};
struct Batch {
    std::vector<Frame> frames;
    std::uint64_t dropped{};
};
struct Summary {
    double fps{}, low1{}, low01{};
};
inline Summary Summarize(std::span<const Frame> history) {
    if (history.empty()) {
        return {};
    }
    std::vector<double> ms;
    ms.reserve(history.size());
    for (const auto& frame : history) {
        ms.push_back(frame.interval_ms);
    }
    std::sort(ms.rbegin(), ms.rend());
    // Invert the mean duration of the slowest ceil(n / divisor) frames.
    const auto rate = [&](std::size_t divisor) {
        if (ms.size() < divisor) {
            return 0.0;
        }
        const auto count = (ms.size() + divisor - 1) / divisor;
        return 1000.0 * count / std::accumulate(ms.begin(), ms.begin() + count, 0.0);
    };
    return {rate(1), rate(100), rate(1000)};
}

namespace Detail {
inline std::atomic_bool enabled{};
inline std::mutex mutex;
inline Batch pending;
inline Clock::time_point start, previous;
inline std::uint64_t usage{}, soft{};
} // namespace Detail

inline void Enable(bool active) {
    std::scoped_lock lock{Detail::mutex};
    Detail::enabled = active;
    Detail::start = Detail::previous = {};
    Detail::usage = Detail::soft = 0;
    Detail::pending = {};
    if (active) {
        Detail::pending.frames.reserve(4096);
    }
}

inline void BreakInterval() {
    std::scoped_lock lock{Detail::mutex};
    Detail::previous = {};
}

inline void PublishMemory(std::uint64_t usage, std::uint64_t soft) {
    if (Detail::enabled.load(std::memory_order_relaxed)) {
        std::scoped_lock lock{Detail::mutex};
        Detail::usage = usage;
        Detail::soft = soft;
    }
}

inline void Tick(Clock::time_point now) {
    using Ms = std::chrono::duration<double, std::milli>;
    std::scoped_lock lock{Detail::mutex};
    if (!Detail::enabled || now <= Detail::previous) {
        return;
    }
    if (Detail::start == Clock::time_point{}) {
        Detail::start = now;
    }
    if (Detail::previous != Clock::time_point{}) {
        if (Detail::pending.frames.size() < 4096) {
            Detail::pending.frames.push_back({Ms(now - Detail::start).count(),
                                              Ms(now - Detail::previous).count(),
                                              Detail::usage, Detail::soft});
        } else {
            ++Detail::pending.dropped;
        }
    }
    Detail::previous = now;
}

inline void Tick() {
    if (Detail::enabled.load(std::memory_order_relaxed)) {
        Tick(Clock::now());
    }
}

inline Batch Drain(bool stop = false) {
    Batch result;
    if (!stop) {
        result.frames.reserve(4096);
    }
    std::scoped_lock lock{Detail::mutex};
    if (stop) {
        Detail::enabled = false;
    }
    std::swap(result, Detail::pending);
    return result;
}
} // namespace RL
