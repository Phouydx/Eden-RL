// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <utility>

#include "core/mod_translator/plugin_module.h"

namespace ModTranslator {
namespace {

constexpr std::uint32_t RelocRelative = 1027;
constexpr std::uint32_t RelocAbsolute = 257;
constexpr std::uint32_t RelocGlobal = 1025;
constexpr std::uint32_t RelocJump = 1026;

enum Tag : std::uint64_t {
    PltSize = 2,
    Hash = 4,
    StringTable = 5,
    SymbolTable = 6,
    Rela = 7,
    RelaSize = 8,
    Init = 12,
    JumpRela = 23,
    RelrSize = 35,
    Relr = 36,
    GnuHash = 0x6FFFFEF5,
};

// Bounds-checked reads, because a plugin file can hold anything.
class Reader {
public:
    explicit Reader(const std::vector<std::uint8_t>& data_) : data{data_} {}

    std::uint64_t Get(std::uint64_t address, unsigned size) const {
        if (address > data.size() || data.size() - address < size)
            return 0;
        std::uint64_t value = 0;
        for (unsigned i = 0; i < size; ++i)
            value |= std::uint64_t{data[static_cast<std::size_t>(address) + i]} << (8 * i);
        return value;
    }
    std::uint32_t U32(std::uint64_t address) const {
        return static_cast<std::uint32_t>(Get(address, 4));
    }
    std::uint64_t U64(std::uint64_t address) const {
        return Get(address, 8);
    }
    std::string Text(std::uint64_t address) const {
        std::string text;
        for (; address < data.size() && data[static_cast<std::size_t>(address)] != 0 &&
               text.size() < 4096;
             ++address)
            text += static_cast<char>(data[static_cast<std::size_t>(address)]);
        return text;
    }

private:
    const std::vector<std::uint8_t>& data;
};

struct Dynamic {
    std::map<std::uint64_t, std::uint64_t> tags;

    std::optional<std::uint64_t> Get(std::uint64_t tag) const {
        const auto it = tags.find(tag);
        return it == tags.end() ? std::nullopt : std::optional{it->second};
    }
};

Dynamic ReadDynamic(const Reader& in, std::size_t size) {
    Dynamic dynamic;
    const std::uint64_t module = in.U32(4);
    if (in.U32(module) != 0x30444F4D) // MOD0
        return dynamic;
    std::uint64_t at = module + static_cast<std::uint64_t>(static_cast<std::int64_t>(
                                    static_cast<std::int32_t>(in.U32(module + 4))));
    for (; at < size && size - at >= 16; at += 16) {
        const auto tag = in.U64(at);
        if (tag == 0)
            break;
        dynamic.tags.emplace(tag, in.U64(at + 8));
    }
    return dynamic;
}

struct Symbol {
    std::string name;
    std::uint64_t value;
    bool defined;
    bool function;
};

template <typename Relative, typename Named>
void ReadRelocations(const Reader& in, const Dynamic& dynamic, std::size_t size,
                     Relative&& relative, Named&& named) {
    for (const auto& [table, bytes] : {std::pair{Rela, RelaSize}, std::pair{JumpRela, PltSize}}) {
        const auto start = dynamic.Get(table);
        const auto length = dynamic.Get(bytes);
        if (!start || !length || *start > size || *length > size - *start)
            continue;
        for (std::uint64_t at = *start; at + 24 <= *start + *length; at += 24) {
            const auto cell = in.U64(at);
            const auto info = in.U64(at + 8);
            const auto addend = in.U64(at + 16);
            const auto type = static_cast<std::uint32_t>(info);
            if (type == RelocRelative)
                relative(cell, addend);
            else if (type == RelocAbsolute || type == RelocGlobal || type == RelocJump)
                named(cell, static_cast<std::uint32_t>(info >> 32), addend);
        }
    }
    const auto packed = dynamic.Get(Relr);
    const auto packed_size = dynamic.Get(RelrSize);
    if (!packed || !packed_size || *packed > size || *packed_size > size - *packed)
        return;
    std::uint64_t where = 0;
    for (std::uint64_t at = *packed; at + 8 <= *packed + *packed_size; at += 8) {
        const auto entry = in.U64(at);
        if ((entry & 1) == 0) {
            relative(entry, in.U64(entry));
            where = entry + 8;
            continue;
        }
        for (unsigned i = 0; i < 63; ++i) {
            if ((entry >> (i + 1) & 1) != 0)
                relative(where + i * 8, in.U64(where + i * 8));
        }
        where += 63 * 8;
    }
}

// Function starts from the unwind index, found by its header and checked for order.
std::vector<std::uint32_t> ReadUnwindIndex(const Reader& in, const NsoImage& image) {
    const std::uint64_t start = image.segments[1].address;
    const std::uint64_t end = start + image.segments[1].size;
    for (std::uint64_t at = start; at + 12 <= end; at += 4) {
        if (in.U32(at) != 0x3B031B01)
            continue;
        const std::uint64_t count = in.U32(at + 8);
        if (count == 0 || count >= 200000 || at + 12 + count * 8 > end + 8)
            continue;
        std::vector<std::uint32_t> starts;
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto address =
                static_cast<std::int64_t>(at) + static_cast<std::int32_t>(in.U32(at + 12 + i * 8));
            if (address < 0 || address >= image.segments[0].size ||
                (!starts.empty() && address < starts.back()))
                break;
            starts.push_back(static_cast<std::uint32_t>(address));
        }
        if (starts.size() == count)
            return starts;
    }
    return {};
}

} // Anonymous namespace

