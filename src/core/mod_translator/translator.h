// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <memory>
#include <string>

#include "core/mod_translator/compatibility.h"
#include "core/mod_translator/nso.h"

namespace ModTranslator {

// "1.2.1" for a build ID of a game version this feature knows, otherwise empty.
std::string GameVersionName(const std::string& build_id);

// Everything needed to convert mods to one game version, given that version's own program without
// mods. The address maps are read from disk.
Translator MakeTranslator(const std::filesystem::path& maps_folder,
                          std::shared_ptr<const NsoImage> game);

} // namespace ModTranslator
