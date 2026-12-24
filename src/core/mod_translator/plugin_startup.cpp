// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/mod_translator/plugin_startup.h"

#if defined(ARCHITECTURE_x86_64) || defined(ARCHITECTURE_arm64)

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/exclusive_monitor.h>

namespace ModTranslator {
namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

constexpr u64 PageSize = 0x1000;
constexpr u64 Stubs = 0x7100000000;
constexpr u64 StubsSize = 0x100000;
constexpr u64 Stack = 0x7200000000;
constexpr u64 StackSize = 0x200000;
constexpr u64 Heap = 0x7300000000;
constexpr u64 HeapSize = 0x4000000;
constexpr u64 Thread = 0x7400000000;
constexpr u64 ReturnAddress = Stubs + 0x20;

constexpr u32 SvcStub = 0xF00; // marks a call to a system function
constexpr u32 SvcEnd = 0xF01;
constexpr u32 InstReturn = 0xD65F03C0;

constexpr u64 InstructionBudget = 60'000'000;
constexpr std::chrono::seconds TimeBudget{10};
constexpr std::size_t MaxPages = 0x8000; // 128 MB

constexpr u32 SvcWord(u32 number) {
    return 0xD4000001 | number << 5;
}

constexpr u64 AlignPage(u64 value) {
    return (value + PageSize - 1) & ~(PageSize - 1);
}

class Sandbox final : public Dynarmic::A64::UserCallbacks {
public:
    Sandbox(const PluginModule& plugin_, const NsoImage& image_, const std::string& version_,
            u64 game_)
        : plugin{plugin_}, image{image_}, version{version_}, game{game_} {
        std::array<u64, 3> sizes;
        for (std::size_t i = 0; i < 3; ++i) {
            const u64 end =
                i < 2 ? image.segments[i + 1].address
                      : u64{image.segments[2].address} + image.segments[2].size + image.bss_size;
            sizes[i] = AlignPage(end - image.segments[i].address);
            game_size += sizes[i];
        }
        base = game + game_size; // plugins follow the game directly
        const u64 rtld = game - 0x5000;
        AddRegion(rtld, 0x1000, 5);
        AddRegion(rtld + 0x1000, 0x2000, 1);
        AddRegion(rtld + 0x3000, 0x2000, 3);
        u64 at = game;
        constexpr std::array<u32, 3> Permissions{5, 1, 3};
        for (std::size_t i = 0; i < 3; ++i) {
            AddRegion(at, sizes[i], Permissions[i]);
            at += sizes[i];
        }
        const u64 end = AlignPage(plugin.end);
        AddRegion(base, plugin.constants_start, 5);
        AddRegion(base + plugin.constants_start, plugin.data_start - plugin.constants_start, 1);
        AddRegion(base + plugin.data_start, end - plugin.data_start, 3);
        const u64 sdk = base + end;
        AddRegion(sdk, 0x400000, 5);
        AddRegion(sdk + 0x400000, 0x200000, 1);
        AddRegion(sdk + 0x600000, 0x100000, 3);
        first = rtld;
        last = sdk + 0x700000;
        returns_zero = last; // near enough for the game's stand-in code to branch to
        AddRegion(Stubs, StubsSize, 5);
        AddRegion(Stack, StackSize, 3);
        AddRegion(Heap, HeapSize, 3);

        const auto& memory = plugin.image.memory;
        for (std::size_t offset = 0; offset < memory.size(); offset += PageSize) {
            const auto count = std::min<std::size_t>(PageSize, memory.size() - offset);
            std::memcpy(Page(base + offset), memory.data() + offset, count);
        }
        for (const auto& [cell, value] : plugin.pointers)
            Write<u64>(base + cell, base + value);
        for (const auto& [cell, name] : plugin.imports)
            Write<u64>(base + cell, Stub(name));

        thread_pointer = Thread + 0x800;
        Write<u64>(Thread + 0x1F8, Heap + 0x100);
        monitor = std::make_unique<Dynarmic::ExclusiveMonitor>(1);
        Dynarmic::A64::UserConfig config;
        config.callbacks = this;
        config.global_monitor = monitor.get();
        config.tpidrro_el0 = &thread_area;
        config.tpidr_el0 = &thread_pointer;
        // The shortcuts between blocks skip the check that ends endless loops.
        config.optimizations =
            Dynarmic::all_safe_optimizations & ~(Dynarmic::OptimizationFlag::BlockLinking |
                                                 Dynarmic::OptimizationFlag::ReturnStackBuffer |
                                                 Dynarmic::OptimizationFlag::FastDispatch);
        config.code_cache_size = 32 * 1024 * 1024;
        jit = std::make_unique<Dynarmic::A64::Jit>(config);
    }

