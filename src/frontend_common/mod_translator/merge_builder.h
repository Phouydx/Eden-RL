// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "frontend_common/mod_translator/compatibility.h"
#include "frontend_common/mod_translator/tkmm_library.h"

namespace ModTranslator {

struct MergeRequest {
    std::filesystem::path tkmm_merge;    // TKMM's merged output, only ever read
    std::filesystem::path tkmm_contents; // TKMM's "contents" folder, only ever read
    const TkmmLibrary* library{};
    std::size_t profile{};
    std::vector<SourceMod> sources; // the mods added to Eden-RL
    const Translator* translator{};
    std::filesystem::path output;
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

} // namespace ModTranslator
