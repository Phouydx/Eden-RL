// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <set>
#include <string>

#include "core/mod_translator/plugin_module.h"

namespace ModTranslator {

// What a plugin's own start-up code leaves in its variables. Found by running it in a sandbox next
// to a copy of the game, twice, with everything at different addresses.
struct StartupState {
    enum class Base : std::uint8_t {
        Game,  // the start of the game's main program
        Alias, // the start of a writable copy of it that the plugin asked for
    };
    struct Value {
        std::uint8_t size;
        bool pointer; // into the plugin itself
        std::uint32_t value;
    };

    std::map<std::uint32_t, Base> bases;   // variables that hold exactly the base
    std::map<std::uint32_t, Value> values; // other variables with the same content both times
    std::set<std::uint32_t> written;       // places in the game it wrote to
    std::set<std::uint32_t> called;        // places in the game it called
    std::array<std::string, 2> ends;       // why each run stopped, for logs
};

// `game` is the version the player has, read only. Its code is not run: calls into it return 0.
StartupState RunStartup(const PluginModule& plugin, const NsoImage& game,
                        const std::string& game_version);

} // namespace ModTranslator
