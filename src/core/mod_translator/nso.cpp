// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <utility>

#include "common/lz4_compression.h"
#include "core/mod_translator/nso.h"

namespace ModTranslator {
namespace {

constexpr std::size_t HeaderSize = 0x100;
constexpr std::size_t FlagsOffset = 0xC;
constexpr std::size_t SegmentsOffset = 0x10;
constexpr std::size_t PackedSizesOffset = 0x60;
constexpr std::uint32_t MaxImageSize = 0x20000000; // far above any real game

std::uint32_t U32(std::span<const std::uint8_t> data, std::size_t offset) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= std::uint32_t{data[offset + i]} << (8 * i);
    return value;
}

void PutU32(std::vector<std::uint8_t>& data, std::size_t offset, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        data[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
}

} // Anonymous namespace

std::optional<NsoImage> NsoImage::Read(std::span<const std::uint8_t> file) {
    const auto build = ReadNsoBuildId(file);
    if (!build || file.size() < HeaderSize)
        return std::nullopt;
    NsoImage image;
    image.build_id = *build;
    const std::uint32_t flags = U32(file, FlagsOffset);
    std::uint64_t end = 0;
    for (std::size_t i = 0; i < 3; ++i) {
        const std::size_t header = SegmentsOffset + i * 0x10;
        auto& segment = image.segments[i];
        segment = {U32(file, header + 4), U32(file, header + 8)};
        if (segment.address < end || segment.address % 0x1000 != 0)
            return std::nullopt; // out of order, or on top of the one before
        end = std::uint64_t{segment.address} + segment.size;
        if (end > MaxImageSize)
            return std::nullopt;
    }
    image.bss_size = U32(file, SegmentsOffset + 2 * 0x10 + 0xC);
    image.memory.resize(static_cast<std::size_t>(end));
    for (std::size_t i = 0; i < 3; ++i) {
        const auto& segment = image.segments[i];
        const bool packed = (flags >> i & 1) != 0;
        const std::size_t offset = U32(file, SegmentsOffset + i * 0x10);
        const std::size_t size = packed ? U32(file, PackedSizesOffset + i * 4) : segment.size;
        if (offset > file.size() || size > file.size() - offset)
            return std::nullopt;
        if (segment.size == 0)
            continue;
        auto* to = image.memory.data() + segment.address;
        if (!packed)
            std::memcpy(to, file.data() + offset, size);
        else if (Common::Compression::DecompressDataLZ4(to, segment.size, file.data() + offset,
                                                        size) != static_cast<int>(segment.size))
            return std::nullopt;
    }
    return image;
}

std::vector<std::uint8_t> NsoImage::Write(std::span<const std::uint8_t> original) const {
    std::vector<std::uint8_t> file{original.begin(), original.begin() + HeaderSize};
    // Not packed, and without the checksums of the old contents.
    PutU32(file, FlagsOffset, U32(original, FlagsOffset) & ~0x3Fu);
    std::fill(file.begin() + 0xA0, file.end(), std::uint8_t{0});
    for (std::size_t i = 0; i < 3; ++i) {
        PutU32(file, SegmentsOffset + i * 0x10, static_cast<std::uint32_t>(file.size()));
        PutU32(file, PackedSizesOffset + i * 4, segments[i].size);
        const auto begin = memory.begin() + segments[i].address;
        file.insert(file.end(), begin, begin + segments[i].size);
    }
    // The header can name a module text between itself and the code. It is not kept.
    PutU32(file, 0x1C, HeaderSize);
    PutU32(file, 0x2C, 0);
    return file;
}

std::optional<std::uint32_t> NsoImage::Word(std::uint32_t address) const {
    if (address % 4 != 0 || memory.size() < 4 || address > memory.size() - 4)
        return std::nullopt;
    return U32(memory, address);
}

GameCode MakeGameCode(std::shared_ptr<const NsoImage> game) {
    return [game = std::move(game)](std::uint32_t address) -> std::optional<std::uint32_t> {
        return game->IsCode(address) ? game->Word(address) : std::nullopt;
    };
}

} // namespace ModTranslator
