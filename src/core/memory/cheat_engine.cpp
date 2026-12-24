// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <cstring>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include "common/logging.h"
#include "common/swap.h"
#include "core/arm/debug.h"
#include "core/core.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_process_page_table.h"
#include "core/hle/kernel/svc_types.h"
#include "core/hle/service/hid/hid_server.h"
#include "core/hle/service/sm/sm.h"
#include "core/memory.h"
#include "core/memory/cheat_engine.h"
#include "core/memory/memory_editor.h"
#include "hid_core/resource_manager.h"
#include "hid_core/resources/npad/npad.h"

namespace Core::Memory {
namespace {
// Whether the menu entry is the group or nested inside it; every entry is inside the root.
bool IsInGroup(const std::vector<RuntimeCheatInfo>& menu, u32 id, u32 group) {
    while (id != group && id != CHEAT_MENU_ROOT) {
        id = menu[id].parent_id;
    }
    return id == group;
}

/// The names of the groups an entry is in, then its own: what stays the same when files are read
/// again
std::string EntryPath(const std::vector<RuntimeCheatInfo>& menu, u32 id) {
    std::string path = menu[id].name;
    for (id = menu[id].parent_id; id != CHEAT_MENU_ROOT; id = menu[id].parent_id) {
        path = menu[id].name + '\n' + path;
    }
    return path;
}

u64 NextSession() {
    static std::atomic<u64> next{1};
    return next++;
}

/// Memory the game can't change itself, such as its constants
bool IsReadOnly(const Kernel::KProcess& process, VAddr address) {
    Kernel::KMemoryInfo info{};
    Kernel::Svc::PageInfo page_info{};
    return process.GetPageTable().QueryInfo(&info, &page_info, address) == ResultSuccess &&
           !True(info.GetPermission() & Kernel::KMemoryPermission::UserWrite);
}

bool IsExecutable(const Kernel::KProcess& process, VAddr address) {
    Kernel::KMemoryInfo info{};
    Kernel::Svc::PageInfo page_info{};
    if (process.GetPageTable().QueryInfo(&info, &page_info, address) != ResultSuccess) {
        return true;
    }
    return True(info.GetPermission() & Kernel::KMemoryPermission::UserExecute);
}

class EngineSource final : public MemorySource {
public:
    explicit EngineSource(const CheatEngine& engine_) : engine{engine_} {}
    bool Read(u64 address, void* data, std::size_t size) override {
        return engine.ReadMemory(address, data, size);
    }

private:
    const CheatEngine& engine;
};
} // Anonymous namespace

StandardVmCallbacks::StandardVmCallbacks(System& system_, Kernel::KProcess& process_,
                                         const CheatProcessMetadata& metadata_)
    : metadata{metadata_}, system{system_}, process{process_} {
}

StandardVmCallbacks::~StandardVmCallbacks() = default;

void StandardVmCallbacks::MemoryReadUnsafe(VAddr address, void* data, u64 size) {
    // Return zero on invalid address
    if (!IsAddressInRange(address) || !process.GetMemory().IsValidVirtualAddress(address)) {
        std::memset(data, 0, size);
        return;
    }

    // (Unsafe: without waiting for the GPU, which must not hold up the timing thread)
    process.GetMemory().ReadBlockUnsafe(address, data, size);
}

void StandardVmCallbacks::MemoryWriteUnsafe(VAddr address, const void* data, u64 size) {
    // Skip invalid memory write address
    if (!IsAddressInRange(address) || !process.GetMemory().IsValidVirtualAddress(address)) {
        return;
    }

    // Cheats write the same values over and over (12 times a second): a write that changes nothing
    // has nothing to write or to invalidate
    std::array<u8, 16> current{};
    const bool have_current =
        size <= current.size() &&
        process.GetMemory().ReadBlockUnsafe(address, current.data(), size);
    const std::span<const u8> bytes{static_cast<const u8*>(data), static_cast<std::size_t>(size)};
    if (have_current && std::memcmp(current.data(), data, size) == 0) {
        // (Two cheats can make the same change; it stays until both are off)
        if (changes.IsTracked(address, size)) {
            changes.Record(running_cheat, address, current, bytes);
        }
        return;
    }
    const bool code = IsExecutable(process, address) || IsExecutable(process, address + size - 1);
    // Code and constants are kept as they were first, to put them back when the cheat is turned
    // off: the game never writes them again itself
    const bool keep = have_current && (code || IsReadOnly(process, address));
    if (!process.GetMemory().WriteBlock(address, data, size)) {
        return;
    }
    if (keep) {
        changes.Record(running_cheat, address, current, bytes);
    }
    // Only code needs the translated code dropped. Invalidating on every data write halted every
    // emulated core and searched its translated blocks, at a cost that grows as more code is
    // translated (Tears of the Kingdom with cheats: ~480 invalidations a second, the frame rate
    // falling over the session).
    if (code) {
        Core::InvalidateInstructionCacheRange(&process, address, size);
    }
}

void StandardVmCallbacks::RestoreOriginalCode() {
    std::size_t restored = 0;
    for (const auto& [start, run] : changes.TakeRestores()) {
        if (process.GetMemory().IsValidVirtualAddress(start) &&
            process.GetMemory().WriteBlock(start, run.data(), run.size())) {
            Core::InvalidateInstructionCacheRange(&process, start, run.size());
            restored += run.size();
        }
    }
    LOG_INFO(CheatEngine, "A cheat was turned off: put back {} bytes of the game's code", restored);
}

u64 StandardVmCallbacks::HidKeysDown() {
    // (The services come up after the process)
    if (!system.IsPoweredOn()) {
        return 0;
    }
    const auto hid = system.ServiceManager().GetService<Service::HID::IHidServer>("hid");
    if (hid == nullptr) {
        LOG_WARNING(CheatEngine, "Attempted to read input state, but hid is not initialized!");
        return 0;
    }

    const auto applet_resource = hid->GetResourceManager();
    if (applet_resource == nullptr || applet_resource->GetNpad() == nullptr) {
        LOG_WARNING(CheatEngine,
                    "Attempted to read input state, but applet resource is not initialized!");
        return 0;
    }

    const auto press_state = applet_resource->GetNpad()->GetAndResetPressState();
    return static_cast<u64>(press_state & HID::NpadButton::All);
}

void StandardVmCallbacks::PauseProcess() {
    if (!process.IsSuspended()) {
        process.SetActivity(Kernel::Svc::ProcessActivity::Paused);
    }
}

void StandardVmCallbacks::ResumeProcess() {
    if (process.IsSuspended()) {
        process.SetActivity(Kernel::Svc::ProcessActivity::Runnable);
    }
}

void StandardVmCallbacks::DebugLog(u8 id, u64 value) {
    LOG_INFO(CheatEngine, "Cheat triggered DebugLog: ID '{:01X}' Value '{:016X}'", id, value);
}

void StandardVmCallbacks::CommandLog(std::string_view data) {
    LOG_DEBUG(CheatEngine, "[DmntCheatVm]: {}",
              data.back() == '\n' ? data.substr(0, data.size() - 1) : data);
}

bool StandardVmCallbacks::IsCommandLogEnabled() const {
    return Common::Log::IsMessageEnabled(Common::Log::Class::CheatEngine,
                                         Common::Log::Level::Debug);
}

bool StandardVmCallbacks::IsAddressInRange(VAddr in) const {
    if ((in < metadata.main_nso_extents.base ||
         in >= metadata.main_nso_extents.base + metadata.main_nso_extents.size) &&
        (in < metadata.heap_extents.base ||
         in >= metadata.heap_extents.base + metadata.heap_extents.size) &&
        (in < metadata.alias_extents.base ||
         in >= metadata.alias_extents.base + metadata.alias_extents.size) &&
        (in < metadata.aslr_extents.base ||
         in >= metadata.aslr_extents.base + metadata.aslr_extents.size)) {
        LOG_DEBUG(CheatEngine,
                  "Cheat attempting to access memory at invalid address={:016X}, if this "
                  "persists, "
                  "the cheat may be incorrect. However, this may be normal early in execution if "
                  "the game has not properly set up yet.",
                  in);
        return false; ///< Invalid addresses will hard crash
    }

    return true;
}

CheatEngine::CheatEngine(System& system_, Kernel::KProcess& process_, CheatList cheats_,
                         const std::array<u8, 0x20>& build_id_, VAddr main_region_begin,
                         u64 main_region_size)
    : vm{std::make_unique<StandardVmCallbacks>(system_, process_, metadata)},
      cheats(std::move(cheats_.cheats)), menu(std::move(cheats_.menu)), process{process_} {
    metadata.main_nso_build_id = build_id_;
    for (auto& cheat : cheats) {
        cheat.enabled = cheat.is_master || cheat.enabled;
    }

    metadata.process_id = process.GetProcessId();
    metadata.title_id = process.GetProgramId();
    metadata.main_nso_extents = {
        .base = main_region_begin,
        .size = main_region_size,
    };

    const auto& page_table = process.GetPageTable();
    metadata.heap_extents = {
        .base = GetInteger(page_table.GetHeapRegionStart()),
        .size = page_table.GetHeapRegionSize(),
    };
    metadata.aslr_extents = {
        .base = GetInteger(page_table.GetAliasCodeRegionStart()),
        .size = page_table.GetAliasCodeRegionSize(),
    };
    metadata.alias_extents = {
        .base = GetInteger(page_table.GetAliasRegionStart()),
        .size = page_table.GetAliasRegionSize(),
    };

    memory_info = {
        .session = NextSession(),
        .title_id = metadata.title_id,
        .build_id = build_id_,
        .main = metadata.main_nso_extents,
        .heap = metadata.heap_extents,
        .pointer_size = process.Is64Bit() ? 8U : 4U,
    };
}

std::vector<RuntimeCheatInfo> CheatEngine::GetCheats() const {
    auto result = menu;
    for (const auto& cheat : cheats) {
        result[cheat.cheat_id].enabled = cheat.enabled;
    }
    return result;
}

bool CheatEngine::SetCheatEnabled(u32 id, bool enabled) {
    if (id != CHEAT_MENU_ROOT) {
        if (id >= menu.size()) {
            return false;
        }
        if (menu[id].is_master) {
            // Master codes cannot be disabled.
            return enabled;
        }
    }
    for (auto& cheat : cheats) {
        if (!cheat.is_master && cheat.enabled != enabled && IsInGroup(menu, cheat.cheat_id, id)) {
            cheat.enabled = enabled;
            is_pending_reload = true;
            if (!enabled) {
                CodeChanges().Release(cheat.cheat_id);
                is_pending_restore = true;
            }
        }
    }
    return true;
}

CheatCodeChanges& CheatEngine::CodeChanges() {
    return static_cast<StandardVmCallbacks*>(vm.GetCallbacks())->CodeChanges();
}

void CheatEngine::Reload(CheatList list) {
    // (Several files can have a cheat of the same name: those are matched in order)
    std::unordered_map<std::string, std::vector<const CheatEntry*>> before;
    for (const auto& cheat : cheats) {
        before[EntryPath(menu, cheat.cheat_id)].push_back(&cheat);
    }
    std::unordered_map<std::string, std::size_t> used;
    std::unordered_map<u32, u32> still_on; // old id -> new id
    for (auto& cheat : list.cheats) {
        const std::string path = EntryPath(list.menu, cheat.cheat_id);
        const auto it = before.find(path);
        const std::size_t index = used[path]++;
        const CheatEntry* const old =
            it != before.end() && index < it->second.size() ? it->second[index] : nullptr;
        cheat.enabled = cheat.is_master || (old != nullptr ? old->enabled : cheat.enabled);
        if (old != nullptr && old->enabled && cheat.enabled &&
            old->definition.opcodes == cheat.definition.opcodes) {
            still_on.emplace(old->cheat_id, cheat.cheat_id);
        }
    }
    CodeChanges().Renumber(still_on);
    is_pending_restore = true;
    cheats = std::move(list.cheats);
    menu = std::move(list.menu);
    is_pending_reload = true;
}

std::vector<MemoryRegionExtents> CheatEngine::GetDataRegions() const {
    using Kernel::Svc::MemoryPermission;
    using Kernel::Svc::MemoryState;
    std::vector<MemoryRegionExtents> regions;
    const auto& page_table = process.GetPageTable();
    for (u64 address = 0;;) {
        Kernel::KMemoryInfo info{};
        Kernel::Svc::PageInfo page_info{};
        if (page_table.QueryInfo(&info, &page_info, address) != ResultSuccess) {
            break;
        }
        const auto block = info.GetSvcMemoryInfo();
        const bool holds_data =
            block.state == MemoryState::CodeData || block.state == MemoryState::Normal ||
            block.state == MemoryState::Alias || block.state == MemoryState::AliasCodeData ||
            block.state == MemoryState::Stack;
        if (holds_data && (block.permission & MemoryPermission::ReadWrite) ==
                              MemoryPermission::ReadWrite) {
            if (!regions.empty() &&
                regions.back().base + regions.back().size == block.base_address) {
                regions.back().size += block.size;
            } else {
                regions.push_back({block.base_address, block.size});
            }
        }
        const u64 end = block.base_address + block.size;
        if (end <= address) {
            break;
        }
        address = end;
    }
    return regions;
}

bool CheatEngine::ReadMemory(u64 address, void* data, std::size_t size) const {
    // (Checked first: a read of unmapped memory is logged as the game's error)
    auto& memory = process.GetMemory();
    return memory.IsValidVirtualAddressRange(address, size) &&
           memory.ReadBlockUnsafe(address, data, size);
}

bool CheatEngine::WriteMemory(u64 address, const void* data, std::size_t size) {
    auto& memory = process.GetMemory();
    if (size == 0 || !memory.IsValidVirtualAddressRange(address, size) ||
        !memory.WriteBlock(address, data, size)) {
        return false;
    }
    if (IsExecutable(process, address) || IsExecutable(process, address + size - 1)) {
        Core::InvalidateInstructionCacheRange(&process, address, size);
    }
    return true;
}

void CheatEngine::SetFrozenValues(std::vector<FrozenValue> values) {
    frozen = std::move(values);
}

void CheatEngine::Execute() {
    // Modules register before loading finishes, and an exited application stays current until
    // AM removes it. Only execute against a running process.
    const auto state = process.GetState();
    if (state != Kernel::KProcess::State::Running &&
        state != Kernel::KProcess::State::RunningAttached &&
        state != Kernel::KProcess::State::DebugBreak) {
        return;
    }

    EngineSource source{*this};
    for (const auto& value : frozen) {
        const auto address = value.path ? ResolvePointer(source, memory_info.main.base, *value.path)
                                        : std::make_optional(value.address);
        u64 current = 0;
        if (address && value.size <= sizeof(current) &&
            ReadMemory(*address, &current, value.size) &&
            std::memcmp(&current, &value.value, value.size) != 0) {
            WriteMemory(*address, &value.value, value.size);
        }
    }
    if (tick++ % TicksPerCheatFrame != 0) {
        return;
    }

    // (Before the reload: the cheats still on write their changes again on this tick)
    if (std::exchange(is_pending_restore, false)) {
        static_cast<StandardVmCallbacks*>(vm.GetCallbacks())->RestoreOriginalCode();
    }
    if (std::exchange(is_pending_reload, false)) {
        vm.LoadProgram(cheats);
    }

    if (vm.GetProgramSize() == 0) {
        return;
    }

    vm.Execute(metadata);
}

} // namespace Core::Memory
