// SPDX-FileCopyrightText: Copyright 2026 Eden-RL contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "core/memory/cheat_code_changes.h"
#include "core/memory/cheat_parser.h"
#include "core/memory/dmnt_cheat_vm.h"
#include "core/memory/memory_editor.h"

namespace {

using namespace Core::Memory;

constexpr u64 MainBase = 0x80004000;
constexpr u64 HeapBase = 0x2100000000;

/// A game with a main module and a heap
class FakeGame final : public MemorySource {
public:
    FakeGame(std::size_t main_size, std::size_t heap_size) {
        memory[MainBase].resize(main_size);
        memory[HeapBase].resize(heap_size);
    }

    bool Read(u64 address, void* data, std::size_t size) override {
        for (u64 page = address & ~0xFFFULL; page < address + size; page += 0x1000) {
            if (unmapped.contains(page)) {
                return false;
            }
        }
        u8* const at = At(address, size);
        if (!at) {
            return false;
        }
        std::memcpy(data, at, size);
        return true;
    }

    template <typename T>
    void Set(u64 address, T value) {
        std::memcpy(At(address, sizeof(T)), &value, sizeof(T));
    }
    template <typename T>
    T Get(u64 address) {
        T value;
        std::memcpy(&value, At(address, sizeof(T)), sizeof(T));
        return value;
    }

    u8* At(u64 address, std::size_t size) {
        if (!alive) {
            return nullptr;
        }
        auto it = memory.upper_bound(address);
        if (it == memory.begin()) {
            return nullptr;
        }
        --it;
        if (address + size > it->first + it->second.size()) {
            return nullptr;
        }
        return it->second.data() + (address - it->first);
    }

    std::vector<MemoryRegionExtents> Regions() const {
        std::vector<MemoryRegionExtents> out;
        for (const auto& [base, data] : memory) {
            out.push_back({base, data.size()});
        }
        return out;
    }
    MemoryRegionExtents Main() const {
        return {MainBase, memory.at(MainBase).size()};
    }

    std::map<u64, std::vector<u8>> memory;
    std::set<u64> unmapped;
    bool alive = true;
};

/// Runs cheat text against the fake game with the emulator's own parser and cheat VM
class VmCallbacks final : public DmntCheatVm::Callbacks {
public:
    explicit VmCallbacks(FakeGame& game_) : game{game_} {}
    void MemoryReadUnsafe(VAddr address, void* data, u64 size) override {
        if (!game.Read(address, data, size)) {
            std::memset(data, 0, size);
        }
    }
    void MemoryWriteUnsafe(VAddr address, const void* data, u64 size) override {
        if (u8* const at = game.At(address, size)) {
            changes.Record(running, address, {at, size}, {static_cast<const u8*>(data), size});
            std::memcpy(at, data, size);
        }
    }
    void SetRunningCheat(u32 cheat_id) override {
        running = cheat_id;
    }
    u64 HidKeysDown() override {
        return keys;
    }
    void PauseProcess() override {}
    void ResumeProcess() override {}
    void DebugLog(u8, u64) override {}
    void CommandLog(std::string_view) override {}
    bool IsCommandLogEnabled() const override {
        return false;
    }

    void Restore() {
        for (const auto& [address, bytes] : changes.TakeRestores()) {
            std::memcpy(game.At(address, bytes.size()), bytes.data(), bytes.size());
        }
    }

    u64 keys{};
    CheatCodeChanges changes;

private:
    FakeGame& game;
    u32 running{};
};

std::size_t RunCheats(FakeGame& game, std::string_view text) {
    const auto list = TextCheatParser{true}.Parse(text);
    CheatProcessMetadata metadata{};
    metadata.main_nso_extents = game.Main();
    metadata.heap_extents = {HeapBase, 0x1000000};
    DmntCheatVm vm{std::make_unique<VmCallbacks>(game)};
    vm.LoadProgram(list.cheats);
    vm.Execute(metadata);
    return list.cheats.size();
}

std::filesystem::path TempDir() {
    return std::filesystem::temp_directory_path() / "eden_memory_editor_test";
}

ScanQuery Value(ValueType type, std::string_view text, ScanCompare compare = ScanCompare::Equal) {
    return {compare, *ParseValue(type, text), IsFloat(type) ? FloatTolerance(text) : 0.0};
}

} // Anonymous namespace

