// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <utility>

#include "frontend_common/mod_translator/address_map.h"

namespace ModTranslator {
namespace {

constexpr const char* FileHeader = "eden-rl-address-map 1";

std::string Hex(std::uint32_t value) {
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "0x%X", value);
    return buffer;
}

std::int64_t SignExtend(std::uint32_t value, unsigned bits) {
    const std::uint32_t sign = 1u << (bits - 1);
    return static_cast<std::int64_t>(value ^ sign) - static_cast<std::int64_t>(sign);
}

// An instruction operand that encodes a distance from the instruction itself.
struct RelativeField {
    unsigned shift;
    unsigned bits;
    unsigned scale;
};

std::optional<RelativeField> FindRelativeField(std::uint32_t op) {
    if ((op & 0x7C000000) == 0x14000000) // B, BL
        return RelativeField{0, 26, 4};
    if ((op & 0xFF000000) == 0x54000000) // B.cond, BC.cond
        return RelativeField{5, 19, 4};
    if ((op & 0x7E000000) == 0x34000000) // CBZ, CBNZ
        return RelativeField{5, 19, 4};
    if ((op & 0x7E000000) == 0x36000000) // TBZ, TBNZ
        return RelativeField{5, 14, 4};
    if ((op & 0x3B000000) == 0x18000000) // LDR (literal)
        return RelativeField{5, 19, 4};
    return std::nullopt;
}

bool IsAdrOrAdrp(std::uint32_t op) {
    return (op & 0x1F000000) == 0x10000000;
}

} // Anonymous namespace

AddressMap::AddressMap(std::string source_build_, std::string target_build_,
                       std::vector<Range> ranges_)
    : source_build{NormalizeBuildId(source_build_)}, target_build{NormalizeBuildId(target_build_)},
      ranges{std::move(ranges_)} {
    std::sort(ranges.begin(), ranges.end(),
              [](const Range& l, const Range& r) { return l.source < r.source; });
}

std::optional<AddressMap> AddressMap::Load(const std::filesystem::path& path) {
    std::ifstream file{path};
    std::string line;
    if (!std::getline(file, line) || line != FileHeader)
        return std::nullopt;
    std::string source;
    std::string target;
    if (!(file >> source >> target))
        return std::nullopt;
    std::vector<Range> ranges;
    std::uint64_t previous_end = 0;
    std::string kind;
    while (file >> kind) {
        std::uint64_t from{}, to{}, size{};
        if ((kind != "c" && kind != "d") || !(file >> std::hex >> from >> to >> size))
            return std::nullopt;
        // Ranges must be in order and must not overlap, so an address has one answer at most.
        if (size == 0 || from < previous_end || from + size > 0x100000000ull ||
            to + size > 0x100000000ull)
            return std::nullopt;
        previous_end = from + size;
        ranges.push_back({static_cast<std::uint32_t>(from), static_cast<std::uint32_t>(to),
                          static_cast<std::uint32_t>(size), kind == "c" ? Kind::Code : Kind::Data});
    }
    return AddressMap{source, target, std::move(ranges)};
}

bool AddressMap::Save(const std::filesystem::path& path) const {
    std::ofstream file{path, std::ios::trunc};
    file << FileHeader << '\n' << source_build << ' ' << target_build << '\n' << std::hex;
    for (const auto& range : ranges)
        file << (range.kind == Kind::Code ? "c " : "d ") << range.source << ' ' << range.target
             << ' ' << range.size << '\n';
    file.flush();
    return file.good();
}

const AddressMap::Range* AddressMap::Find(std::uint32_t address, std::uint32_t size) const {
    auto it = std::upper_bound(ranges.begin(), ranges.end(), address,
                               [](std::uint32_t a, const Range& r) { return a < r.source; });
    if (it == ranges.begin())
        return nullptr;
    --it;
    return std::uint64_t{address} + size <= std::uint64_t{it->source} + it->size ? &*it : nullptr;
}

PatchTranslation TranslatePatch(const CodePatch& patch, const AddressMap& map) {
    PatchTranslation result;
    result.patch.build_id = map.TargetBuild();
    if (NormalizeBuildId(patch.build_id) != map.SourceBuild()) {
        result.problems.push_back("The patch is for a different version than this address map");
        return result;
    }

    for (auto it = patch.bytes.begin(); it != patch.bytes.end();) {
        const std::uint32_t address = it->first;
        const auto* range = map.Find(address, 1);
        if (range == nullptr) {
            result.problems.push_back("No match for " + Hex(address));
            ++it;
            continue;
        }
        if (range->kind == AddressMap::Kind::Data) {
            result.patch.bytes[address - range->source + range->target] = it->second;
            ++it;
            continue;
        }

        const std::uint32_t start = address & ~3u;
        std::uint32_t op = 0;
        unsigned count = 0;
        for (; it != patch.bytes.end() && it->first - start < 4; ++it, ++count)
            op |= std::uint32_t{it->second} << (8 * (it->first - start));
        if (count != 4 || map.Find(start, 4) != range) {
            result.problems.push_back("Only part of the instruction at " + Hex(start) +
                                      " is patched or matched");
            continue;
        }
        const std::uint32_t moved = start - range->source + range->target;

        if (IsAdrOrAdrp(op)) {
            // The matching low half sits in another instruction, so this needs data flow.
            result.problems.push_back("The instruction at " + Hex(start) +
                                      " builds an address in two parts");
            continue;
        }
        if (const auto field = FindRelativeField(op)) {
            const std::uint32_t mask = ((1u << field->bits) - 1) << field->shift;
            const std::int64_t goal =
                start + SignExtend((op & mask) >> field->shift, field->bits) * field->scale;
            const auto* goal_range = goal >= 0 && goal <= 0xFFFFFFFFll
                                         ? map.Find(static_cast<std::uint32_t>(goal), 4)
                                         : nullptr;
            if (goal_range == nullptr) {
                result.problems.push_back("The instruction at " + Hex(start) +
                                          " points to an address with no match");
                continue;
            }
            const std::int64_t distance =
                (goal - goal_range->source + goal_range->target - std::int64_t{moved}) /
                field->scale;
            const std::int64_t limit = std::int64_t{1} << (field->bits - 1);
            if (distance < -limit || distance >= limit ||
                (goal_range->target - goal_range->source) % 4 != 0) {
                result.problems.push_back("The instruction at " + Hex(start) +
                                          " cannot reach its target in this version");
                continue;
            }
            op = (op & ~mask) | ((static_cast<std::uint32_t>(distance) << field->shift) & mask);
        }
        for (unsigned i = 0; i < 4; ++i)
            result.patch.bytes[moved + i] = static_cast<std::uint8_t>(op >> (8 * i));
    }
    return result;
}

} // namespace ModTranslator