    void Call(u32 function) {
        deadline = std::chrono::steady_clock::now() + TimeBudget;
        jit->SetSP(Stack + StackSize - 0x10000);
        jit->SetRegister(30, ReturnAddress);
        jit->SetPC(base + function);
        while (stop.empty()) {
            slice = 20000;
            jit->Run();
            jit->ClearHalt();
            if (stop.empty() &&
                (used >= InstructionBudget || std::chrono::steady_clock::now() > deadline))
                stop =
                    "budget at " + std::to_string(static_cast<std::int64_t>(jit->GetPC() - base));
        }
    }

    // Reads the plugin's memory as it is now.
    u64 PluginValue(u32 address, unsigned size) {
        return size == 4 ? Read<u32>(base + address) : Read<u64>(base + address);
    }
    std::optional<StartupState::Base> AsBase(u64 value) const {
        if (value == game)
            return StartupState::Base::Game;
        for (const auto& alias : aliases) {
            if (value - alias.address < alias.size && value - alias.address + alias.source == game)
                return StartupState::Base::Alias;
        }
        return std::nullopt;
    }
    u64 PluginBase() const {
        return base;
    }

    std::set<u32> written;
    std::set<u32> called;
    std::string stop;

    std::optional<u32> MemoryReadCode(u64 address) override {
        if (address >= game && address - game < game_size) {
            called.insert(static_cast<u32>(address - game));
            return Arm64::EncodeBranch(static_cast<std::int64_t>(address),
                                       static_cast<std::int64_t>(returns_zero));
        }
        if (address == returns_zero)
            return 0xD2800000; // mov x0, #0
        if (address == returns_zero + 4)
            return InstReturn;
        if (address == ReturnAddress)
            return SvcWord(SvcEnd);
        if (address >= Stubs && address - Stubs < StubsSize)
            return address % 8 == 0 ? SvcWord(SvcStub) : InstReturn;
        if (address >= base && address - base < plugin.constants_start)
            return Read<u32>(address);
        return std::nullopt;
    }
    u8 MemoryRead8(u64 address) override {
        return Read<u8>(address);
    }
    u16 MemoryRead16(u64 address) override {
        return Read<u16>(address);
    }
    u32 MemoryRead32(u64 address) override {
        return Read<u32>(address);
    }
    u64 MemoryRead64(u64 address) override {
        return Read<u64>(address);
    }
    Dynarmic::A64::Vector MemoryRead128(u64 address) override {
        return {Read<u64>(address), Read<u64>(address + 8)};
    }
    void MemoryWrite8(u64 address, u8 value) override {
        Write(address, value);
    }
    void MemoryWrite16(u64 address, u16 value) override {
        Write(address, value);
    }
    void MemoryWrite32(u64 address, u32 value) override {
        Write(address, value);
    }
    void MemoryWrite64(u64 address, u64 value) override {
        Write(address, value);
    }
    void MemoryWrite128(u64 address, Dynarmic::A64::Vector value) override {
        Write(address, value[0]);
        Write(address + 8, value[1]);
    }
    bool MemoryWriteExclusive8(u64 address, u8 value, u8) override {
        return Write(address, value);
    }
    bool MemoryWriteExclusive16(u64 address, u16 value, u16) override {
        return Write(address, value);
    }
    bool MemoryWriteExclusive32(u64 address, u32 value, u32) override {
        return Write(address, value);
    }
    bool MemoryWriteExclusive64(u64 address, u64 value, u64) override {
        return Write(address, value);
    }
    bool MemoryWriteExclusive128(u64 address, Dynarmic::A64::Vector value,
                                 Dynarmic::A64::Vector) override {
        MemoryWrite128(address, value);
        return true;
    }
    void ExceptionRaised(u64 pc, Dynarmic::A64::Exception) override {
        Stop("exception at " + std::to_string(static_cast<std::int64_t>(pc - base)));
    }
    void AddTicks(u64 ticks) override {
        used += ticks;
        slice = slice > ticks ? slice - ticks : 0;
    }
    u64 GetTicksRemaining() override {
        return slice;
    }
    u64 GetCNTPCT() override {
        return used;
    }

