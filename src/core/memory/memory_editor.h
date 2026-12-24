// SPDX-FileCopyrightText: Copyright 2026 Eden-RL contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"
#include "core/memory/dmnt_cheat_types.h"

// The logic of the live cheat editor: searching a running game's memory, following pointers and
// writing the result as Atmosphere cheat codes. It only knows the game through MemorySource.
namespace Core::Memory {

enum class ValueType : u32 {
    U8,
    S8,
    U16,
    S16,
    U32,
    S32,
    U64,
    S64,
    F32,
    F64,
};

[[nodiscard]] std::size_t ValueSize(ValueType type);
[[nodiscard]] bool IsFloat(ValueType type);

/// A value as the game stores it (in the low bytes)
using ValueBits = u64;

/// Reads what the user typed (decimal, or hexadecimal with 0x); nothing when it does not fit the
/// type
[[nodiscard]] std::optional<ValueBits> ParseValue(ValueType type, std::string_view text);
[[nodiscard]] std::string FormatValue(ValueType type, ValueBits bits);

enum class ScanCompare : u32 {
    // Against the value typed
    Equal,
    NotEqual,
    GreaterThan,
    LessThan,
    // Against the scan before
    Changed,
    Unchanged,
    Increased,
    Decreased,
    IncreasedBy,
    DecreasedBy,
    /// Only for a first scan: every place is kept
    Unknown,
};

[[nodiscard]] bool NeedsValue(ScanCompare compare);
[[nodiscard]] bool NeedsPrevious(ScanCompare compare);

/// The running game's memory. Calls fail (rather than crash) once the game stops.
class MemorySource {
public:
    virtual ~MemorySource() = default;
    virtual bool Read(u64 address, void* data, std::size_t size) = 0;
};

struct ScanProgress {
    std::atomic<u64> done{};
    std::atomic<u64> total{};
    std::atomic<bool> cancel{};
};

struct ScanQuery {
    ScanCompare compare{ScanCompare::Equal};
    ValueBits value{};
    /// Floats: how far from the value still counts as equal to it
    double tolerance{};
};

/// The tolerance that makes a float match what the user typed: a game that shows 3 may hold 2.8,
/// but one that shows 2.75 holds something close to it
[[nodiscard]] double FloatTolerance(std::string_view typed);

enum class ScanStatus {
    Ok,
    Cancelled,
    /// The game stopped, or another one runs
    GameGone,
    /// The previous values did not fit on the disk
    DiskFull,
};

/// Narrows down where a value is stored. While many places are left their previous values are kept
/// in a temporary file, so an unknown value can be searched for in several GiB of memory; once
/// few are left they move to a list.
class MemorySearch {
public:
    static constexpr std::size_t DefaultListLimit = 4'000'000;

    explicit MemorySearch(std::filesystem::path temp_dir,
                          std::size_t list_limit = DefaultListLimit);
    ~MemorySearch();

    MemorySearch(const MemorySearch&) = delete;
    MemorySearch& operator=(const MemorySearch&) = delete;

    void Reset();
    ScanStatus First(MemorySource& source, const std::vector<MemoryRegionExtents>& regions,
                     ValueType type, const ScanQuery& query, ScanProgress& progress);
    /// A scan that does not finish leaves the places found as they were
    ScanStatus Next(MemorySource& source, const ScanQuery& query, ScanProgress& progress);

    [[nodiscard]] bool Active() const {
        return active;
    }
    [[nodiscard]] ValueType Type() const {
        return type;
    }
    [[nodiscard]] u64 Count() const {
        return count;
    }
    /// The first places found, in address order
    [[nodiscard]] std::vector<u64> Results(std::size_t max) const;

private:
    struct FileCloser {
        void operator()(std::FILE* file) const {
            std::fclose(file);
        }
    };
    using File = std::unique_ptr<std::FILE, FileCloser>;

    struct Chunk {
        u64 address{};
        u32 size{};
        /// All zero: takes no room in the file
        bool zero{};
        /// One bit for each place, set while it is a candidate; empty when all of them are
        std::vector<u64> candidates;
    };
    struct Item {
        u64 address{};
        ValueBits previous{};
    };

    template <typename T>
    ScanStatus FirstImpl(MemorySource& source, const std::vector<MemoryRegionExtents>& regions,
                         const ScanQuery& query, ScanProgress& progress, bool to_file);
    template <typename T>
    ScanStatus NextImpl(MemorySource& source, const ScanQuery& query, ScanProgress& progress);
    /// Bytes that may still be written
    [[nodiscard]] u64 DiskRoom() const;
    [[nodiscard]] File OpenTemp() const;
    /// Moves the candidates to the list when there are few enough
    template <typename T>
    bool ShrinkToList();

    std::filesystem::path temp_dir;
    std::size_t list_limit;

    bool active{};
    ValueType type{ValueType::U32};
    u64 count{};
    // One of the two holds the candidates
    std::vector<Item> list;
    std::vector<Chunk> chunks;
    File snapshot;
};

/// A way to find an address again after the game restarts:
/// [[main + main_offset] + offsets[0]] + offsets[1] ...
struct PointerPath {
    u64 main_offset{};
    std::vector<u32> offsets;

    bool operator==(const PointerPath&) const = default;
};

struct PointerSearchOptions {
    u32 max_depth{4};
    u32 max_offset{0x1000};
    std::size_t max_results{2000};
    /// How many places are followed further at each level
    std::size_t max_frontier{20000};
};

struct PointerSearchResult {
    ScanStatus status{ScanStatus::Ok};
    std::vector<PointerPath> paths;
    /// Some places were not followed or not listed because there were too many
    bool truncated{};
};

/// Finds paths of pointers from the game's main module to the address, shortest first
[[nodiscard]] PointerSearchResult FindPointers(MemorySource& source,
                                               const std::vector<MemoryRegionExtents>& regions,
                                               const MemoryRegionExtents& main, u64 target,
                                               const PointerSearchOptions& options,
                                               ScanProgress& progress);

[[nodiscard]] std::optional<u64> ResolvePointer(MemorySource& source, u64 main_base,
                                                const PointerPath& path);
[[nodiscard]] std::string FormatPointer(const PointerPath& path);

// Cheat codes. Each returns the lines of one cheat, without its [name].

/// Holds a value at a place found through pointers
[[nodiscard]] std::string PointerCheat(const PointerPath& path, ValueType type, ValueBits value);

enum class CheatRegion : u32 {
    Main = 0,
    Heap = 1,
};
/// Holds a value at a fixed distance from the start of a region; nothing when it is too far
[[nodiscard]] std::optional<std::string> StaticCheat(CheatRegion region, u64 offset,
                                                     ValueType type, ValueBits value);

/// A name that can stand between [ and ] in a cheat file and is not in use in it
[[nodiscard]] std::string UniqueCheatName(std::string_view file_text, std::string_view wanted);
/// The cheat file's text with one more cheat at its end
[[nodiscard]] std::string AppendCheat(std::string_view file_text, std::string_view name,
                                      std::string_view code);

} // namespace Core::Memory
