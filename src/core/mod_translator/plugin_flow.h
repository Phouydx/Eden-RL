// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <compare>
#include <cstdint>
#include <set>
#include <vector>

#include "core/mod_translator/plugin_module.h"
#include "core/mod_translator/plugin_startup.h"

namespace ModTranslator {

// Where a number in a plugin comes from.
struct Origin {
    enum class Kind : std::uint8_t {
        None,
        Code,     // the instruction at `address` that makes a constant
        CodePair, // the same, completed by the one at `second` that fills in another 16 bits
        Data,     // `size` bytes at `address`
        Variable, // a variable that holds the game's base
    };
    Kind kind{Kind::None};
    std::uint8_t size{};
    std::uint32_t address{};
    std::uint32_t second{};

    explicit operator bool() const {
        return kind != Kind::None;
    }
    auto operator<=>(const Origin&) const = default;
};

// A game address used for something.
struct GameUse {
    enum class Kind : std::uint8_t {
        Read,
        Write,
        Call,
        Hook,         // passed on together with a function of the plugin
        Argument,     // passed to a function of the plugin that reads it
        SoftArgument, // in a register at a call to something unknown
        Indexed,      // start of something a changing index is added to
        Compare,      // the game's memory there is compared with `value`
    };
    std::int64_t offset{}; // from the start of the game's main program
    Kind kind{};
    std::uint32_t site{};
    bool has_value{}; // Write and Compare: with a known number
    std::int64_t value{};
    Origin origin{}; // of `value`

    auto operator<=>(const GameUse&) const = default;
};

// An instruction that turns the game address `from` into `from + step`.
struct GameStep {
    enum class Slot : std::uint8_t {
        Result,     // left in the instruction's result
        Access,     // only used as the address of its memory access
        Comparison, // `step` is compared with a distance from the game's start
    };
    std::uint32_t site{};
    Slot slot{};
    bool own{}; // `step` is part of the instruction itself
    std::int64_t from{};
    std::int64_t step{};
    Origin origin{}; // of `step`, unless it is `own`

    auto operator<=>(const GameStep&) const = default;
};

struct PluginFlow {
    bool finished{}; // false when it ran out of time
    std::set<GameUse> uses;
    std::set<GameStep> steps;
    std::set<std::uint32_t> loose;       // sites that add a number nobody could follow
    std::set<Origin> plain;              // numbers that are also used for something else
    std::set<std::int64_t> beyond_table; // cells after the part of a table known to be used
    std::size_t functions{};
};

// Follows the game's base address from the variables that hold it to every address made from it.
PluginFlow FollowGameAddresses(const PluginModule& plugin, const StartupState& startup,
                               std::chrono::milliseconds limit);

} // namespace ModTranslator