TEST_CASE("MemoryEditor: values", "[core]") {
    REQUIRE(ParseValue(ValueType::U8, "255") == 0xFF);
    REQUIRE(!ParseValue(ValueType::U8, "256"));
    REQUIRE(!ParseValue(ValueType::U32, "-1"));
    REQUIRE(ParseValue(ValueType::S16, "-2") == 0xFFFE);
    REQUIRE(ParseValue(ValueType::S32, "0xFFFFFFFF") == 0xFFFFFFFF);
    REQUIRE(ParseValue(ValueType::U64, "18446744073709551615") == ~u64{0});
    REQUIRE(ParseValue(ValueType::F32, " 1.5 ") == 0x3FC00000);
    REQUIRE(!ParseValue(ValueType::U32, ""));
    REQUIRE(!ParseValue(ValueType::U32, "12x"));
    REQUIRE(!ParseValue(ValueType::F32, "nan"));
    REQUIRE(FormatValue(ValueType::S16, 0xFFFE) == "-2");
    REQUIRE(FormatValue(ValueType::U8, 200) == "200");
    REQUIRE(FormatValue(ValueType::F32, 0x3FC00000) == "1.5");
    REQUIRE(FormatValue(ValueType::U64, ~u64{0}) == "18446744073709551615");
}

TEST_CASE("MemoryEditor: exact search narrows to the value", "[core]") {
    FakeGame game{0x4000, 0x300000};
    const u64 health = HeapBase + 0x1FFFFC;
    game.Set<u32>(health, 12);
    game.Set<u32>(HeapBase + 0x100, 12);
    game.Set<u32>(MainBase + 0x20, 12);
    MemorySearch search{TempDir()};
    ScanProgress progress;
    REQUIRE(search.First(game, game.Regions(), ValueType::U32, Value(ValueType::U32, "12"),
                         progress) == ScanStatus::Ok);
    REQUIRE(search.Count() == 3);
    game.Set<u32>(health, 8);
    REQUIRE(search.Next(game, Value(ValueType::U32, "4", ScanCompare::DecreasedBy), progress) ==
            ScanStatus::Ok);
    REQUIRE(search.Results(10) == std::vector<u64>{health});
}

