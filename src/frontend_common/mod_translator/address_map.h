// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "frontend_common/mod_translator/code_patch.h"

namespace ModTranslator {

// Where the pieces of one game version ended up in another. Holds addresses only, no game code.
class AddressMap {
public:
    enum class Kind : std::uint8_t { Code, Data };

    // Bytes [source, source + size) of the old version match [target, target + size) of the new
    // one, instruction for instruction, apart from operands that encode an address.
    struct Range {
        std::uint32_t source;
        std::uint32_t target;
        std::uint32_t size;
        Kind kind;
    };

    AddressMap(std::string source_build, std::string target_build, std::vector<Range> ranges);

    static std::optional<AddressMap> Load(const std::filesystem::path& path);
    bool Save(const std::filesystem::path& path) const;

    const std::string& SourceBuild() const { return source_build; }
    const std::string& TargetBuild() const { return target_build; }

    // The range that holds all of [address, address + size), if any.
    const Range* Find(std::uint32_t address, std::uint32_t size) const;

private:
    std::string source_build;
    std::string target_build;
    std::vector<Range> ranges;
};

struct PatchTranslation {
    CodePatch patch;
    std::vector<std::string> problems; // empty when every byte was translated
    bool Ok() const { return problems.empty(); }
};

// Moves a patch to the map's target version and re-aims its branches. All or nothing: half a patch
// can crash the game, so callers must not use the result unless Ok().
PatchTranslation TranslatePatch(const CodePatch& patch, const AddressMap& map);

} // namespace ModTranslator
