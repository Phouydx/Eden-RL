// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <bit>
#include <fstream>
#include <iterator>
#include <stdexcept>

#include "frontend_common/mod_translator/tkmm_library.h"

namespace ModTranslator {
namespace {

constexpr std::uint32_t StateMagic = 0x4D4D4B54;     // "TKMM"
constexpr std::uint32_t StateVersion = 0x10100000;   // 1.1.0
constexpr std::uint32_t ChangelogMagic = 0x4C434B54; // "TKCL"
// TKMM adds its bundled optimizer mod itself instead of through the profile.
constexpr const char* OptimizerId = "00000000000000000000000001";

class Reader {
public:
    explicit Reader(std::vector<std::uint8_t> data_) : data{std::move(data_)} {}

    std::uint8_t U8() {
        return *Take(1);
    }

    std::uint32_t U32() {
        const auto* p = Take(4);
        return std::uint32_t{p[0]} | std::uint32_t{p[1]} << 8 | std::uint32_t{p[2]} << 16 |
               std::uint32_t{p[3]} << 24;
    }

    std::int32_t S32() {
        return static_cast<std::int32_t>(U32());
    }

    bool Bool() {
        return U8() != 0;
    }

    // Every counted item takes at least min_size bytes, so a damaged count fails here instead of
    // asking for a huge allocation.
    std::size_t Count(std::size_t min_size = 1) {
        const std::int32_t count = S32();
        if (count < 0 || static_cast<std::size_t>(count) > (data.size() - pos) / min_size)
            throw std::runtime_error("impossible item count");
        return static_cast<std::size_t>(count);
    }

    std::size_t Index(std::size_t limit) {
        const std::int32_t index = S32();
        if (index < 0 || static_cast<std::size_t>(index) >= limit)
            throw std::runtime_error("index out of range");
        return static_cast<std::size_t>(index);
    }

    std::string String() {
        const std::int32_t length = S32();
        if (length == -1)
            return {};
        if (length < 0)
            throw std::runtime_error("impossible text length");
        const auto* p = Take(static_cast<std::size_t>(length));
        return {reinterpret_cast<const char*>(p), static_cast<std::size_t>(length)};
    }

    std::string Ulid() {
        constexpr std::string_view digits = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
        const auto* p = Take(16);
        // 128 bits as 26 base-32 digits, padded with two zero bits at the top.
        std::string out;
        for (int digit = 0; digit < 26; ++digit) {
            unsigned value = 0;
            for (int bit = 0; bit < 5; ++bit) {
                const int index = digit * 5 + bit - 2;
                value = value << 1 | (index < 0 ? 0u : (p[index / 8] >> (7 - index % 8)) & 1u);
            }
            out += digits[value];
        }
        return out;
    }

    void Thumbnail() {
        if (Bool())
            String();
    }

    bool AtEnd() const {
        return pos == data.size();
    }

private:
    const std::uint8_t* Take(std::size_t size) {
        if (size > data.size() - pos)
            throw std::runtime_error("file ends early");
        const auto* p = data.data() + pos;
        pos += size;
        return p;
    }