TEST_CASE("MemoryEditor: unknown search matches a plain reference", "[core]") {
    // Small list limits keep the search in its file mode for longer; the result must not change
    for (const std::size_t limit : {std::size_t{0}, std::size_t{500}, std::size_t{10'000'000}}) {
        FakeGame game{0x3000, 0x280000};
        std::mt19937 rng{1234};
        auto& heap = game.memory[HeapBase];
        for (std::size_t i = 0x1000; i < 0x90000; ++i) { // the rest stays zero
            heap[i] = static_cast<u8>(rng());
        }
        MemorySearch search{TempDir(), limit};
        ScanProgress progress;
        REQUIRE(search.First(game, game.Regions(), ValueType::S16, {ScanCompare::Unknown},
                             progress) == ScanStatus::Ok);
        REQUIRE(search.Count() == (0x3000 + 0x280000) / 2);

        std::map<u64, s16> reference;
        for (const auto& region : game.Regions()) {
            for (u64 at = region.base; at < region.base + region.size; at += 2) {
                reference[at] = game.Get<s16>(at);
            }
        }
        const std::pair<ScanCompare, s16> steps[]{
            {ScanCompare::Unchanged, 0},   {ScanCompare::Increased, 0},
            {ScanCompare::Changed, 0},     {ScanCompare::Decreased, 0},
            {ScanCompare::LessThan, 9000}, {ScanCompare::NotEqual, 3},
        };
        for (const auto& [compare, value] : steps) {
            for (int i = 0; i < 400000; ++i) {
                heap[rng() % heap.size()] = static_cast<u8>(rng());
            }
            std::erase_if(reference, [&, compare = compare, value = value](auto& entry) {
                const s16 now = game.Get<s16>(entry.first);
                const s16 before = std::exchange(entry.second, now);
                switch (compare) {
                case ScanCompare::Unchanged:
                    return now != before;
                case ScanCompare::Changed:
                    return now == before;
                case ScanCompare::Increased:
                    return now <= before;
                case ScanCompare::Decreased:
                    return now >= before;
                case ScanCompare::LessThan:
                    return now >= value;
                default:
                    return now == value;
                }
            });
            REQUIRE(search.Next(game, {compare, static_cast<u16>(value)}, progress) ==
                    ScanStatus::Ok);
            REQUIRE(search.Count() == reference.size());
            std::vector<u64> expected;
            for (const auto& entry : reference) {
                expected.push_back(entry.first);
            }
            REQUIRE(search.Results(~std::size_t{0}) == expected);
        }
    }
}

TEST_CASE("MemoryEditor: floats, unmapped pages and a stopped game", "[core]") {
    for (const std::size_t limit : {std::size_t{0}, std::size_t{1000}}) {
        FakeGame game{0x1000, 0x10000};
        game.Set<f32>(HeapBase + 0x10, 2.8f);
        game.Set<f32>(HeapBase + 0x2010, 3.0f);
        game.Set<f32>(HeapBase + 0x20, 4.0f);
        game.Set<u32>(HeapBase + 0x30, 0x7FC00000); // not a number
        MemorySearch search{TempDir(), limit};
        ScanProgress progress;
        REQUIRE(search.First(game, game.Regions(), ValueType::F32, Value(ValueType::F32, "3"),
                             progress) == ScanStatus::Ok);
        REQUIRE(search.Count() == 2);
        // The game lets go of a page: its place is gone, not zero
        game.unmapped.insert(HeapBase + 0x2000);
        REQUIRE(search.Next(game, {ScanCompare::Unchanged}, progress) == ScanStatus::Ok);
        REQUIRE(search.Results(10) == std::vector<u64>{HeapBase + 0x10});
        // A scan that can't finish changes nothing
        progress.cancel = true;
        REQUIRE(search.Next(game, {ScanCompare::Changed}, progress) == ScanStatus::Cancelled);
        progress.cancel = false;
        game.alive = false;
        REQUIRE(search.Next(game, {ScanCompare::Changed}, progress) == ScanStatus::GameGone);
        REQUIRE(search.Count() == 1);
    }
}

