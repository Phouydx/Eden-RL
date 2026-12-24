// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>

#include <catch2/catch_test_macros.hpp>

#include "core/mod_translator/merge_builder.h"
#include "core/mod_translator/translator.h"

using namespace ModTranslator;
namespace fs = std::filesystem;

namespace {

using Bytes = std::vector<std::uint8_t>;

const std::string Old = "9b4e43650501a4d4489b4bbfdb740f26af3cf850";
const std::string New = "6f32c68dd3bc7d77aa714b80e92a096a737cda77";

void Word(CodePatch& patch, std::uint32_t address, std::uint32_t op) {
    for (unsigned i = 0; i < 4; ++i)
        patch.bytes[address + i] = static_cast<std::uint8_t>(op >> (8 * i));
}

std::uint32_t Word(const CodePatch& patch, std::uint32_t address) {
    std::uint32_t op = 0;
    for (unsigned i = 0; i < 4; ++i)
        op |= std::uint32_t{patch.bytes.at(address + i)} << (8 * i);
    return op;
}

AddressMap TestMap() {
    using Kind = AddressMap::Kind;
    return {Old,
            New,
            {{0x1000, 0x1800, 0x100, Kind::Code},
             {0x2000, 0x9000, 0x100, Kind::Code},
             {0x3000, 0x40000, 0x100, Kind::Code},
             {0x8000, 0x8100, 0x40, Kind::Data}}};
}

Bytes Raw(std::initializer_list<int> values) {
    Bytes out;
    for (const int value : values)
        out.push_back(static_cast<std::uint8_t>(value));
    return out;
}

Bytes Plugin(std::uint8_t seed) {
    Bytes data(0x120, seed);
    std::copy_n("NSO0", 4, data.begin());
    return data;
}

struct FakeContent {
    std::vector<std::pair<std::string, std::vector<std::pair<std::uint32_t, std::uint32_t>>>> patches;
    std::vector<Bytes> plugins;
};

struct FakeMod {
    std::string name;
    FakeContent content;
    bool enabled = true;
};

// Writes TKMM's library, its merge, and the folders of the original mods.
struct Setup {
    fs::path root;
    std::vector<FakeMod> mods; // highest priority first
    Translator translator;
    TkmmLibrary library;
    std::vector<SourceMod> sources;

    explicit Setup(std::vector<FakeMod> mods_) : mods{std::move(mods_)} {
        static std::atomic<int> counter;
        root = fs::temp_directory_path() /
               ("eden_rl_mod_translator_" + std::to_string(std::random_device{}()) + "_" +
                std::to_string(counter++));
        translator.target_build = New;
        translator.maps.push_back(TestMap());
        translator.version_name = [](const std::string& build) {
            return build == NormalizeBuildId(Old)   ? std::string{"1.2.1"}
                   : build == NormalizeBuildId(New) ? std::string{"1.2.0"}
                                                    : std::string{};
        };
        WriteLibrary();
        WriteMerge();
        Load();
    }

    ~Setup() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    static void Write(const fs::path& path, const Bytes& data) {
        fs::create_directories(path.parent_path());
        std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(data.data()),
                                                    static_cast<std::streamsize>(data.size()));
    }

    static Bytes Read(const fs::path& path) {
        std::ifstream file{path, std::ios::binary};
        return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    }

    static std::string Id(std::size_t index) {
        return std::string(24, '0') + "1" + std::string(1, static_cast<char>('0' + index));
    }