    void CallSVC(u32 number) override {
        if (number == SvcStub) {
            const u64 stub = jit->GetPC() - 4;
            SetX(0, SystemCall(names[static_cast<std::size_t>((stub - FirstStub) / 8)]));
            return;
        }
        if (number == SvcEnd) {
            Stop("returned");
            return;
        }
        Kernel(number);
    }

private:
    struct Region {
        u64 address;
        u64 size;
        u32 permission;
    };
    struct Alias {
        u64 address;
        u64 source;
        u64 size;
    };
    static constexpr u64 FirstStub = Stubs + 0x100;

    void AddRegion(u64 address, u64 size, u32 permission) {
        if (size != 0)
            regions.push_back({address, size, permission});
    }
    void Stop(std::string why) {
        if (stop.empty())
            stop = std::move(why);
        jit->HaltExecution();
    }
    u64 X(std::size_t index) const {
        return jit->GetRegister(index);
    }
    void SetX(std::size_t index, u64 value) {
        jit->SetRegister(index, value);
    }

    u64 Resolve(u64 address) const {
        for (auto alias = aliases.rbegin(); alias != aliases.rend(); ++alias) {
            if (address - alias->address < alias->size)
                return address - alias->address + alias->source;
        }
        return address;
    }
    u8* Page(u64 address) {
        const u64 number = address / PageSize;
        if (number == cached_number)
            return cached_page;
        auto& page = pages[number];
        if (!page) {
            if (pages.size() > MaxPages) {
                Stop("memory");
                page = std::make_unique<std::array<u8, PageSize>>();
                page->fill(0);
                u8* scratch = page->data();
                spare = std::move(page);
                pages.erase(number);
                return scratch;
            }
            page = std::make_unique<std::array<u8, PageSize>>();
            page->fill(0);
            if (const u64 offset = number * PageSize - game; offset < image.memory.size())
                std::memcpy(page->data(), image.memory.data() + offset,
                            std::min<std::size_t>(PageSize, image.memory.size() - offset));
        }
        cached_number = number;
        cached_page = page->data();
        return cached_page;
    }
    // Most of the stand-in for the game is never written, so reading it takes no memory.
    const u8* PageOrZero(u64 address) const {
        static constexpr std::array<u8, PageSize> Zero{};
        const u64 number = address / PageSize;
        if (number == cached_number)
            return cached_page;
        const auto page = pages.find(number);
        if (page != pages.end())
            return page->second->data();
        const u64 offset = number * PageSize - game;
        return offset < image.memory.size() && image.memory.size() - offset >= PageSize
                   ? image.memory.data() + offset
                   : Zero.data();
    }
    template <typename T>
    T Read(u64 address) const {
        address = Resolve(address);
        T value;
        if (address % PageSize + sizeof(T) <= PageSize) {
            std::memcpy(&value, PageOrZero(address) + address % PageSize, sizeof(T));
            return value;
        }
        std::array<u8, sizeof(T)> bytes;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            bytes[i] = PageOrZero(address + i)[(address + i) % PageSize];
        std::memcpy(&value, bytes.data(), sizeof(T));
        return value;
    }
    template <typename T>
    bool Write(u64 address, T value) {
        address = Resolve(address);
        if (address - game < game_size && written.size() < 200000)
            written.insert(static_cast<u32>(address - game));
        std::array<u8, sizeof(T)> bytes;
        std::memcpy(bytes.data(), &value, sizeof(T));
        for (std::size_t i = 0; i < sizeof(T); ++i)
            Page(address + i)[(address + i) % PageSize] = bytes[i];
        return true;
    }
    std::string Text(u64 address, u64 limit = 512) const {
        std::string text;
        while (text.size() < limit) {
            const auto c = static_cast<char>(Read<u8>(address + text.size()));
            if (c == 0)
                break;
            text += c;
        }
        return text;
    }
    void Copy(u64 to, u64 from, u64 size) {
        size = std::min<u64>(size, HeapSize);
        std::vector<u8> bytes(static_cast<std::size_t>(size));
        for (std::size_t i = 0; i < bytes.size(); ++i)
            bytes[i] = Read<u8>(from + i);
        for (std::size_t i = 0; i < bytes.size(); ++i)
            Write(to + i, bytes[i]);
    }

    u64 Stub(const std::string& name) {
        const auto found = std::ranges::find(names, name);
        const auto index = static_cast<u64>(found - names.begin());
        if (found == names.end())
            names.push_back(name);
        return FirstStub + index * 8;
    }
    u64 Allocate(u64 size, u64 alignment = 16) {
        if (alignment == 0 || (alignment & (alignment - 1)) != 0 || size > HeapSize)
            return 0;
        const u64 at = (heap + alignment - 1) & ~(alignment - 1);
        if (at + size + 32 > Heap + HeapSize - 0x100000)
            return 0;
        heap = at + size + 32;
        return at;
    }

