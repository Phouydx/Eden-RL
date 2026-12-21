// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>

namespace Vulkan {

class RLPacer {
    using Clock = std::chrono::steady_clock;

public:
    // The caller supplies time and performs any wait. Zero disables the schedule.
    Clock::time_point Next(Clock::time_point now, double fps) {
        if (fps <= 0.0) {
            target = 0.0;
            return now;
        }
        if (fps != target) {
            target = fps;
            interval = std::chrono::duration_cast<Clock::duration>(
                std::chrono::duration<double>{1.0 / fps});
            deadline = now;
        }
        deadline += interval;
        if (deadline < now) {
            // Drop missed slots instead of paying them back with short frames.
            deadline = now;
        }
        return deadline;
    }

private:
    double target{};
    Clock::duration interval{};
    Clock::time_point deadline{};
};

} // namespace Vulkan
