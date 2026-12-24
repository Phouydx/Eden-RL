// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <utility>

#include "core/mod_translator/address_map.h"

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

bool IsConditionalBranch(std::uint32_t op) {
    return (op & 0xFF000000) == 0x54000000 || (op & 0x7C000000) == 0x34000000;
}

bool IsAdr(std::uint32_t op) {
    return (op & 0x9F000000) == 0x10000000;
}

bool IsAdrp(std::uint32_t op) {
    return (op & 0x9F000000) == 0x90000000;
}

bool IsCall(std::uint32_t op) {
    return (op & 0xFC000000) == 0x94000000 || (op & 0xFFFFFC1F) == 0xD63F0000; // BL, BLR
}

// Nothing runs on from here: B, BR, RET.
bool IsJump(std::uint32_t op) {
    return (op & 0xFC000000) == 0x14000000 || (op & 0xFFDFFC1F) == 0xD61F0000 ||
           (op & 0xFFFFFC1F) == 0xD65F0000;
}

unsigned TargetRegister(std::uint32_t op) {
    return op & 0x1F;
}

unsigned BaseRegister(std::uint32_t op) {
    return op >> 5 & 0x1F;
}

// An instruction that can hold the lower 12 bits of an address: ADD, or LDR and STR with a plain
// offset. Gives the size the offset is counted in.
std::optional<unsigned> LowHalfScale(std::uint32_t op) {
    if ((op & 0xFFC00000) == 0x91000000)
        return 1;
    if ((op & 0x3B000000) == 0x39000000) {
        const bool vector128 = (op & 0x04800000) == 0x04800000 && op >> 30 == 0;
        return vector128 ? 16u : 1u << (op >> 30);
    }
    return std::nullopt;
}

bool IsGeneralLoad(std::uint32_t op) { // LDR, LDRB, LDRSW ... with a plain offset, into X or W
    return (op & 0x3F000000) == 0x39000000 && (op & 0x00C00000) != 0 &&
           (op & 0xFFC00000) != 0xF9800000; // PRFM
}

// Whether the instruction certainly gives the register a new value. "No" may also mean unknown.
bool Overwrites(std::uint32_t op, unsigned reg) {
    if (IsCall(op) && reg <= 17)
        return true;
    if (TargetRegister(op) != reg)
        return false;
    if ((op & 0x7F800000) == 0x72800000 || (op & 0x7F800000) == 0x33000000) // MOVK, BFM
        return false; // keeps part of the old value
    if ((op & 0x1FE00000) == 0x1A400000 || (op & 0x1FE00C00) == 0x1A000400 ||
        (op & 0x1FE00C00) == 0x1A000800)                        // CCMP, RMIF, SETF
        return false;                                           // the field is not a register here
    const bool add_or_move = (op & 0x1C000000) == 0x10000000;   // immediate forms, ADR, ADRP
    const bool register_form = (op & 0x0E000000) == 0x0A000000; // from other registers
    return add_or_move || register_form || IsGeneralLoad(op);
}

