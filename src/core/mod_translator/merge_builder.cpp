// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <system_error>

#include "core/mod_translator/merge_builder.h"

namespace ModTranslator {
namespace fs = std::filesystem;
namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr const char* ManifestName = "eden_rl_merge.txt";
constexpr const char* ManifestHeader = "eden-rl-merge 1";
constexpr const char* UnfinishedText = "unfinished merge\n";
constexpr const char* OffName = "off.txt";
constexpr const char* PatchName = "eden_rl_merged.pchtxt";
constexpr std::size_t MaxPlugins = 9; // TKMM's own limit

struct Failure {
    std::string text;
};

std::string Utf8(const fs::path& path) {
    const auto text = path.generic_u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

fs::path FromUtf8(const std::string& text) {
    return fs::path{std::u8string{text.begin(), text.end()}};
}

std::string Lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

std::optional<Bytes> ReadFile(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    if (!file)
        return std::nullopt;
    Bytes data{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    return file.bad() ? std::nullopt : std::optional{std::move(data)};
}

void WriteFile(const fs::path& path, const void* data, std::size_t size) {
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    file.close();
    if (!file)
        throw Failure{"Could not write " + Utf8(path.filename())};
}

std::vector<fs::path> ListFiles(const fs::path& root) {
    std::vector<fs::path> files;
    for (const auto& entry : fs::recursive_directory_iterator{root}) {
        if (entry.is_regular_file())
            files.push_back(entry.path().lexically_relative(root));
    }
    std::ranges::sort(files);
    return files;
}

// Names, sizes and times of every file, plus the contents of the code files.
std::string Fingerprint(const fs::path& root, const std::vector<fs::path>& files) {
    std::uint64_t hash = 0xCBF29CE484222325ull;
    const auto add = [&](const void* data, std::size_t size) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        for (std::size_t i = 0; i < size; ++i)
            hash = (hash ^ bytes[i]) * 0x100000001B3ull;
    };
    for (const auto& file : files) {
        const auto name = Utf8(file);
        const std::uint64_t size = fs::file_size(root / file);
        const std::int64_t time = fs::last_write_time(root / file).time_since_epoch().count();
        add(name.c_str(), name.size() + 1);
        add(&size, sizeof(size));
        add(&time, sizeof(time));
        if (Lower(name).starts_with("exefs/")) {
            const auto data = ReadFile(root / file);
            if (!data)
                throw Failure{"Could not read " + name};
            add(data->data(), data->size());
        }
    }
    return std::to_string(hash) + "-" + std::to_string(files.size());
}

bool Contains(const fs::path& outer, const fs::path& inner) {
    const auto rel = inner.lexically_relative(outer);
    return !rel.empty() && *rel.begin() != "..";
}

void CheckFolders(const MergeRequest& request) {
    if (!fs::is_directory(request.tkmm_merge / "exefs") &&
        !fs::is_directory(request.tkmm_merge / "romfs") &&
        !fs::is_directory(request.tkmm_merge / "romfslite") &&
        !fs::is_directory(request.tkmm_merge / "RomfsLiteEX"))
        throw Failure{"TKMM's merged folder is empty. Merge in TKMM first"};
    const auto output = fs::weakly_canonical(request.output);
    for (const auto& input : {request.tkmm_merge, request.tkmm_contents}) {
        if (input.empty())
            continue;
        const auto folder = fs::weakly_canonical(input);
        if (Contains(folder, output) || Contains(output, folder))
            throw Failure{"The new merge needs a folder separate from TKMM's"};
    }
    // Only replace a folder that this feature made.
    if (fs::exists(output) && !fs::is_empty(output) && !fs::exists(output / ManifestName))
        throw Failure{"The output folder holds other files"};
}

// Removes a folder left by an earlier merge, but never one that holds something else.
void RemoveOwn(const fs::path& folder) {
    if (!fs::exists(fs::symlink_status(folder)))
        return;
    if (!fs::is_directory(folder) || (!fs::is_empty(folder) && !fs::exists(folder / ManifestName)))
        throw Failure{Utf8(folder) + " is in the way. Move or rename it, then try again"};
    fs::remove_all(folder);
}

// One mod of the active profile, with every part of it that takes part in the merge.
struct ActiveMod {
    std::size_t index{};
    const SourceMod* source{};
    bool source_certain{}; // no other mod or source fits as well
    ModReport report;
    std::vector<Bytes> plugins;
};

struct PluginSlot {
    std::string file;
    Bytes data;
    PluginResult result;
    std::vector<ActiveMod*> owners;
};

// All code TKMM stores for one mod, whatever options are switched on.
struct LibraryCode {
    std::string name;
    std::vector<Bytes> plugins;
    std::vector<const CodePatch*> patches;
};

std::size_t MatchScore(const SourceMod& source, const LibraryCode& code) {
    std::size_t score = Lower(source.name) == Lower(code.name) ? 1 : 0;
    for (const auto& plugin : source.plugins)
        score += std::ranges::find(code.plugins, plugin.data) != code.plugins.end() ? 2 : 0;
    for (const auto& patch : source.patches) {
        const bool same = std::ranges::any_of(code.patches, [&](const CodePatch* other) {
            return !patch.bytes.empty() && patch.build_id == other->build_id &&
                   patch.bytes == other->bytes;
        });
        score += same ? 2 : 0;
    }
    return score;
}

// TKMM keeps only 4-byte .ips changes and garbles what follows a longer one, so prefer the
// original file when it can be identified.
const CodePatch& Original(const CodePatch& patch, const SourceMod* source, bool certain) {
    if (source == nullptr)
        return patch;
    const CodePatch* best = nullptr;
    std::size_t best_shared = 0;
    std::size_t candidates = 0;
    for (const auto& other : source->patches) {
        if (other.build_id != patch.build_id)
            continue;
        ++candidates;
        std::size_t shared = 0;
        for (const auto& [address, value] : patch.bytes) {
            const auto it = other.bytes.find(address);
            shared += it != other.bytes.end() && it->second == value ? 1 : 0;
        }
        if (best == nullptr || shared > best_shared ||
            (shared == best_shared && other.bytes == patch.bytes)) {
            best = &other;
            best_shared = shared;
        }
    }
    if (best == nullptr)
        return patch;
    if (patch.bytes.empty())
        return certain && candidates == 1 ? *best : patch;
    return best_shared * 2 >= patch.bytes.size() ? *best : patch;
}

class Builder {
public:
    explicit Builder(const MergeRequest& request_)
        : request{request_}, target{NormalizeBuildId(request_.translator->target_build)} {}

    void Run(MergeResult& result) {
        CheckFolders(request);
        files = ListFiles(request.tkmm_merge);
        const auto fingerprint = Fingerprint(request.tkmm_merge, files);

        ReadMergedCode();
        CollectMods(result);
        CheckPlugins();
        MergePatches(result);

        if (request.check_only) {
            CollectReports(result);
            return;
        }

        const auto staging = Sibling(".new");
        RemoveOwn(staging);
        RemoveOwn(Sibling(".old"));
        try {
            fs::create_directories(staging);
            // Marks the folder as ours from the start, in case the merge is interrupted.
            WriteFile(staging / ManifestName, UnfinishedText, std::strlen(UnfinishedText));
            CopyFiles(staging);
            WriteCode(staging);
            // TKMM may have started a new merge while the files were being copied.
            if (Fingerprint(request.tkmm_merge, ListFiles(request.tkmm_merge)) != fingerprint)
                throw Failure{"TKMM's merge changed while it was being read. Try again"};
            const auto manifest = std::string{ManifestHeader} + "\n" + target + "\n" + fingerprint +
                                  "\n" + Utf8(request.tkmm_merge) + "\n";
            WriteFile(staging / ManifestName, manifest.data(), manifest.size());
            Replace(staging);
        } catch (...) {
            std::error_code ec;
            fs::remove_all(staging, ec);
            throw;
        }

        CollectReports(result);
    }

private:
    void CollectReports(MergeResult& result) {
        for (auto it = mods.rbegin(); it != mods.rend(); ++it)
            result.mods.push_back(std::move(it->report));
    }

    fs::path Sibling(const char* suffix) const {
        auto path = request.output;
        if (!path.has_filename())
            path = path.parent_path();
        path += suffix;
        return path;
    }

    void ReadMergedCode() {
        for (const auto& file : files) {
            const auto name = Lower(Utf8(file));
            if (name.size() == 13 && name.starts_with("exefs/subsdk")) {
                auto data = ReadFile(request.tkmm_merge / file);
                if (!data)
                    throw Failure{"Could not read " + name};
                slots.push_back({name, std::move(*data), {}, {}});
            } else if (name.starts_with("exefs/") && name.ends_with(".ips") &&
                       NormalizeBuildId(name.substr(6, name.size() - 10)) == target) {
                const auto data = ReadFile(request.tkmm_merge / file);
                const auto patch = data ? ReadIps(*data, target) : std::nullopt;
                if (!patch)
                    throw Failure{"TKMM's merged patch file is damaged. Merge in TKMM again"};
                tkmm_patch = *patch;
                tkmm_patch_file = file;
            }
        }
    }

    void CollectMods(MergeResult& result) {
        if (request.library == nullptr)
            throw Failure{"TKMM's library is needed for the load order"};
        const auto& library = *request.library;
        if (request.profile >= library.profiles.size())
            throw Failure{"TKMM has no profile to read the load order from"};
        steps = library.MergeOrder(request.profile);
        mods.reserve(steps.size()); // pointers to entries are kept
        for (const auto& step : steps) {
            auto mod = std::ranges::find(mods, step.mod, &ActiveMod::index);
            if (mod == mods.end()) {
                mods.push_back({step.mod, nullptr, false, {}, {}});
                mod = std::prev(mods.end());
                mod->report.name = library.mods[step.mod].name;
            }
            for (const auto& name : step.content->plugins) {
                auto data = ReadFile(request.tkmm_contents / FromUtf8(step.content->folder) /
                                     "exefs" / FromUtf8(name));
                if (!data)
                    throw Failure{"TKMM's copy of " + library.mods[step.mod].name +
                                  " is incomplete"};
                mod->plugins.push_back(std::move(*data));
            }
        }
        for (std::size_t i = 0; i < library.mods.size(); ++i)
            library_code.push_back(ReadLibraryCode(library.mods[i]));
        std::set<const SourceMod*> used;
        for (auto& mod : mods) {
            LinkSource(mod);
            used.insert(mod.source);
        }
        for (const auto& source : request.sources) {
            if (!used.contains(&source))
                result.notes.push_back(source.name +
                                       " is not enabled in TKMM's current profile, so it is not "
                                       "part of the new merge");
        }
        CheckMergeIsFresh();
    }

    // The library says what TKMM would merge now. If its output differs, the player changed
    // something after the last merge and the load order can't be trusted.
    void CheckMergeIsFresh() {
        const Failure stale{"TKMM's mods or load order changed since its last merge. Merge in "
                            "TKMM again"};
        std::vector<const Bytes*> expected;
        for (auto step = steps.rbegin(); step != steps.rend(); ++step) {
            const auto mod = std::ranges::find(mods, step->mod, &ActiveMod::index);
            // Plugins were collected step by step, so find this step's share again.
            std::size_t first = 0;
            for (const auto& other : steps) {
                if (&other == &*step)
                    break;
                if (other.mod == step->mod)
                    first += other.content->plugins.size();
            }
            for (std::size_t i = 0; i < step->content->plugins.size(); ++i) {
                const auto& data = mod->plugins[first + i];
                if (std::ranges::none_of(expected, [&](const Bytes* p) { return *p == data; }))
                    expected.push_back(&data);
            }
        }
        std::size_t next = 0;
        for (auto& slot : slots) {
            const bool known =
                std::ranges::any_of(expected, [&](const Bytes* p) { return *p == slot.data; });
            if (known) {
                if (next >= expected.size() || *expected[next] != slot.data)
                    throw stale;
                ++next;
                for (auto& mod : mods) {
                    if (std::ranges::find(mod.plugins, slot.data) != mod.plugins.end())
                        slot.owners.push_back(&mod);
                }
            } else if (IsLibraryPlugin(slot.data)) {
                throw stale; // belongs to a mod that is switched off now
            }
        }
        if (next != expected.size() && slots.size() < MaxPlugins)
            throw stale;

        std::map<std::uint32_t, std::uint8_t> bytes;
        for (const auto& step : steps) {
            for (const auto& patch : step.content->patches) {
                if (patch.build_id == target) {
                    for (const auto& [address, value] : patch.bytes)
                        bytes[address] = value;
                }
            }
        }
        for (const auto& [address, value] : bytes) {
            const auto it = tkmm_patch.bytes.find(address);
            if (it == tkmm_patch.bytes.end() || it->second != value)
                throw stale;
        }
    }

    LibraryCode ReadLibraryCode(const TkmmMod& mod) const {
        LibraryCode code{mod.name, {}, {}};
        const auto add = [&](const TkmmContent& content) {
            for (const auto& name : content.plugins) {
                if (auto data = ReadFile(request.tkmm_contents / FromUtf8(content.folder) /
                                         "exefs" / FromUtf8(name)))
                    code.plugins.push_back(std::move(*data));
            }
            for (const auto& patch : content.patches)
                code.patches.push_back(&patch);
        };
        add(mod.content);
        for (const auto& group : mod.groups) {
            for (const auto& option : group.options)
                add(option.content);
        }
        return code;
    }

    // Mods can share a plugin, so the source that agrees on the most code wins. The link is
    // certain only if neither side has another partner that fits just as well.
    void LinkSource(ActiveMod& mod) const {
        const auto& code = library_code[mod.index];
        std::size_t best = 0;
        for (const auto& source : request.sources) {
            const auto score = MatchScore(source, code);
            if (score > best)
                mod.source = &source;
            if (score >= best)
                mod.source_certain = score > best;
            best = std::max(best, score);
        }
        for (std::size_t i = 0; mod.source_certain && i < library_code.size(); ++i)
            mod.source_certain = i == mod.index || MatchScore(*mod.source, library_code[i]) < best;
    }

    bool IsLibraryPlugin(const Bytes& data) const {
        return std::ranges::any_of(library_code, [&](const LibraryCode& code) {
            return std::ranges::find(code.plugins, data) != code.plugins.end();
        });
    }

    void Raise(ModReport& report, Verdict verdict, const std::string& reason) {
        report.verdict = std::max(report.verdict, verdict);
        report.reasons.push_back(reason);
    }

    void CheckPlugins() {
        for (auto& slot : slots) {
            if (request.translator->plugin)
                slot.result = request.translator->plugin(slot.data);
            else
                slot.result.reason = "has not been analysed";
            if (slot.result.verdict == Verdict::Translatable && !ReadNsoBuildId(slot.result.data))
                slot.result = {Verdict::Blocked, "could not be converted", {}};
            for (auto* mod : slot.owners) {
                if (slot.result.verdict != Verdict::Compatible)
                    Raise(mod->report, slot.result.verdict, "Plugin " + slot.result.reason);
            }
        }
    }

    // Patches of the original mod that TKMM did not import at all, such as old-style .ips files.
    std::vector<const CodePatch*> Dropped(const ActiveMod& mod) const {
        std::vector<const CodePatch*> dropped;
        if (!mod.source_certain)
            return dropped;
        std::set<std::string> imported;
        const auto add = [&](const TkmmContent& content) {
            for (const auto& patch : content.patches)
                imported.insert(patch.build_id);
        };
        const auto& library_mod = request.library->mods[mod.index];
        add(library_mod.content);
        for (const auto& group : library_mod.groups) {
            for (const auto& option : group.options)
                add(option.content);
        }
        for (const auto& patch : mod.source->patches) {
            if (!imported.contains(patch.build_id) && !patch.bytes.empty())
                dropped.push_back(&patch);
        }
        return dropped;
    }

    void AddDropped(ActiveMod& mod, std::vector<CodePatch>& patches, MergeResult& result) {
        const auto dropped = Dropped(mod);
        for (const auto* patch : dropped) {
            // Several files for one version can belong to different options of the mod.
            if (std::ranges::count(dropped, patch->build_id, &CodePatch::build_id) == 1)
                patches.push_back(*patch);
            else
                result.notes.push_back(mod.report.name +
                                       " has several patch files that TKMM did not import");
        }
    }

    void MergePatches(MergeResult& result) {
        merged.build_id = target;
        merged.bytes = tkmm_patch.bytes;
        // Each step is applied again below, from the original files where possible. What stays is
        // what TKMM adds by itself.
        for (const auto& step : steps) {
            for (const auto& patch : step.content->patches) {
                if (patch.build_id == target) {
                    for (const auto& [address, value] : patch.bytes)
                        merged.bytes.erase(address);
                }
            }
        }

        std::vector<std::vector<CodePatch>> ready(steps.size());
        for (auto& mod : mods) {
            const auto is_target = [&](const CodePatch& p) { return p.build_id == target; };
            const bool has_native =
                std::ranges::any_of(steps,
                                    [&](const TkmmMergeStep& step) {
                                        return step.mod == mod.index &&
                                               std::ranges::any_of(step.content->patches,
                                                                   is_target);
                                    }) ||
                std::ranges::any_of(Dropped(mod),
                                    [&](const CodePatch* p) { return is_target(*p); });
            for (std::size_t i = 0; i < steps.size(); ++i) {
                if (steps[i].mod != mod.index)
                    continue;
                std::vector<CodePatch> patches;
                for (const auto& patch : steps[i].content->patches)
                    patches.push_back(Original(patch, mod.source, mod.source_certain));
                if (steps[i].content == &request.library->mods[mod.index].content)
                    AddDropped(mod, patches, result);
                if (has_native) {
                    std::erase_if(patches, [&](const CodePatch& p) { return !is_target(p); });
                    ready[i] = std::move(patches);
                    continue;
                }
                auto report = CheckPatches(patches, *request.translator);
                for (const auto& reason : report.reasons)
                    Raise(mod.report, report.verdict, reason);
                ready[i] = std::move(report.translated);
            }
        }

        std::map<std::uint32_t, std::size_t> owner;
        std::set<std::pair<std::size_t, std::size_t>> clashes;
        for (std::size_t i = 0; i < steps.size(); ++i) {
            const auto mod = std::ranges::find(mods, steps[i].mod, &ActiveMod::index);
            // Half of a mod's code can crash the game, so a blocked mod adds none.
            if (mod->report.verdict == Verdict::Blocked)
                continue;
            for (const auto& patch : ready[i]) {
                for (const auto& [address, value] : patch.bytes) {
                    const auto previous = owner.find(address);
                    if (previous != owner.end() && previous->second != steps[i].mod &&
                        merged.bytes[address] != value)
                        clashes.emplace(previous->second, steps[i].mod);
                    merged.bytes[address] = value;
                    owner[address] = steps[i].mod;
                }
            }
        }
        for (const auto& [low, high] : clashes)
            result.notes.push_back(request.library->mods[high].name + " and " +
                                   request.library->mods[low].name + " change the same code. " +
                                   request.library->mods[high].name +
                                   " wins because it is higher in the load order");
    }

    void CopyFiles(const fs::path& staging) {
        std::uintmax_t total = 0;
        for (const auto& file : files)
            total += fs::file_size(request.tkmm_merge / file);
        if (fs::space(staging).available < total)
            throw Failure{"There is not enough free space for the new merge"};
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (request.progress && !request.progress(i, files.size()))
                throw Failure{"Cancelled"};
            const auto to = staging / files[i];
            if (Lower(Utf8(files[i])) == ManifestName)
                continue;
            fs::create_directories(to.parent_path());
            fs::copy_file(request.tkmm_merge / files[i], to);
            // Copies inherit a read-only flag, which would stop the next merge replacing them.
            fs::permissions(to, fs::perms::owner_write, fs::perm_options::add);
        }
    }

    void WriteCode(const fs::path& staging) {
        for (const auto& slot : slots) {
            const auto path = staging / slot.file;
            const bool blocked_owner =
                !slot.owners.empty() && std::ranges::all_of(slot.owners, [](const ActiveMod* mod) {
                    return mod->report.verdict == Verdict::Blocked;
                });
            if (slot.result.verdict == Verdict::Blocked || blocked_owner)
                fs::remove(path);
            else if (slot.result.verdict == Verdict::Translatable)
                WriteFile(path, slot.result.data.data(), slot.result.data.size());
        }
        // Eden does not read .ips files here, so write the merged patch in the form it reads.
        if (!tkmm_patch_file.empty())
            fs::remove(staging / tkmm_patch_file);
        if (!merged.bytes.empty()) {
            fs::create_directories(staging / "exefs");
            const auto text = WritePchtxt(merged, "Merged patches");
            WriteFile(staging / "exefs" / PatchName, text.data(), text.size());
        }
    }

    void Replace(const fs::path& staging) {
        const auto old = Sibling(".old");
        const bool had_output = fs::exists(request.output);
        if (had_output)
            fs::rename(request.output, old);
        std::error_code ec;
        fs::rename(staging, request.output, ec);
        if (ec) {
            if (had_output)
                fs::rename(old, request.output);
            throw Failure{"The new merge could not be put in place: " + ec.message()};
        }
        fs::remove_all(old, ec); // a leftover is removed next time
    }

    const MergeRequest& request;
    std::string target;
    std::vector<fs::path> files;
    std::vector<PluginSlot> slots;
    CodePatch tkmm_patch;
    fs::path tkmm_patch_file;
    std::vector<TkmmMergeStep> steps;
    std::vector<LibraryCode> library_code;
    std::vector<ActiveMod> mods; // lowest priority first
    CodePatch merged;
};

} // Anonymous namespace