    // The few system functions plugins need to get through their start-up. All others return 0.
    u64 SystemCall(const std::string name) {
        if (++system_calls > 200000) {
            Stop("budget");
            return 0;
        }
        const auto has = [&](std::string_view part) {
            return name.find(part) != std::string::npos;
        };
        if (name.starts_with('@'))
            return 0;
        if (has("GetDisplayVersion")) {
            for (std::size_t i = 0; i <= version.size(); ++i)
                Write(X(0) + i, static_cast<u8>(i < version.size() ? version[i] : 0));
            return 0;
        }
        if (has("LookupSymbol")) {
            Write<u64>(X(0), names.size() < 10000 ? Stub("@" + Text(X(1))) : 0);
            return 0;
        }
        if (name == "memcpy" || name == "memmove") {
            Copy(X(0), X(1), X(2));
            return X(0);
        }
        if (name == "memset") {
            for (u64 i = 0; i < std::min(X(2), HeapSize); ++i)
                Write(X(0) + i, static_cast<u8>(X(1)));
            return X(0);
        }
        if (name == "memcmp") {
            for (u64 i = 0; i < std::min(X(2), HeapSize); ++i) {
                const int difference = Read<u8>(X(0) + i) - Read<u8>(X(1) + i);
                if (difference != 0)
                    return static_cast<u64>(static_cast<std::int64_t>(difference));
            }
            return 0;
        }
        if (name == "strcmp" || name == "strncmp") {
            const u64 limit = name == "strcmp" ? 512 : std::min<u64>(X(2), 512);
            return static_cast<u64>(
                static_cast<std::int64_t>(Text(X(0), limit).compare(Text(X(1), limit))));
        }
        if (name == "strlen")
            return Text(X(0), 0x10000).size();
        if (name == "malloc" || name == "_Znwm" || name == "_Znam" || name == "_ZnwmRKSt9nothrow_t")
            return Allocate(X(0));
        if (name == "calloc")
            return Allocate(X(0) * X(1));
        if (name == "aligned_alloc" || name == "memalign")
            return Allocate(X(1), std::max<u64>(16, X(0)));
        if (name == "_ZnwmSt11align_val_t")
            return Allocate(X(0), std::max<u64>(16, X(1)));
        if (has("StandardAllocator8Allocate"))
            return Allocate(X(1));
        if (has("GetAllocator"))
            return Heap + 0x200;
        if (name == "__cxa_guard_acquire")
            return Read<u8>(X(0)) == 0;
        if (name == "__cxa_guard_release")
            Write<u8>(X(0), 1);
        return 0;
    }

    void QueryMemory() {
        auto known = regions;
        for (const auto& alias : aliases)
            known.push_back({alias.address, alias.size, 3});
        std::ranges::sort(known, {}, &Region::address);
        const u64 address = X(2);
        Region found{0, 0, 0};
        u32 type = 0;
        u64 end = 0;
        for (const auto& region : known) {
            if (address < region.address) {
                found = {end, region.address - end, 0};
                break;
            }
            if (address - region.address < region.size) {
                found = region;
                type = region.address >= Stubs ? (region.address == Heap ? 5 : 11)
                                               : (region.permission == 3 ? 4 : 3);
                break;
            }
            end = region.address + region.size;
        }
        if (found.size == 0) {
            found = {end, 0 - end, 0};
            type = 16;
        }
        const u64 out = X(0);
        Write(out, found.address);
        Write(out + 8, found.size);
        Write(out + 16, type);
        Write<u32>(out + 20, 0);
        Write(out + 24, found.permission);
        Write<u32>(out + 28, 0);
        Write<u64>(out + 32, 0);
        SetX(1, 0);
        SetX(0, 0);
    }