    void WriteLibrary() {
        Bytes out;
        const auto u32 = [&](std::uint32_t value) {
            for (int i = 0; i < 4; ++i)
                out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
        };
        const auto text = [&](const std::string& value) {
            u32(static_cast<std::uint32_t>(value.size()));
            out.insert(out.end(), value.begin(), value.end());
        };
        const auto id = [&](std::size_t index) {
            out.insert(out.end(), 15, 0);
            out.push_back(static_cast<std::uint8_t>(0x20 + index));
        };
        u32(0x4D4D4B54);
        u32(0x10100000);
        u32(static_cast<std::uint32_t>(mods.size()));
        for (std::size_t m = 0; m < mods.size(); ++m) {
            const auto& content = mods[m].content;
            id(m);
            text(mods[m].name);
            text("");
            out.push_back(0);
            u32(0x4C434B54);
            u32(200);
            u32(121);
            u32(0);
            u32(0);
            u32(static_cast<std::uint32_t>(content.patches.size()));
            for (const auto& [build, entries] : content.patches) {
                text(build);
                u32(static_cast<std::uint32_t>(entries.size()));
                for (const auto& [address, op] : entries) {
                    u32(address);
                    u32(op >> 24 | (op >> 8 & 0xFF00) | (op << 8 & 0xFF0000) | op << 24);
                }
            }
            u32(0);
            u32(static_cast<std::uint32_t>(content.plugins.size()));
            for (std::size_t p = 0; p < content.plugins.size(); ++p) {
                text("subsdk" + std::to_string(p + 1));
                Write(root / "tkmm/contents" / Id(m) / "exefs" / ("subsdk" + std::to_string(p + 1)),
                      content.plugins[p]);
            }
            for (int i = 0; i < 3; ++i)
                u32(0);
            text("1.0");
            text("author");
            for (int i = 0; i < 3; ++i)
                u32(0);
        }
        u32(1);
        id(9);
        text("Default");
        text("");
        out.push_back(0);
        u32(static_cast<std::uint32_t>(mods.size()));
        for (std::size_t m = 0; m < mods.size(); ++m) {
            u32(static_cast<std::uint32_t>(m));
            out.push_back(mods[m].enabled);
            out.push_back(0);
            u32(0);
        }
        u32(0xFFFFFFFF);
        u32(0xFFFFFFFF);
        u32(0);
        Write(root / "tkmm/state.db", out);
    }

    void WriteMerge() {
        fs::remove_all(root / "merged");
        CodePatch patch{New, {}};
        Word(patch, 0x5000, 0x52804008); // TKMM's own default patch
        std::vector<Bytes> plugins;
        for (const auto& mod : mods) {
            for (const auto& plugin : mod.content.plugins) {
                if (mod.enabled && std::ranges::find(plugins, plugin) == plugins.end())
                    plugins.push_back(plugin);
            }
        }
        for (auto mod = mods.rbegin(); mod != mods.rend(); ++mod) {
            for (const auto& [build, entries] : mod->content.patches) {
                if (mod->enabled && build == New) {
                    for (const auto& [address, op] : entries)
                        Word(patch, address, op);
                }
            }
        }
        for (std::size_t i = 0; i < plugins.size(); ++i)
            Write(root / "merged/exefs" / ("subsdk" + std::to_string(i + 1)), plugins[i]);
        Bytes ips = Raw({'I', 'P', 'S', '3', '2'});
        for (auto it = patch.bytes.begin(); it != patch.bytes.end(); std::advance(it, 4)) {
            const auto at = it->first + 0x100;
            for (int shift = 24; shift >= 0; shift -= 8)
                ips.push_back(static_cast<std::uint8_t>(at >> shift));
            ips.push_back(0);
            ips.push_back(4);
            for (unsigned i = 0; i < 4; ++i)
                ips.push_back(patch.bytes[it->first + i]);
        }
        for (const char c : {'E', 'E', 'O', 'F'})
            ips.push_back(static_cast<std::uint8_t>(c));
        Write(root / "merged/exefs" / (New + ".ips"), ips);
        Write(root / "merged/romfs/Data/file.bin", Bytes(1000, 7));
    }

    void Load() {
        std::string error;
        auto loaded = TkmmLibrary::Load(root / "tkmm/state.db", error);
        INFO(error);
        REQUIRE(loaded);
        library = std::move(*loaded);
    }

    MergeRequest Request() const {
        return {root / "merged",  root / "tkmm/contents", &library, 0, sources, &translator,
                root / "eden_rl", {}};
    }

    MergeResult Build() const {
        return BuildMerge(Request());
    }

    CodePatch Merged() const {
        const auto data = Read(root / "eden_rl/exefs/eden_rl_merged.pchtxt");
        const auto patch = ReadPchtxt({reinterpret_cast<const char*>(data.data()), data.size()});
        REQUIRE(patch);
        return *patch;
    }

    std::map<std::string, Bytes> Tree(const char* folder) const {
        std::map<std::string, Bytes> files;
        for (const auto& entry : fs::recursive_directory_iterator{root / folder}) {
            if (entry.is_regular_file())
                files[entry.path().lexically_relative(root).generic_string()] = Read(entry.path());
        }
        return files;
    }
};

} // Anonymous namespace