TEST_CASE("MemoryEditor: the last search can be undone", "[core]") {
    FakeGame game{0x4000, 0x200000};
    for (u64 i = 0; i < 0x200000; i += 4) {
        game.Set<s32>(HeapBase + i, static_cast<s32>(i / 4 % 1000));
    }
    ScanProgress progress;
    // (A list limit of 1000 keeps the first steps in the file, the later ones in a list)
    MemorySearch search{TempDir(), 1000};
    REQUIRE(!search.CanUndo());
    REQUIRE(search.First(game, game.Regions(), ValueType::S32, {ScanCompare::Unknown}, progress) ==
            ScanStatus::Ok);
    REQUIRE(!search.CanUndo());
    const auto all = search.Count();
    const auto next = [&](ScanCompare compare, s32 value) {
        return search.Next(game, {compare, static_cast<u32>(value)}, progress);
    };
    // File to list, and back
    REQUIRE(next(ScanCompare::Equal, 7) == ScanStatus::Ok);
    const auto sevens = search.Results(10000);
    REQUIRE(sevens.size() == search.Count());
    REQUIRE(search.CanUndo());
    search.Undo();
    REQUIRE(!search.CanUndo());
    REQUIRE(search.Count() == all);
    // The values from before are back too: nothing changed since
    REQUIRE(next(ScanCompare::Changed, 0) == ScanStatus::Ok);
    REQUIRE(search.Count() == 0);
    search.Undo();
    REQUIRE(next(ScanCompare::Equal, 7) == ScanStatus::Ok);
    REQUIRE(search.Results(10000) == sevens);
    // List to list
    game.Set<s32>(sevens[3], 8);
    REQUIRE(next(ScanCompare::Decreased, 0) == ScanStatus::Ok);
    REQUIRE(search.Count() == 0);
    search.Undo();
    REQUIRE(next(ScanCompare::Increased, 0) == ScanStatus::Ok);
    REQUIRE(search.Results(10) == std::vector<u64>{sevens[3]});
    // A cancelled search changes nothing
    progress.cancel = true;
    REQUIRE(next(ScanCompare::Changed, 0) == ScanStatus::Cancelled);
    REQUIRE(search.Count() == 1);
}