MergeResult BuildMerge(const MergeRequest& request) {
    MergeResult result;
    try {
        Builder{request}.Run(result);
        result.ok = true;
    } catch (const Failure& failure) {
        result.error = failure.text;
    } catch (const std::exception& e) {
        result.error = e.what();
    }
    return result;
}

bool IsMergeCurrent(const fs::path& output, const fs::path& tkmm_merge,
                    const std::string& target_build) {
    try {
        std::ifstream file{output / ManifestName};
        std::string header, build, fingerprint;
        if (!std::getline(file, header) || !std::getline(file, build) ||
            !std::getline(file, fingerprint))
            return false;
        return header == ManifestHeader && build == NormalizeBuildId(target_build) &&
               fingerprint == Fingerprint(tkmm_merge, ListFiles(tkmm_merge));
    } catch (...) {
        return false;
    }
}

ExistingMerge FindMerge(const fs::path& game_folder, const std::string& target_build) {
    ExistingMerge merge;
    std::error_code ec;
    for (fs::directory_iterator it{game_folder, ec}, end; !ec && it != end; it.increment(ec)) {
        std::ifstream file{it->path() / ManifestName};
        std::string line;
        for (int i = 0; i < 4; ++i)
            std::getline(file, line);
        // Staging folders of an interrupted merge are never used.
        const auto name = Utf8(it->path().filename());
        if (!file || line.empty() || name.ends_with(".new") || name.ends_with(".old"))
            continue;
        merge.folder = it->path();
        merge.tkmm_merge = FromUtf8(line);
        merge.state = fs::exists(game_folder / OffName, ec) ? MergeState::Off
                      : IsMergeCurrent(merge.folder, merge.tkmm_merge, target_build)
                          ? MergeState::Ready
                          : MergeState::Outdated;
        return merge;
    }
    return merge;
}

