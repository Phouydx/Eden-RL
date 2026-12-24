// SPDX-FileCopyrightText: Copyright 2026 Eden-RL contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/hle/kernel/code_set.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "core/memory/cheat_engine.h"
#include "core/memory/cheat_parser.h"

namespace {

using namespace Core::Memory;

constexpr u64 SegmentSize = 0x1000;
constexpr u64 Code = 0;
constexpr u64 Constants = SegmentSize;
constexpr u64 Data = SegmentSize * 2;

/// The emulator's own kernel with one process: a page of code, one of constants and one of data.
/// Nothing runs in it; only its memory and state are real.
class Game {
public:
    Game() {
        system.Initialize();
        auto& kernel = system.Kernel();
        kernel.Initialize();
        process = Kernel::KProcess::Create(kernel);
        Kernel::KProcess::Register(kernel, process);
        kernel.AppendNewProcess(process);
        kernel.MakeApplicationProcess(process);
        REQUIRE(process->LoadFromMetadata(FileSys::ProgramMetadata::GetDefault(), SegmentSize * 3,
                                          0, 0, false) == ResultSuccess);
        base = GetInteger(process->GetEntryPoint());

        Kernel::CodeSet code;
        code.memory.resize(SegmentSize * 3);
        for (std::size_t i = 0; i < code.memory.size(); ++i) {
            code.memory[i] = static_cast<u8>(i * 7 + 1);
        }
        original = {code.memory.begin(), code.memory.end()};
        const std::array offsets{Code, Constants, Data};
        for (std::size_t i = 0; i < offsets.size(); ++i) {
            code.segments[i] = {offsets[i], offsets[i], static_cast<u32>(SegmentSize)};
        }
        process->LoadModule(std::move(code), base);
        REQUIRE(process->Run(44, 0x10000) == ResultSuccess);
    }
    ~Game() {
        engine.reset();
        system.Kernel().Shutdown();
    }

    void Load(std::string_view text) {
        engine = std::make_unique<CheatEngine>(system, *process,
                                               TextCheatParser{false}.Parse(text),
                                               std::array<u8, 0x20>{}, base, SegmentSize * 3);
    }
    u32 Id(std::string_view name) const {
        for (const auto& cheat : engine->GetCheats()) {
            if (cheat.name == name) {
                return cheat.id;
            }
        }
        FAIL("no such cheat");
        return 0;
    }
    /// Long enough for the cheats to run
    void Tick() {
        for (u32 i = 0; i < CheatEngine::TicksPerCheatFrame; ++i) {
            engine->Execute();
        }
    }
    u32 Read(u64 offset) const {
        u32 value = 0;
        REQUIRE(engine->ReadMemory(base + offset, &value, sizeof(value)));
        return value;
    }
    u32 Original(u64 offset) const {
        u32 value = 0;
        std::memcpy(&value, original.data() + offset, sizeof(value));
        return value;
    }

    Core::System system;
    Kernel::KProcess* process{};
    std::unique_ptr<CheatEngine> engine;
    std::vector<u8> original;
    u64 base{};
};

constexpr std::string_view Cheats = "[Code]\n04000000 00000100 D503201F\n"
                                    "[Constant]\n04000000 00001040 3F800000\n"
                                    "[Data]\n04000000 00002080 000003E7\n"
                                    "[Same code]\n04000000 00000100 D503201F\n";

void TestTurningOff(Game& game) {
    game.Load(Cheats);
    auto& engine = *game.engine;
    const auto original_state = [&] {
        return game.Read(0x100) == game.Original(0x100) &&
               game.Read(0x1040) == game.Original(0x1040);
    };

    game.Tick();
    REQUIRE(original_state());
    REQUIRE(game.Read(0x2080) == game.Original(0x2080));

    REQUIRE(engine.SetCheatEnabled(CHEAT_MENU_ROOT, true));
    game.Tick();
    game.Tick();
    REQUIRE(game.Read(0x100) == 0xD503201F);
    REQUIRE(game.Read(0x1040) == 0x3F800000);
    REQUIRE(game.Read(0x2080) == 999);

    // Two cheats hold the same instruction: it comes back once both are off
    engine.SetCheatEnabled(game.Id("Code"), false);
    game.Tick();
    REQUIRE(game.Read(0x100) == 0xD503201F);
    REQUIRE(game.Read(0x1040) == 0x3F800000);
    engine.SetCheatEnabled(game.Id("Same code"), false);
    game.Tick();
    REQUIRE(game.Read(0x100) == game.Original(0x100));
    REQUIRE(game.Read(0x1040) == 0x3F800000);

    // On again, off again
    engine.SetCheatEnabled(game.Id("Code"), true);
    game.Tick();
    REQUIRE(game.Read(0x100) == 0xD503201F);

    engine.SetCheatEnabled(CHEAT_MENU_ROOT, false);
    game.Tick();
    REQUIRE(original_state());
    // Data is the game's own: it keeps the value and may change it again
    REQUIRE(game.Read(0x2080) == 999);
    const u32 spent = 998;
    REQUIRE(engine.WriteMemory(game.base + 0x2080, &spent, sizeof(spent)));
    game.Tick();
    REQUIRE(game.Read(0x2080) == 998);

    // Nothing else was touched
    for (u64 offset = 0; offset < SegmentSize * 3; offset += 4) {
        if (offset != 0x2080) {
            REQUIRE(game.Read(offset) == game.Original(offset));
        }
    }
}

void TestReloadAndFrozen(Game& game) {
    game.Load(Cheats);
    auto& engine = *game.engine;
    engine.SetCheatEnabled(game.Id("Code"), true);
    engine.SetCheatEnabled(game.Id("Constant"), true);
    game.Tick();

    // The code cheat left the file; the other one moved to another place in it and stays on
    engine.Reload(TextCheatParser{false}.Parse("[New]\n04000000 00000200 00000001\n"
                                               "[Constant]\n04000000 00001040 3F800000\n"));
    game.Tick();
    REQUIRE(game.Read(0x100) == game.Original(0x100));
    REQUIRE(game.Read(0x200) == game.Original(0x200));
    REQUIRE(game.Read(0x1040) == 0x3F800000);
    engine.SetCheatEnabled(game.Id("Constant"), false);
    game.Tick();
    REQUIRE(game.Read(0x1040) == game.Original(0x1040));

    // Freezing holds a value on every tick, through a pointer as well
    const u64 pointer = game.base + 0x2100;
    REQUIRE(engine.WriteMemory(game.base + 0x2200, &pointer, sizeof(pointer)));
    engine.SetFrozenValues({{game.base + 0x2080, {}, 4, 77},
                            {0, PointerPath{0x2200, {0x10}, 8}, 4, 88}});
    engine.Execute();
    REQUIRE(game.Read(0x2080) == 77);
    REQUIRE(game.Read(0x2110) == 88);

    // The editor searches what the game can write, and only that
    bool data = false;
    for (const auto& region : engine.GetDataRegions()) {
        data |= region.base <= game.base + Data &&
                region.base + region.size >= game.base + Data + SegmentSize;
        REQUIRE((region.base + region.size <= game.base || region.base >= game.base + Data));
    }
    REQUIRE(data);
}

// (One test: a second kernel can't be made on the same host thread)
TEST_CASE("CheatEngine: cheats in a real process", "[core]") {
    Game game;
    TestTurningOff(game);
    TestReloadAndFrozen(game);
}

} // Anonymous namespace
