// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <numeric>
#include <span>
#include <vector>

/// Lag meter for RL-Monitor. It measures the two delays the emulator can see for itself: how long a
/// finished game frame waits before it is handed to the graphics driver, and how often the
/// controller reports. Lag inside the game, the driver's queue and the display is not visible here.
namespace RL::Latency {

using Clock = std::chrono::steady_clock;

struct Summary {
    std::size_t frames{};
    double hold_mean_ms{};
    double hold_worst_ms{}; ///< Mean of the slowest 1% (at least one frame).
    std::size_t reports{};
    double report_ms{}; ///< Median gap between controller reports.
};

/// Fixed-size history that keeps the newest samples.
template <std::size_t N>
class Ring {
public:
    void Push(double value) {
        values[next] = value;
        next = (next + 1) % N;
        count = (std::min)(count + 1, N);
    }

    void Clear() {
        next = count = 0;
    }

    [[nodiscard]] std::vector<double> Copy() const {
        return {values.begin(), values.begin() + count};
    }

private:
    std::array<double, N> values{};
    std::size_t next{};
    std::size_t count{};
};

class Meter {
    using Ms = std::chrono::duration<double, std::milli>;

public:
    void Enable(bool active) {
        std::scoped_lock lock{mutex};
        enabled.store(active);
        ignore_before_ns = 0;
        holds.Clear();
        gaps.Clear();
        has_source = false;
    }

    /// Call when a paused game continues: frames queued before now waited for the user, not for Eden.
    void Resume(Clock::time_point now = Clock::now()) {
        std::scoped_lock lock{mutex};
        ignore_before_ns = std::chrono::nanoseconds(now.time_since_epoch()).count();
    }

    /// queued_ns is the Stamp() taken when the game queued the frame; zero means unknown.
    void RecordPresent(std::int64_t queued_ns, Clock::time_point now = Clock::now()) {
        if (queued_ns <= 0 || !enabled.load(std::memory_order_relaxed)) {
            return;
        }
        const double ms = Ms(now.time_since_epoch() - std::chrono::nanoseconds{queued_ns}).count();
        if (ms < 0.0) {
            return;
        }
        std::scoped_lock lock{mutex};
        if (queued_ns < ignore_before_ns) {
            return;
        }
        holds.Push(ms);
    }

    /// Call for every controller event. One report arrives as a burst of events, so events closer
    /// together than MergeMs count once, and gaps longer than IdleMs mean nothing was moving.
    void RecordInput(std::int64_t source, Clock::time_point now = Clock::now()) {
        if (!enabled.load(std::memory_order_relaxed)) {
            return;
        }
        std::scoped_lock lock{mutex};
        const double gap = has_source ? Ms(now - last_report).count() : IdleMs + 1.0;
        if (has_source && source != current_source && gap <= IdleMs) {
            return; // Follow one controller at a time.
        }
        if (has_source && source == current_source) {
            if (gap < MergeMs) {
                return;
            }
            if (gap <= IdleMs) {
                gaps.Push(gap);
            }
        } else {
            gaps.Clear();
        }
        has_source = true;
        current_source = source;
        last_report = now;
    }

    [[nodiscard]] Summary Summarize() const {
        std::vector<double> hold, gap;
        {
            std::scoped_lock lock{mutex};
            hold = holds.Copy();
            gap = gaps.Copy();
        }
        Summary result{.frames = hold.size(), .reports = gap.size()};
        if (!hold.empty()) {
            std::sort(hold.rbegin(), hold.rend());
            const std::size_t worst = (hold.size() + 99) / 100;
            result.hold_mean_ms = Mean(hold);
            result.hold_worst_ms = Mean(std::span{hold}.first(worst));
        }
        if (!gap.empty()) {
            const auto middle = gap.begin() + gap.size() / 2;
            std::nth_element(gap.begin(), middle, gap.end());
            result.report_ms = *middle;
        }
        return result;
    }

private:
    static constexpr double MergeMs = 0.3;
    static constexpr double IdleMs = 100.0;

    static double Mean(std::span<const double> values) {
        return std::accumulate(values.begin(), values.end(), 0.0) /
               static_cast<double>(values.size());
    }

    mutable std::mutex mutex;
    std::atomic_bool enabled{};
    std::int64_t ignore_before_ns{};
    Ring<600> holds;
    Ring<256> gaps;
    bool has_source{};
    std::int64_t current_source{};
    Clock::time_point last_report{};
};

inline Meter meter;

/// Host time in nanoseconds, for tagging a frame when the game queues it.
[[nodiscard]] inline std::int64_t Stamp() {
    return std::chrono::nanoseconds(Clock::now().time_since_epoch()).count();
}

} // namespace RL::Latency
