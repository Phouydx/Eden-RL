// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace VideoCommon::Reserve {
using Bytes = std::uint64_t;
inline constexpr Bytes MiB = 1ULL << 20;
inline constexpr Bytes GiB = 1ULL << 30;

struct Sample {
    Bytes capacity{}, budget{}, usage{};
    bool valid{};
};

struct Limits {
    Bytes soft{}, normal{}, high{}, critical{};
};

struct Snapshot {
    Bytes usage{};
    std::optional<Limits> limits;
    bool valid{}, extended{}, emergency{};
};

constexpr Bytes Sub(Bytes a, Bytes b) {
    return a > b ? a - b : 0;
}

constexpr std::optional<Limits> ComputeLimits(const Sample& sample) {
    if (!sample.valid || sample.capacity < 16 * GiB || !sample.budget) {
        return std::nullopt;
    }
    const Bytes budget = (std::min)(sample.capacity, sample.budget);
    const Bytes soft = Sub(budget, (std::max)(GiB, budget / 25));
    const Bytes high = Sub(soft, 4 * GiB * 6 / 10 - 256 * MiB);
    const Bytes critical = Sub(soft, 4 * GiB * 2 / 10 - 128 * MiB);
    const Bytes normal = soft / 4 * 3 + soft % 4 * 3 / 4;
    return Limits{soft, (std::min)(normal, high), high, critical};
}

class Controller {
public:
    constexpr Snapshot Update(Sample sample, std::uint64_t now_ms,
                              std::optional<Limits> baseline = {}, bool allocation_pressure = false) {
        auto proposal = ComputeLimits(sample);
        if (proposal && baseline && baseline->soft >= 8 * GiB) {
            proposal->high = (std::min)(proposal->high, baseline->high);
            proposal->critical = (std::min)(proposal->critical, baseline->critical);
            proposal->normal = (std::min)(proposal->normal, proposal->high);
        }
        if (!proposal || allocation_pressure ||
            (last && (now_ms < *last || now_ms - *last > 1000))) {
            recovery.reset();
            suspended = true;
        }
        last = now_ms;
        if (!proposal) {
            return {sample.usage, current, false, false, allocation_pressure};
        }
        if (!current || proposal->soft < current->soft) {
            current = proposal;
            recovery.reset();
        }
        // Never credit an eviction before the driver reports it. Only raise limits after
        // a continuous low-pressure window, adopting its smallest proposal.
        if (current->soft < 8 * GiB || sample.usage >= current->critical) {
            suspended = true;
        }
        const bool dropped = proposal->soft < previous_soft;
        previous_soft = proposal->soft;
        if (dropped) {
            recovery.reset();
        }
        const Bytes high = recovery ? recovery->floor.high : proposal->high;
        if (allocation_pressure || sample.usage >= high - high / 10 ||
            (!suspended && proposal->soft == current->soft)) {
            recovery.reset();
        } else if (!recovery) {
            recovery = Window{now_ms, *proposal};
        } else if (now_ms - recovery->start >= 5000) {
            current = recovery->floor;
            recovery.reset();
            suspended = false;
        }
        const bool emergency = allocation_pressure || current->soft < 8 * GiB ||
                               sample.usage >= current->critical;
        return {sample.usage, current, true, !suspended && !emergency, emergency};
    }

private:
    struct Window {
        std::uint64_t start;
        Limits floor;
    };
    std::optional<Limits> current;
    std::optional<Window> recovery;
    std::optional<std::uint64_t> last;
    Bytes previous_soft{};
    bool suspended{};
};
} // namespace VideoCommon::Reserve
