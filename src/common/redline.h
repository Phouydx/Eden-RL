// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/settings.h"

namespace Settings {

constexpr bool RLResolve(RLProfile profile, RLChoice choice) {
    return (profile == RLProfile::Automatic && choice == RLChoice::Follow) ||
           ((profile == RLProfile::Automatic || profile == RLProfile::Custom) &&
            choice == RLChoice::Enabled);
}

inline bool RLActive(RLChoice choice) {
    return RLResolve(values.rl_profile.GetValue(), choice);
}

constexpr RLResponse ResolveResponse(RLProfile profile, RLResponse mode) {
    if (profile != RLProfile::Automatic && profile != RLProfile::Custom) {
        return RLResponse::Existing;
    }
    switch (mode) {
    case RLResponse::Follow:
        return profile == RLProfile::Automatic ? RLResponse::Enabled : RLResponse::Existing;
    case RLResponse::Enabled:
    case RLResponse::LowLatency:
    case RLResponse::Boost:
        return mode;
    case RLResponse::Existing:
    default:
        return RLResponse::Existing;
    }
}

inline RLResponse ActiveResponse() {
    return ResolveResponse(values.rl_profile.GetValue(), values.rl_response.GetValue());
}

inline bool LowLatencyActive() {
    // Frames are only composed early on the multicore vsync thread, so the mode is all or nothing.
    return values.rl_low_latency.GetValue() && values.use_multi_core.GetValue();
}

} // namespace Settings