TEST_CASE("ModTranslator: IPS files", "[mod_translator]") {
    const auto ips = ReadIps(Raw({'P', 'A', 'T', 'C', 'H', 0, 1, 4, 0, 2, 0xAA, 0xBB, // normal
                                  0, 1, 8, 0, 0, 0, 3, 0xCC,                          // repeated
                                  0, 0, 0xFF, 0, 2, 1, 2,                             // header edge
                                  'E', 'O', 'F'}),
                             New);
    REQUIRE(ips);
    CHECK(ips->bytes == std::map<std::uint32_t, std::uint8_t>{
                            {0, 2}, {4, 0xAA}, {5, 0xBB}, {8, 0xCC}, {9, 0xCC}, {10, 0xCC}});
    CHECK(ReadIps(Raw({'I', 'P', 'S', '3', '2', 'E', 'E', 'O', 'F'}), New));
    CHECK_FALSE(ReadIps(Raw({'I', 'P', 'S', '3', '2'}), New));
    CHECK_FALSE(ReadIps(Raw({'I', 'P', 'S', '3', '2', 0, 0, 1, 0, 0, 9, 1}), New));
    CHECK_FALSE(ReadIps(Raw({}), New));
}

TEST_CASE("ModTranslator: IPSwitch text files", "[mod_translator]") {
    const auto patch = ReadPchtxt("@nsobid-9B4E43650501A4D4489B4BBFDB740F26AF3CF850000000\r\n"
                                  "@flag offset_shift 0x100\r\n\r\n"
                                  "// one\r\n@enabled\r\n00001000 1F2003D5 // nop\r\n"
                                  "00001010 \"a\\\"b\\n\"\r\n\r\n"
                                  "// off\r\n@disabled\r\n00002000 FFFFFFFF\r\n\r\n"
                                  "@little-endian\r\n@enabled\r\n00003000 D503201F\r\n@stop\r\n"
                                  "@enabled\r\n00004000 00000000\r\n");
    REQUIRE(patch);
    CHECK(patch->build_id == NormalizeBuildId(Old));
    CHECK(Word(*patch, 0x1000) == 0xD503201F);
    CHECK(Word(*patch, 0x3000) == 0xD503201F);
    CHECK(patch->bytes.at(0x1011) == '"');
    CHECK(patch->bytes.at(0x1013) == '\n');
    CHECK(patch->bytes.size() == 12);

    CHECK(ReadPchtxt("@nsobid-9b\n@enabled\n00001100 AABB\n")->bytes.contains(0x1000));
    CHECK_FALSE(ReadPchtxt("@enabled\n00001000 1F2003D5\n"));
    CHECK_FALSE(ReadPchtxt("@nsobid-9b\n@enabled\n0000100G 1F2003D5\n"));

    const auto again = ReadPchtxt(WritePchtxt(*patch, "copy"));
    REQUIRE(again);
    CHECK(again->bytes == patch->bytes);
    CHECK(again->build_id == patch->build_id);
}

TEST_CASE("ModTranslator: patches move to the other version", "[mod_translator]") {
    CodePatch patch{Old, {}};
    Word(patch, 0x1000, 0xD503201F);              // nop
    Word(patch, 0x1004, 0x94000000 | 0x3FF);      // bl 0x2000
    Word(patch, 0x2000, 0x14000000 | 0x3FFFC04);  // b 0x1010
    Word(patch, 0x1008, 0x34000000 | 2u << 5);    // cbz w0, 0x1010
    Word(patch, 0x8000, 0x12345678);              // data
    const auto result = TranslatePatch(patch, TestMap());
    REQUIRE(result.Ok());
    CHECK(result.patch.build_id == NormalizeBuildId(New));
    CHECK(result.patch.bytes.size() == patch.bytes.size());
    CHECK(Word(result.patch, 0x1800) == 0xD503201F);
    CHECK(Word(result.patch, 0x1804) == (0x94000000 | (0x9000 - 0x1804) / 4));
    CHECK(Word(result.patch, 0x9000) == (0x14000000 | (((0x1810 - 0x9000) / 4) & 0x3FFFFFF)));
    CHECK(Word(result.patch, 0x1808) == (0x34000000 | 2u << 5));
    CHECK(Word(result.patch, 0x8100) == 0x12345678);
}