    void Kernel(u32 number) {
        switch (number) {
        case 0x06:
            QueryMemory();
            return;
        case 0x29: { // GetInfo
            u64 value = 0x1234;
            switch (static_cast<u32>(X(1))) {
            case 2:
                value = 0x7600000000;
                break;
            case 3:
                value = 0x100000000;
                break;
            case 4:
                value = Heap;
                break;
            case 5:
                value = HeapSize;
                break;
            case 6:
                value = 0x100000000;
                break;
            case 7:
                value = 0x10000000;
                break;
            case 12:
                value = first - 0x10000;
                break;
            case 13:
                value = 0x8000000000;
                break;
            case 14:
                value = Stack;
                break;
            case 15:
                value = StackSize;
                break;
            default:
                break;
            }
            SetX(1, value);
            break;
        }
        case 0x74:   // MapProcessMemory
        case 0x77:   // MapProcessCodeMemory
        case 0x04: { // MapMemory
            const u64 source = number == 0x04 ? X(1) : X(2);
            const u64 size = AlignPage(number == 0x04 ? X(2) : X(3));
            if (source >= first && source <= last && size <= last - source &&
                aliases.size() < 256) {
                // Neighbours are one mapping, however many calls made it.
                if (!aliases.empty() && aliases.back().address + aliases.back().size == X(0) &&
                    aliases.back().source + aliases.back().size == source)
                    aliases.back().size += size;
                else
                    aliases.push_back({X(0), source, size});
            }
            break;
        }
        case 0x05: // UnmapMemory
        case 0x75:
        case 0x78:
            // Kept, so that addresses in it still say what they stood for.
            break;
        case 0x07:
        case 0x0A:
            Stop("exit");
            return;
        case 0x26:
            Stop("break");
            return;
        case 0x1E:
            SetX(0, used);
            return;
        default:
            for (std::size_t i = 1; i < 4; ++i)
                SetX(i, 0x1111 * i);
            break;
        }
        SetX(0, 0);
    }

    const PluginModule& plugin;
    const NsoImage& image;
    std::string version;
    u64 game;
    u64 game_size{};
    u64 base{};
    u64 first{};
    u64 last{};
    u64 returns_zero{};
    u64 heap{Heap + 0x1000};
    u64 used{};
    u64 slice{};
    u64 system_calls{};
    u64 thread_area{Thread};
    u64 thread_pointer{};
    std::vector<Region> regions;
    std::vector<Alias> aliases;
    std::vector<std::string> names;
    std::unordered_map<u64, std::unique_ptr<std::array<u8, PageSize>>> pages;
    std::unique_ptr<std::array<u8, PageSize>> spare;
    u64 cached_number{~0ull};
    u8* cached_page{};
    std::chrono::steady_clock::time_point deadline;
    std::unique_ptr<Dynarmic::ExclusiveMonitor> monitor;
    std::unique_ptr<Dynarmic::A64::Jit> jit;
};

} // Anonymous namespace

StartupState RunStartup(const PluginModule& plugin, const NsoImage& game,
                        const std::string& game_version) {
    StartupState state;
    if (!plugin.init)
        return state;
    std::array<std::unique_ptr<Sandbox>, 2> runs;
    constexpr std::array<u64, 2> Bases{0x10A4D2B000, 0x2377E19000};
    for (std::size_t i = 0; i < 2; ++i) {
        runs[i] = std::make_unique<Sandbox>(plugin, game, game_version, Bases[i]);
        runs[i]->Call(*plugin.init);
        state.ends[i] = runs[i]->stop;
    }
    for (u32 at = plugin.data_start & ~7u; at + 8 <= plugin.end; at += 8) {
        const u64 a = runs[0]->PluginValue(at, 8);
        const u64 b = runs[1]->PluginValue(at, 8);
        const auto kind = runs[0]->AsBase(a);
        if (kind && kind == runs[1]->AsBase(b)) {
            state.bases[at] = *kind;
            continue;
        }
        const u64 inside = a - runs[0]->PluginBase();
        if (inside == b - runs[1]->PluginBase() && inside < plugin.end &&
            !plugin.pointers.contains(at) && !plugin.imports.contains(at)) {
            state.values[at] = {8, true, static_cast<u32>(inside)};
            continue;
        }
        for (u32 half = at; half < at + 8; half += 4) {
            const u64 value = runs[0]->PluginValue(half, 4);
            if (value == runs[1]->PluginValue(half, 4) && value > 0 && value < 256 &&
                value != plugin.Value(half, 4))
                state.values[half] = {4, false, static_cast<u32>(value)};
        }
    }
    std::ranges::set_intersection(runs[0]->written, runs[1]->written,
                                  std::inserter(state.written, state.written.end()));
    std::ranges::set_intersection(runs[0]->called, runs[1]->called,
                                  std::inserter(state.called, state.called.end()));
    return state;
}

} // namespace ModTranslator

#else

namespace ModTranslator {

StartupState RunStartup(const PluginModule&, const NsoImage&, const std::string&) {
    return {};
}

} // namespace ModTranslator

#endif