TEST_CASE("MemoryEditor: any number finds the type", "[core]") {
    FakeGame game{0x4000, 0x10000};
    const u64 as_int = HeapBase + 0x100;
    const u64 as_float = HeapBase + 0x204;
    const u64 as_short = HeapBase + 0x302;
    const u64 as_double = HeapBase + 0x408;
    const auto set = [&](int value) {
        game.Set<s32>(as_int, value);
        game.Set<f32>(as_float, static_cast<f32>(value));
        game.Set<s16>(as_short, static_cast<s16>(value));
        game.Set<f64>(as_double, value);
    };
    const auto places = [](const ValueSearch& search) {
        std::map<u64, ValueType> out;
        for (const auto& place : search.Results(100)) {
            REQUIRE(out.emplace(place.address, place.type).second);
        }
        REQUIRE(out.size() == search.Count());
        return out;
    };
    const std::map<u64, ValueType> everything{{as_int, ValueType::S32},
                                              {as_float, ValueType::F32},
                                              {as_short, ValueType::S16},
                                              {as_double, ValueType::F64}};
    ScanProgress progress;
    ValueSearch search{TempDir(), 1000};
    set(1234);
    REQUIRE(search.First(game, game.Regions(), ValueSearch::AnyNumber, ScanCompare::Equal, "1234",
                         progress) == ScanStatus::Ok);
    // (The 32-bit number is not listed a second time as a 16-bit one)
    REQUIRE(places(search) == everything);
    set(1200);
    REQUIRE(search.Next(game, ScanCompare::DecreasedBy, "34", progress) == ScanStatus::Ok);
    REQUIRE(places(search) == everything);

    // Only a float can hold a fraction. Undo brings the other types back.
    game.Set<f32>(as_float, 1200.5f);
    REQUIRE(search.Next(game, ScanCompare::Equal, "1200.5", progress) == ScanStatus::Ok);
    REQUIRE(places(search) == std::map<u64, ValueType>{{as_float, ValueType::F32}});
    REQUIRE(search.CanUndo());
    search.Undo();
    REQUIRE(places(search) == everything);

    // The game freeing the only place of some types leaves the others
    game.Set<f32>(as_float, 1200.0f);
    FakeGame moved{0x4000, 0x10000};
    moved.memory[HeapBase + 0x100000].resize(0x1000);
    moved.Set<s32>(HeapBase + 0x100000, 55);
    moved.Set<f32>(HeapBase + 0x200, 55.0f);
    ValueSearch other{TempDir(), 1000};
    REQUIRE(other.First(moved, moved.Regions(), ValueSearch::AnyNumber, ScanCompare::Equal, "55",
                        progress) == ScanStatus::Ok);
    REQUIRE(other.Count() == 2);
    moved.unmapped.insert(HeapBase + 0x100000);
    REQUIRE(other.Next(moved, ScanCompare::Unchanged, "", progress) == ScanStatus::Ok);
    REQUIRE(places(other) == std::map<u64, ValueType>{{HeapBase + 0x200, ValueType::F32}});

    // A stopped game or a cancelled search leaves everything
    game.alive = false;
    REQUIRE(search.Next(game, ScanCompare::Unchanged, "", progress) == ScanStatus::GameGone);
    game.alive = true;
    REQUIRE(places(search) == everything);
    progress.cancel = true;
    REQUIRE(search.Next(game, ScanCompare::Changed, "", progress) == ScanStatus::Cancelled);
    REQUIRE(places(search) == everything);
    progress.cancel = false;

    // Zero is everywhere: the less likely types give up rather than fill the disk
    REQUIRE(search.First(game, game.Regions(), ValueSearch::AnyNumber, ScanCompare::Equal, "0",
                         progress) == ScanStatus::Ok);
    REQUIRE(search.Types() == std::vector{ValueType::S32, ValueType::F32});
    REQUIRE(search.First(game, game.Regions(), ValueSearch::AnyNumber, ScanCompare::Unknown, "",
                         progress) == ScanStatus::Ok);
    set(1300);
    REQUIRE(search.Next(game, ScanCompare::Increased, "", progress) == ScanStatus::Ok);
    // (Each rose in both types, but is listed once, as the likely one)
    REQUIRE(places(search).at(as_int) == ValueType::S32);
    REQUIRE(places(search).at(as_float) == ValueType::F32);

    // A value that changes between the passes for two types is still listed, once
    class Flipping final : public MemorySource {
    public:
        bool Read(u64, void* data, std::size_t size) override {
            std::memset(data, 0, size);
            const f32 value = reads++ % 2 == 0 ? 1.0f : 0.0f;
            std::memcpy(data, &value, sizeof(value));
            return true;
        }
        u32 reads = 0;
    };
    for (const u32 start : {0U, 1U}) {
        Flipping flipping;
        flipping.reads = start;
        REQUIRE(search.First(flipping, {{HeapBase, 4}}, ValueSearch::AnyNumber,
                             ScanCompare::Unknown, "", progress) == ScanStatus::Ok);
        REQUIRE(search.Count() == 1);
        REQUIRE(places(search).size() == 1);
    }

    REQUIRE(!ValueSearch::Fits(ValueSearch::AnyNumber, ScanCompare::Equal, "12x"));
    REQUIRE(ValueSearch::Fits(ValueSearch::AnyNumber, ScanCompare::Equal, "1.5"));
    const std::array whole{ValueType::S32};
    REQUIRE(!ValueSearch::Fits(whole, ScanCompare::Equal, "1.5"));
}