TEST_CASE("ModTranslator: patches that can't move are refused", "[mod_translator]") {
    const auto refused = [](std::uint32_t address, std::uint32_t op) {
        CodePatch patch{Old, {}};
        Word(patch, address, op);
        return !TranslatePatch(patch, TestMap()).Ok();
    };
    CHECK(refused(0x5000, 0xD503201F));                      // unknown address
    CHECK(refused(0x10FE, 0xD503201F));                      // runs over the edge of a match
    CHECK(refused(0x1000, 0x94000000 | 0x1000));             // calls an unknown address
    CHECK(refused(0x1000, 0x90000000));                      // adrp
    CHECK(refused(0x1000, 0x10000000));                      // adr
    CHECK(refused(0x1000, 0x36000000 | 0x800 << 5));         // tbz to 0x3000, now too far
    CHECK_FALSE(refused(0x1000, 0x34000000 | 0x800u << 5));  // cbz reaches it

    CodePatch half{Old, {{0x1000, 1}, {0x1001, 2}}};
    CHECK_FALSE(TranslatePatch(half, TestMap()).Ok());
    CodePatch other{New, {}};
    CHECK_FALSE(TranslatePatch(other, TestMap()).Ok());
}

TEST_CASE("ModTranslator: address map files", "[mod_translator]") {
    Setup setup{{}};
    const auto path = setup.root / "map.txt";
    REQUIRE(TestMap().Save(path));
    const auto map = AddressMap::Load(path);
    REQUIRE(map);
    CHECK(map->SourceBuild() == NormalizeBuildId(Old));
    REQUIRE(map->Find(0x20FC, 4));
    CHECK(map->Find(0x20FC, 4)->target == 0x9000);
    CHECK(map->Find(0x20FD, 4) == nullptr);
    CHECK(map->Find(0xFFF, 1) == nullptr);

    for (const std::string body :
         {"c 1000 2000 100\nc 10ff 9000 4\n", "x 1 2 3\n", "c 1000 2000\n", "c 1000 2000 0\n",
          "c ffffffff 0 2\n"}) {
        const auto text = "eden-rl-address-map 1\naa bb\n" + body;
        Setup::Write(path, {text.begin(), text.end()});
        CHECK_FALSE(AddressMap::Load(path));
    }
}

TEST_CASE("ModTranslator: translated patches keep the load order", "[mod_translator]") {
    // Both change old address 0x1000, which is 0x1800 in the new version.
    for (const bool old_mod_wins : {true, false}) {
        FakeMod old_mod{"Old", {{{Old, {{0x1000, 0x11111111}, {0x1004, 0x11111112}}}}, {}}};
        FakeMod new_mod{"New", {{{New, {{0x1800, 0x22222222}}}}, {}}};
        Setup setup{old_mod_wins ? std::vector{old_mod, new_mod} : std::vector{new_mod, old_mod}};
        const auto before = setup.Tree("merged");
        const auto library_before = setup.Tree("tkmm");
        const auto result = setup.Build();
        INFO(result.error);
        REQUIRE(result.ok);
        const auto patch = setup.Merged();
        CHECK(Word(patch, 0x1800) == (old_mod_wins ? 0x11111111 : 0x22222222));
        CHECK(Word(patch, 0x1804) == 0x11111112);
        CHECK(Word(patch, 0x5000) == 0x52804008);
        CHECK(patch.bytes.size() == 12);
        CHECK(result.notes.size() == 1); // both change the same code
        REQUIRE(result.mods.size() == 2);
        CHECK(result.mods[old_mod_wins ? 0 : 1].verdict == Verdict::Translatable);
        CHECK(result.mods[old_mod_wins ? 1 : 0].verdict == Verdict::Compatible);
        CHECK(setup.Tree("merged") == before);
        CHECK(setup.Tree("tkmm") == library_before);
        CHECK(IsMergeCurrent(setup.root / "eden_rl", setup.root / "merged", New));
        CHECK_FALSE(IsMergeCurrent(setup.root / "eden_rl", setup.root / "merged", Old));
    }
}