    std::vector<std::uint8_t> data;
    std::size_t pos{};
};

void SkipStrings(Reader& in) {
    for (auto count = in.Count(4); count > 0; --count)
        in.String();
}

TkmmContent ReadChangelog(Reader& in, std::string folder) {
    TkmmContent content;
    content.folder = std::move(folder);
    if (in.U32() != ChangelogMagic)
        throw std::runtime_error("bad mod record");
    in.U32(); // builder version
    in.U32(); // game version
    for (auto files = in.Count(21); files > 0; --files) {
        in.String();
        in.U32(); // type
        in.U32(); // attributes
        in.U32(); // dictionary
        for (auto versions = in.U8(); versions > 0; --versions)
            in.U32();
        SkipStrings(in);
    }
    SkipStrings(in); // mals
    for (auto patches = in.Count(8); patches > 0; --patches) {
        CodePatch patch;
        patch.build_id = NormalizeBuildId(in.String());
        for (auto entries = in.Count(8); entries > 0; --entries) {
            const std::uint32_t address = in.U32();
            // Kept as a big-endian number, i.e. the first byte in memory is the highest one.
            const std::uint32_t value = in.U32();
            for (unsigned i = 0; i < 4; ++i)
                patch.bytes[address + i] = static_cast<std::uint8_t>(value >> (24 - 8 * i));
        }
        content.patches.push_back(std::move(patch));
    }
    for (auto cheats = in.Count(8); cheats > 0; --cheats) {
        content.cheat_builds.push_back(NormalizeBuildId(in.String()));
        for (auto entries = in.Count(8); entries > 0; --entries) {
            in.String();
            for (auto lines = in.Count(4); lines > 0; --lines) {
                for (auto values = in.Count(4); values > 0; --values)
                    in.U32();
            }
        }
    }
    for (auto count = in.Count(4); count > 0; --count)
        content.plugins.push_back(in.String());
    SkipStrings(in); // other exefs files
    SkipStrings(in);
    SkipStrings(in);
    return content;
}

void SkipDependencies(Reader& in) {
    for (auto count = in.Count(20); count > 0; --count) {
        in.String();
        in.Ulid();
    }
}

TkmmOptionGroup ReadGroup(Reader& in, const std::string& mod_folder) {
    TkmmOptionGroup group;
    group.name = in.String();
    in.String();
    in.Thumbnail();
    const auto type = in.U32();
    group.required = type == 1 || type == 3; // MultiRequired, SingleRequired
    in.String();
    in.S32(); // group priority, unused when merging
    for (auto count = in.Count(16); count > 0; --count) {
        TkmmOption option;
        const std::string id = in.Ulid();
        option.name = in.String();
        in.String();
        in.Thumbnail();
        option.content = ReadChangelog(in, mod_folder + "/" + id);
        option.priority = in.S32();
        group.options.push_back(std::move(option));
    }
    for (auto count = in.Count(4); count > 0; --count)
        in.Index(group.options.size()); // defaults
    SkipDependencies(in);
    return group;
}

TkmmMod ReadMod(Reader& in) {
    TkmmMod mod;
    mod.id = in.Ulid();
    mod.name = in.String();
    in.String();
    in.Thumbnail();
    mod.content = ReadChangelog(in, mod.id);
    mod.version = in.String();
    in.String(); // author
    for (auto count = in.Count(8); count > 0; --count) {
        in.String();
        in.String();
    }
    for (auto count = in.Count(8); count > 0; --count)
        mod.groups.push_back(ReadGroup(in, mod.id));
    SkipDependencies(in);
    return mod;
}

TkmmProfile ReadProfile(Reader& in, const std::vector<TkmmMod>& mods) {
    TkmmProfile profile;
    in.Ulid();
    profile.name = in.String();
    in.String();
    in.Thumbnail();
    for (auto count = in.Count(10); count > 0; --count) {
        TkmmProfileMod entry;
        entry.mod = in.Index(mods.size());
        entry.enabled = in.Bool();
        in.Bool();
        const auto& groups = mods[entry.mod].groups;
        for (auto selections = in.Count(8); selections > 0; --selections) {
            const auto group = in.Index(groups.size());
            std::vector<std::size_t> options;
            for (auto chosen = in.Count(4); chosen > 0; --chosen)
                options.push_back(in.Index(groups[group].options.size()));
            entry.selected.emplace_back(group, std::move(options));
        }
        // TKMM falls back to the first option of a required group with nothing selected.
        for (std::size_t group = 0; group < groups.size(); ++group) {
            const bool chosen = std::ranges::any_of(
                entry.selected, [&](const auto& s) { return s.first == group; });
            if (!chosen && groups[group].required && !groups[group].options.empty())
                entry.selected.emplace_back(group, std::vector<std::size_t>{0});
        }
        profile.mods.push_back(std::move(entry));
    }
    in.S32(); // selected row
    return profile;
}

} // Anonymous namespace

std::optional<TkmmLibrary> TkmmLibrary::Load(const std::filesystem::path& state_db,
                                             std::string& error) {
    std::ifstream file{state_db, std::ios::binary};
    if (!file) {
        error = "TKMM's library file could not be opened";
        return std::nullopt;
    }
    Reader in{{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}}};
    try {
        if (in.U32() != StateMagic)
            throw std::runtime_error("not a TKMM library");
        if (in.U32() != StateVersion)
            throw std::runtime_error("unsupported TKMM library version");
        TkmmLibrary library;
        for (auto count = in.Count(16); count > 0; --count)
            library.mods.push_back(ReadMod(in));
        for (auto count = in.Count(16); count > 0; --count)
            library.profiles.push_back(ReadProfile(in, library.mods));
        in.S32(); // selected mod
        const auto current = in.S32();
        if (current >= 0 && static_cast<std::size_t>(current) < library.profiles.size())
            library.current_profile = static_cast<std::size_t>(current);
        else if (!library.profiles.empty())
            library.current_profile = 0;
        if (!in.AtEnd())
            throw std::runtime_error("unexpected data at the end");
        return library;
    } catch (const std::exception& e) {
        error = std::string{"TKMM's library file could not be read: "} + e.what();
        return std::nullopt;
    }
}

std::vector<TkmmMergeStep> TkmmLibrary::MergeOrder(std::size_t profile) const {
    std::vector<TkmmMergeStep> steps;
    for (const auto& entry : profiles.at(profile).mods) {
        const auto& mod = mods[entry.mod];
        if (!entry.enabled || mod.id == OptimizerId)
            continue;
        std::vector<const TkmmOption*> options;
        for (const auto& [group, chosen] : entry.selected) {
            for (const auto option : chosen)
                options.push_back(&mod.groups[group].options[option]);
        }
        std::ranges::stable_sort(options, std::ranges::greater{}, &TkmmOption::priority);
        for (const auto* option : options)
            steps.push_back({entry.mod, &option->content});
        steps.push_back({entry.mod, &mod.content});
    }
    std::ranges::reverse(steps);
    return steps;
}

} // namespace ModTranslator