// Whether the instruction may read the register. "Yes" may also mean unknown.
bool MayRead(std::uint32_t op, unsigned reg) {
    if (IsAdr(op) || IsAdrp(op) || (op & 0x7C000000) == 0x14000000 || op == 0xD503201F)
        return false;
    const unsigned first = op >> 5 & 0x1F;
    const unsigned second = op >> 16 & 0x1F;
    if ((op & 0x1E000000) == 0x0A000000) // AND, ORR, ADD, SUB ... of two registers
        return first == reg || second == reg;
    const bool written_only = Overwrites(op, reg);
    return (TargetRegister(op) == reg && !written_only) || first == reg || second == reg ||
           (op >> 10 & 0x1F) == reg;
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

namespace {

class PatchTranslator {
public:
    explicit PatchTranslator(const CodePatch& patch_, const AddressMap& map_, const GameCode& game_)
        : patch{patch_}, map{map_}, game{game_} {}

    PatchTranslation Run() {
        result.patch.build_id = map.TargetBuild();
        if (NormalizeBuildId(patch.build_id) != map.SourceBuild()) {
            result.problems.push_back("The patch is for a different version than this address map");
            return std::move(result);
        }
        ReadPatch();
        for (const auto& [address, op] : words) {
            if (IsAdrp(op))
                MoveAddressPair(address, op);
        }
        for (const auto& [address, op] : words) {
            if (!done.contains(address))
                MoveInstruction(address, op);
        }
        for (const auto address : low_halves)
            CheckLowHalf(address);
        for (const auto& [address, op] : moved) {
            for (unsigned i = 0; i < 4; ++i)
                result.patch.bytes[address + i] = static_cast<std::uint8_t>(op >> (8 * i));
        }
        return std::move(result);
    }

private:
    void Problem(std::uint32_t address, const char* text) {
        result.problems.push_back("The instruction at " + Hex(address) + text);
    }

    std::uint32_t Move(std::uint32_t address) const {
        const auto* range = map.Find(address, 1);
        return address - range->source + range->target;
    }

    // Splits the patch into whole instructions, and moves data bytes right away.
    void ReadPatch() {
        for (auto it = patch.bytes.begin(); it != patch.bytes.end();) {
            const std::uint32_t address = it->first;
            const auto* range = map.Find(address, 1);
            if (range == nullptr) {
                result.problems.push_back("No match for " + Hex(address));
                ++it;
                continue;
            }
            if (range->kind == AddressMap::Kind::Data) {
                result.patch.bytes[Move(address)] = it->second;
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
            words[start] = op;
        }
    }

    // ADRP gives the page of an address, and later instructions add the rest. Both have to be in
    // the patch, and nothing else may use the half-finished address.
    void MoveAddressPair(std::uint32_t start, std::uint32_t op) {
        const unsigned reg = TargetRegister(op);
        const std::int64_t pages =
            SignExtend((op >> 5 & 0x7FFFF) << 2 | (op >> 29 & 3), 21) * 0x1000;
        const std::int64_t page = (start & ~0xFFFu) + pages;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> parts;
        std::optional<std::uint32_t> new_page;
        bool complete = false;
        for (std::uint32_t at = start + 4; !complete; at += 4) {
            const auto word = words.find(at);
            if (word == words.end() || map.Find(at, 4) != map.Find(start, 4))
                break;
            const std::uint32_t part = word->second;
            const auto scale = LowHalfScale(part);
            if (scale && BaseRegister(part) == reg) {
                const bool is_add = (part & 0xFFC00000) == 0x91000000;
                const bool stores_it =
                    TargetRegister(part) == reg && !IsGeneralLoad(part) && !is_add;
                const std::int64_t goal = page + std::int64_t{part >> 10 & 0xFFF} * *scale;
                const auto* range = goal >= 0 && goal <= 0xFFFFFFFFll
                                        ? map.Find(static_cast<std::uint32_t>(goal), 1)
                                        : nullptr;
                if (range == nullptr || stores_it)
                    break;
                const auto to = Move(static_cast<std::uint32_t>(goal));
                if ((new_page && *new_page != (to & ~0xFFFu)) || (to & 0xFFF) % *scale != 0)
                    break;
                new_page = to & ~0xFFFu;
                parts.emplace_back(at, (part & ~(0xFFFu << 10)) | (to & 0xFFF) / *scale << 10);
                complete = Overwrites(part, reg);
            } else if (IsConditionalBranch(part)) {
                break; // the address would have to be followed along both ways
            } else if (MayRead(part, reg) && !(IsCall(part) && reg <= 17)) {
                break;
            } else {
                // The caller of a function never looks at these registers.
                complete = Overwrites(part, reg) || (part == 0xD65F03C0 && reg >= 8 && reg <= 17);
                if (IsJump(part) && !complete)
                    break;
            }
        }
        const std::uint32_t at = Move(start);
        const std::int64_t distance =
            new_page ? (std::int64_t{*new_page} - std::int64_t{at & ~0xFFFu}) / 0x1000 : 0;
        if (!complete || !new_page || distance < -0x100000 || distance >= 0x100000) {
            Problem(start, " builds an address that could not be followed");
            done.insert(start);
            return;
        }
        const auto bits = static_cast<std::uint32_t>(distance) & 0x1FFFFF;
        moved[at] = (op & 0x9F00001F) | (bits & 3) << 29 | (bits >> 2) << 5;
        done.insert(start);
        for (const auto& [address, part] : parts) {
            moved[Move(address)] = part;
            done.insert(address);
        }
    }

    void MoveInstruction(std::uint32_t start, std::uint32_t op) {
        const std::uint32_t to = Move(start);
        if (IsAdr(op)) {
            const std::int64_t goal =
                start + SignExtend((op >> 5 & 0x7FFFF) << 2 | (op >> 29 & 3), 21);
            const auto* range = goal >= 0 && goal <= 0xFFFFFFFFll
                                    ? map.Find(static_cast<std::uint32_t>(goal), 1)
                                    : nullptr;
            if (range == nullptr) {
                Problem(start, " points to an address with no match");
                return;
            }
            const std::int64_t distance = goal - range->source + range->target - std::int64_t{to};
            if (distance < -0x100000 || distance >= 0x100000) {
                Problem(start, " cannot reach its target in this version");
                return;
            }
            const auto bits = static_cast<std::uint32_t>(distance) & 0x1FFFFF;
            moved[to] = (op & 0x9F00001F) | (bits & 3) << 29 | (bits >> 2) << 5;
            return;
        }
        if (const auto field = FindRelativeField(op)) {
            const std::uint32_t mask = ((1u << field->bits) - 1) << field->shift;
            const std::int64_t goal =
                start + SignExtend((op & mask) >> field->shift, field->bits) * field->scale;
            const auto* range = goal >= 0 && goal <= 0xFFFFFFFFll
                                    ? map.Find(static_cast<std::uint32_t>(goal), 4)
                                    : nullptr;
            if (range == nullptr) {
                Problem(start, " points to an address with no match");
                return;
            }
            const std::int64_t bytes = goal - range->source + range->target - std::int64_t{to};
            const std::int64_t distance = bytes / field->scale;
            const std::int64_t limit = std::int64_t{1} << (field->bits - 1);
            if (distance < -limit || distance >= limit || bytes % field->scale != 0) {
                Problem(start, " cannot reach its target in this version");
                return;
            }
            op = (op & ~mask) | ((static_cast<std::uint32_t>(distance) << field->shift) & mask);
        } else if (LowHalfScale(op) && BaseRegister(op) != 31) {
            low_halves.push_back(start);
        }
        moved[to] = op;
    }

    std::optional<std::uint32_t> Fetch(std::uint32_t address) const {
        const auto patched = moved.find(address);
        return patched != moved.end() ? std::optional{patched->second} : game(address);
    }

    // The number in this instruction must not be the rest of an address that the game's own code
    // started, because that address is a different one in the other version. So look at everything
    // that can run before it, up to where its register gets a value.
    void CheckLowHalf(std::uint32_t source) {
        const std::uint32_t start = Move(source);
        const unsigned reg = BaseRegister(moved.at(start));
        if (!game) {
            Problem(source, " could not be checked without the game's code");
            return;
        }
        constexpr std::uint32_t Reach = 0x8000;
        constexpr std::size_t Limit = 2000;
        std::multimap<std::uint32_t, std::uint32_t> branches; // where to, where from
        for (std::uint32_t at = start - std::min(start, Reach); at < start + Reach; at += 4) {
            const auto op = Fetch(at);
            if (!op || IsCall(*op))
                continue;
            const auto field = FindRelativeField(*op);
            if (!field || (*op & 0x3B000000) == 0x18000000)
                continue;
            const std::uint32_t mask = (1u << field->bits) - 1;
            const std::int64_t goal =
                at + SignExtend(*op >> field->shift & mask, field->bits) * field->scale;
            if (goal >= 0 && goal <= 0xFFFFFFFFll)
                branches.emplace(static_cast<std::uint32_t>(goal), at);
        }

        std::vector<std::uint32_t> open{start};
        std::set<std::uint32_t> seen{start};
        while (!open.empty()) {
            const std::uint32_t at = open.back();
            open.pop_back();
            std::vector<std::uint32_t> before;
            if (at >= 4) {
                const auto op = Fetch(at - 4);
                if (op && !IsJump(*op))
                    before.push_back(at - 4);
            }
            const auto [first, last] = branches.equal_range(at);
            for (auto it = first; it != last; ++it)
                before.push_back(it->second);
            for (const auto previous : before) {
                const auto op = Fetch(previous);
                if ((IsAdrp(*op) && TargetRegister(*op) == reg) || seen.size() > Limit) {
                    Problem(source, " holds part of an address the game works out");
                    return;
                }
                if (!Overwrites(*op, reg) && seen.insert(previous).second)
                    open.push_back(previous);
            }
        }
    }

    const CodePatch& patch;
    const AddressMap& map;
    const GameCode& game;
    std::map<std::uint32_t, std::uint32_t> words; // instructions at their old addresses
    std::map<std::uint32_t, std::uint32_t> moved; // and at their new ones
    std::set<std::uint32_t> done;
    std::vector<std::uint32_t> low_halves;
    PatchTranslation result;
};

} // Anonymous namespace

PatchTranslation TranslatePatch(const CodePatch& patch, const AddressMap& map,
                                const GameCode& game) {
    return PatchTranslator{patch, map, game}.Run();
}

} // namespace ModTranslator
