// SPDX-FileCopyrightText: Copyright 2026 Eden-RL contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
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
    /// Several searches one after the other: which one runs, of how many
    std::atomic<u32> part{};
    std::atomic<u32> parts{1};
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
    /// Without allow_file, more places than fit in the list count as a full disk
    ScanStatus First(MemorySource& source, const std::vector<MemoryRegionExtents>& regions,
                     ValueType type, const ScanQuery& query, ScanProgress& progress,
                     bool allow_file = true);
    /// A scan that does not finish leaves the places found as they were
    ScanStatus Next(MemorySource& source, const ScanQuery& query, ScanProgress& progress);
    /// A next scan that finds nothing, without looking
    void DropAll();

    /// Back to the places found before the last next scan (one step)
    [[nodiscard]] bool CanUndo() const {
        return undo.has_value();
    }
    void Undo();
    /// Forgets that step if it takes room on the disk
    void FreeUndoFile();

    [[nodiscard]] bool Active() const {
        return active;
    }
    [[nodiscard]] ValueType Type() const {
        return type;
    }
    [[nodiscard]] u64 Count() const {
        return now.count;
    }
    /// The first places found, in address order
    [[nodiscard]] std::vector<u64> Results(std::size_t max) const;

    struct Item {
        u64 address{};
        ValueBits previous{};
    };
    /// All places found, in address order; empty while they are still too many for a list
    [[nodiscard]] const std::vector<Item>& List() const {
        return now.list;
    }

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
    /// The candidates: one of the two holds them
    struct Places {
        u64 count{};
        std::vector<Item> list;
        std::vector<Chunk> chunks;
        File snapshot;
    };

    /// Makes these the places found, and the ones before them the step to undo
    void Replace(Places places);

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
    Places now;
    std::optional<Places> undo;
};

struct FoundPlace {
    u64 address{};
    ValueType type{};
};

/// A search in one or several types at once, for a user who does not know how the game stores the
/// value
class ValueSearch {
public:
    /// What "any number" looks for. 8-bit is left out: small numbers are in millions of bytes.
    static constexpr std::array AnyNumber{ValueType::S32, ValueType::F32, ValueType::S16,
                                          ValueType::F64};

    explicit ValueSearch(std::filesystem::path temp_dir,
                         std::size_t list_limit = MemorySearch::DefaultListLimit);

    void Reset();
    /// Whether what the user typed is a value of at least one of the types
    [[nodiscard]] static bool Fits(std::span<const ValueType> types, ScanCompare compare,
                                   std::string_view typed);
    ScanStatus First(MemorySource& source, const std::vector<MemoryRegionExtents>& regions,
                     std::span<const ValueType> types, ScanCompare compare, std::string_view typed,
                     ScanProgress& progress);
    /// A scan that does not finish leaves the places found as they were
    ScanStatus Next(MemorySource& source, ScanCompare compare, std::string_view typed,
                    ScanProgress& progress);
    [[nodiscard]] bool CanUndo() const {
        return can_undo;
    }
    void Undo();

    [[nodiscard]] bool Active() const {
        return !searches.empty();
    }
    /// The types still searched for
    [[nodiscard]] std::vector<ValueType> Types() const;
    [[nodiscard]] u64 Count() const {
        return count;
    }
    /// The first places found; the types that found the fewest come first
    [[nodiscard]] std::vector<FoundPlace> Results(std::size_t max) const;

private:
    /// The same place can fit several types; it is only shown as the likeliest one
    [[nodiscard]] bool IsShown(ValueType type, const MemorySearch::Item& item) const;
    void UpdateCount();

    std::filesystem::path temp_dir;
    std::size_t list_limit;
    std::vector<std::unique_ptr<MemorySearch>> searches;
    bool can_undo{};
    u64 count{};
    u64 count_before{};
};

struct PointerSearchOptions {
    /// 8, or 4 in a 32-bit game
    u32 pointer_size{8};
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