fs::path GetGameFolder(const fs::path& eden_folder, const std::string& title) {
    return eden_folder / "mod_translator" / "merged" / title;
}

fs::path GetModsFolder(const fs::path& eden_folder, const std::string& title) {
    return eden_folder / "mod_translator" / "mods" / title;
}

fs::path GetMapsFolder(const fs::path& eden_folder) {
    return eden_folder / "mod_translator" / "maps";
}

std::optional<std::string> FindSlot(const fs::path& tkmm_merge, const fs::path& sd_card,
                                    const fs::path& load, const std::string& title) {
    std::error_code ec;
    const auto game = load / title;
    if (fs::equivalent(tkmm_merge, sd_card / "atmosphere" / "contents" / title, ec))
        return std::string{};
    for (fs::directory_iterator it{game, ec}, end; !ec && it != end; it.increment(ec)) {
        std::error_code compare;
        if (it->is_directory(compare) && fs::equivalent(tkmm_merge, it->path(), compare))
            return Utf8(it->path().filename());
    }
    return std::nullopt;
}

bool SetMergeEnabled(const fs::path& game_folder, bool enabled) {
    std::error_code ec;
    if (enabled) {
        fs::remove(game_folder / OffName, ec);
        return !ec;
    }
    fs::create_directories(game_folder, ec);
    std::ofstream file{game_folder / OffName};
    file << "The merge is switched off\n";
    file.close();
    return !file.fail();
}

} // namespace ModTranslator
