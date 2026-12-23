// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "frontend_common/mod_translator/code_patch.h"

namespace ModTranslator {

// The code-related part of one TKMM mod, or of one of its options.
struct TkmmContent {
    std::string folder; // relative to TKMM's "contents" folder
    std::vector<CodePatch> patches;
    std::vector<std::string> plugins; // file names under <folder>/exefs
    std::vector<std::string> cheat_builds;
};

struct TkmmOption {
    std::string name;
    std::int32_t priority{};
    TkmmContent content;
};

struct TkmmOptionGroup {
    std::string name;
    bool required{};
    std::vector<TkmmOption> options;
};

struct TkmmMod {
    std::string id;
    std::string name;
    std::string version;
    TkmmContent content;
    std::vector<TkmmOptionGroup> groups;
};

struct TkmmProfileMod {
    std::size_t mod{};
    bool enabled{};
    // Selected option indices per group, in TKMM's own order.
    std::vector<std::pair<std::size_t, std::vector<std::size_t>>> selected;
};

struct TkmmProfile {
    std::string name;
    std::vector<TkmmProfileMod> mods; // first is highest priority
};

// One step of a merge. Later steps override earlier ones.
struct TkmmMergeStep {
    std::size_t mod{};
    const TkmmContent* content{};
};

// Read-only view of TKMM's library file (state.db).
struct TkmmLibrary {
    std::vector<TkmmMod> mods;
    std::vector<TkmmProfile> profiles;
    std::optional<std::size_t> current_profile;

    static std::optional<TkmmLibrary> Load(const std::filesystem::path& state_db,
                                           std::string& error);

    // Same order as TkModManager.GetMergeTargets. The pointers belong to this object.
    std::vector<TkmmMergeStep> MergeOrder(std::size_t profile) const;
};

} // namespace ModTranslator
