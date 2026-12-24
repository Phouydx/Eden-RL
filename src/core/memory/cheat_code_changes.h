// SPDX-FileCopyrightText: Copyright 2026 Eden-RL contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Core::Memory {

/// Remembers which cheat changed which byte of the game's code and constants, so that turning one
/// cheat off undoes that cheat alone
class CheatCodeChanges {
public:
    struct Restore {
        u64 address{};
        std::vector<u8> bytes;
    };

    [[nodiscard]] bool IsTracked(u64 address, std::size_t size) const {
        const auto it = bytes.lower_bound(address);
        return it != bytes.end() && it->first - address < size;
    }

    /// The cheat writes data over current
    void Record(u32 cheat, u64 address, std::span<const u8> current, std::span<const u8> data) {
        for (std::size_t i = 0; i < data.size(); ++i) {
            auto it = bytes.find(address + i);
            if (it == bytes.end()) {
                if (current[i] == data[i]) {
                    continue;
                }
                it = bytes.emplace(address + i, Byte{current[i], {}}).first;
            }
            auto& writes = it->second.writes;
            const std::pair<u32, u8> write{cheat, data[i]};
            if (!writes.empty() && writes.back() == write) {
                continue;
            }
            std::erase_if(writes, [cheat](const auto& other) { return other.first == cheat; });
            writes.push_back(write);
        }
    }

    /// The cheat was turned off
    void Release(u32 cheat) {
        for (auto& [address, byte] : bytes) {
            for (auto& write : byte.writes) {
                if (write.first == cheat) {
                    write.first = Released;
                }
            }
        }
    }

    /// The cheats were read again: old id -> new id. The ones left out are released.
    void Renumber(const std::unordered_map<u32, u32>& ids) {
        for (auto& [address, byte] : bytes) {
            for (auto& write : byte.writes) {
                const auto it = ids.find(write.first);
                write.first = it != ids.end() ? it->second : Released;
            }
        }
    }

    /// What to write to undo the released cheats: the value of the last cheat still on, or the
    /// game's own. Neighbouring bytes come together.
    [[nodiscard]] std::vector<Restore> TakeRestores() {
        std::vector<Restore> out;
        for (auto it = bytes.begin(); it != bytes.end();) {
            auto& writes = it->second.writes;
            const auto removed =
                std::erase_if(writes, [](const auto& write) { return write.first == Released; });
            if (removed != 0) {
                if (out.empty() || out.back().address + out.back().bytes.size() != it->first) {
                    out.push_back({it->first, {}});
                }
                out.back().bytes.push_back(writes.empty() ? it->second.original
                                                          : writes.back().second);
            }
            it = writes.empty() ? bytes.erase(it) : std::next(it);
        }
        return out;
    }

private:
    static constexpr u32 Released = 0xFFFFFFFF;

    struct Byte {
        u8 original{};
        /// Each cheat's value, the last one written at the end
        std::vector<std::pair<u32, u8>> writes;
    };
    std::map<u64, Byte> bytes;
};

} // namespace Core::Memory