TEST_CASE("MemoryEditor: pointers survive a restart and work as cheats", "[core]") {
    // main+0x1230 -> object+0x40 -> player+0x18 -> stats+0x8 = health
    const auto build = [](FakeGame& game, u64 object, u64 player, u64 stats) {
        game.Set<u64>(MainBase + 0x1230, object);
        game.Set<u64>(object + 0x40, player);
        game.Set<u64>(player + 0x18, stats);
        game.Set<u32>(stats + 0x8, 40);
        return stats + 0x8;
    };
    FakeGame first{0x4000, 0x300000};
    const u64 target = build(first, HeapBase + 0x10000, HeapBase + 0x150000, HeapBase + 0x2A0000);
    // A wrong path that only works now
    first.Set<u64>(MainBase + 0x2000, target - 0x10);
    ScanProgress progress;
    const auto found =
        FindPointers(first, first.Regions(), first.Main(), target, {}, progress);
    REQUIRE(found.status == ScanStatus::Ok);
    REQUIRE(!found.truncated);
    const PointerPath wanted{0x1230, {0x40, 0x18, 0x8}};
    const PointerPath wrong{0x2000, {0x10}};
    REQUIRE(found.paths == std::vector<PointerPath>{wrong, wanted});
    REQUIRE(FormatPointer(wanted) == "[[[main+1230]+40]+18]+8");
    REQUIRE(ResolvePointer(first, MainBase, wanted) == target);

    FakeGame second{0x4000, 0x300000};
    const u64 moved = build(second, HeapBase + 0x20000, HeapBase + 0x5000, HeapBase + 0x111000);
    REQUIRE(ResolvePointer(second, MainBase, wanted) == moved);
    REQUIRE(!ResolvePointer(second, MainBase, wrong));

    const std::string text =
        AppendCheat("", "Health", PointerCheat(wanted, ValueType::U32, 999));
    REQUIRE(RunCheats(second, text) == 1);
    REQUIRE(second.Get<u32>(moved) == 999);
    REQUIRE(second.Get<u32>(moved + 4) == 0);
}

TEST_CASE("MemoryEditor: every pointer in an object is found", "[core]") {
    FakeGame game{0x4000, 0x300000};
    const u64 target = HeapBase + 0x200000;
    const u64 object = HeapBase + 0x10000;
    game.Set<u64>(MainBase + 0x100, object);
    game.Set<u64>(object + 0x10, target - 0x80);
    game.Set<u64>(object + 0x100, target - 0x100);
    ScanProgress progress;
    const auto found = FindPointers(game, game.Regions(), game.Main(), target, {}, progress);
    REQUIRE(found.paths ==
            std::vector<PointerPath>{{0x100, {0x10, 0x80}}, {0x100, {0x100, 0x100}}});
}

TEST_CASE("MemoryEditor: pointers of 32-bit games", "[core]") {
    constexpr u64 Main32 = 0x200000;
    constexpr u64 Heap32 = 0x40000000;
    FakeGame game{0x4000, 0x1000};
    game.memory.clear();
    game.memory[Main32].resize(0x4000);
    game.memory[Heap32].resize(0x100000);
    const MemoryRegionExtents main{Main32, 0x4000};
    game.Set<u32>(Main32 + 0x104, Heap32 + 0x1000);
    game.Set<u32>(Heap32 + 0x1014, Heap32 + 0x8000);
    game.Set<u32>(Heap32 + 0x1018, 0xFFFFFFFF); // next to a pointer: must not be read with it
    ScanProgress progress;
    PointerSearchOptions options;
    options.pointer_size = 4;
    const auto found =
        FindPointers(game, game.Regions(), main, Heap32 + 0x800C, options, progress);
    REQUIRE(found.paths == std::vector<PointerPath>{{0x104, {0x14, 0xC}, 4}});
    REQUIRE(ResolvePointer(game, Main32, found.paths[0]) == Heap32 + 0x800C);
    // (The first cheat leaves something in every register the second could trip over)
    const std::string text = AppendCheat("[Junk]\n400F0000 12345678 9ABCDEF0\n", "p",
                                         PointerCheat(found.paths[0], ValueType::U32, 55));
    const auto list = TextCheatParser{true}.Parse(text);
    CheatProcessMetadata metadata{};
    metadata.main_nso_extents = main;
    DmntCheatVm vm{std::make_unique<VmCallbacks>(game)};
    vm.LoadProgram(list.cheats);
    vm.Execute(metadata);
    REQUIRE(game.Get<u32>(Heap32 + 0x800C) == 55);
}

