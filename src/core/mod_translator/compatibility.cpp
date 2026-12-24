// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <system_error>

#include "core/mod_translator/compatibility.h"

namespace ModTranslator {
namespace fs = std::filesystem;
namespace {

std::string Utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

std::string Lower(std::string text) {
    std::ranges::transform(text, text.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::vector<std::uint8_t> ReadAll(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

bool IsPluginName(const std::string& name) {
    return name.size() == 7 && name.starts_with("subsdk") && name[6] >= '0' && name[6] <= '9';
}

bool IsGameModule(const std::string& name) {
    return name == "main" || name == "rtld" || name == "sdk";
}

void Raise(ModReport& report, Verdict verdict, std::string reason) {
    report.verdict = std::max(report.verdict, verdict);
    if (std::ranges::find(report.reasons, reason) == report.reasons.end())
        report.reasons.push_back(std::move(reason));
}

} // Anonymous namespace

SourceMod ScanMod(const fs::path& folder) {
    SourceMod mod;
    mod.name = Utf8(folder.filename());
    mod.path = folder;

    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::recursive_directory_iterator it{folder, ec}, end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec))
            files.push_back(it->path());
    }
    if (ec)
        mod.unreadable.push_back(ec.message());
    std::ranges::sort(files); // directory order differs between systems

    for (const auto& file : files) {
        const auto parent = Lower(Utf8(file.parent_path().filename()));
        const auto name = Lower(Utf8(file.filename()));
        if (parent == "exefs") {
            if (name.ends_with(".ips")) {
                if (auto patch = ReadIps(ReadAll(file), name.substr(0, name.find('.'))))
                    mod.patches.push_back(std::move(*patch));
                else
                    mod.unreadable.push_back(Utf8(file.filename()));
            } else if (name.ends_with(".pchtxt") || name.ends_with(".pchtxt.txt")) {
                const auto data = ReadAll(file);
                if (auto patch =
                        ReadPchtxt({reinterpret_cast<const char*>(data.data()), data.size()}))
                    mod.patches.push_back(std::move(*patch));
                else
                    mod.unreadable.push_back(Utf8(file.filename()));
            } else if (IsPluginName(name)) {
                ModPlugin plugin{file, {}, ReadAll(file)};
                if (auto build = ReadNsoBuildId(plugin.data)) {
                    plugin.build_id = std::move(*build);
                    mod.plugins.push_back(std::move(plugin));
                } else {
                    mod.unreadable.push_back(Utf8(file.filename()));
                }
            } else if (IsGameModule(name)) {
                mod.replaced_modules.push_back(name);
            }
        } else if (parent == "cheats" && name.ends_with(".txt")) {
            mod.cheat_builds.push_back(NormalizeBuildId(name.substr(0, name.size() - 4)));
        } else {
            for (const auto& part : file.lexically_relative(folder).parent_path())
                mod.has_data_files |= Lower(Utf8(part)).starts_with("romfs");
        }
    }
    return mod;
}

std::vector<SourceMod> ScanMods(const fs::path& folder) {
    std::vector<fs::path> folders;
    std::error_code ec;
    for (fs::directory_iterator it{folder, ec}, end; !ec && it != end; it.increment(ec)) {
        if (it->is_directory(ec))
            folders.push_back(it->path());
    }
    std::ranges::sort(folders);
    std::vector<SourceMod> mods;
    for (const auto& path : folders)
        mods.push_back(ScanMod(path));
    return mods;
}

const AddressMap* Translator::MapFrom(const std::string& source_build) const {
    const auto source = NormalizeBuildId(source_build);
    const auto target = NormalizeBuildId(target_build);
    const auto it = std::ranges::find_if(maps, [&](const AddressMap& map) {
        return map.SourceBuild() == source && map.TargetBuild() == target;
    });
    return it == maps.end() ? nullptr : &*it;
}

ModReport CheckPatches(const std::vector<CodePatch>& patches, const Translator& translator) {
    ModReport report;
    const auto target = NormalizeBuildId(translator.target_build);
    const auto name_of = [&](const std::string& build) {
        return translator.version_name ? translator.version_name(build) : std::string{};
    };
    // A mod that ships one patch per game version already has what this version needs.
    if (std::ranges::any_of(patches, [&](const auto& p) { return p.build_id == target; }))
        return report;

    std::vector<std::string> failures;
    // Several builds of the same change must not be applied on top of each other, so take the
    // patches of one version only: the first one that translates completely.
    std::vector<std::string> builds;
    for (const auto& patch : patches) {
        const bool game_version =
            translator.MapFrom(patch.build_id) != nullptr || !name_of(patch.build_id).empty();
        if (game_version && std::ranges::find(builds, patch.build_id) == builds.end())
            builds.push_back(patch.build_id);
    }
    for (const auto& build : builds) {
        const auto version = name_of(build).empty() ? build.substr(0, 8) : name_of(build);
        const auto* map = translator.MapFrom(build);
        if (map == nullptr) {
            failures.push_back("Its patch is for " + version +
                               ", and there is no address map for that version yet");
            continue;
        }
        std::vector<CodePatch> translated;
        std::string problem;
        for (const auto& patch : patches) {
            if (patch.build_id != build)
                continue;
            auto result = TranslatePatch(patch, *map, translator.game);
            if (!result.Ok()) {
                problem = result.problems.front();
                if (result.problems.size() > 1)
                    problem += " (and " + std::to_string(result.problems.size() - 1) + " more)";
                break;
            }
            translated.push_back(std::move(result.patch));
        }
        if (problem.empty()) {
            report.translated = std::move(translated);
            Raise(report, Verdict::Translatable, "Patch converted from " + version);
            return report;
        }
        failures.push_back("Its " + version + " patch could not be converted: " + problem);
    }
    for (auto& failure : failures)
        Raise(report, Verdict::Blocked, std::move(failure));
    return report;
}

ModReport CheckMod(const SourceMod& mod, const Translator& translator) {
    ModReport report = CheckPatches(mod.patches, translator);
    report.name = mod.name;
    const auto target = NormalizeBuildId(translator.target_build);

    for (const auto& plugin : mod.plugins) {
        const auto name = Utf8(plugin.path.filename());
        if (!translator.plugin) {
            Raise(report, Verdict::NeedsCheck, "Plugin " + name + " has not been analysed");
            continue;
        }
        const auto result = translator.plugin(plugin.data);
        if (result.verdict != Verdict::Compatible)
            Raise(report, result.verdict, name + ": " + result.reason);
    }
    for (const auto& module : mod.replaced_modules)
        Raise(report, Verdict::Blocked, "It replaces the game's whole " + module + " program");
    for (const auto& file : mod.unreadable)
        Raise(report, Verdict::NeedsCheck, "Could not read " + file);
    if (!mod.cheat_builds.empty() &&
        std::ranges::none_of(mod.cheat_builds, [&](const std::string& build) {
            // Cheat files are named after the first 16 digits only.
            return !build.empty() && target.starts_with(build);
        }))
        Raise(report, Verdict::NeedsCheck, "Its cheats are for another version and stay off");
    return report;
}

} // namespace ModTranslator
