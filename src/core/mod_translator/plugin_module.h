// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/mod_translator/arm64.h"
#include "core/mod_translator/nso.h"

namespace ModTranslator {

// A code plugin (subsdk) with everything its own headers say about it. Addresses are relative to
// the start of the plugin.
struct PluginModule {
    NsoImage image;
    std::vector<Arm64::Op> code; // one per instruction, from address 0
    std::uint32_t code_end{};
    std::uint32_t constants_start{};
    std::uint32_t constants_end{};
    std::uint32_t data_start{};
    std::uint32_t file_end{};
    std::uint32_t end{}; // with bss

    std::optional<std::uint32_t> init; // the function that starts the plugin
    std::unordered_map<std::uint32_t, std::uint32_t> pointers; // cell to plugin address
    std::map<std::uint32_t, std::string> imports;              // cell to symbol
    std::vector<std::uint32_t> functions; // starts named by symbols and unwind tables
    std::vector<std::uint32_t> tables;    // where the loader's own tables start

    static std::optional<PluginModule> Load(NsoImage image);

    const Arm64::Op& At(std::int64_t address) const;
    // Little-endian value from the file image. Zero in bss.
    std::uint64_t Value(std::uint32_t address, unsigned size) const;
};

// Addresses other parts of a program call or point to. Used on the game itself.
std::vector<bool> FindFunctionStarts(const NsoImage& game);

} // namespace ModTranslator
