// SPDX-FileCopyrightText: Copyright 2026 Eden-RL contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <locale>
#include <sstream>
#include <type_traits>
#include <unordered_set>
#include <utility>

#include "core/memory/memory_editor.h"

namespace Core::Memory {
namespace {

constexpr std::size_t PageSize = 0x1000;
constexpr std::size_t ChunkSize = 1 << 20;
/// Consecutive listed places are read together when they are within this distance
constexpr std::size_t WindowSize = 1 << 16;

/// Calls func with a value of the C++ type
template <typename Func>
decltype(auto) Dispatch(ValueType type, Func&& func) {
    switch (type) {
    case ValueType::U8:
        return func(u8{});
    case ValueType::S8:
        return func(s8{});
    case ValueType::U16:
        return func(u16{});
    case ValueType::S16:
        return func(s16{});
    case ValueType::S32:
        return func(s32{});
    case ValueType::U64:
        return func(u64{});
    case ValueType::S64:
        return func(s64{});
    case ValueType::F32:
        return func(f32{});
    case ValueType::F64:
        return func(f64{});
    case ValueType::U32:
    default:
        return func(u32{});
    }
}

template <typename T>
T FromBits(ValueBits bits) {
    T value;
    std::memcpy(&value, &bits, sizeof(T));
    return value;
}

template <typename T>
ValueBits ToBits(T value) {
    ValueBits bits = 0;
    std::memcpy(&bits, &value, sizeof(T));
    return bits;
}

/// Calls func with the test for the query: bool(T now, T previous)
template <typename T, typename Func>
decltype(auto) WithTest(const ScanQuery& query, Func&& func) {
    const T value = FromBits<T>(query.value);
    if constexpr (std::is_floating_point_v<T>) {
        const T tolerance = static_cast<T>(query.tolerance);
        const auto finite = [](T now) { return std::isfinite(now); };
        switch (query.compare) {
        case ScanCompare::Equal:
            return func([=](T now, T) { return std::abs(now - value) <= tolerance; });
        case ScanCompare::NotEqual:
            return func([=](T now, T) { return finite(now) && std::abs(now - value) > tolerance; });
        case ScanCompare::GreaterThan:
            return func([=](T now, T) { return finite(now) && now > value; });
        case ScanCompare::LessThan:
            return func([=](T now, T) { return finite(now) && now < value; });
        case ScanCompare::Changed:
            return func([=](T now, T before) { return finite(now) && now != before; });
        case ScanCompare::Unchanged:
            return func([=](T now, T before) { return now == before; });
        case ScanCompare::Increased:
            return func([=](T now, T before) { return finite(now) && now > before; });
        case ScanCompare::Decreased:
            return func([=](T now, T before) { return finite(now) && now < before; });
        case ScanCompare::IncreasedBy:
            return func(
                [=](T now, T before) { return std::abs((now - before) - value) <= tolerance; });
        case ScanCompare::DecreasedBy:
            return func(
                [=](T now, T before) { return std::abs((before - now) - value) <= tolerance; });
        case ScanCompare::Unknown:
        default:
            return func([=](T now, T) { return finite(now); });
        }
    } else {
        using U = std::make_unsigned_t<T>;
        switch (query.compare) {
        case ScanCompare::Equal:
            return func([=](T now, T) { return now == value; });
        case ScanCompare::NotEqual:
            return func([=](T now, T) { return now != value; });
        case ScanCompare::GreaterThan:
            return func([=](T now, T) { return now > value; });
        case ScanCompare::LessThan:
            return func([=](T now, T) { return now < value; });
        case ScanCompare::Changed:
            return func([=](T now, T before) { return now != before; });
        case ScanCompare::Unchanged:
            return func([=](T now, T before) { return now == before; });
        case ScanCompare::Increased:
            return func([=](T now, T before) { return now > before; });
        case ScanCompare::Decreased:
            return func([=](T now, T before) { return now < before; });
        case ScanCompare::IncreasedBy:
            return func([=](T now, T before) {
                return now > before && static_cast<U>(static_cast<U>(now) - static_cast<U>(before)) ==
                                           static_cast<U>(value);
            });
        case ScanCompare::DecreasedBy:
            return func([=](T now, T before) {
                return now < before && static_cast<U>(static_cast<U>(before) - static_cast<U>(now)) ==
                                           static_cast<U>(value);
            });
        case ScanCompare::Unknown:
        default:
            return func([](T, T) { return true; });
        }
    }
}

/// Reads as much of a block as is still mapped. Pages that are not come back as zero and are
/// listed in `missing`.
bool ReadMapped(MemorySource& source, u64 address, u8* data, std::size_t size,
                std::vector<u64>& missing) {
    missing.clear();
    if (source.Read(address, data, size)) {
        return true;
    }
    bool any = false;
    for (u64 at = address; at < address + size;) {
        const u64 next = std::min<u64>((at & ~(PageSize - 1)) + PageSize, address + size);
        if (source.Read(at, data + (at - address), static_cast<std::size_t>(next - at))) {
            any = true;
        } else {
            std::memset(data + (at - address), 0, static_cast<std::size_t>(next - at));
            missing.push_back(at & ~(PageSize - 1));
        }
        at = next;
    }
    return any;
}

bool IsMissing(const std::vector<u64>& missing, u64 address) {
    return std::binary_search(missing.begin(), missing.end(), address & ~(PageSize - 1));
}

/// Tests every place of a block; returns how many pass
template <typename T, typename Test>
std::size_t TestBlock(const u8* now, const u8* before, std::size_t size,
                      const std::vector<u64>& candidates, std::vector<u64>& out, Test&& test) {
    const std::size_t places = size / sizeof(T);
    const std::size_t words = (places + 63) / 64;
    out.assign(words, 0);
    std::size_t kept = 0;
    for (std::size_t word = 0; word < words; ++word) {
        const u64 allowed = candidates.empty() ? ~u64{0} : candidates[word];
        if (allowed == 0) {
            continue;
        }
        const std::size_t first = word * 64;
        const std::size_t in_word = std::min<std::size_t>(64, places - first);
        u64 bits = 0;
        for (std::size_t i = 0; i < in_word; ++i) {
            T a;
            T b;
            std::memcpy(&a, now + (first + i) * sizeof(T), sizeof(T));
            std::memcpy(&b, before + (first + i) * sizeof(T), sizeof(T));
            bits |= static_cast<u64>(test(a, b)) << i;
        }
        bits &= allowed;
        out[word] = bits;
        kept += static_cast<std::size_t>(std::popcount(bits));
    }
    return kept;
}

/// Takes the places in unmapped pages out of the candidates; returns how many there were
template <typename T>
std::size_t DropMissing(std::vector<u64>& candidates, u64 address, std::size_t size,
                        const std::vector<u64>& missing) {
    std::size_t dropped = 0;
    for (const u64 page : missing) {
        const u64 begin = std::max(page, address);
        const u64 end = std::min<u64>(page + PageSize, address + size);
        for (u64 at = begin; at + sizeof(T) <= end; at += sizeof(T)) {
            const std::size_t place = static_cast<std::size_t>((at - address) / sizeof(T));
            const u64 bit = u64{1} << (place % 64);
            if (candidates[place / 64] & bit) {
                candidates[place / 64] &= ~bit;
                ++dropped;
            }
        }
    }
    return dropped;
}

template <typename Func>
void ForEachBit(const std::vector<u64>& words, Func&& func) {
    for (std::size_t word = 0; word < words.size(); ++word) {
        for (u64 bits = words[word]; bits != 0; bits &= bits - 1) {
            func(word * 64 + static_cast<std::size_t>(std::countr_zero(bits)));
        }
    }
}

bool IsAllZero(const u8* data, std::size_t size) {
    return size == 0 || (data[0] == 0 && std::memcmp(data, data + 1, size - 1) == 0);
}

u64 TotalSize(const std::vector<MemoryRegionExtents>& regions) {
    u64 total = 0;
    for (const auto& region : regions) {
        total += region.size;
    }
    return total;
}

std::string Hex8(u64 value) {
    constexpr std::string_view digits = "0123456789ABCDEF";
    std::string out(8, '0');
    for (std::size_t i = 0; i < 8; ++i) {
        out[7 - i] = digits[(value >> (i * 4)) & 0xF];
    }
    return out;
}

std::string ShortHex(u64 value) {
    char buffer[16];
    const auto end = std::to_chars(buffer, buffer + sizeof(buffer), value, 16).ptr;
    std::string out(buffer, end);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return out;
}

std::string_view Trim(std::string_view text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string_view::npos) {
        return {};
    }
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

} // Anonymous namespace

std::size_t ValueSize(ValueType type) {
    return Dispatch(type, [](auto zero) { return sizeof(zero); });
}

bool IsFloat(ValueType type) {
    return type == ValueType::F32 || type == ValueType::F64;
}

std::optional<ValueBits> ParseValue(ValueType type, std::string_view text) {
    text = Trim(text);
    if (text.starts_with('+')) {
        text.remove_prefix(1);
    }
    if (text.empty()) {
        return std::nullopt;
    }
    return Dispatch(type, [&](auto zero) -> std::optional<ValueBits> {
        using T = decltype(zero);
        const auto parse = [](std::string_view digits, auto& out, auto... args) {
            const auto [end, error] =
                std::from_chars(digits.data(), digits.data() + digits.size(), out, args...);
            return error == std::errc{} && end == digits.data() + digits.size();
        };
        if constexpr (std::is_floating_point_v<T>) {
            T value{};
#if defined(__cpp_lib_to_chars)
            const bool parsed = parse(text, value);
#else
            // (libc++ reads only whole numbers before version 20)
            std::istringstream stream{std::string{text}};
            stream.imbue(std::locale::classic());
            const bool parsed =
                (stream >> std::noskipws >> value) && stream.peek() == std::char_traits<char>::eof();
#endif
            if (!parsed || !std::isfinite(value)) {
                return std::nullopt;
            }
            return ToBits(value);
        } else {
            if (text.starts_with("0x") || text.starts_with("0X")) {
                // Hexadecimal gives the bytes as they are, for signed types too
                std::make_unsigned_t<T> value{};
                if (!parse(text.substr(2), value, 16)) {
                    return std::nullopt;
                }
                return ToBits(value);
            }
            T value{};
            if (!parse(text, value)) {
                return std::nullopt;
            }
            return ToBits(value);
        }
    });
}

std::string FormatValue(ValueType type, ValueBits bits) {
    return Dispatch(type, [&](auto zero) {
        using T = decltype(zero);
        char buffer[400];
        const auto end = std::to_chars(buffer, buffer + sizeof(buffer), FromBits<T>(bits)).ptr;
        return std::string(buffer, end);
    });
}

bool NeedsValue(ScanCompare compare) {
    switch (compare) {
    case ScanCompare::Equal:
    case ScanCompare::NotEqual:
    case ScanCompare::GreaterThan:
    case ScanCompare::LessThan:
    case ScanCompare::IncreasedBy:
    case ScanCompare::DecreasedBy:
        return true;
    default:
        return false;
    }
}

bool NeedsPrevious(ScanCompare compare) {
    switch (compare) {
    case ScanCompare::Changed:
    case ScanCompare::Unchanged:
    case ScanCompare::Increased:
    case ScanCompare::Decreased:
    case ScanCompare::IncreasedBy:
    case ScanCompare::DecreasedBy:
        return true;
    default:
        return false;
    }
}

double FloatTolerance(std::string_view typed) {
    typed = Trim(typed);
    if (typed.find_first_of("eE") != std::string_view::npos) {
        return 0.0;
    }
    const auto point = typed.find('.');
    const auto decimals = point == std::string_view::npos ? 0 : typed.size() - point - 1;
    return 0.5 * std::pow(10.0, -static_cast<double>(decimals));
}

MemorySearch::MemorySearch(std::filesystem::path temp_dir_, std::size_t list_limit_)
    : temp_dir{std::move(temp_dir_)}, list_limit{list_limit_} {}

MemorySearch::~MemorySearch() = default;

void MemorySearch::Reset() {
    active = false;
    now = {};
    undo.reset();
}

void MemorySearch::Replace(Places places) {
    undo = std::move(now);
    now = std::move(places);
}

void MemorySearch::DropAll() {
    Replace({});
}

void MemorySearch::Undo() {
    if (undo) {
        now = std::move(*undo);
        undo.reset();
    }
}

void MemorySearch::FreeUndoFile() {
    if (undo && undo->snapshot) {
        undo.reset();
    }
}

u64 MemorySearch::DiskRoom() const {
    // Leave room for everything else on the disk
    constexpr u64 Spare = u64{2} << 30;
    std::error_code error;
    std::filesystem::create_directories(temp_dir, error);
    const auto space = std::filesystem::space(temp_dir, error);
    return error || space.available < Spare ? 0 : space.available - Spare;
}

MemorySearch::File MemorySearch::OpenTemp() const {
    // Two are open at once during a next scan
    static std::atomic<u32> serial{0};
    std::error_code error;
    std::filesystem::create_directories(temp_dir, error);
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = temp_dir / ("memory_search_" + std::to_string(stamp) + "_" +
                                  std::to_string(serial++) + ".tmp");
#ifdef _WIN32
    // T: kept in memory while there is room, D: deleted when closed
    File file{_wfopen(path.c_str(), L"w+bTD")};
#else
    File file{std::fopen(path.c_str(), "w+b")};
    std::filesystem::remove(path, error);
#endif
    if (file) {
        std::setvbuf(file.get(), nullptr, _IONBF, 0);
    }
    return file;
}

ScanStatus MemorySearch::First(MemorySource& source,
                               const std::vector<MemoryRegionExtents>& regions, ValueType type_,
                               const ScanQuery& query, ScanProgress& progress,
                               bool allow_file) {
    Reset();
    type = type_;
    const ScanStatus status = Dispatch(type, [&](auto zero) {
        using T = decltype(zero);
        if (query.compare != ScanCompare::Unknown) {
            const auto listed = FirstImpl<T>(source, regions, query, progress, false);
            if (listed != ScanStatus::DiskFull || !allow_file) {
                return listed;
            }
        }
        // Too many for the list (or all of them asked for)
        return FirstImpl<T>(source, regions, query, progress, true);
    });
    if (status == ScanStatus::Ok) {
        active = true;
    } else {
        Reset();
    }
    return status;
}

template <typename T>
ScanStatus MemorySearch::FirstImpl(MemorySource& source,
                                   const std::vector<MemoryRegionExtents>& regions,
                                   const ScanQuery& query, ScanProgress& progress, bool to_file) {
    now = {};
    progress.done = 0;
    progress.total = TotalSize(regions);
    if (to_file) {
        if (DiskRoom() < progress.total) {
            return ScanStatus::DiskFull;
        }
        now.snapshot = OpenTemp();
        if (!now.snapshot) {
            return ScanStatus::DiskFull;
        }
    }
    std::vector<u8> data(ChunkSize);
    std::vector<u64> missing;
    std::vector<u64> found;
    u64 read_bytes = 0;
    for (const auto& region : regions) {
        for (u64 offset = 0; offset < region.size; offset += ChunkSize) {
            if (progress.cancel) {
                return ScanStatus::Cancelled;
            }
            const u64 address = region.base + offset;
            const std::size_t size =
                static_cast<std::size_t>(std::min<u64>(ChunkSize, region.size - offset));
            progress.done += size;
            if (!ReadMapped(source, address, data.data(), size, missing)) {
                continue;
            }
            read_bytes += size;
            std::size_t kept = WithTest<T>(query, [&](auto test) {
                return TestBlock<T>(data.data(), data.data(), size, {}, found, test);
            });
            kept -= DropMissing<T>(found, address, size, missing);
            if (kept == 0) {
                continue;
            }
            now.count += kept;
            if (!to_file) {
                if (now.count > list_limit) {
                    return ScanStatus::DiskFull; // (First tries again with the file)
                }
                ForEachBit(found, [&](std::size_t place) {
                    T value;
                    std::memcpy(&value, data.data() + place * sizeof(T), sizeof(T));
                    now.list.push_back({address + place * sizeof(T), ToBits(value)});
                });
                continue;
            }
            const bool zero = IsAllZero(data.data(), size);
            if (!zero && std::fwrite(data.data(), 1, size, now.snapshot.get()) != size) {
                return ScanStatus::DiskFull;
            }
            now.chunks.push_back({address, static_cast<u32>(size), zero,
                                  kept == size / sizeof(T) ? std::vector<u64>{} : found});
        }
    }
    if (read_bytes == 0) {
        return ScanStatus::GameGone;
    }
    if (to_file && !ShrinkToList<T>()) {
        return ScanStatus::DiskFull;
    }
    return ScanStatus::Ok;
}

ScanStatus MemorySearch::Next(MemorySource& source, const ScanQuery& query,
                              ScanProgress& progress) {
    if (!active) {
        return ScanStatus::GameGone;
    }
    return Dispatch(type,
                    [&](auto zero) { return NextImpl<decltype(zero)>(source, query, progress); });
}

template <typename T>
ScanStatus MemorySearch::NextImpl(MemorySource& source, const ScanQuery& query,
                                  ScanProgress& progress) {
    progress.done = 0;
    FreeUndoFile();
    std::vector<u64> missing;
    bool read_any = false;

    if (now.chunks.empty()) {
        const auto& list = now.list;
        progress.total = list.size();
        Places next;
        std::vector<u8> window(WindowSize);
        const bool finished = WithTest<T>(query, [&](auto test) {
            for (std::size_t i = 0; i < list.size();) {
                if (progress.cancel) {
                    return false;
                }
                const u64 start = list[i].address;
                std::size_t end = i + 1;
                while (end < list.size() && list[end].address + sizeof(T) - start <= WindowSize) {
                    ++end;
                }
                const std::size_t size =
                    static_cast<std::size_t>(list[end - 1].address + sizeof(T) - start);
                if (ReadMapped(source, start, window.data(), size, missing)) {
                    read_any = true;
                    for (std::size_t j = i; j < end; ++j) {
                        T value;
                        std::memcpy(&value, window.data() + (list[j].address - start),
                                    sizeof(T));
                        if (test(value, FromBits<T>(list[j].previous)) &&
                            !IsMissing(missing, list[j].address)) {
                            next.list.push_back({list[j].address, ToBits(value)});
                        }
                    }
                }
                i = end;
                progress.done = i;
            }
            return true;
        });
        if (!finished) {
            return ScanStatus::Cancelled;
        }
        if (!read_any && !list.empty()) {
            return ScanStatus::GameGone;
        }
        next.count = next.list.size();
        Replace(std::move(next));
        return ScanStatus::Ok;
    }

    u64 total = 0;
    for (const auto& chunk : now.chunks) {
        total += chunk.size;
    }
    progress.total = total;
    // (Most searches keep far less than they start with, so the room is checked on the way)
    u64 room = DiskRoom();
    Places next;
    next.snapshot = OpenTemp();
    if (!next.snapshot) {
        return ScanStatus::DiskFull;
    }
    std::vector<u8> data(ChunkSize);
    std::vector<u8> before(ChunkSize);
    std::vector<u64> found;
    std::rewind(now.snapshot.get());
    for (const auto& chunk : now.chunks) {
        if (progress.cancel) {
            return ScanStatus::Cancelled;
        }
        progress.done += chunk.size;
        if (chunk.zero) {
            std::memset(before.data(), 0, chunk.size);
        } else if (std::fread(before.data(), 1, chunk.size, now.snapshot.get()) != chunk.size) {
            return ScanStatus::DiskFull;
        }
        if (!ReadMapped(source, chunk.address, data.data(), chunk.size, missing)) {
            continue;
        }
        read_any = true;
        std::size_t kept = WithTest<T>(query, [&](auto test) {
            return TestBlock<T>(data.data(), before.data(), chunk.size, chunk.candidates, found,
                                test);
        });
        kept -= DropMissing<T>(found, chunk.address, chunk.size, missing);
        if (kept == 0) {
            continue;
        }
        next.count += kept;
        const bool zero = IsAllZero(data.data(), chunk.size);
        if (!zero) {
            if (room < chunk.size ||
                std::fwrite(data.data(), 1, chunk.size, next.snapshot.get()) != chunk.size) {
                return ScanStatus::DiskFull;
            }
            room -= chunk.size;
        }
        next.chunks.push_back({chunk.address, chunk.size, zero,
                               kept == chunk.size / sizeof(T) ? std::vector<u64>{} : found});
    }
    if (!read_any) {
        return ScanStatus::GameGone;
    }
    Replace(std::move(next));
    if (!ShrinkToList<T>()) {
        Undo();
        return ScanStatus::DiskFull;
    }
    return ScanStatus::Ok;
}

template <typename T>
bool MemorySearch::ShrinkToList() {
    if (now.count > list_limit) {
        return true;
    }
    std::vector<Item> items;
    items.reserve(static_cast<std::size_t>(now.count));
    std::vector<u8> data(ChunkSize);
    std::rewind(now.snapshot.get());
    for (const auto& chunk : now.chunks) {
        if (chunk.zero) {
            std::memset(data.data(), 0, chunk.size);
        } else if (std::fread(data.data(), 1, chunk.size, now.snapshot.get()) != chunk.size) {
            return false;
        }
        const auto add = [&](std::size_t place) {
            T value;
            std::memcpy(&value, data.data() + place * sizeof(T), sizeof(T));
            items.push_back({chunk.address + place * sizeof(T), ToBits(value)});
        };
        if (chunk.candidates.empty()) {
            for (std::size_t place = 0; place < chunk.size / sizeof(T); ++place) {
                add(place);
            }
        } else {
            ForEachBit(chunk.candidates, add);
        }
    }
    now.list = std::move(items);
    now.chunks = {};
    now.snapshot.reset();
    return true;
}

std::vector<u64> MemorySearch::Results(std::size_t max) const {
    std::vector<u64> out;
    out.reserve(static_cast<std::size_t>(std::min<u64>(max, now.count)));
    for (const auto& item : now.list) {
        if (out.size() == max) {
            return out;
        }
        out.push_back(item.address);
    }
    const std::size_t size = ValueSize(type);
    for (const auto& chunk : now.chunks) {
        for (std::size_t place = 0; place < chunk.size / size; ++place) {
            if (out.size() == max) {
                return out;
            }
            if (chunk.candidates.empty() ||
                (chunk.candidates[place / 64] >> (place % 64) & 1) != 0) {
                out.push_back(chunk.address + place * size);
            }
        }
    }
    return out;
}

// Several types at once

namespace {
/// The query in one type; nothing when what was typed is no value of it
std::optional<ScanQuery> QueryFor(ValueType type, ScanCompare compare, std::string_view typed) {
    ScanQuery query{.compare = compare};
    if (NeedsValue(compare)) {
        const auto value = ParseValue(type, typed);
        if (!value) {
            return std::nullopt;
        }
        query.value = *value;
        query.tolerance = IsFloat(type) ? FloatTolerance(typed) : 0.0;
    }
    return query;
}
} // Anonymous namespace

ValueSearch::ValueSearch(std::filesystem::path temp_dir_, std::size_t list_limit_)
    : temp_dir{std::move(temp_dir_)}, list_limit{list_limit_} {}

void ValueSearch::Reset() {
    searches.clear();
    can_undo = false;
    count = 0;
}

bool ValueSearch::Fits(std::span<const ValueType> types, ScanCompare compare,
                       std::string_view typed) {
    return std::any_of(types.begin(), types.end(), [&](ValueType type) {
        return QueryFor(type, compare, typed).has_value();
    });
}

ScanStatus ValueSearch::First(MemorySource& source,
                              const std::vector<MemoryRegionExtents>& regions,
                              std::span<const ValueType> types, ScanCompare compare,
                              std::string_view typed, ScanProgress& progress) {
    Reset();
    progress.part = 0;
    progress.parts = static_cast<u32>(types.size());
    for (const auto type : types) {
        const auto query = QueryFor(type, compare, typed);
        // (Every value of all memory is only remembered for the two most likely types)
        const bool likely = types.size() == 1 || type == types[0] || type == types[1];
        if (query && (likely || compare != ScanCompare::Unknown)) {
            auto search = std::make_unique<MemorySearch>(temp_dir, list_limit);
            const auto status = search->First(source, regions, type, *query, progress, likely);
            if (status == ScanStatus::Ok) {
                searches.push_back(std::move(search));
            } else if (likely || status != ScanStatus::DiskFull) {
                Reset();
                return status;
            }
        }
        ++progress.part;
    }
    UpdateCount();
    return searches.empty() ? ScanStatus::GameGone : ScanStatus::Ok;
}

ScanStatus ValueSearch::Next(MemorySource& source, ScanCompare compare, std::string_view typed,
                             ScanProgress& progress) {
    can_undo = false;
    progress.part = 0;
    progress.parts = static_cast<u32>(searches.size());
    for (auto& search : searches) {
        search->FreeUndoFile();
    }
    bool read_any = false;
    bool gone = false;
    for (std::size_t i = 0; i < searches.size(); ++i) {
        auto& search = *searches[i];
        const auto query = QueryFor(search.Type(), compare, typed);
        const bool had_places = search.Count() != 0;
        const auto status = query ? search.Next(source, *query, progress) : ScanStatus::Ok;
        if (!query || status == ScanStatus::GameGone) {
            // (The few places of one type can be gone while the game still runs)
            gone |= query.has_value();
            search.DropAll();
        } else if (status != ScanStatus::Ok) {
            for (std::size_t done = 0; done < i; ++done) {
                searches[done]->Undo();
            }
            return status;
        } else {
            read_any |= had_places;
        }
        ++progress.part;
    }
    if (gone && !read_any) {
        for (auto& search : searches) {
            search->Undo();
        }
        return ScanStatus::GameGone;
    }
    can_undo = true;
    count_before = count;
    UpdateCount();
    return ScanStatus::Ok;
}

void ValueSearch::Undo() {
    if (can_undo) {
        for (auto& search : searches) {
            search->Undo();
        }
        can_undo = false;
        count = count_before;
    }
}

std::vector<ValueType> ValueSearch::Types() const {
    std::vector<ValueType> types;
    for (const auto& search : searches) {
        types.push_back(search->Type());
    }
    return types;
}

bool ValueSearch::IsShown(ValueType type, const MemorySearch::Item& item) const {
    /// The same place in the search for another type
    const auto in = [&](ValueType other) -> const MemorySearch::Item* {
        for (const auto& search : searches) {
            if (search->Type() != other) {
                continue;
            }
            const auto& list = search->List();
            const auto it = std::lower_bound(
                list.begin(), list.end(), item.address,
                [](const MemorySearch::Item& a, u64 address) { return a.address < address; });
            return it != list.end() && it->address == item.address ? &*it : nullptr;
        }
        return nullptr;
    };
    // Bits that make a float of an everyday size (a millionth to a billion) would be an odd
    // whole number, and the other way round. Both types go by what the 32-bit search read: the
    // value can change before the next type is searched, and then neither might show the place.
    const auto is_float = [](const MemorySearch::Item& whole) {
        const u32 exponent = static_cast<u32>(whole.previous) >> 23 & 0xFF;
        return exponent >= 107 && exponent <= 157;
    };
    switch (type) {
    case ValueType::S16:
        return !in(ValueType::S32); // A small 32-bit number is a 16-bit one too
    case ValueType::S32:
        return !is_float(item) || !in(ValueType::F32);
    case ValueType::F32: {
        const auto* const whole = in(ValueType::S32);
        return !whole || is_float(*whole);
    }
    default:
        return true;
    }
}

void ValueSearch::UpdateCount() {
    count = 0;
    for (const auto& search : searches) {
        const auto& list = search->List();
        count += list.empty() || searches.size() == 1
                     ? search->Count()
                     : static_cast<u64>(std::count_if(
                           list.begin(), list.end(), [&](const MemorySearch::Item& item) {
                               return IsShown(search->Type(), item);
                           }));
    }
}

std::vector<FoundPlace> ValueSearch::Results(std::size_t max) const {
    std::vector<const MemorySearch*> order;
    for (const auto& search : searches) {
        order.push_back(search.get());
    }
    std::stable_sort(order.begin(), order.end(),
                     [](const auto* a, const auto* b) { return a->Count() < b->Count(); });
    std::vector<FoundPlace> out;
    for (const auto* search : order) {
        if (search->List().empty()) {
            for (const u64 address : search->Results(max - out.size())) {
                out.push_back({address, search->Type()});
            }
        }
        for (const auto& item : search->List()) {
            if (out.size() == max) {
                break;
            }
            if (searches.size() == 1 || IsShown(search->Type(), item)) {
                out.push_back({item.address, search->Type()});
            }
        }
    }
    return out;
}

PointerSearchResult FindPointers(MemorySource& source,
                                 const std::vector<MemoryRegionExtents>& regions,
                                 const MemoryRegionExtents& main, u64 target,
                                 const PointerSearchOptions& options, ScanProgress& progress) {
    /// A node a pointer leads to, and how far past the pointer that is
    struct Link {
        u32 next{};
        u32 offset{};
    };
    struct Node {
        u64 address{};
        /// Its links, nearest first. An object can hold several pointers that lead on: any of
        /// them may be the one that is still there after a restart.
        std::size_t first_link{};
        u32 link_count{};
    };
    constexpr u32 MaxLinks = 32;
    constexpr std::size_t MaxLinksPerLevel = 8'000'000;
    constexpr std::size_t MaxPathsPerPlace = 200;
    const auto in_main = [&](u64 address) {
        return address >= main.base && address - main.base < main.size;
    };

    PointerSearchResult result;
    if (in_main(target)) {
        result.paths.push_back({target - main.base, {}, options.pointer_size});
        return result;
    }
    const u64 region_total = TotalSize(regions);
    progress.done = 0;
    progress.total = region_total * options.max_depth;

    // Backwards from the target: whatever points a little before a node leads to it. Each level
    // is one pass over the memory.
    std::vector<Node> nodes{{target, 0, 0}};
    std::vector<Link> links;
    const auto nearest = [&](std::size_t node) {
        return nodes[node].link_count != 0 ? links[nodes[node].first_link].offset : 0;
    };
    std::unordered_set<u64> seen{target};
    std::size_t level_begin = 0;
    std::vector<u64> buffer(ChunkSize / sizeof(u64));
    std::vector<u64> missing;
    constexpr std::size_t MaxPerLevel = 2'000'000;
    // Which pages a pointer has to lead to, hashed: rejects nearly every value at once
    constexpr u64 FilterBits = 1 << 22;
    std::vector<u64> filter(FilterBits / 64);

    for (u32 depth = 0; depth < options.max_depth; ++depth) {
        std::vector<std::pair<u64, std::size_t>> frontier;
        for (std::size_t i = level_begin; i < nodes.size(); ++i) {
            if (!in_main(nodes[i].address)) {
                frontier.emplace_back(nodes[i].address, i);
            }
        }
        if (frontier.empty()) {
            break;
        }
        if (frontier.size() > options.max_frontier) {
            // Objects are small: the nearest pointers are the likeliest
            std::nth_element(frontier.begin(), frontier.begin() + options.max_frontier,
                             frontier.end(), [&](const auto& a, const auto& b) {
                                 return nearest(a.second) < nearest(b.second);
                             });
            frontier.resize(options.max_frontier);
            result.truncated = true;
        }
        std::sort(frontier.begin(), frontier.end());
        std::fill(filter.begin(), filter.end(), 0);
        for (const auto& [address, node] : frontier) {
            const u64 lowest = address > options.max_offset ? address - options.max_offset : 0;
            for (u64 page = lowest / PageSize; page <= address / PageSize; ++page) {
                filter[(page % FilterBits) / 64] |= u64{1} << (page % 64);
            }
        }
        const u64 highest = frontier.back().first;
        const u64 lowest = frontier.front().first > options.max_offset
                               ? frontier.front().first - options.max_offset
                               : 1;

        level_begin = nodes.size();
        const std::size_t level_links = links.size();
        bool read_any = false;
        for (const auto& region : regions) {
            for (u64 offset = 0; offset < region.size; offset += ChunkSize) {
                if (progress.cancel) {
                    result.status = ScanStatus::Cancelled;
                    return result;
                }
                const u64 base = region.base + offset;
                const std::size_t size =
                    static_cast<std::size_t>(std::min<u64>(ChunkSize, region.size - offset));
                progress.done += size;
                // (Missing pages read as zero, which is no pointer)
                if (!ReadMapped(source, base, reinterpret_cast<u8*>(buffer.data()), size,
                                missing)) {
                    continue;
                }
                read_any = true;
                const bool wide = options.pointer_size == 8;
                for (std::size_t i = 0; i < size / options.pointer_size; ++i) {
                    u64 value = 0;
                    if (wide) {
                        value = buffer[i];
                    } else {
                        u32 half;
                        std::memcpy(&half, reinterpret_cast<const u8*>(buffer.data()) + i * 4, 4);
                        value = half;
                    }
                    if (value < lowest || value > highest) {
                        continue;
                    }
                    const u64 page = value / PageSize;
                    if ((filter[(page % FilterBits) / 64] >> (page % 64) & 1) == 0) {
                        continue;
                    }
                    auto it = std::lower_bound(
                        frontier.begin(), frontier.end(), value,
                        [](const auto& entry, u64 wanted) { return entry.first < wanted; });
                    if (it == frontier.end() || it->first - value > options.max_offset) {
                        continue;
                    }
                    const u64 address = base + i * options.pointer_size;
                    if (nodes.size() - level_begin >= MaxPerLevel ||
                        links.size() - level_links >= MaxLinksPerLevel) {
                        result.truncated = true;
                        continue;
                    }
                    if (!seen.insert(address).second) {
                        continue;
                    }
                    Node node{address, links.size(), 0};
                    for (; it != frontier.end() && it->first - value <= options.max_offset; ++it) {
                        if (node.link_count == MaxLinks) {
                            result.truncated = true;
                            break;
                        }
                        links.push_back({static_cast<u32>(it->second),
                                         static_cast<u32>(it->first - value)});
                        ++node.link_count;
                    }
                    nodes.push_back(node);
                }
            }
        }
        if (!read_any) {
            result.status = ScanStatus::GameGone;
            return result;
        }
        for (std::size_t i = level_begin; i < nodes.size(); ++i) {
            if (!in_main(nodes[i].address)) {
                continue;
            }
            // Every way from this place to the target
            PointerPath path{nodes[i].address - main.base, {}, options.pointer_size};
            const std::size_t limit = result.paths.size() + MaxPathsPerPlace;
            const auto follow = [&](const auto& self, std::size_t at) -> void {
                if (at == 0) {
                    result.paths.push_back(path);
                    return;
                }
                for (u32 link = 0; link < nodes[at].link_count; ++link) {
                    if (result.paths.size() >= limit) {
                        result.truncated = true;
                        return;
                    }
                    const Link next = links[nodes[at].first_link + link];
                    path.offsets.push_back(next.offset);
                    self(self, next.next);
                    path.offsets.pop_back();
                }
            };
            follow(follow, i);
            if (result.paths.size() >= options.max_results * 20) {
                result.truncated = true;
                break;
            }
        }
        if (result.paths.size() >= options.max_results) {
            break;
        }
    }
    std::stable_sort(result.paths.begin(), result.paths.end(),
                     [](const PointerPath& a, const PointerPath& b) {
                         const auto sum = [](const PointerPath& path) {
                             u64 total = 0;
                             for (const u32 offset : path.offsets) {
                                 total += offset;
                             }
                             return total;
                         };
                         return a.offsets.size() != b.offsets.size()
                                    ? a.offsets.size() < b.offsets.size()
                                    : sum(a) < sum(b);
                     });
    if (result.paths.size() > options.max_results) {
        result.paths.resize(options.max_results);
        result.truncated = true;
    }
    progress.done = progress.total.load();
    return result;
}

std::optional<u64> ResolvePointer(MemorySource& source, u64 main_base, const PointerPath& path) {
    u64 address = main_base + path.main_offset;
    for (const u32 offset : path.offsets) {
        u64 value = 0;
        if (!source.Read(address, &value, path.pointer_size) || value == 0) {
            return std::nullopt;
        }
        address = value + offset;
    }
    return address;
}

std::string FormatPointer(const PointerPath& path) {
    std::string out = "main+" + ShortHex(path.main_offset);
    for (const u32 offset : path.offsets) {
        out = "[" + out + "]+" + ShortHex(offset);
    }
    return out;
}

std::string PointerCheat(const PointerPath& path, ValueType type, ValueBits value) {
    if (path.offsets.empty()) {
        return StaticCheat(CheatRegion::Main, path.main_offset, type, value).value_or("");
    }
    // Register F follows the pointers:
    // 5T0F00AA AAAAAAAA: F = [main + A], 5T0F1000 AAAAAAAA: F = [F + A], 7T0F0000 VVVVVVVV: F += V
    const std::string width = std::to_string(path.pointer_size);
    std::string out = "5" + width + "0F00" + Hex8(path.main_offset >> 32).substr(6) + " " +
                      Hex8(path.main_offset) + "\n";
    if (path.pointer_size == 8) {
        for (std::size_t i = 0; i + 1 < path.offsets.size(); ++i) {
            out += "580F1000 " + Hex8(path.offsets[i]) + "\n";
        }
        if (path.offsets.back() != 0) {
            out += "780F0000 " + Hex8(path.offsets.back()) + "\n";
        }
    } else {
        // A 4-byte load leaves the register's upper half as it was; a 4-byte addition clears it
        for (std::size_t i = 0; i < path.offsets.size(); ++i) {
            out += i == 0 ? "" : "540F1000 00000000\n";
            out += "740F0000 " + Hex8(path.offsets[i]) + "\n";
        }
    }
    // 6T0F0000 VVVVVVVV VVVVVVVV: [F] = V
    out += "6" + std::to_string(ValueSize(type)) + "0F0000 " + Hex8(value >> 32) + " " +
           Hex8(value) + "\n";
    return out;
}

std::optional<std::string> StaticCheat(CheatRegion region, u64 offset, ValueType type,
                                       ValueBits value) {
    if (offset >= u64{1} << 40) {
        return std::nullopt;
    }
    // 0TMR00AA AAAAAAAA VVVVVVVV (VVVVVVVV): [region + R + A] = V, with R = register F set to
    // zero first (400F0000), as another cheat may have left something in any register
    std::string out = "400F0000 00000000 00000000\n0" + std::to_string(ValueSize(type)) +
                      std::to_string(static_cast<u32>(region)) + "F00" +
                      Hex8(offset >> 32).substr(6) + " " + Hex8(offset) + " ";
    if (ValueSize(type) == 8) {
        out += Hex8(value >> 32) + " ";
    }
    return out + Hex8(value) + "\n";
}

std::string UniqueCheatName(std::string_view file_text, std::string_view wanted) {
    std::string name;
    for (const char c : Trim(wanted)) {
        if (c == '[' || c == '{') {
            name += '(';
        } else if (c == ']' || c == '}') {
            name += ')';
        } else if (static_cast<unsigned char>(c) >= 0x20) {
            name += c;
        }
    }
    if (name.empty()) {
        name = "Cheat";
    }
    std::string unique = name;
    for (u32 i = 2; file_text.find("[" + unique + "]") != std::string_view::npos; ++i) {
        unique = name + " (" + std::to_string(i) + ")";
    }
    return unique;
}

std::string AppendCheat(std::string_view file_text, std::string_view name, std::string_view code) {
    std::string out{file_text};
    if (!out.empty()) {
        out += out.ends_with('\n') ? "\n" : "\n\n";
    }
    out += '[';
    out += name;
    out += "]\n";
    out += code;
    return out;
}

} // namespace Core::Memory