std::optional<PluginModule> PluginModule::Load(NsoImage image) {
    PluginModule module;
    module.image = std::move(image);
    const auto& segments = module.image.segments;
    if (segments[0].address != 0 || segments[0].size < 8)
        return std::nullopt;
    module.code_end = segments[0].size & ~3u;
    module.constants_start = segments[1].address;
    module.constants_end = segments[1].address + segments[1].size;
    module.data_start = segments[2].address;
    module.file_end = static_cast<std::uint32_t>(module.image.memory.size());
    module.end = module.file_end + module.image.bss_size;
    if (module.end < module.file_end || module.end > 0x10000000)
        return std::nullopt;

    const Reader in{module.image.memory};
    module.code.reserve(module.code_end / 4);
    for (std::uint32_t pc = 0; pc < module.code_end; pc += 4)
        module.code.push_back(Arm64::Decode(in.U32(pc), pc));

    const auto dynamic = ReadDynamic(in, module.image.memory.size());
    if (const auto init = dynamic.Get(Init); init && *init < module.code_end)
        module.init = static_cast<std::uint32_t>(*init);
    for (const auto tag : {Hash, StringTable, SymbolTable, Rela, JumpRela, Relr, GnuHash}) {
        if (const auto start = dynamic.Get(tag); start && *start < module.end)
            module.tables.push_back(static_cast<std::uint32_t>(*start));
    }
    std::ranges::sort(module.tables);

    std::vector<Symbol> symbols;
    const auto symbol_table = dynamic.Get(SymbolTable);
    const auto string_table = dynamic.Get(StringTable);
    if (symbol_table && string_table) {
        const auto hash = dynamic.Get(Hash);
        std::uint64_t count = hash                            ? in.U32(*hash + 4)
                              : *string_table > *symbol_table ? (*string_table - *symbol_table) / 24
                                                              : 0;
        count = std::min<std::uint64_t>(count, module.file_end / 24);
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto at = *symbol_table + i * 24;
            const auto info = in.U64(at);
            Symbol symbol{in.Text(*string_table + static_cast<std::uint32_t>(info)), in.U64(at + 8),
                          (info >> 48 & 0xFFFF) != 0, (info >> 32 & 15) == 2};
            if (symbol.defined && symbol.function && symbol.value < module.code_end)
                module.functions.push_back(static_cast<std::uint32_t>(symbol.value));
            symbols.push_back(std::move(symbol));
        }
    }
    const auto cell_ok = [&](std::uint64_t cell) { return cell + 8 <= module.end; };
    ReadRelocations(
        in, dynamic, module.image.memory.size(),
        [&](std::uint64_t cell, std::uint64_t value) {
            if (cell_ok(cell) && value <= module.end)
                module.pointers[static_cast<std::uint32_t>(cell)] =
                    static_cast<std::uint32_t>(value);
        },
        [&](std::uint64_t cell, std::uint32_t index, std::uint64_t addend) {
            if (!cell_ok(cell) || index >= symbols.size())
                return;
            const auto& symbol = symbols[index];
            const auto at = static_cast<std::uint32_t>(cell);
            if (symbol.defined && symbol.value + addend < module.end)
                module.pointers[at] = static_cast<std::uint32_t>(symbol.value + addend);
            else
                module.imports[at] = symbol.name;
        });
    for (const auto start : ReadUnwindIndex(in, module.image))
        module.functions.push_back(start);
    std::ranges::sort(module.functions);
    const auto repeated = std::ranges::unique(module.functions);
    module.functions.erase(repeated.begin(), repeated.end());
    return module;
}

const Arm64::Op& PluginModule::At(std::int64_t address) const {
    static const Arm64::Op Nothing{};
    if (address < 0 || address >= code_end || address % 4 != 0)
        return Nothing;
    return code[static_cast<std::size_t>(address / 4)];
}

std::uint64_t PluginModule::Value(std::uint32_t address, unsigned size) const {
    return Reader{image.memory}.Get(address, size);
}

std::vector<bool> FindFunctionStarts(const NsoImage& game) {
    const Reader in{game.memory};
    const auto base = game.segments[0].address;
    const auto size = game.segments[0].size & ~3u;
    std::vector<bool> starts(size / 4);
    const auto mark = [&](std::uint64_t address) {
        if (address >= base && address - base < size && address % 4 == 0)
            starts[static_cast<std::size_t>(address - base) / 4] = true;
    };
    for (std::uint32_t at = base; at < base + size; at += 4) {
        const auto word = in.U32(at);
        if (word >> 26 == 0x25) // BL
            mark(at + (static_cast<std::uint64_t>(
                           static_cast<std::int64_t>(static_cast<std::int32_t>(word << 6) >> 6)) *
                       4));
    }
    ReadRelocations(
        in, ReadDynamic(in, game.memory.size()), game.memory.size(),
        [&](std::uint64_t, std::uint64_t value) { mark(value); },
        [](std::uint64_t, std::uint32_t, std::uint64_t) {});
    return starts;
}

} // namespace ModTranslator
