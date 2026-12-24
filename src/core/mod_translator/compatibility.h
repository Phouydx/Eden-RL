// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "core/mod_translator/address_map.h"
#include "core/mod_translator/code_patch.h"

namespace ModTranslator {

struct ModPlugin {
    std::filesystem::path path;
    std::string build_id;
    std::vector<std::uint8_t> data;
};

// A mod folder as the player added it to Eden-RL. Only code is read; other files are counted.
struct SourceMod {
    std::string name;
    std::filesystem::path path;
    std::vector<CodePatch> patches;
    std::vector<ModPlugin> plugins;
    std::vector<std::string> cheat_builds;
    std::vector<std::string> replaced_modules; // whole game programs shipped by the mod
    std::vector<std::string> unreadable;
    bool has_data_files{};
};

SourceMod ScanMod(const std::filesystem::path& folder);
// Every direct subfolder is one mod.
std::vector<SourceMod> ScanMods(const std::filesystem::path& folder);

enum class Verdict {
    Compatible,   // works on the target version as it is
    Translatable, // code will be converted
    NeedsCheck,   // Eden-RL cannot tell yet; kept unchanged
    Blocked,      // would not work; its code is left out
};

struct PluginResult {
    Verdict verdict{Verdict::NeedsCheck};
    std::string reason;
    std::vector<std::uint8_t> data; // the converted plugin when Translatable
};

struct Translator {
    std::string target_build;
    std::vector<AddressMap> maps;
    GameCode game; // the code of the target version, without mods
    // Decides about a plugin, and converts it if needed. Without it plugins are NeedsCheck.
    std::function<PluginResult(const std::vector<std::uint8_t>& plugin)> plugin;
    // Optional: "1.2.1" for a build ID. Empty result means the build is not a known game version.
    std::function<std::string(const std::string& build_id)> version_name;

    const AddressMap* MapFrom(const std::string& source_build) const;
};

struct ModReport {
    std::string name;
    Verdict verdict{Verdict::Compatible};
    std::vector<std::string> reasons;
    std::vector<CodePatch> translated; // patches ready for the target version
};

ModReport CheckPatches(const std::vector<CodePatch>& patches, const Translator& translator);
ModReport CheckMod(const SourceMod& mod, const Translator& translator);

} // namespace ModTranslator