TEST_CASE("ModTranslator: a mod with its own build for this version is not converted",
          "[mod_translator]") {
    Setup setup{{{"Both", {{{Old, {{0x1000, 0x11111111}}}, {New, {{0x1900, 0x22222222}}}}, {}}}}};
    REQUIRE(setup.Build().ok);
    CHECK(Word(setup.Merged(), 0x1900) == 0x22222222);
    CHECK_FALSE(setup.Merged().bytes.contains(0x1800));
}

TEST_CASE("ModTranslator: a mod that can't be converted loses all of its code",
          "[mod_translator]") {
    Setup setup{{{"Bad", {{{Old, {{0x1000, 0x11111111}, {0x7000, 1}}}}, {Plugin(1), Plugin(3)}}},
                 {"Good", {{{Old, {{0x2000, 0x33333333}}}}, {Plugin(2), Plugin(3)}}}}};
    const auto result = setup.Build();
    REQUIRE(result.ok);
    CHECK(result.mods[0].verdict == Verdict::Blocked);
    CHECK_FALSE(setup.Merged().bytes.contains(0x1800));
    CHECK(Word(setup.Merged(), 0x9000) == 0x33333333);
    const auto files = setup.Tree("eden_rl");
    CHECK_FALSE(files.contains("eden_rl/exefs/subsdk1"));
    CHECK(files.at("eden_rl/exefs/subsdk2") == Plugin(3)); // the good mod uses it too
    CHECK(files.at("eden_rl/exefs/subsdk3") == Plugin(2));
}

TEST_CASE("ModTranslator: converted plugins keep their place", "[mod_translator]") {
    Setup setup{{{"A", {{}, {Plugin(1)}}}, {"B", {{}, {Plugin(2)}}}, {"C", {{}, {Plugin(3)}}}}};
    setup.translator.plugin = [](const Bytes& data) -> PluginResult {
        if (data == Plugin(2))
            return {Verdict::Translatable, "converted", Plugin(9)};
        if (data == Plugin(3))
            return {Verdict::Blocked, "no match", {}};
        return {Verdict::Compatible, {}, {}};
    };
    const auto result = setup.Build();
    REQUIRE(result.ok);
    const auto files = setup.Tree("eden_rl");
    CHECK(files.at("eden_rl/exefs/subsdk1") == Plugin(1));
    CHECK(files.at("eden_rl/exefs/subsdk2") == Plugin(9));
    CHECK_FALSE(files.contains("eden_rl/exefs/subsdk3"));
    CHECK(result.mods[0].verdict == Verdict::Compatible);
    CHECK(result.mods[1].verdict == Verdict::Translatable);
    CHECK(result.mods[2].verdict == Verdict::Blocked);
}

TEST_CASE("ModTranslator: patches TKMM dropped come from the original mod", "[mod_translator]") {
    // TKMM keeps the first change only, because the second is 8 bytes long.
    Setup setup{{{"Long", {{{Old, {{0x1000, 0x11111111}}}}, {}}}, {"Classic", {}}}};
    const Bytes long_ips = Raw({'I', 'P', 'S', '3', '2', 0, 0, 0x11, 0, 0, 4, 0x11, 0x11, 0x11,
                                0x11, 0, 0, 0x11, 8, 0, 8, 1, 1, 1, 1, 2, 2, 2, 2, 'E', 'E', 'O',
                                'F'});
    Setup::Write(setup.root / "mods/Long/exefs" / (Old + ".ips"), long_ips);
    // TKMM ignores old-style .ips files.
    Setup::Write(setup.root / "mods/Classic/exefs" / (Old + ".ips"),
                 Raw({'P', 'A', 'T', 'C', 'H', 0, 0x21, 0, 0, 4, 3, 3, 3, 3, 'E', 'O', 'F'}));
    setup.sources = ScanMods(setup.root / "mods");
    REQUIRE(setup.Build().ok);
    CHECK(Word(setup.Merged(), 0x1800) == 0x11111111);
    CHECK(Word(setup.Merged(), 0x1808) == 0x01010101);
    CHECK(Word(setup.Merged(), 0x180C) == 0x02020202);
    CHECK(Word(setup.Merged(), 0x9000) == 0x03030303);
}

