// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <bitset>
#include "common/redline.h"

namespace RedLinePreset {

using Profile = Settings::RLProfile;
// In display order: Reserve, Flow, Pace, Response, Forge.
using Rows = std::array<int, 5>;
constexpr int enabled = static_cast<int>(Settings::RLChoice::Enabled);
constexpr int existing = static_cast<int>(Settings::RLChoice::Existing);
constexpr int FromIndex(int index) {
    return index + existing;
}
constexpr int ToIndex(int value) {
    return value - existing;
}
constexpr Rows automatic{enabled, enabled, enabled,
                         static_cast<int>(Settings::ResolveResponse(Profile::Automatic,
                                                                    Settings::RLResponse::Follow)),
                         enabled};

struct State {
    Profile profile;
    Rows rows;
    std::bitset<5> local{};
    bool profile_local{};
    // A displayed preset can differ from the stored value (e.g. inherited Follow).
    Rows stored = rows;

    void Initialize() {
        if (profile == Profile::Standard) {
            rows.fill(existing);
            return;
        }
        for (size_t i = 0; i < rows.size(); ++i) {
            if (rows[i] == static_cast<int>(Settings::RLChoice::Follow)) {
                rows[i] = profile == Profile::Automatic ? automatic[i] : existing;
            }
        }
        if (profile == Profile::Automatic && rows != automatic) {
            profile = Profile::Custom;
            if (profile_local || local.any()) {
                MakeCustom();
            }
        }
    }

    void Select(Profile selected) {
        if (selected == Profile::Custom) {
            MakeCustom();
            return;
        }
        profile = selected;
        profile_local = true;
        local.set();
        rows = automatic;
        if (selected == Profile::Standard) {
            rows.fill(existing);
        }
    }

    void Edit(size_t index, int value, bool restore = false) {
        const bool restored_follow =
            restore && value == static_cast<int>(Settings::RLChoice::Follow);
        if (restore) {
            stored[index] = value;
            local.reset(index);
            if (restored_follow) {
                value = existing;
            }
        }
        if (rows[index] == value) {
            return;
        }
        rows[index] = value;
        local[index] = !restore;
        MakeCustom();
        if (restored_follow) {
            local.reset(index);
        }
    }

private:
    void MakeCustom() {
        profile = Profile::Custom;
        profile_local = true;
        // Pin only inherited rows whose raw values would change meaning under Custom.
        for (size_t i = 0; i < rows.size(); ++i) {
            const int effective_stored =
                stored[i] == static_cast<int>(Settings::RLChoice::Follow) ? existing : stored[i];
            if (effective_stored != rows[i]) {
                local.set(i);
            }
        }
    }
};

} // namespace RedLinePreset
