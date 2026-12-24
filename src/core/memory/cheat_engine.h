// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <vector>
#include "common/common_types.h"
#include "core/memory/cheat_code_changes.h"
#include "core/memory/cheat_parser.h"
#include "core/memory/dmnt_cheat_types.h"
#include "core/memory/dmnt_cheat_vm.h"

namespace Core {
class System;
}

namespace Kernel {
class KProcess;
}

namespace Core::Memory {

class StandardVmCallbacks : public DmntCheatVm::Callbacks {
public:
    StandardVmCallbacks(System& system_, Kernel::KProcess& process_, const CheatProcessMetadata& metadata_);
    ~StandardVmCallbacks() override;

    void MemoryReadUnsafe(VAddr address, void* data, u64 size) override;
    void MemoryWriteUnsafe(VAddr address, const void* data, u64 size) override;
    void SetRunningCheat(u32 cheat_id) override {
        running_cheat = cheat_id;
    }
    u64 HidKeysDown() override;
    void PauseProcess() override;
    void ResumeProcess() override;
    void DebugLog(u8 id, u64 value) override;
    void CommandLog(std::string_view data) override;
    [[nodiscard]] bool IsCommandLogEnabled() const override;

    /// Puts back the game's code that the cheats turned off had changed, so they stop working.
    /// What the cheats still on changed stays, also where they act only on a button. Data (health, ammo) is never kept or
    /// put back: the game owns it. On the cheat engine's tick, like every cheat write.
    void RestoreOriginalCode();
    [[nodiscard]] CheatCodeChanges& CodeChanges() {
        return changes;
    }

private:
    bool IsAddressInRange(VAddr address) const;

    const CheatProcessMetadata& metadata;
    Core::System& system;
    Kernel::KProcess& process;
    CheatCodeChanges changes;
    u32 running_cheat{};
};

// Runs a CheatList against the process that loaded it. Not thread-safe: System serializes every
// call and drives Execute from CoreTiming.
class CheatEngine final {
public:
    static constexpr u32 TicksPerSecond = 60;
    /// Cheats run 12 times a second, as on Atmosphere; frozen values are written on every tick
    static constexpr u32 TicksPerCheatFrame = 5;

    CheatEngine(System& system_, Kernel::KProcess& process_, CheatList cheats_,
                const std::array<u8, 0x20>& build_id_, VAddr main_region_begin,
                u64 main_region_size);

    [[nodiscard]] std::vector<RuntimeCheatInfo> GetCheats() const;
    // Accepts a cheat, a submenu or CHEAT_MENU_ROOT; groups toggle every regular cheat inside.
    bool SetCheatEnabled(u32 id, bool enabled);
    // Takes a list read again from the files; cheats found in both keep their state.
    void Reload(CheatList list);

    [[nodiscard]] const GameMemoryInfo& GetMemoryInfo() const {
        return memory_info;
    }
    [[nodiscard]] std::vector<MemoryRegionExtents> GetDataRegions() const;
    [[nodiscard]] bool ReadMemory(u64 address, void* data, std::size_t size) const;
    bool WriteMemory(u64 address, const void* data, std::size_t size);
    void SetFrozenValues(std::vector<FrozenValue> values);

    // Runs one tick against the process, if it is running.
    void Execute();

private:
    DmntCheatVm vm;
    CheatProcessMetadata metadata;

    std::vector<CheatEntry> cheats;
    // Read-only GUI metadata indexed by menu id; enabled states are tracked in `cheats` only.
    std::vector<RuntimeCheatInfo> menu;
    bool is_pending_reload{true};
    /// A cheat was turned off: put back the code cheats changed
    bool is_pending_restore{false};
    [[nodiscard]] CheatCodeChanges& CodeChanges();
    std::vector<FrozenValue> frozen;
    u32 tick{};
    GameMemoryInfo memory_info;

    Kernel::KProcess& process;
};

} // namespace Core::Memory