TEST_CASE("ModTranslator: an outdated TKMM merge is refused", "[mod_translator]") {
    const std::vector<FakeMod> mods{{"A", {{{New, {{0x1000, 1}}}}, {Plugin(1)}}},
                                    {"B", {{{New, {{0x1000, 2}}}}, {Plugin(2)}}}};
    const auto refused = [&](std::vector<FakeMod> now) {
        Setup setup{mods};
        REQUIRE(setup.Build().ok);
        const auto good = setup.Tree("eden_rl");
        setup.mods = std::move(now);
        setup.WriteLibrary();
        setup.Load();
        return !setup.Build().ok && setup.Tree("eden_rl") == good;
    };
    CHECK(refused({mods[1], mods[0]})); // order changed
    auto off = mods;
    off[0].enabled = false;
    CHECK(refused(off));
    auto added = mods;
    added.push_back({"C", {{}, {Plugin(3)}}});
    CHECK(refused(added));
    CHECK_FALSE(refused(mods));
}

TEST_CASE("ModTranslator: a failed merge keeps the last one", "[mod_translator]") {
    Setup setup{{{"A", {{{Old, {{0x1000, 1}}}}, {Plugin(1)}}}}};
    REQUIRE(setup.Build().ok);
    const auto good = setup.Tree("eden_rl");
    const auto tkmm = setup.Tree("merged");

    auto request = setup.Request();
    request.progress = [](std::size_t done, std::size_t) { return done < 1; };
    CHECK(BuildMerge(request).error == "Cancelled");

    // TKMM merges again while the files are being copied.
    request.progress = [&](std::size_t done, std::size_t) {
        if (done == 1)
            Setup::Write(setup.root / "merged/romfs/late.bin", Bytes(3));
        return true;
    };
    CHECK_FALSE(BuildMerge(request).ok);
    fs::remove(setup.root / "merged/romfs/late.bin");

    CHECK(setup.Tree("eden_rl") == good);
    CHECK(setup.Tree("merged") == tkmm);
    CHECK_FALSE(fs::exists(setup.root / "eden_rl.new"));

    Setup::Write(setup.root / "merged/romfs/Data/file.bin", Bytes(1000, 8));
    CHECK_FALSE(IsMergeCurrent(setup.root / "eden_rl", setup.root / "merged", New));
}

TEST_CASE("ModTranslator: TKMM's folders and other people's files are safe", "[mod_translator]") {
    Setup setup{{{"A", {{}, {Plugin(1)}}}}};
    const auto merged = setup.Tree("merged");
    const auto library = setup.Tree("tkmm");
    Setup::Write(setup.root / "photos/me.jpg", Bytes(5));
    for (const char* output : {"merged", "merged/new", "tkmm", "tkmm/contents/x", ".", "photos",
                               "merged/../merged", "tkmm/contents/"}) {
        auto request = setup.Request();
        request.output = setup.root / output;
        INFO(output);
        CHECK_FALSE(BuildMerge(request).ok);
    }
    CHECK(setup.Tree("merged") == merged);
    CHECK(setup.Tree("tkmm") == library);
    CHECK(fs::exists(setup.root / "photos/me.jpg"));
}

TEST_CASE("ModTranslator: damaged TKMM libraries are refused", "[mod_translator]") {
    Setup setup{{{"A", {{{Old, {{0x1000, 1}}}}, {Plugin(1)}}}, {"B", {{}, {Plugin(2)}}}}};
    const auto good = Setup::Read(setup.root / "tkmm/state.db");
    const auto path = setup.root / "broken.db";
    std::string error;
    for (std::size_t size = 0; size < good.size(); ++size) {
        Setup::Write(path, {good.begin(), good.begin() + static_cast<std::ptrdiff_t>(size)});
        REQUIRE_FALSE(TkmmLibrary::Load(path, error));
    }
    std::mt19937 random{1};
    for (int i = 0; i < 5000; ++i) { // must not crash or hang; some changes are harmless
        auto data = good;
        for (int k = 0; k < 3; ++k)
            data[random() % data.size()] = static_cast<std::uint8_t>(random());
        Setup::Write(path, data);
        if (auto library = TkmmLibrary::Load(path, error); library && library->current_profile)
            library->MergeOrder(*library->current_profile);
    }
}

