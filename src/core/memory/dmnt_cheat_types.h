// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace Core::Memory {

struct MemoryRegionExtents {
    u64 base{};
    u64 size{};
};

struct CheatProcessMetadata {
    u64 process_id{};
    u64 title_id{};
    MemoryRegionExtents main_nso_extents{};
    MemoryRegionExtents heap_extents{};
    MemoryRegionExtents alias_extents{};
    MemoryRegionExtents aslr_extents{};
    std::array<u8, 0x20> main_nso_build_id{};
};

/// The running application, for the live cheat editor
struct GameMemoryInfo {
    /// Different for every run of a game
    u64 session{};
    u64 title_id{};
    std::array<u8, 0x20> build_id{};
    MemoryRegionExtents main{};
    MemoryRegionExtents heap{};
    /// 8, or 4 in a 32-bit game
    u32 pointer_size{8};
};

/// A way to find an address again after the game restarts:
/// [[main + main_offset] + offsets[0]] + offsets[1] ...
struct PointerPath {
    u64 main_offset{};
    std::vector<u32> offsets;
    u32 pointer_size{8};

    bool operator==(const PointerPath&) const = default;
};

/// A value held in place while the game runs
struct FrozenValue {
    /// Not used with a path: that is followed again for each write, because the game may free or
    /// move the object at any time
    u64 address{};
    std::optional<PointerPath> path;
    /// 1, 2, 4 or 8
    u32 size{};
    u64 value{};
};

struct CheatDefinition {
    std::array<char, 0x40> readable_name{};
    std::vector<u32> opcodes;
};

struct CheatEntry {
    bool enabled{};
    bool is_master{};
    u32 cheat_id{};
    CheatDefinition definition{};
};

enum class CheatMenuEntryType : u32 {
    Cheat,
    Submenu,
};

constexpr u32 CHEAT_MENU_ROOT = 0xFFFFFFFF;

struct RuntimeCheatInfo {
    u32 id{};
    std::string name;
    bool enabled{};
    bool is_master{};
    CheatMenuEntryType type{CheatMenuEntryType::Cheat};
    u32 parent_id{CHEAT_MENU_ROOT};
};

} // namespace Core::Memory
