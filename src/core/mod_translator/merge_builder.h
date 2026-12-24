// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "core/mod_translator/compatibility.h"
#include "core/mod_translator/tkmm_library.h"

namespace ModTranslator {

struct MergeRequest {
    std::filesystem::path tkmm_merge;    // TKMM's merged output, only ever read
    std::filesystem::path tkmm_contents; // TKMM's "contents" folder, only ever read
    const TkmmLibrary* library{};
    std::size_t profile{};
    std::vector<SourceMod> sources; // the mods added to Eden-RL
    const Translator* translator{};
    std::filesystem::path output;
    bool check_only{}; // report on the mods without writing anything
    // Optional: files done and files in total. Return false to cancel.
    std::function<bool(std::size_t, std::size_t)> progress;
};

struct MergeResult {
    bool ok{};
    std::string error;
    std::vector<ModReport> mods; // highest priority first, as TKMM lists them
    std::vector<std::string> notes;
};

// Makes a complete new merge in request.output. The previous one is replaced only on success.
MergeResult BuildMerge(const MergeRequest& request);

// Whether an earlier merge still fits this game version and TKMM's present output.
bool IsMergeCurrent(const std::filesystem::path& output, const std::filesystem::path& tkmm_merge,
                    const std::string& target_build);

enum class MergeState {
    None,     // no merge was made for this game
    Off,      // the player went back to TKMM's merge
    Outdated, // the game version or TKMM's merge changed
    Ready,
};

struct ExistingMerge {
    MergeState state{MergeState::None};
    std::filesystem::path folder;
    std::filesystem::path tkmm_merge; // the folder it takes the place of
};

// Each game has its own folder. The merge inside is named after the folder it replaces, because
// Eden orders mods by folder name.
ExistingMerge FindMerge(const std::filesystem::path& game_folder, const std::string& target_build);
std::filesystem::path GetGameFolder(const std::filesystem::path& eden_folder,
                                    const std::string& title);
// Where the player puts the original mods, and where address maps are kept.
std::filesystem::path GetModsFolder(const std::filesystem::path& eden_folder,
                                    const std::string& title);
std::filesystem::path GetMapsFolder(const std::filesystem::path& eden_folder);

// Which mod folder a TKMM merge fills: empty text for the SD card's folder of this game, the
// folder's name for one in Eden's load folder, or nothing if Eden does not load it at all.
std::optional<std::string> FindSlot(const std::filesystem::path& tkmm_merge,
                                    const std::filesystem::path& sd_card,
                                    const std::filesystem::path& load,
                                    const std::string& title);
bool SetMergeEnabled(const std::filesystem::path& game_folder, bool enabled);

} // namespace ModTranslator