TEST_CASE("ModTranslator: mod folders are read as added", "[mod_translator]") {
    Setup setup{{}};
    const auto mod = setup.root / "mods/My Mod";
    Setup::Write(mod / "1.2.1/ExeFS/subsdk9", Plugin(1));
    Setup::Write(mod / "1.2.1/exefs/broken.ips", Raw({1, 2, 3}));
    Setup::Write(mod / "romfs/a.bin", Bytes(1));
    Setup::Write(mod / "cheats/9B4E43650501A4D4.txt", Bytes(1));
    Setup::Write(mod / "exefs/main", Plugin(2));
    const auto mods = ScanMods(setup.root / "mods");
    REQUIRE(mods.size() == 1);
    CHECK(mods[0].plugins.size() == 1);
    CHECK(mods[0].unreadable == std::vector<std::string>{"broken.ips"});
    CHECK(mods[0].has_data_files);
    const auto report = CheckMod(mods[0], setup.translator);
    CHECK(report.verdict == Verdict::Blocked);
    CHECK(report.reasons.size() == 4);
    CHECK(ScanMods(setup.root / "nothing").empty());
}

TEST_CASE("ModTranslator: a blocked plugin also removes the mod's ready patches",
          "[mod_translator]") {
    // The plugin is blocked, and its mod has a patch for this very version.
    Setup setup{{{"Bad", {{{New, {{0x1900, 0x22222222}}}}, {Plugin(1)}}},
                 {"Good", {{{New, {{0x1900, 0x33333333}}}}, {Plugin(2)}}}}};
    setup.translator.plugin = [](const Bytes& data) -> PluginResult {
        return data == Plugin(1) ? PluginResult{Verdict::Blocked, "no match", {}}
                                 : PluginResult{Verdict::Compatible, {}, {}};
    };
    const auto result = setup.Build();
    REQUIRE(result.ok);
    CHECK(Word(setup.Merged(), 0x1900) == 0x33333333);
    CHECK(Word(setup.Merged(), 0x5000) == 0x52804008);
    CHECK_FALSE(setup.Tree("eden_rl").contains("eden_rl/exefs/subsdk1"));
}

TEST_CASE("ModTranslator: outdated merges are seen by plugins or patches alone",
          "[mod_translator]") {
    const auto refused = [](std::vector<FakeMod> before, std::vector<FakeMod> now) {
        Setup setup{std::move(before)};
        setup.mods = std::move(now);
        setup.WriteLibrary();
        setup.Load();
        return !setup.Build().ok;
    };
    const FakeMod a{"A", {{}, {Plugin(1)}}};
    const FakeMod b{"B", {{}, {Plugin(2)}}};
    auto a_off = a;
    a_off.enabled = false;
    CHECK(refused({a, b}, {b, a}));
    CHECK(refused({a, b}, {a_off, b}));
    CHECK(refused({b}, {a, b}));
    const FakeMod c{"C", {{{New, {{0x1000, 1}}}}, {}}};
    const FakeMod d{"D", {{{New, {{0x1000, 2}}}}, {}}};
    CHECK(refused({c, d}, {d, c}));
    CHECK_FALSE(refused({c, d}, {c, d}));
}

TEST_CASE("ModTranslator: a shared plugin does not mix up two mods", "[mod_translator]") {
    // "Other" was added to Eden-RL, "Active" was not. Both ship the same plugin.
    FakeMod other{"Other", {{{New, {{0x1900, 7}}}}, {Plugin(1)}}};
    other.enabled = false;
    Setup setup{{{"Active", {{}, {Plugin(1)}}}, other}};
    Setup::Write(setup.root / "mods/Other/exefs/subsdk1", Plugin(1));
    const std::string text = "@nsobid-" + New + "\n@flag offset_shift 0x100\n@enabled\n"
                             "00001900 07000000\n";
    Setup::Write(setup.root / "mods/Other/exefs/a.pchtxt", {text.begin(), text.end()});
    setup.sources = ScanMods(setup.root / "mods");
    REQUIRE(setup.sources.at(0).patches.size() == 1);
    REQUIRE(setup.Build().ok);
    CHECK_FALSE(setup.Merged().bytes.contains(0x1900));
}

