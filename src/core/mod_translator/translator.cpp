// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <system_error>
#include <utility>

#include "core/mod_translator/translator.h"

namespace ModTranslator {
namespace {

struct KnownVersion {
    std::string_view build_id;
    std::string_view name;
};

// The Legend of Zelda: Tears of the Kingdom
constexpr std::array KnownVersions{
    KnownVersion{"082ce09b", "1.0.0"}, KnownVersion{"d5ad6ac7", "1.1.0"},
    KnownVersion{"168dd518", "1.1.1"}, KnownVersion{"9a10ed94", "1.1.2"},
    KnownVersion{"6f32c68d", "1.2.0"}, KnownVersion{"9b4e4365", "1.2.1"},
    KnownVersion{"6265f94d", "1.4.0"}, KnownVersion{"965eab9c", "1.4.1"},
    KnownVersion{"5cb42b1c", "1.4.2"}, KnownVersion{"277178b7", "1.4.3"},
    KnownVersion{"e14feff3", "1.5.0"},
};

} // Anonymous namespace

std::string GameVersionName(const std::string& build_id) {
    const auto build = NormalizeBuildId(build_id);
    for (const auto& version : KnownVersions) {
        if (build.starts_with(version.build_id))
            return std::string{version.name};
    }
    return {};
}

Translator MakeTranslator(const std::filesystem::path& maps_folder,
                          std::shared_ptr<const NsoImage> game) {
    Translator translator;
    translator.target_build = game->build_id;
    translator.game = MakeGameCode(std::move(game));
    translator.version_name = GameVersionName;
    std::error_code ec;
    for (std::filesystem::directory_iterator it{maps_folder, ec}, end; !ec && it != end;
         it.increment(ec)) {
        if (it->path().extension() != ".map")
            continue;
        auto map = AddressMap::Load(it->path());
        if (map && map->TargetBuild() == translator.target_build)
            translator.maps.push_back(std::move(*map));
    }
    return translator;
}

} // namespace ModTranslator
