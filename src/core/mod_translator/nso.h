// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/mod_translator/address_map.h"

namespace ModTranslator {

// A program module, unpacked the way it sits in memory.
struct NsoImage {
    struct Segment {
        std::uint32_t address{};
        std::uint32_t size{};
    };

    std::string build_id;
    std::array<Segment, 3> segments; // code, constants, data
    std::uint32_t bss_size{};
    std::vector<std::uint8_t> memory; // from the load address to the end of the data, without bss

    static std::optional<NsoImage> Read(std::span<const std::uint8_t> file);

    // The same module with this image's memory in place of the original's. The segments must be
    // unchanged.
    std::vector<std::uint8_t> Write(std::span<const std::uint8_t> original) const;

    bool IsCode(std::uint32_t address) const {
        return address >= segments[0].address && address - segments[0].address < segments[0].size;
    }
    std::optional<std::uint32_t> Word(std::uint32_t address) const;
};

GameCode MakeGameCode(std::shared_ptr<const NsoImage> game);

} // namespace ModTranslator