TEST_CASE("ModTranslator: checking mods writes nothing", "[mod_translator]") {
    Setup setup{{{"A", {{{Old, {{0x1000, 1}}}}, {Plugin(1)}}}}};
    auto request = setup.Request();
    request.check_only = true;
    const auto checked = BuildMerge(request);
    REQUIRE(checked.ok);
    CHECK(checked.mods.at(0).verdict == Verdict::NeedsCheck);
    CHECK_FALSE(fs::exists(setup.root / "eden_rl"));
    CHECK_FALSE(fs::exists(setup.root / "eden_rl.new"));

    REQUIRE(setup.Build().ok);
    const auto good = setup.Tree("eden_rl");
    CHECK(BuildMerge(request).ok);
    CHECK(setup.Tree("eden_rl") == good);
}

TEST_CASE("ModTranslator: the game finds the merge that fits it", "[mod_translator]") {
    Setup setup{{{"A", {{{Old, {{0x1000, 1}}}}, {}}}}};
    const auto game = setup.root / "game";
    CHECK(FindMerge(game, New).state == MergeState::None);
    auto request = setup.Request();
    request.output = game / "TKMM";
    REQUIRE(BuildMerge(request).ok);

    auto found = FindMerge(game, New + std::string(24, '0'));
    CHECK(found.state == MergeState::Ready);
    CHECK(found.folder == game / "TKMM");
    CHECK(fs::equivalent(found.tkmm_merge, setup.root / "merged"));
    CHECK(FindMerge(game, Old).state == MergeState::Outdated);

    REQUIRE(SetMergeEnabled(game, false));
    CHECK(FindMerge(game, New).state == MergeState::Off);
    REQUIRE(SetMergeEnabled(game, true));
    REQUIRE(SetMergeEnabled(game, true));
    CHECK(FindMerge(game, New).state == MergeState::Ready);

    Setup::Write(setup.root / "merged/romfs/new.bin", Bytes(3));
    CHECK(FindMerge(game, New).state == MergeState::Outdated);
    fs::remove(setup.root / "merged/romfs/new.bin");

    // What an interrupted merge leaves behind is not used.
    fs::rename(game / "TKMM", game / "TKMM.new");
    CHECK(FindMerge(game, New).state == MergeState::None);
    fs::rename(game / "TKMM.new", game / "TKMM");
    fs::remove_all(setup.root / "merged");
    CHECK(FindMerge(game, New).state == MergeState::Outdated);
}

TEST_CASE("ModTranslator: only merges in folders Eden loads are replaced", "[mod_translator]") {
    Setup setup{{}};
    const auto sd = setup.root / "sd";
    const auto load = setup.root / "load";
    const std::string title = "0100F2C0115B6000";
    CHECK_FALSE(FindSlot(setup.root / "merged", sd, load, title));
    fs::create_directories(sd / "atmosphere/contents" / title);
    fs::create_directories(load / title / "TKMM");
    fs::create_directories(load / "0100000000010000/TKMM");
    CHECK(FindSlot(sd / "atmosphere/contents" / title, sd, load, title) == "");
    CHECK(FindSlot(load / title / "TKMM", sd, load, title) == "TKMM");
    CHECK(FindSlot(load / title / "." / "TKMM" / "", sd, load, title) == "TKMM");
    CHECK_FALSE(FindSlot(load / "0100000000010000/TKMM", sd, load, title));
    CHECK_FALSE(FindSlot(load / title, sd, load, title));
    CHECK_FALSE(FindSlot(setup.root / "merged", sd, load, title));
}

TEST_CASE("ModTranslator: address maps are picked by game version", "[mod_translator]") {
    Setup setup{{}};
    const auto maps = setup.root / "maps";
    CHECK(MakeTranslator(maps, New).maps.empty());
    fs::create_directories(maps);
    REQUIRE(TestMap().Save(maps / "a.map"));
    REQUIRE(AddressMap(New, Old, {}).Save(maps / "b.map"));
    Setup::Write(maps / "broken.map", Bytes(50, 'x'));
    const auto translator = MakeTranslator(maps, New + std::string(24, '0'));
    CHECK(translator.maps.size() == 1);
    CHECK(translator.MapFrom(Old) != nullptr);
    CHECK(translator.version_name(Old) == "1.2.1");
    CHECK(translator.version_name("1234").empty());
    CHECK(MakeTranslator(maps, "1234").maps.empty());
}