TEST_CASE("MemoryEditor: fixed cheats write only their value", "[core]") {
    for (const auto type : {ValueType::U8, ValueType::S16, ValueType::F32, ValueType::U64}) {
        FakeGame game{0x4000, 0x10000};
        const auto value = *ParseValue(type, type == ValueType::S16 ? "-5" : "77");
        std::string text = "[Old]\n04000000 00000100 00000007\n40000000 00000000 00000040";
        const std::string name = UniqueCheatName(text, " Old ");
        REQUIRE(name == "Old (2)");
        text = AppendCheat(text, name, *StaticCheat(CheatRegion::Main, 0x208, type, value));
        text = AppendCheat(text, UniqueCheatName(text, "a [b]\n"),
                           *StaticCheat(CheatRegion::Heap, 0x308, type, value));
        text = AppendCheat(text, "p", PointerCheat({0x3000, {0x20, 0x0}}, type, value));
        game.Set<u64>(MainBase + 0x3000, HeapBase + 0x1000);
        game.Set<u64>(HeapBase + 0x1020, HeapBase + 0x5000);
        REQUIRE(RunCheats(game, text) == 4);
        REQUIRE(game.Get<u32>(MainBase + 0x100) == 7);
        REQUIRE(game.Get<u64>(MainBase + 0x208) == value);
        REQUIRE(game.Get<u64>(HeapBase + 0x308) == value);
        REQUIRE(game.Get<u64>(HeapBase + 0x5000) == value);
    }
    REQUIRE(!StaticCheat(CheatRegion::Main, u64{1} << 40, ValueType::U8, 1));
}

TEST_CASE("MemoryEditor: turning a cheat off undoes that cheat alone", "[core]") {
    // A patches always; B only while L is held, one place shared with A; C repeats A's change
    const auto list = TextCheatParser{true}.Parse(
        "[A]\n04000000 00000100 11111111\n04000000 00000200 11111111\n"
        "[B]\n80000040\n04000000 00000200 22222222\n04000000 00000300 22222222\n20000000\n"
        "[C]\n04000000 00000100 11111111\n");
    REQUIRE(list.cheats.size() == 3);
    const u32 a = list.cheats[0].cheat_id;
    const u32 b = list.cheats[1].cheat_id;
    const u32 c = list.cheats[2].cheat_id;
    FakeGame game{0x1000, 0x1000};
    for (const u64 offset : {0x100, 0x200, 0x300}) {
        game.Set<u32>(MainBase + offset, 0xAAAAAAAA);
    }
    const auto at = [&](u64 offset) { return game.Get<u32>(MainBase + offset); };
    CheatProcessMetadata metadata{};
    metadata.main_nso_extents = game.Main();
    auto owned = std::make_unique<VmCallbacks>(game);
    auto& callbacks = *owned;
    DmntCheatVm vm{std::move(owned)};
    vm.LoadProgram(list.cheats);
    callbacks.keys = 0x40;
    vm.Execute(metadata);
    REQUIRE(at(0x200) == 0x22222222);
    callbacks.keys = 0;

    SECTION("the button cheat keeps its change") {
        callbacks.changes.Release(a);
        callbacks.Restore();
        REQUIRE(at(0x100) == 0x11111111); // C makes the same change
        REQUIRE(at(0x200) == 0x22222222);
        REQUIRE(at(0x300) == 0x22222222);
        callbacks.changes.Release(c);
        callbacks.Restore();
        REQUIRE(at(0x100) == 0xAAAAAAAA);
    }
    SECTION("the other cheat's value comes back") {
        callbacks.changes.Release(b);
        callbacks.Restore();
        REQUIRE(at(0x200) == 0x11111111);
        REQUIRE(at(0x300) == 0xAAAAAAAA);
    }
    SECTION("cheats read again under other ids") {
        callbacks.changes.Renumber({{b, a}});
        callbacks.Restore();
        REQUIRE(at(0x100) == 0xAAAAAAAA);
        REQUIRE(at(0x200) == 0x22222222);
        callbacks.changes.Release(a);
        callbacks.Restore();
        REQUIRE(at(0x200) == 0xAAAAAAAA);
        REQUIRE(at(0x300) == 0xAAAAAAAA);
    }
}
