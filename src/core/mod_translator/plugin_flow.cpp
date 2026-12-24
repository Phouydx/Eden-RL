// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <queue>

#include "core/mod_translator/plugin_flow.h"

// How this works: every register and every remembered memory cell holds a set of alternatives. One
// alternative is a number plus a sum of symbols: the game's base, the plugin's base, the stack, an
// argument of the function, something loaded from memory, or an unknown. Functions are followed one
// at a time with symbols for their arguments, and what they do with those is replayed at each call.

namespace ModTranslator {
namespace {

using Arm64::Kind;
using Arm64::Op;
using Arm64::Reg;
using Arm64::Sp;
using Arm64::Vec;
using Arm64::Zr;
using s64 = std::int64_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using u8 = std::uint8_t;
using Clock = std::chrono::steady_clock;

constexpr std::size_t MaxAlternatives = 24;
constexpr std::size_t MaxUnion = 3 * MaxAlternatives;
constexpr s64 AddressLimit = 0x6000000; // no game program is larger
constexpr s64 SmallOffset = 0x1000;     // a field of an object rather than an address

constexpr s64 Add64(s64 a, s64 b) {
    return static_cast<s64>(static_cast<u64>(a) + static_cast<u64>(b));
}
constexpr s64 Mul64(s64 a, s64 b) {
    return static_cast<s64>(static_cast<u64>(a) * static_cast<u64>(b));
}
// Empty when `a` is not a multiple of `b`.
constexpr std::optional<s64> Divide(s64 a, s64 b) {
    if (b == -1)
        return Mul64(a, -1);
    return a % b == 0 ? std::optional{a / b} : std::nullopt;
}
constexpr u64 LowBits(unsigned bits) {
    return bits >= 64 ? ~0ull : (1ull << bits) - 1;
}

// Origins are packed, because every alternative carries one.
u64 Pack(Origin::Kind kind, u32 address, u32 size = 0, u32 second = 0) {
    return static_cast<u64>(kind) << 61 | static_cast<u64>(size) << 56 |
           static_cast<u64>(second) << 28 | address;
}
Origin Unpack(u64 packed) {
    return {static_cast<Origin::Kind>(packed >> 61), static_cast<u8>(packed >> 56 & 31),
            static_cast<u32>(packed & 0xFFFFFFF), static_cast<u32>(packed >> 28 & 0xFFFFFFF)};
}

template <typename T, typename Hash>
class Interner {
public:
    u32 Get(const T& item) {
        if (items.size() * 2 >= slots.size())
            Grow();
        std::size_t at = Hash{}(item) & (slots.size() - 1);
        while (slots[at] != Empty) {
            if (items[slots[at]] == item)
                return slots[at];
            at = (at + 1) & (slots.size() - 1);
        }
        slots[at] = static_cast<u32>(items.size());
        items.push_back(item);
        return slots[at];
    }
    const T& operator[](u32 id) const {
        return items[id];
    }

private:
    static constexpr u32 Empty = ~0u;

    void Grow() {
        slots.assign(std::max<std::size_t>(1024, slots.size() * 2), Empty);
        for (u32 id = 0; id < items.size(); ++id) {
            std::size_t at = Hash{}(items[id]) & (slots.size() - 1);
            while (slots[at] != Empty)
                at = (at + 1) & (slots.size() - 1);
            slots[at] = id;
        }
    }

    std::vector<u32> slots;
    std::deque<T> items; // references stay valid
};

constexpr u64 Mix(u64 hash, u64 value) {
    hash = (hash ^ value) * 0x9E3779B97F4A7C15ull;
    return hash ^ (hash >> 29);
}

struct Atom {
    enum class Kind : u8 { Game, Alias, Self, Stack, Param, Load, Unknown, Loop };
    Kind kind{};
    u8 size{};
    u32 terms{};
    s64 a{};
    s64 b{};
    bool operator==(const Atom&) const = default;
};
struct AtomHash {
    std::size_t operator()(const Atom& x) const {
        return Mix(
            Mix(Mix(static_cast<u64>(x.kind) << 40 | static_cast<u64>(x.size) << 32 | x.terms,
                    static_cast<u64>(x.a)),
                static_cast<u64>(x.b)),
            1);
    }
};

struct Term {
    u32 atom;
    s64 times;
    bool operator==(const Term&) const = default;
};
struct Terms {
    std::vector<Term> list; // sorted by atom
    s64 base{};             // how often the game's base is in it
    s64 self{};
    s64 stack{};
    bool param{}; // anywhere, also inside a load
    bool load{};
    u8 depth{};
    bool operator==(const Terms& other) const {
        return list == other.list;
    }
};
struct TermsHash {
    std::size_t operator()(const Terms& x) const {
        u64 hash = x.list.size();
        for (const auto& term : x.list)
            hash = Mix(Mix(hash, term.atom), static_cast<u64>(term.times));
        return hash;
    }
};

struct Alt {
    s64 o{};
    u32 t{};
    u64 p{};
    auto operator<=>(const Alt&) const = default;
};
using Alts = std::vector<Alt>; // sorted, no repeats
struct AltsHash {
    std::size_t operator()(const Alts& x) const {
        u64 hash = x.size();
        for (const auto& alt : x)
            hash = Mix(Mix(Mix(hash, static_cast<u64>(alt.o)), alt.t), alt.p);
        return hash;
    }
};

// Something stored: a value, or a reference to memory that was copied without looking at it.
struct Content {
    enum class Kind : u8 { Lost, Value, Copy };
    Kind kind{};
    u32 id{}; // value, or the terms of the address
    s64 o{};
    auto operator<=>(const Content&) const = default;
};
struct Piece {
    u8 at{};
    u8 size{};
    Content content{};
    auto operator<=>(const Piece&) const = default;
};
using Pieces = std::vector<Piece>;
struct PiecesHash {
    std::size_t operator()(const Pieces& x) const {
        u64 hash = x.size();
        for (const auto& p : x)
            hash = Mix(Mix(hash, static_cast<u64>(p.at) << 48 | static_cast<u64>(p.size) << 40 |
                                     static_cast<u64>(p.content.kind) << 32 | p.content.id),
                       static_cast<u64>(p.content.o));
        return hash;
    }
};

struct Cell {
    u32 t;
    s64 o;
    u8 size;
    Content content;
};

struct State {
    std::array<u32, 33> r{};
    std::array<u32, 32> v{};
    std::vector<Cell> memory; // sorted by (t, o)

    auto Lower(u32 t, s64 o) {
        return std::ranges::lower_bound(memory, std::pair{t, o}, {},
                                        [](const Cell& c) { return std::pair{c.t, c.o}; });
    }
    Cell* Find(u32 t, s64 o) {
        const auto it = Lower(t, o);
        return it != memory.end() && it->t == t && it->o == o ? &*it : nullptr;
    }
    void Erase(u32 t, s64 o) {
        const auto it = Lower(t, o);
        if (it != memory.end() && it->t == t && it->o == o)
            memory.erase(it);
    }
    void Set(u32 t, s64 o, u8 size, Content content) {
        const auto it = Lower(t, o);
        if (it != memory.end() && it->t == t && it->o == o) {
            it->size = size;
            it->content = content;
        } else {
            memory.insert(it, Cell{t, o, size, content});
        }
    }
};

// What a function does with things only its callers know.
struct Effect {
    enum class Type : u8 { Use, Hook, Global, Step };
    Type type{};
    u8 kind{};
    u8 size{};
    bool own{};
    bool has_value{};
    u32 site{};
    s64 o{};
    u32 t{};
    u64 p{};
    s64 o2{};
    u32 t2{};
    u64 p2{};
    s64 times{};
    u32 value{};
    auto operator<=>(const Effect&) const = default;
};

struct Bound {
    u32 atom{};
    u32 function{}; // for arguments, whose symbols are shared
    auto operator<=>(const Bound&) const = default;
};

struct Found {
    std::set<GameUse> uses;
    std::set<GameStep> steps;
    std::set<Effect> effects;
    std::set<u32> loose;
    std::set<u64> plain;
    std::map<Bound, s64> bounds;

    void Merge(const Found& other) {
        uses.insert(other.uses.begin(), other.uses.end());
        steps.insert(other.steps.begin(), other.steps.end());
        effects.insert(other.effects.begin(), other.effects.end());
        loose.insert(other.loose.begin(), other.loose.end());
        plain.insert(other.plain.begin(), other.plain.end());
    }
};

struct ParamCell {
    u32 param;
    s64 o;
    u8 size;
    auto operator<=>(const ParamCell&) const = default;
};

struct Summary {
    std::array<u32, 2> returns{}; // 0 when unknown
    std::set<Effect> effects;
    std::array<u8, 9> param_uses{};
    std::map<ParamCell, Content> stores;
    std::set<u32> wild; // arguments written through in ways not followed
    u16 live{};
    bool operator==(const Summary&) const = default;
};

struct Function {
    u32 entry{};
    std::map<u32, u32> blocks; // first to last instruction
    std::map<u32, std::vector<u32>> next;
    std::unordered_map<u32, u32> order; // reverse post-order
    std::vector<u32> by_order;
    std::set<u32> calls;
    Summary summary;
    Found found;
    bool done{};
};

constexpr std::array<GameUse::Kind, 4> ParamUseKinds{GameUse::Kind::Read, GameUse::Kind::Write,
                                                     GameUse::Kind::Call, GameUse::Kind::Hook};
constexpr u8 UseBit(GameUse::Kind kind) {
    return static_cast<u8>(1u << static_cast<unsigned>(kind));
}

bool Holds(u8 condition, s64 a, s64 b, bool& known) {
    known = true;
    switch (condition) {
    case 0:
        return a == b;
    case 1:
        return a != b;
    case 2:
        return static_cast<u64>(a) >= static_cast<u64>(b);
    case 3:
        return static_cast<u64>(a) < static_cast<u64>(b);
    case 8:
        return static_cast<u64>(a) > static_cast<u64>(b);
    case 9:
        return static_cast<u64>(a) <= static_cast<u64>(b);
    case 10:
        return a >= b;
    case 11:
        return a < b;
    case 12:
        return a > b;
    case 13:
        return a <= b;
    default:
        known = false;
        return false;
    }
}

class Flow {
public:
    Flow(const PluginModule& plugin, const StartupState& startup, Clock::time_point deadline_)
        : N{plugin}, deadline{deadline_} {
        terms.Get({});
        alternatives.Get({});
        pieces.Get({});
        game = Single({Atom::Kind::Game});
        alias = Single({Atom::Kind::Alias});
        self = Single({Atom::Kind::Self});
        stack = Single({Atom::Kind::Stack});
        zero = Number(0);
        for (const auto& [cell, base] : startup.bases)
            globals[cell][8] = {{0, base == StartupState::Base::Game ? game : alias,
                                 Pack(Origin::Kind::Variable, cell)}};
        for (const auto& [cell, value] : startup.values) {
            if (!startup.bases.contains(cell))
                globals[cell][value.size].insert({value.value, value.pointer ? self : 0,
                                                  Pack(Origin::Kind::Data, cell, value.size)});
        }
        FindFunctions();
    }

    PluginFlow Run() {
        PluginFlow out;
        out.functions = functions.size();
        Solve();
        out.finished = !expired;
        if (expired)
            return out;
        for (const auto& [entry, function] : functions) {
            const auto& found = function.found;
            out.uses.insert(found.uses.begin(), found.uses.end());
            out.steps.insert(found.steps.begin(), found.steps.end());
            out.loose.insert(found.loose.begin(), found.loose.end());
            for (const u64 origin : found.plain)
                out.plain.insert(Unpack(origin));
            for (const auto& effect : found.effects)
                ExpandTables(effect, entry, out);
        }
        return out;
    }

private:
    // ---- Finding the functions

    void FindFunctions() {
        std::set<s64> refs;
        std::unordered_map<Reg, std::pair<u32, s64>> last;
        if (N.init)
            entries.insert(*N.init);
        for (u32 pc = 0; pc < N.code_end; pc += 4) {
            const Op& op = N.At(pc);
            if (op.kind == Kind::Call && op.imm >= 0 && op.imm < N.code_end) {
                entries.insert(static_cast<u32>(op.imm));
            } else if (op.kind == Kind::Address) {
                last[op.r[0]] = {pc, op.imm};
                const bool jump_table =
                    op.imm > pc && op.imm <= pc + 24 && N.At(op.imm - 4).kind == Kind::BranchReg;
                if (!jump_table)
                    refs.insert(op.imm);
                if (op.imm % 0x1000 == 0)
                    pages.insert(op.imm);
            } else if (op.kind == Kind::AddImm) {
                if (const auto it = last.find(op.r[1]);
                    it != last.end() && pc - it->second.first < 64)
                    refs.insert(it->second.second + op.imm);
            }
        }
        std::set<s64> stored;
        for (const auto& [cell, value] : N.pointers)
            stored.insert(value);
        const auto is_code = [&](s64 address) {
            return address > 0 && address < N.code_end && address % 4 == 0 &&
                   N.At(address).kind != Kind::Undefined;
        };
        for (const auto* from : {&refs, &stored}) {
            for (const s64 address : *from) {
                if (is_code(address))
                    code_pointers.insert(address);
            }
        }
        std::set<s64> found_objects;
        for (const s64 address : refs) {
            if (address >= N.code_end && !pages.contains(address))
                found_objects.insert(address);
        }
        for (const s64 address : stored) {
            if (address >= N.code_end)
                found_objects.insert(address);
        }
        for (const auto& [cell, sizes] : globals)
            found_objects.insert(cell);
        objects.assign(found_objects.begin(), found_objects.end());

        entries.insert(N.functions.begin(), N.functions.end());
        for (const s64 address : code_pointers) {
            if (stored.contains(address) || FollowsAnEnd(address))
                entries.insert(static_cast<u32>(address));
        }
        std::vector<bool> seen(N.code_end / 4);
        const std::vector<u32> known{entries.begin(), entries.end()};
        for (const u32 entry : known)
            Explore(entry, seen, false);
        // Code no known path reaches: start new functions there.
        for (u32 pc = 0; pc < N.code_end; pc += 4) {
            const Kind kind = N.At(pc).kind;
            if (seen[pc / 4] || kind == Kind::Undefined || kind == Kind::Nop || kind == Kind::Stop)
                continue;
            entries.insert(pc);
            Explore(pc, seen, true);
        }
    }

    bool FollowsAnEnd(s64 address) const {
        switch (N.At(address - 4).kind) {
        case Kind::Return:
        case Kind::Branch:
        case Kind::BranchReg:
        case Kind::Undefined:
        case Kind::Nop:
        case Kind::Stop:
        case Kind::Call:
            return true;
        default:
            return false;
        }
    }

    void Explore(u32 entry, std::vector<bool>& all_seen, bool stop_at_seen) {
        if (functions.contains(entry))
            return;
        std::set<u32> seen;
        std::set<u32> leads{entry};
        std::vector<s64> todo{entry};
        std::unordered_map<u32, std::vector<u32>> next;
        Function function;
        function.entry = entry;
        while (!todo.empty()) {
            s64 at = todo.back();
            todo.pop_back();
            while (at >= 0 && at < N.code_end && !seen.contains(static_cast<u32>(at))) {
                const u32 pc = static_cast<u32>(at);
                const Op& op = N.At(pc);
                seen.insert(pc);
                if (op.kind == Kind::Undefined || (stop_at_seen && all_seen[pc / 4])) {
                    next[pc] = {};
                    break;
                }
                const u32 after = pc + 4;
                const u32 target = static_cast<u32>(op.imm);
                const bool inside = op.imm >= 0 && op.imm < N.code_end;
                if (op.kind == Kind::Call) {
                    if (inside)
                        function.calls.insert(target);
                    if (entries.contains(after)) {
                        next[pc] = {};
                        break;
                    }
                } else if (op.kind == Kind::Branch) {
                    if (!inside) {
                        next[pc] = {};
                    } else if (entries.contains(target) && target != entry) {
                        function.calls.insert(target);
                        next[pc] = {};
                    } else {
                        next[pc] = {target};
                        leads.insert(target);
                        todo.push_back(target);
                    }
                    break;
                } else if (op.kind == Kind::CondBranch) {
                    if (!inside) {
                        next[pc] = {after};
                        leads.insert(after);
                        todo.push_back(after);
                        break;
                    }
                    next[pc] = {after, target};
                    leads.insert({after, target});
                    todo.push_back(target);
                    todo.push_back(after);
                    break;
                } else if (op.kind == Kind::Return || op.kind == Kind::Stop) {
                    next[pc] = {};
                    break;
                } else if (op.kind == Kind::BranchReg) {
                    const auto targets = JumpTable(pc);
                    next[pc] = targets;
                    leads.insert(targets.begin(), targets.end());
                    todo.insert(todo.end(), targets.begin(), targets.end());
                    break;
                }
                at = after;
            }
        }
        for (const u32 lead : leads) {
            if (!seen.contains(lead))
                continue;
            u32 pc = lead;
            const auto ends = [&](u32 at) {
                return next.contains(at) || !seen.contains(at + 4) ||
                       (leads.contains(at + 4) && seen.contains(at + 4));
            };
            while (!ends(pc))
                pc += 4;
            function.blocks[lead] = pc;
            if (const auto it = next.find(pc); it != next.end())
                function.next[lead] = it->second;
            else if (seen.contains(pc + 4))
                function.next[lead] = {pc + 4};
            else
                function.next[lead] = {};
            std::erase_if(function.next[lead], [&](u32 to) { return !seen.contains(to); });
        }
        Order(function);
        for (const u32 pc : seen)
            all_seen[pc / 4] = true;
        functions.emplace(entry, std::move(function));
    }

    static void Order(Function& function) {
        std::vector<u32> finished;
        std::set<u32> visited{function.entry};
        std::vector<std::pair<u32, std::size_t>> path{{function.entry, 0}};
        while (!path.empty()) {
            auto& [block, at] = path.back();
            const auto& next = function.next[block];
            if (at == next.size()) {
                finished.push_back(block);
                path.pop_back();
                continue;
            }
            const u32 to = next[at++];
            if (visited.insert(to).second)
                path.emplace_back(to, 0);
        }
        std::ranges::reverse(finished);
        for (u32 i = 0; i < finished.size(); ++i)
            function.order[finished[i]] = i;
        function.by_order = std::move(finished);
    }

    // A constant plugin address in a register, by looking back through straight code.
    std::optional<s64> LookBack(s64 pc, Reg reg, unsigned count) const {
        s64 add = 0;
        for (s64 at = pc - 4; at >= 0 && at > pc - 4 * static_cast<s64>(count); at -= 4) {
            const Op& op = N.At(at);
            if (!Arm64::Writes(op).Has(reg))
                continue;
            if (op.kind == Kind::Address)
                return op.imm + add;
            if (op.kind == Kind::AddImm)
                add += op.imm;
            else if (op.kind != Kind::Move)
                return std::nullopt;
            reg = op.r[1];
        }
        return std::nullopt;
    }

    std::vector<u32> JumpTable(u32 pc) const {
        const auto writer = [&](s64 from, s64 stop, Reg reg) -> std::optional<s64> {
            for (s64 at = from; at > std::max<s64>(0, stop); at -= 4) {
                if (Arm64::Writes(N.At(at)).Has(reg))
                    return at;
            }
            return std::nullopt;
        };
        const auto sum = writer(s64{pc} - 4, s64{pc} - 40, N.At(pc).r[0]);
        if (!sum || N.At(*sum).kind != Kind::AddReg || N.At(*sum).scale <= 0)
            return {};
        const Op& add = N.At(*sum);
        const u32 word = static_cast<u32>(N.Value(static_cast<u32>(*sum), 4));
        const bool extends_sign = (word >> 21 & 1) == 0 || (word >> 13 & 4) != 0;
        for (const auto& [anchor, entry, scale] :
             {std::tuple{add.r[1], add.r[2], add.scale}, std::tuple{add.r[2], add.r[1], s64{1}}}) {
            const auto load = writer(*sum - 4, *sum - 60, entry);
            if (!load || N.At(*load).kind != Kind::LoadReg || N.At(*load).size > 4)
                continue;
            const auto table = LookBack(*load, N.At(*load).r[1], 4000);
            const auto start = LookBack(*sum, anchor, 400);
            if (!table || !start || *table < 0)
                continue;
            const u8 size = N.At(*load).size;
            s64 count = 0;
            for (s64 at = *load - 4; at > std::max<s64>(0, *load - 120); at -= 4) {
                const Op& compare = N.At(at);
                if (compare.kind == Kind::Compare && compare.r[2] == Arm64::NoReg &&
                    compare.imm >= 0) {
                    count = compare.imm + 1;
                    break;
                }
            }
            std::set<u32> targets;
            for (s64 i = 0; i < std::min<s64>(count, 2048); ++i) {
                const s64 cell = *table + i * size;
                if (cell + size > N.file_end)
                    break;
                u64 value = N.Value(static_cast<u32>(cell), size);
                if ((extends_sign || size == 4) && (value >> (size * 8 - 1) & 1) != 0)
                    value |= ~LowBits(size * 8);
                const s64 target = Add64(*start, Mul64(static_cast<s64>(value), scale));
                if (target < 0 || target >= N.code_end || target % 4 != 0 ||
                    N.At(target).kind == Kind::Undefined)
                    break;
                targets.insert(static_cast<u32>(target));
            }
            if (!targets.empty())
                return {targets.begin(), targets.end()};
        }
        return {};
    }

    // ---- Values

    u32 Single(const Atom& atom) {
        return MakeTerms({{atoms.Get(atom), 1}});
    }
    u32 MakeTerms(std::vector<Term> list) {
        Terms t;
        t.list = std::move(list);
        for (const auto& [id, times] : t.list) {
            const Atom& atom = atoms[id];
            switch (atom.kind) {
            case Atom::Kind::Game:
            case Atom::Kind::Alias:
                t.base += times;
                break;
            case Atom::Kind::Self:
                t.self = times;
                break;
            case Atom::Kind::Stack:
                t.stack = times;
                break;
            case Atom::Kind::Param:
                t.param = true;
                break;
            case Atom::Kind::Load: {
                const auto& inner = terms[atom.terms];
                t.load = true;
                t.param |= inner.param;
                if (inner.stack != 0)
                    t.stack += 1000; // never equal to the plain stack pointer
                t.depth = std::max<u8>(t.depth, static_cast<u8>(inner.depth + 1));
                break;
            }
            default:
                break;
            }
        }
        return terms.Get(t);
    }
    u32 AddTerms(u32 a, u32 b, s64 times) {
        if (b == 0 || times == 0)
            return a;
        const u64 key = Mix(static_cast<u64>(a) << 32 | b, static_cast<u64>(times));
        auto& memo = sums[key % sums.size()];
        if (memo.a == a && memo.b == b && memo.times == times)
            return memo.result;
        std::vector<Term> list;
        const auto& x = terms[a].list;
        const auto& y = terms[b].list;
        auto i = x.begin();
        auto j = y.begin();
        while (i != x.end() || j != y.end()) {
            if (j == y.end() || (i != x.end() && i->atom < j->atom)) {
                list.push_back(*i++);
            } else if (i == x.end() || j->atom < i->atom) {
                list.push_back({j->atom, Mul64(j->times, times)});
                ++j;
            } else {
                if (const s64 sum = Add64(i->times, Mul64(j->times, times)); sum != 0)
                    list.push_back({i->atom, sum});
                ++i;
                ++j;
            }
        }
        const u32 result = MakeTerms(std::move(list));
        memo = {a, b, times, result};
        return result;
    }
    // The one symbol of these terms, if it stands there once and alone.
    const Atom* Only(u32 t) const {
        const auto& list = terms[t].list;
        return list.size() == 1 && list[0].times == 1 ? &atoms[list[0].atom] : nullptr;
    }
    const Atom* OnlyParam(u32 t) const {
        const auto* atom = Only(t);
        return atom != nullptr && atom->kind == Atom::Kind::Param ? atom : nullptr;
    }
    bool IsGame(u32 t) const {
        return t == game || t == alias;
    }
    s64 TimesOf(u32 t, u32 atom) const {
        for (const auto& term : terms[t].list) {
            if (term.atom == atom)
                return term.times;
        }
        return 0;
    }

    u32 Value(Alts alts) {
        std::ranges::sort(alts);
        const auto repeated = std::ranges::unique(alts);
        alts.erase(repeated.begin(), repeated.end());
        return alternatives.Get(alts);
    }
    u32 Number(s64 value, u64 origin = 0) {
        return alternatives.Get({{value, 0, origin}});
    }
    u32 Unknown(s64 a, s64 b = -1) {
        Atom atom{Atom::Kind::Unknown};
        atom.a = a;
        atom.b = b;
        return alternatives.Get({{0, Single(atom), 0}});
    }
    u32 Limited(Alts alts, s64 pc, s64 key = -1, std::size_t limit = MaxUnion) {
        const u32 value = Value(std::move(alts));
        return alternatives[value].size() <= limit ? value : Unknown(pc, key);
    }
    u32 Union(u32 a, u32 b) {
        if (a == b)
            return a;
        Alts all = alternatives[a];
        const auto& more = alternatives[b];
        all.insert(all.end(), more.begin(), more.end());
        return Value(std::move(all));
    }
    std::optional<s64> AsNumber(u32 value) const {
        const auto& alts = alternatives[value];
        return alts.size() == 1 && alts[0].t == 0 ? std::optional{alts[0].o} : std::nullopt;
    }

    struct Note {
        GameStep::Slot slot{};
        bool own{};
        bool enabled{true};
    };

    u32 Add(u32 a, u32 b, s64 times, u32 pc, Note note) {
        const auto& x = alternatives[a];
        const auto& y = alternatives[b];
        if (x.size() * y.size() > 256)
            return Unknown(pc);
        Alts out;
        out.reserve(x.size() * y.size());
        for (const auto& l : x) {
            for (const auto& r : y) {
                const u32 t = AddTerms(l.t, r.t, times);
                if (terms[t].list.size() > 4)
                    return Unknown(pc);
                const bool base_left = terms[l.t].base != 0;
                const bool base_right = terms[r.t].base != 0;
                const u64 origin = base_left && !base_right   ? r.p
                                   : base_right && !base_left ? l.p
                                   : l.p != 0                 ? l.p
                                                              : r.p;
                if (note.enabled)
                    NoteStep(pc, note, l, r, times);
                out.push_back({Add64(l.o, Mul64(times, r.o)), t, origin});
            }
        }
        return Limited(std::move(out), pc);
    }

    // ---- Memory

    std::optional<u32> Static(s64 address, unsigned size, bool watch) {
        if (address < 0 || address + size > N.end)
            return std::nullopt;
        const u32 at = static_cast<u32>(address);
        const auto pointer = size == 8 ? N.pointers.find(at) : N.pointers.end();
        const auto from_file = [&] {
            if (pointer != N.pointers.end())
                return Alt{pointer->second, self, Pack(Origin::Kind::Data, at, 8)};
            return Alt{static_cast<s64>(N.Value(at, size)), 0, Pack(Origin::Kind::Data, at, size)};
        };
        const bool import = N.imports.contains(at);
        if (at < N.data_start) {
            if (import || address + size > N.file_end)
                return std::nullopt;
            return Value({from_file()});
        }
        if (watch)
            readers[at].insert(current->entry);
        Alts out;
        const auto add_part = [&](u32 cell, unsigned shift) {
            const auto it = globals.find(cell);
            if (it == globals.end())
                return;
            const auto whole = it->second.find(8);
            if (whole == it->second.end())
                return;
            for (const auto& alt : whole->second) {
                if (alt.t == 0)
                    out.push_back(
                        {static_cast<s64>(static_cast<u64>(alt.o) >> shift & LowBits(size * 8)), 0,
                         alt.p});
                else if (shift == 0)
                    out.push_back(alt);
            }
        };
        if (const auto it = globals.find(at); it != globals.end()) {
            if (const auto same = it->second.find(static_cast<u8>(size)); same != it->second.end())
                out.assign(same->second.begin(), same->second.end());
            else if (size < 8)
                add_part(at, 0);
        } else if (size == 4 && at % 8 == 4) {
            add_part(at - 4, 32);
        }
        if (import)
            return out.empty() ? std::nullopt : std::optional{Value(std::move(out))};
        const Alt initial = from_file();
        if (initial.t != 0 || initial.o != 0 || out.empty())
            out.push_back(initial);
        return Value(std::move(out));
    }

    // Bytes [shift, shift + size) of something stored with `stored` bytes.
    u32 Cut(const Content& content, unsigned stored, unsigned shift, unsigned size, State& state,
            s64 pc, s64 key) {
        if (content.kind == Content::Kind::Lost)
            return Unknown(pc, key);
        if (content.kind == Content::Kind::Copy)
            return LoadOne(content.o + shift, content.id, size, state, pc, key);
        if (shift == 0 && size == stored)
            return content.id;
        Alts out;
        for (const auto& alt : alternatives[content.id]) {
            const auto* only = Only(alt.t);
            if (alt.t == 0) {
                out.push_back(
                    {static_cast<s64>(static_cast<u64>(alt.o) >> (8 * shift) & LowBits(8 * size)),
                     0, alt.p});
            } else if (shift == 0 && terms[alt.t].list.size() == 1 && !terms[alt.t].load) {
                out.push_back(alt);
            } else if (only != nullptr && only->kind == Atom::Kind::Load && alt.o == 0) {
                out.push_back({0, LoadTerm(only->a + shift, only->terms, size), alt.p});
            } else {
                return Unknown(pc, key);
            }
        }
        return Value(std::move(out));
    }
    u32 CutValue(u32 value, unsigned shift, unsigned size, State& state, s64 pc, s64 key = -1) {
        return Cut({Content::Kind::Value, value, 0}, 8, shift, size, state, pc, key);
    }
    u32 LoadTerm(s64 o, u32 t, unsigned size) {
        Atom atom{Atom::Kind::Load, static_cast<u8>(size), t};
        atom.a = o;
        return Single(atom);
    }

    u32 LoadOne(s64 o, u32 t, unsigned size, State& state, s64 pc, s64 key) {
        if (t == self) {
            const auto value = Static(o, size, true);
            return value ? *value : Unknown(pc, key);
        }
        for (const s64 before : {0, 4, 8, 12}) {
            const Cell* cell = state.Find(t, o - before);
            if (cell != nullptr && cell->size >= before + size) {
                const Cell found = *cell;
                return Cut(found.content, found.size, static_cast<unsigned>(before), size, state,
                           pc, key);
            }
        }
        if (size == 8) {
            const Cell* low = state.Find(t, o);
            const Cell* high = state.Find(t, o + 4);
            if (low != nullptr && high != nullptr && low->size == 4 && high->size == 4 &&
                low->content.kind == Content::Kind::Value &&
                high->content.kind == Content::Kind::Value) {
                const auto a = AsNumber(low->content.id);
                const auto b = AsNumber(high->content.id);
                if (a && b)
                    return Number(static_cast<s64>((static_cast<u64>(*a) & 0xFFFFFFFF) |
                                                   static_cast<u64>(*b) << 32),
                                  alternatives[low->content.id][0].p);
            }
        }
        const Terms& info = terms[t];
        const u32 stack_atom = terms[stack].list[0].atom;
        if (info.list.size() == 2 && TimesOf(t, stack_atom) == 1) {
            // An array on the stack, read with a changing index.
            const Term index = info.list[0].atom == stack_atom ? info.list[1] : info.list[0];
            const auto kind = atoms[index.atom].kind;
            const auto bound = bounds.find({index.atom, 0});
            const s64 count = std::min<s64>(bound == bounds.end() ? 64 : bound->second, 64);
            if ((kind == Atom::Kind::Loop || kind == Atom::Kind::Unknown) &&
                index.times >= static_cast<s64>(size) && index.times <= 256) {
                Alts out;
                for (s64 row = 0; row < count; ++row) {
                    const Cell* cell = state.Find(stack, o + row * index.times);
                    if (cell == nullptr || cell->size != size ||
                        cell->content.kind != Content::Kind::Value)
                        break;
                    const auto& alts = alternatives[cell->content.id];
                    out.insert(out.end(), alts.begin(), alts.end());
                }
                if (!out.empty()) {
                    const u32 value = Value(std::move(out));
                    if (alternatives[value].size() <= MaxUnion)
                        return value;
                }
            }
        }
        if (info.stack != 0 || t == 0 || info.depth > 2 ||
            (!info.param && !info.load && info.self == 0 && info.base == 0))
            return Unknown(pc, key);
        return alternatives.Get({{0, LoadTerm(o, t, size), 0}});
    }

    u32 Load(u32 address, unsigned size, State& state, u32 pc, s64 key = 0) {
        const Alts alts = alternatives[address];
        if (alts.size() > MaxAlternatives)
            return Unknown(pc, key);
        Alts out;
        for (const auto& alt : alts) {
            Touch(GameUse::Kind::Read, alt, pc);
            const auto& more = alternatives[LoadOne(alt.o, alt.t, size, state, pc, key)];
            out.insert(out.end(), more.begin(), more.end());
        }
        return Limited(std::move(out), pc, key);
    }

    // A vector load remembers what is copied, piece by piece.
    u32 LoadVector(u32 address, unsigned size, State& state, u32 pc) {
        const Alts alts = alternatives[address];
        if (alts.size() != 1) {
            Load(address, 8, state, pc);
            return 0;
        }
        const Alt alt = alts[0];
        Touch(GameUse::Kind::Read, alt, pc);
        Pieces out;
        for (unsigned at = 0; at < size;) {
            const s64 o = alt.o + at;
            const Cell* cell = state.Find(alt.t, o);
            if (cell != nullptr && at + cell->size <= size && cell->size >= 4) {
                out.push_back({static_cast<u8>(at), cell->size, cell->content});
                at += cell->size;
                continue;
            }
            unsigned part = std::min(size - at, 8u);
            if (cell != nullptr || state.Find(alt.t, o - 8) != nullptr ||
                state.Find(alt.t, o - 4) != nullptr ||
                (part == 8 && state.Find(alt.t, o + 4) != nullptr)) {
                part = std::min(part, 4u);
                out.push_back({static_cast<u8>(at),
                               static_cast<u8>(part),
                               {Content::Kind::Value, LoadOne(o, alt.t, part, state, pc, at), 0}});
            } else if (terms[alt.t].stack != 0) {
                out.push_back({static_cast<u8>(at), static_cast<u8>(part), {}});
            } else {
                out.push_back(
                    {static_cast<u8>(at), static_cast<u8>(part), {Content::Kind::Copy, alt.t, o}});
            }
            at += part;
        }
        return pieces.Get(out);
    }

    void StoreGlobal(s64 address, unsigned size, u32 value) {
        if (address < N.data_start || address >= N.end)
            return;
        const u32 at = static_cast<u32>(address);
        auto& known = globals[at][static_cast<u8>(size)];
        if (known.size() > 64)
            return;
        for (Alt alt : alternatives[value]) {
            const auto& info = terms[alt.t];
            if (info.param || info.stack != 0)
                continue;
            if (alt.t != 0 && info.base == 0 && !info.load && info.self == 0) {
                Atom atom{Atom::Kind::Unknown};
                atom.a = -2;
                atom.b = address;
                alt = {0, Single(atom), 0};
            }
            if (known.insert(alt).second)
                changed_globals.insert(at);
        }
    }

    void StoreOne(s64 o, u32 t, unsigned size, Content content, State& state, bool weak) {
        if (t == self) {
            if (content.kind == Content::Kind::Lost) {
                StoreGlobal(o, size, Unknown(-2, o));
            } else if (content.kind == Content::Kind::Copy) {
                for (unsigned at = 0; at < size; at += 4) {
                    for (const unsigned part : {4u, 8u}) {
                        if (at % part == 0 && at + part <= size)
                            StoreGlobal(
                                o + at, part,
                                LoadOne(content.o + at, content.id, part, state, -2, o + at));
                    }
                }
            } else {
                StoreGlobal(o, size, content.id);
                Alts symbolic;
                for (const auto& alt : alternatives[content.id]) {
                    if (terms[alt.t].param)
                        symbolic.push_back(alt);
                }
                if (!symbolic.empty()) {
                    Effect effect;
                    effect.type = Effect::Type::Global;
                    effect.o = o;
                    effect.size = static_cast<u8>(size);
                    effect.value = Value(std::move(symbolic));
                    AddEffect(effect);
                }
            }
            return;
        }
        for (const s64 d : {-12, -8, -4, 4, 8, 12}) {
            const Cell* cell = state.Find(t, o + d);
            if (cell != nullptr && (d > 0 ? d < static_cast<s64>(size) : cell->size > -d))
                state.Erase(t, o + d);
        }
        if (Cell* cell = state.Find(t, o); weak && cell != nullptr && cell->size == size &&
                                           content.kind == Content::Kind::Value &&
                                           cell->content.kind == Content::Kind::Value)
            content.id = Union(content.id, cell->content.id);
        if (state.memory.size() < 1500)
            state.Set(t, o, static_cast<u8>(size), content);
        auto& summary = current->summary;
        if (const auto* param = OnlyParam(t)) {
            const auto index = static_cast<u32>(param->a);
            if (content.kind == Content::Kind::Lost || summary.stores.size() >= 96) {
                summary.wild.insert(index);
                return;
            }
            const ParamCell key{index, o, static_cast<u8>(size)};
            const auto [it, fresh] = summary.stores.emplace(key, content);
            if (fresh || it->second == content)
                return;
            Content joined{};
            if (it->second.kind == Content::Kind::Value && content.kind == Content::Kind::Value) {
                const u32 both = Union(it->second.id, content.id);
                if (alternatives[both].size() <= MaxAlternatives)
                    joined = {Content::Kind::Value, both, 0};
            }
            it->second = joined;
        } else if (terms[t].param && !terms[t].load) {
            for (const auto& term : terms[t].list) {
                if (atoms[term.atom].kind == Atom::Kind::Param)
                    summary.wild.insert(static_cast<u32>(atoms[term.atom].a));
            }
        }
    }

    void Store(u32 address, unsigned size, Content content, State& state, u32 pc) {
        const Alts alts = alternatives[address];
        for (const auto& alt : alts) {
            Touch(GameUse::Kind::Write, alt, pc, size == 4 ? &content : nullptr);
            if (alt.t != 0)
                StoreOne(alt.o, alt.t, size, content, state, alts.size() > 1);
        }
    }
    void StoreVector(u32 address, unsigned size, u32 vector, State& state, u32 pc) {
        Pieces parts = pieces[vector];
        if (parts.empty()) {
            for (unsigned at = 0; at < size; at += 8)
                parts.push_back(
                    {static_cast<u8>(at), static_cast<u8>(std::min(8u, size - at)), {}});
        }
        for (const auto& part : parts) {
            if (part.at < size)
                Store(Moved(address, part.at), part.size, part.content, state, pc);
        }
    }
    u32 Moved(u32 value, s64 by) {
        if (by == 0)
            return value;
        Alts out = alternatives[value];
        for (auto& alt : out)
            alt.o = Add64(alt.o, by);
        return Value(std::move(out));
    }

    // ---- Writing down what was seen

    void AddEffect(const Effect& effect) {
        if (found->effects.size() < 1500)
            found->effects.insert(effect);
    }

    void AddUse(GameUse::Kind kind, s64 o, u32 t, u32 pc, bool has_value = false, s64 value = 0,
                u64 origin = 0) {
        const auto& info = terms[t];
        if (info.param || info.load) {
            Effect effect;
            effect.type = Effect::Type::Use;
            effect.kind = static_cast<u8>(kind);
            effect.o = o;
            effect.t = t;
            effect.site = pc;
            effect.has_value = has_value;
            effect.o2 = value;
            effect.p2 = origin;
            AddEffect(effect);
        } else if (o != 0 && o < AddressLimit) {
            found->uses.insert({o, IsGame(t) ? kind : GameUse::Kind::Indexed, pc,
                                has_value && IsGame(t), value, Unpack(origin)});
        }
    }

    // The same for an address that may turn out to be in the game once the caller is known.
    void AddLater(GameUse::Kind kind, s64 o, u32 t, u32 pc) {
        const auto& info = terms[t];
        if (info.base != 0 || !info.param || info.stack != 0)
            return;
        if (info.list.size() == 1) {
            if (o < SmallOffset || o >= AddressLimit || info.list[0].times != 1)
                return;
        } else {
            for (const auto& term : info.list) {
                const auto atom = atoms[term.atom].kind;
                if (term.times != 1 || (atom != Atom::Kind::Param && atom != Atom::Kind::Load))
                    return;
            }
        }
        Effect effect;
        effect.type = Effect::Type::Use;
        effect.kind = static_cast<u8>(kind);
        effect.o = o;
        effect.t = t;
        effect.site = pc;
        AddEffect(effect);
    }

    void Touch(GameUse::Kind kind, const Alt& alt, u32 pc, const Content* content = nullptr) {
        if (terms[alt.t].base == 1) {
            std::optional<s64> number;
            u64 origin = 0;
            if (content != nullptr && content->kind == Content::Kind::Value) {
                number = AsNumber(content->id);
                if (number)
                    origin = alternatives[content->id][0].p;
            }
            AddUse(kind, alt.o, alt.t, pc, number.has_value(), number.value_or(0), origin);
            return;
        }
        if (const auto* param = OnlyParam(alt.t))
            current->summary.param_uses[static_cast<std::size_t>(param->a)] |= UseBit(kind);
        AddLater(kind, alt.o, alt.t, pc);
    }

    void NoteStep(u32 pc, Note note, const Alt& l, const Alt& r, s64 times) {
        const Alt* before = &l;
        const Alt* added = &r;
        const auto* x = &terms[l.t];
        const auto* y = &terms[r.t];
        if (x->base == 0 && y->base == 1 && times == 1) {
            std::swap(before, added);
            std::swap(x, y);
        }
        const bool open = x->param || x->load || y->param || y->load;
        if (x->base == 1 && y->base == 0) {
            if (r.t == 0 && l.t != 0 && r.o == 0)
                return;
            if (open) {
                AddStepEffect(pc, note, *before, *added, times);
            } else if (added->t == 0) {
                const s64 step = Mul64(times, added->o);
                if (step != 0 && before->o < AddressLimit && Add64(before->o, step) < AddressLimit)
                    found->steps.insert({pc, note.slot, note.own, before->o, step,
                                         note.own ? Origin{} : Unpack(added->p)});
            } else if (before->o == 0) {
                found->loose.insert(pc);
            } else {
                AddUse(GameUse::Kind::Indexed, before->o, before->t, pc);
            }
            return;
        }
        if (x->base != 0 || y->base != 0)
            return;
        // A number that is added to something else as well must keep its value.
        if (!note.own && !open) {
            for (const auto* alt : {before, added}) {
                if (alt->t == 0 && alt->p != 0)
                    found->plain.insert(alt->p);
            }
        }
        if (!open || times != 1)
            return;
        const auto could_be_base = [&](const Alt& alt) {
            const auto* only = Only(alt.t);
            return only != nullptr && terms[alt.t].param;
        };
        if (added->t == 0) {
            if (could_be_base(*before) && added->o >= SmallOffset && added->o < AddressLimit)
                AddStepEffect(pc, note, *before, *added, 1);
        } else if (before->t == 0) {
            if (could_be_base(*added) && before->o >= SmallOffset && before->o < AddressLimit)
                AddStepEffect(pc, note, *added, *before, 1);
        } else if (could_be_base(*before) || could_be_base(*added)) {
            const auto simple = [&](const Alt& alt) {
                const auto* only = Only(alt.t);
                return only != nullptr &&
                       (only->kind == Atom::Kind::Param || only->kind == Atom::Kind::Load);
            };
            if (simple(*before) && simple(*added))
                AddStepEffect(pc, note, *before, *added, 1);
        }
    }
    void AddStepEffect(u32 pc, Note note, const Alt& before, const Alt& added, s64 times) {
        Effect effect;
        effect.type = Effect::Type::Step;
        effect.kind = static_cast<u8>(note.slot);
        effect.own = note.own;
        effect.site = pc;
        effect.o = before.o;
        effect.t = before.t;
        effect.p = before.p;
        effect.o2 = added.o;
        effect.t2 = added.t;
        effect.p2 = added.p;
        effect.times = times;
        AddEffect(effect);
    }

    void Compare(u32 a, u32 b, u32 pc, bool own) {
        for (const auto& l : Alts{alternatives[a]}) {
            for (const auto& r : Alts{alternatives[b]}) {
                const u32 d = AddTerms(l.t, r.t, -1);
                const auto& list = terms[d].list;
                const s64 distance = Add64(r.o, Mul64(l.o, -1));
                if (list.size() == 1) {
                    const auto kind = atoms[list[0].atom].kind;
                    if (kind == Atom::Kind::Unknown || kind == Atom::Kind::Loop ||
                        kind == Atom::Kind::Param) {
                        const Bound key{list[0].atom,
                                        kind == Atom::Kind::Param ? current->entry + 1 : 0};
                        auto count = Divide(distance, list[0].times);
                        // Compared after moving on to the next row: that row is not used.
                        const auto start = sequence_starts.find({list[0].atom, l.t});
                        if (count && start != sequence_starts.end() &&
                            Add64(l.o, Mul64(start->second, -1)) == list[0].times)
                            ++*count;
                        if (count && *count > 0 && *count < 1 << 20) {
                            auto& bound = found->bounds[key];
                            bound = std::max(bound, *count);
                        }
                    }
                }
                if (r.t != 0)
                    continue;
                if (terms[l.t].base == -1 && r.o >= SmallOffset && r.o < AddressLimit)
                    found->steps.insert({pc, GameStep::Slot::Comparison, own, 0, distance,
                                         own ? Origin{} : Unpack(r.p)});
                const auto* only = Only(l.t);
                if (only != nullptr && only->kind == Atom::Kind::Load && only->size == 4 &&
                    terms[only->terms].base == 1)
                    AddUse(GameUse::Kind::Compare, only->a, only->terms, pc, l.o == 0, r.o,
                           own ? Pack(Origin::Kind::Code, pc) : r.p);
            }
        }
    }

    // ---- Calls

    using Arguments = std::array<u32, 9>;

    u32 Replace(s64 o, u32 t, u64 p, const Arguments& args, State& state, u32 pc,
                unsigned depth = 0) {
        if (!terms[t].param)
            return alternatives.Get({{o, t, p}});
        const u64 key = Mix(Mix(Mix(p, static_cast<u64>(o)), t), depth);
        const auto [memo, fresh] = replaced.try_emplace(key, std::tuple{o, t, p, 0u});
        if (!fresh && std::get<3>(memo->second) != 0 &&
            memo->second == std::tuple{o, t, p, std::get<3>(memo->second)})
            return std::get<3>(memo->second);
        const u32 value = ReplaceTerms(o, t, p, args, state, pc, depth);
        replaced[key] = {o, t, p, value};
        return value;
    }
    u32 ReplaceTerms(s64 o, u32 t, u64 p, const Arguments& args, State& state, u32 pc,
                     unsigned depth) {
        u32 out = alternatives.Get({{o, 0, p}});
        const std::vector<Term> list = terms[t].list;
        for (const auto& [id, times] : list) {
            const Atom atom = atoms[id];
            u32 value;
            if (atom.kind == Atom::Kind::Param) {
                value = args[static_cast<std::size_t>(atom.a)];
            } else if (atom.kind == Atom::Kind::Load && terms[atom.terms].param) {
                if (depth > 3)
                    return Unknown(pc);
                Alts loaded;
                const Alts from =
                    alternatives[Replace(atom.a, atom.terms, 0, args, state, pc, depth + 1)];
                for (const auto& alt : from) {
                    const auto& more =
                        alternatives[LoadOne(alt.o, alt.t, atom.size, state, pc, -3)];
                    loaded.insert(loaded.end(), more.begin(), more.end());
                }
                value = Limited(std::move(loaded), pc);
            } else {
                value = alternatives.Get({{0, MakeTerms({{id, 1}}), 0}});
            }
            out = Add(out, value, times, pc, {.enabled = false});
        }
        return out;
    }
    Content ReplaceContent(const Content& content, const Arguments& args, State& state, u32 pc) {
        if (content.kind == Content::Kind::Lost)
            return content;
        if (content.kind == Content::Kind::Copy) {
            const Alts alts = alternatives[Replace(content.o, content.id, 0, args, state, pc)];
            return alts.size() == 1 ? Content{Content::Kind::Copy, alts[0].t, alts[0].o}
                                    : Content{};
        }
        return {Content::Kind::Value, ReplaceValue(content.id, args, state, pc), 0};
    }
    u32 ReplaceValue(u32 value, const Arguments& args, State& state, u32 pc) {
        Alts out;
        for (const auto& alt : Alts{alternatives[value]}) {
            const auto& more = alternatives[Replace(alt.o, alt.t, alt.p, args, state, pc)];
            out.insert(out.end(), more.begin(), more.end());
        }
        return Limited(std::move(out), pc);
    }

    void Call(State& state, std::optional<s64> target, u32 pc) {
        Arguments args;
        std::copy_n(state.r.begin(), args.size(), args.begin());
        const auto it = target && *target >= 0 && *target < N.code_end
                            ? functions.find(static_cast<u32>(*target))
                            : functions.end();
        const Function* callee = it == functions.end() ? nullptr : &it->second;
        const bool known = callee != nullptr && callee->done;
        const u16 live = known ? callee->summary.live : callee == nullptr ? 0xF : 0;
        NoteArguments(args, live, known ? callee : nullptr, callee == nullptr, pc);

        std::array<u32, 2> results{};
        replaced.clear();
        if (known) {
            // Copied, because a function can call itself.
            const Summary summary = callee->summary;
            for (const auto& effect :
                 callee == current ? std::set<Effect>{summary.effects} : callee->summary.effects)
                Replay(effect, args, state, pc);
            struct Change {
                u32 address;
                u8 size;
                Content content;
            };
            std::vector<Change> changes;
            for (const auto& [cell, content] : summary.stores) {
                Atom atom{Atom::Kind::Param};
                atom.a = cell.param;
                changes.push_back({Replace(cell.o, Single(atom), 0, args, state, pc), cell.size,
                                   ReplaceContent(content, args, state, pc)});
            }
            for (const u32 param : summary.wild)
                Spoil(state, args[param]);
            for (const auto& change : changes) {
                const Alts alts = alternatives[change.address];
                if (alts.size() > 4) {
                    Spoil(state, change.address);
                    continue;
                }
                for (const auto& alt : alts) {
                    if (alt.t != 0 && terms[alt.t].base == 0)
                        StoreOne(alt.o, alt.t, change.size, change.content, state, alts.size() > 1);
                }
            }
            for (std::size_t i = 0; i < 2; ++i) {
                if (summary.returns[i] != 0)
                    results[i] = ReplaceValue(summary.returns[i], args, state, pc);
            }
        } else {
            for (std::size_t i = 0; i < 8; ++i)
                Spoil(state, args[i]);
        }
        for (u32 i = 0; i < 19; ++i)
            state.r[i] = Unknown(pc, i);
        state.r[30] = Unknown(pc, 30);
        for (u32 i = 0; i < 32; ++i) {
            if (i < 8 || i >= 16)
                state.v[i] = 0;
        }
        for (std::size_t i = 0; i < 2; ++i) {
            if (results[i] == 0)
                continue;
            Alts out = alternatives[results[i]];
            for (auto& alt : out) {
                const auto& info = terms[alt.t];
                if (alt.t != 0 && info.base == 0 && !info.param && !info.load && info.self == 0)
                    alt = alternatives[Unknown(pc, static_cast<s64>(i))][0];
            }
            state.r[i] = Value(std::move(out));
        }
    }

    void NoteArguments(const Arguments& args, u16 live, const Function* callee, bool soft, u32 pc) {
        const auto argument = soft ? GameUse::Kind::SoftArgument : GameUse::Kind::Argument;
        for (std::size_t i = 0; i < 4; ++i) {
            if ((live >> i & 1) == 0)
                continue;
            for (const auto& alt : Alts{alternatives[args[i]]}) {
                const Terms info = terms[alt.t];
                // A game address handed over with a pointer to the plugin's code installs a hook.
                for (std::size_t j = 0; j < 4 && info.base == 1; ++j) {
                    if (j == i || (live >> j & 1) == 0)
                        continue;
                    for (const auto& other : Alts{alternatives[args[j]]}) {
                        if (other.t == self && code_pointers.contains(other.o))
                            AddUse(GameUse::Kind::Hook, alt.o, alt.t, pc);
                        else if (info.param && OnlyParam(other.t) != nullptr)
                            AddHook(alt.o, alt.t, other.o, other.t, pc);
                    }
                }
                if (info.param && info.base == 0)
                    AddLater(argument, alt.o, alt.t, pc);
                if (info.base == 1) {
                    AddUse(argument, alt.o, alt.t, pc);
                    for (const auto kind : ParamUseKinds) {
                        if (callee != nullptr &&
                            (callee->summary.param_uses[i] & UseBit(kind)) != 0)
                            AddUse(kind, alt.o, alt.t, pc);
                    }
                } else if (const auto* param = OnlyParam(alt.t);
                           param != nullptr && callee != nullptr) {
                    current->summary.param_uses[static_cast<std::size_t>(param->a)] |=
                        callee->summary.param_uses[i];
                }
            }
        }
    }
    void AddHook(s64 o, u32 t, s64 o2, u32 t2, u32 pc) {
        Effect effect;
        effect.type = Effect::Type::Hook;
        effect.o = o;
        effect.t = t;
        effect.o2 = o2;
        effect.t2 = t2;
        effect.site = pc;
        AddEffect(effect);
    }

    void Replay(const Effect& effect, const Arguments& args, State& state, u32 pc) {
        if (effect.type == Effect::Type::Global) {
            StoreOne(effect.o, self, effect.size,
                     {Content::Kind::Value, ReplaceValue(effect.value, args, state, pc), 0}, state,
                     false);
            return;
        }
        if (!terms[effect.t].param && !terms[effect.t2].param)
            return; // already as clear as it gets, and kept with the function itself
        const Alts first = alternatives[Replace(effect.o, effect.t, effect.p, args, state, pc)];
        if (effect.type == Effect::Type::Use) {
            for (const auto& alt : first) {
                if (terms[alt.t].base == 1)
                    AddUse(static_cast<GameUse::Kind>(effect.kind), alt.o, alt.t, effect.site,
                           effect.has_value, effect.o2, effect.p2);
                else if (terms[alt.t].param)
                    AddLater(static_cast<GameUse::Kind>(effect.kind), alt.o, alt.t, effect.site);
            }
            return;
        }
        const Alts second = alternatives[Replace(effect.o2, effect.t2, effect.p2, args, state, pc)];
        if (first.size() * second.size() > 256)
            return;
        for (const auto& a : first) {
            for (const auto& b : second) {
                if (effect.type == Effect::Type::Step) {
                    NoteStep(effect.site,
                             {static_cast<GameStep::Slot>(effect.kind), effect.own, true}, a, b,
                             effect.times);
                } else if (terms[a.t].base == 1) {
                    if (b.t == self && code_pointers.contains(b.o))
                        AddUse(GameUse::Kind::Hook, a.o, a.t, effect.site);
                    else if (b.t == self || terms[b.t].param)
                        AddHook(a.o, a.t, b.o, b.t, effect.site);
                }
            }
        }
    }

    void Spoil(State& state, u32 value) {
        for (const auto& alt : alternatives[value]) {
            const auto* param = OnlyParam(alt.t);
            if (param != nullptr)
                current->summary.wild.insert(static_cast<u32>(param->a));
            if (alt.t == stack || param != nullptr)
                std::erase_if(state.memory, [&](const Cell& cell) {
                    return cell.t == alt.t && cell.o >= alt.o && cell.o < alt.o + 0x400;
                });
        }
    }

    void CallThrough(State& state, u32 value, u32 pc) {
        const Alts alts = alternatives[value];
        std::optional<s64> target;
        for (const auto& alt : alts) {
            if (alt.t == self && alts.size() == 1)
                target = alt.o;
            else
                Touch(GameUse::Kind::Call, alt, pc);
        }
        Call(state, target, pc);
        if (target && *target >= 0 && *target < N.code_end) {
            const u32 entry = static_cast<u32>(*target);
            if (functions.contains(entry) && current->calls.insert(entry).second)
                new_calls.insert(current->entry);
        }
    }

    // ---- One function

    struct Joiner {
        u32 block;
        bool loop;
        unsigned visits;
    };

    u32 JoinValues(u32 a, u32 b, const Atom& loop_atom, const Joiner& at) {
        if (a == b)
            return a;
        u32 joined = Union(a, b);
        if (joined == a)
            return a;
        if (at.loop && at.visits >= 3)
            joined = FindSequences(joined, Single(loop_atom));
        if (alternatives[joined].size() > MaxAlternatives || at.visits > (at.loop ? 6u : 16u))
            return alternatives.Get({{0, Single(loop_atom), 0}});
        return joined;
    }

    // Turns "a, a+8, a+16" into "a plus a multiple of 8".
    u32 FindSequences(u32 value, u32 step) {
        std::map<u32, std::vector<s64>> groups;
        const u32 step_atom = terms[step].list[0].atom;
        for (const auto& alt : alternatives[value])
            groups[alt.t].push_back(alt.o);
        for (auto& [t, list] : groups) {
            std::ranges::sort(list);
            const auto repeated = std::ranges::unique(list);
            list.erase(repeated.begin(), repeated.end());
        }
        for (const auto& [t, list] : groups) {
            if (TimesOf(t, step_atom) != 0)
                continue;
            bool found_one = false;
            for (const auto& [q, unused] : groups) {
                const s64 times = TimesOf(q, step_atom);
                if (times != 0 && AddTerms(q, step, -times) == t) {
                    value = OneSequence(value, t, q, times, step_atom);
                    found_one = true;
                }
            }
            if (!found_one && list.size() >= 3 &&
                Add64(list[1], Mul64(list[0], -1)) == Add64(list[2], Mul64(list[1], -1)) &&
                list[1] - list[0] > 0) {
                const s64 times = list[1] - list[0];
                value = OneSequence(value, t, AddTerms(t, step, times), times, step_atom);
            }
        }
        for (const auto& [q, unused] : groups) {
            const s64 times = TimesOf(q, step_atom);
            if (times == 0)
                continue;
            const u32 t = AddTerms(q, step, -times);
            if (!groups.contains(t))
                value = OneSequence(value, t, q, times, step_atom);
        }
        return value;
    }
    u32 OneSequence(u32 value, u32 t, u32 q, s64 times, u32 step_atom) {
        const Alts alts = alternatives[value];
        std::optional<s64> plain, sequence;
        const auto better = [&](std::optional<s64>& best, s64 o) {
            if (!best || (times > 0 ? o < *best : o > *best))
                best = o;
        };
        for (const auto& alt : alts) {
            if (alt.t == q)
                better(sequence, alt.o);
            if (alt.t == q || alt.t == t)
                better(plain, alt.o);
        }
        if (!plain)
            return value;
        const s64 start = sequence.value_or(*plain);
        std::optional<s64> first;
        Alts out;
        for (const auto& alt : alts) {
            if ((alt.t == t || alt.t == q) && Divide(Add64(alt.o, Mul64(start, -1)), times))
                better(first, alt.o);
            else
                out.push_back(alt);
        }
        sequence_starts[{step_atom, q}] = first.value_or(start);
        out.push_back({first.value_or(start), q, 0});
        return Value(std::move(out));
    }

    bool Join(State& old, const State& more, const Joiner& at) {
        bool changed = false;
        Atom atom{Atom::Kind::Loop};
        atom.a = at.block;
        atom.terms = ~0u;
        for (std::size_t i = 0; i < old.r.size(); ++i) {
            if (old.r[i] == more.r[i])
                continue;
            atom.b = static_cast<s64>(i);
            const u32 joined = JoinValues(old.r[i], more.r[i], atom, at);
            changed |= joined != old.r[i];
            old.r[i] = joined;
        }
        for (std::size_t i = 0; i < old.v.size(); ++i) {
            if (old.v[i] != more.v[i] && old.v[i] != 0) {
                old.v[i] = 0;
                changed = true;
            }
        }
        auto it = more.memory.begin();
        std::size_t kept = 0;
        for (auto& cell : old.memory) {
            while (it != more.memory.end() && std::pair{it->t, it->o} < std::pair{cell.t, cell.o})
                ++it;
            if (it == more.memory.end() || it->t != cell.t || it->o != cell.o ||
                it->size != cell.size) {
                changed = true;
                continue;
            }
            if (it->content != cell.content) {
                changed = true;
                if (it->content.kind != Content::Kind::Value ||
                    cell.content.kind != Content::Kind::Value)
                    continue;
                atom.terms = cell.t;
                atom.b = cell.o;
                const u32 joined = JoinValues(cell.content.id, it->content.id, atom, at);
                changed |= joined != cell.content.id;
                cell.content.id = joined;
            }
            old.memory[kept++] = cell;
        }
        old.memory.resize(kept, Cell{});
        return changed;
    }

    // The state on one side of a branch: alternatives that contradict the condition are dropped.
    void Narrow(State& state, u32 block, u32 end, bool taken) {
        const Op& branch = N.At(end);
        Reg reg;
        u32 against = zero;
        u8 condition;
        bool wide;
        if (branch.kind != Kind::CondBranch || branch.mode == Arm64::TestBit)
            return;
        const u32 word = static_cast<u32>(N.Value(end, 4));
        if (branch.mode == Arm64::TestZero) {
            reg = branch.r[0];
            condition = static_cast<u8>(word >> 24 & 1);
            wide = (word >> 31) != 0;
        } else {
            std::set<Reg> written;
            s64 at = s64{end} - 4;
            for (; at >= block && N.At(at).kind != Kind::Compare; at -= 4) {
                for (const Reg r : Arm64::Writes(N.At(at)))
                    written.insert(r);
            }
            if (at < block || end - at > 32)
                return;
            const Op& compare = N.At(at);
            reg = compare.r[1];
            condition = branch.mode;
            wide = compare.wide;
            if (written.contains(reg) || reg == compare.r[0])
                return;
            if (compare.r[2] == Arm64::NoReg) {
                against = Number(compare.imm);
            } else {
                if (compare.scale != -1 || written.contains(compare.r[2]) ||
                    compare.r[2] == compare.r[0])
                    return;
                against = state.r[compare.r[2]];
            }
        }
        bool known;
        Holds(condition, 0, 0, known);
        const u32 value = state.r[reg];
        const Alts alts = alternatives[value];
        if (!known || alternatives[against].size() != 1 || alts.size() < 2)
            return;
        const Alt other = alternatives[against][0];
        if (other.t != 0 && !wide)
            return;
        const auto narrow = [&](s64 x) { return wide ? x : s64{static_cast<std::int32_t>(x)}; };
        Alts out;
        for (const auto& alt : alts) {
            if (alt.t != other.t ||
                Holds(condition, narrow(alt.o), narrow(other.o), known) == taken)
                out.push_back(alt);
        }
        if (out.empty() || out.size() == alts.size())
            return;
        const u32 kept = Value(std::move(out));
        for (u32& r : state.r) {
            if (r == value)
                r = kept;
        }
        for (auto& cell : state.memory) {
            if (cell.content.kind == Content::Kind::Value && cell.content.id == value)
                cell.content.id = kept;
        }
    }

    void Analyse(Function& function) {
        current = &function;
        function.summary = {};
        State first;
        for (u32 i = 0; i < 33; ++i)
            first.r[i] = Unknown(-1 - s64{function.entry} * 64, i);
        for (u32 i = 0; i < 9; ++i) {
            Atom atom{Atom::Kind::Param};
            atom.a = i;
            first.r[i] = alternatives.Get({{0, Single(atom), 0}});
        }
        first.r[Sp] = alternatives.Get({{0, stack, 0}});
        first.r[Zr] = zero;

        std::unordered_map<u32, State> states;
        std::unordered_map<u32, unsigned> visits;
        std::map<u32, Found> last; // only the last, settled visit of a block counts
        std::set<u32> todo{0};     // positions in by_order
        states.emplace(function.entry, std::move(first));
        returns = {};
        while (!todo.empty() && !expired) {
            const u32 block = function.by_order[*todo.begin()];
            todo.erase(todo.begin());
            if (++visits[block] > 40)
                continue;
            if (Clock::now() > deadline)
                expired = true;
            State state = states[block];
            found = &(last[block] = {});
            const u32 end = function.blocks[block];
            RunBlock(state, block, end);
            const auto& next = function.next[block];
            for (std::size_t i = 0; i < next.size(); ++i) {
                const u32 to = next[i];
                State side = state;
                if (next.size() == 2 && next[0] != next[1])
                    Narrow(side, block, end, i == 1);
                const auto known = states.find(to);
                bool changed = true;
                if (known == states.end())
                    states.emplace(to, std::move(side));
                else
                    changed = Join(known->second, side,
                                   {to, function.order[to] <= function.order[block], visits[to]});
                if (changed)
                    todo.insert(function.order[to]);
            }
        }
        function.found = {};
        found = &function.found;
        for (const auto& [block, seen] : last) {
            function.found.Merge(seen);
            for (const auto& [key, count] : seen.bounds) {
                auto& bound = bounds[key];
                bound = std::max(bound, count);
            }
        }
        auto& effects = function.found.effects;
        while (effects.size() > 3000)
            effects.erase(std::prev(effects.end()));
        function.summary.effects = effects;
        for (std::size_t i = 0; i < 2; ++i) {
            Alts out;
            for (const auto& alt : returns[i]) {
                if (terms[alt.t].stack == 0)
                    out.push_back(alt);
            }
            function.summary.returns[i] =
                out.empty() || out.size() > 2 * MaxAlternatives ? 0 : Value(std::move(out));
        }
        function.summary.live = Liveness(function);
        function.done = true;
        current = nullptr;
    }

    void Returned(const State& state) {
        for (std::size_t i = 0; i < 2; ++i) {
            const auto& alts = alternatives[state.r[i]];
            returns[i].insert(alts.begin(), alts.end());
        }
    }

    void Set(State& state, Reg reg, u32 value) {
        if (reg != Zr)
            state.r[reg] = value;
    }

    // Moves the base register of a memory access and returns the address used.
    u32 Address(State& state, Reg base, const Op& op, u32 pc, s64 extra = 0) {
        const u32 value = state.r[base];
        if (op.mode == Arm64::PostIndex)
            return Moved(value, extra);
        if (op.mode == Arm64::PreIndex)
            return Moved(value, op.imm + extra);
        if (op.imm + extra == 0)
            return value;
        return Add(value, Number(op.imm + extra), 1, pc, {GameStep::Slot::Access, true});
    }
    void MoveBase(State& state, Reg base, const Op& op, u32 pc) {
        if (op.mode != 0)
            state.r[base] =
                Add(state.r[base], Number(op.imm), 1, pc, {GameStep::Slot::Result, true});
    }

    void RunBlock(State& state, u32 start, u32 end) {
        for (u32 pc = start; pc <= end; pc += 4)
            Step(state, N.At(pc), pc, end);
    }

    void Step(State& state, const Op& op, u32 pc, u32 end) {
        auto& r = state.r;
        const u64 here = Pack(Origin::Kind::Code, pc);
        const Note result{};
        const auto value_of = [](u32 id) { return Content{Content::Kind::Value, id, 0}; };
        const auto is_vector = [](Reg reg) { return reg >= Vec; };
        switch (op.kind) {
        case Kind::Move:
            Set(state, op.r[0], op.wide ? r[op.r[1]] : CutValue(r[op.r[1]], 0, 4, state, pc));
            break;
        case Kind::AddImm: {
            u32 value = Add(r[op.r[1]], Number(op.imm, here), 1, pc, {{}, true});
            if (const auto number = AsNumber(value); number && !op.wide)
                value = Number(static_cast<s64>(static_cast<u64>(*number) & 0xFFFFFFFF),
                               alternatives[value][0].p);
            Set(state, op.r[0], value);
            break;
        }
        case Kind::AddReg:
            Set(state, op.r[0], Add(r[op.r[1]], r[op.r[2]], op.scale, pc, result));
            break;
        case Kind::Load:
        case Kind::LoadReg: {
            const u32 address = op.kind == Kind::Load ? Address(state, op.r[1], op, pc)
                                                      : Add(r[op.r[1]], r[op.r[2]], op.scale, pc,
                                                            {GameStep::Slot::Access});
            const u32 loaded = is_vector(op.r[0]) ? LoadVector(address, op.size, state, pc)
                                                  : Load(address, op.size, state, pc);
            if (op.kind == Kind::Load)
                MoveBase(state, op.r[1], op, pc);
            if (is_vector(op.r[0]))
                state.v[op.r[0] - Vec] = loaded;
            else
                Set(state, op.r[0], loaded);
            break;
        }
        case Kind::Store:
        case Kind::StoreReg: {
            const u32 address = op.kind == Kind::Store ? Address(state, op.r[1], op, pc)
                                                       : Add(r[op.r[1]], r[op.r[2]], op.scale, pc,
                                                             {GameStep::Slot::Access});
            if (is_vector(op.r[0])) {
                StoreVector(address, op.size, state.v[op.r[0] - Vec], state, pc);
            } else {
                u32 value = r[op.r[0]];
                if (op.size < 4 &&
                    std::ranges::any_of(alternatives[value], [](const Alt& a) { return a.t != 0; }))
                    value = Unknown(pc);
                Store(address, op.size, value_of(value), state, pc);
            }
            if (op.kind == Kind::Store)
                MoveBase(state, op.r[1], op, pc);
            break;
        }
        case Kind::LoadPair:
        case Kind::StorePair: {
            const std::array<u32, 2> addresses{Address(state, op.r[2], op, pc),
                                               Address(state, op.r[2], op, pc, op.size)};
            std::array<u32, 2> loaded{};
            for (std::size_t i = 0; i < 2; ++i) {
                const Reg reg = op.r[i];
                if (op.kind == Kind::StorePair) {
                    if (is_vector(reg))
                        StoreVector(addresses[i], op.size, state.v[reg - Vec], state, pc);
                    else
                        Store(addresses[i], op.size, value_of(r[reg]), state, pc);
                } else {
                    loaded[i] = is_vector(reg)
                                    ? LoadVector(addresses[i], op.size, state, pc)
                                    : Load(addresses[i], op.size, state, pc, static_cast<s64>(i));
                }
            }
            MoveBase(state, op.r[2], op, pc);
            for (std::size_t i = 0; i < 2 && op.kind == Kind::LoadPair; ++i) {
                if (is_vector(op.r[i]))
                    state.v[op.r[i] - Vec] = loaded[i];
                else
                    Set(state, op.r[i], loaded[i]);
            }
            break;
        }
        case Kind::Address:
            Set(state, op.r[0], alternatives.Get({{op.imm, self, here}}));
            break;
        case Kind::Constant:
            Set(state, op.r[0], Number(op.imm, here));
            break;
        case Kind::MoveKeep: {
            if (op.r[0] == Zr)
                break;
            const u64 mask = 0xFFFFull << op.scale;
            Alts out;
            for (const auto& alt : alternatives[r[op.r[0]]]) {
                if (alt.t != 0) {
                    out.clear();
                    break;
                }
                const auto origin = Unpack(alt.p);
                const u64 pair = origin.kind == Origin::Kind::Code
                                     ? Pack(Origin::Kind::CodePair, origin.address, 0, pc)
                                     : 0;
                out.push_back({static_cast<s64>((static_cast<u64>(alt.o) & ~mask) |
                                                static_cast<u64>(op.imm) << op.scale),
                               0, pair});
            }
            r[op.r[0]] = out.empty() ? Unknown(pc) : Value(std::move(out));
            break;
        }
        case Kind::Compare: {
            const u32 left = r[op.r[1]];
            u32 difference = Unknown(pc);
            if (op.r[2] == Arm64::NoReg) {
                const u32 right = Number(op.imm);
                Compare(left, right, pc, true);
                if (op.r[0] != Zr)
                    difference = Add(left, right, -1, pc, {{}, true});
            } else {
                const u32 right = r[op.r[2]];
                if (op.scale == -1) {
                    Compare(left, right, pc, false);
                    Compare(right, left, pc, false);
                }
                if (op.scale != 0 && op.r[0] != Zr)
                    difference = Add(left, right, op.scale, pc, result);
            }
            Set(state, op.r[0], difference);
            break;
        }
        case Kind::Call:
            Call(state, op.imm, pc);
            break;
        case Kind::CallReg:
            CallThrough(state, r[op.r[0]], pc);
            break;
        case Kind::Literal: {
            if (is_vector(op.r[0])) {
                Pieces out;
                for (unsigned at = 0; at < std::max<unsigned>(op.size, 8); at += 8)
                    out.push_back(
                        {static_cast<u8>(at), 8, {Content::Kind::Copy, self, op.imm + at}});
                state.v[op.r[0] - Vec] = pieces.Get(out);
            } else {
                const auto value = Static(op.imm, op.size, true);
                Set(state, op.r[0], value ? *value : Unknown(pc));
            }
            break;
        }
        case Kind::Select: {
            u32 other = r[op.r[2]];
            if (op.mode == 1) {
                other = Add(other, Number(1), 1, pc, {{}, true});
            } else if (op.mode == 2) {
                Alts out;
                for (const auto& alt : Alts{alternatives[other]})
                    out.push_back(alt.t == 0 ? Alt{~alt.o, 0, 0} : alternatives[Unknown(pc)][0]);
                other = Value(std::move(out));
            } else if (op.mode == 3) {
                other = Add(zero, other, -1, pc, {.enabled = false});
            }
            const u32 both = Union(r[op.r[1]], other);
            Set(state, op.r[0], alternatives[both].size() <= MaxUnion ? both : Unknown(pc));
            break;
        }
        case Kind::Bitfield:
            Set(state, op.r[0], ShiftedField(op, state, pc));
            break;
        case Kind::MultiplyAdd: {
            u32 many = r[op.r[1]];
            auto factor = AsNumber(r[op.r[2]]);
            if (!factor) {
                many = r[op.r[2]];
                factor = AsNumber(r[op.r[1]]);
            }
            if (!factor || *factor <= -(1 << 24) || *factor >= 1 << 24) {
                Set(state, op.r[0], Unknown(pc));
                break;
            }
            Set(state, op.r[0], Add(r[op.r[3]], Scaled(many, *factor), op.scale, pc, result));
            break;
        }
        case Kind::Logic: {
            if (op.r[1] == Zr && op.mode == 1) {
                Set(state, op.r[0], Number(op.imm, here));
                break;
            }
            const u64 mask = static_cast<u64>(op.imm);
            Alts out;
            for (const auto& alt : alternatives[r[op.r[1]]]) {
                if (alt.t != 0) {
                    if (op.mode != 0 || (mask & 0xFFFFFFFF) != 0xFFFFFFFF) {
                        out.clear();
                        break;
                    }
                    out.push_back(alt);
                    continue;
                }
                const u64 value = static_cast<u64>(alt.o);
                out.push_back({static_cast<s64>(op.mode == 1   ? value | mask
                                                : op.mode == 2 ? value ^ mask
                                                               : value & mask),
                               0, alt.p});
            }
            Set(state, op.r[0], out.empty() ? Unknown(pc) : Value(std::move(out)));
            break;
        }
        case Kind::Or: {
            const auto a = AsNumber(r[op.r[1]]);
            const auto b = AsNumber(r[op.r[2]]);
            Set(state, op.r[0],
                a && b ? Number(static_cast<s64>(static_cast<u64>(*a) | static_cast<u64>(*b)
                                                                            << op.scale),
                                alternatives[r[op.r[1]]][0].p)
                       : Unknown(pc));
            break;
        }
        case Kind::Clobber:
            for (unsigned i = 0; i < op.count; ++i) {
                if (is_vector(op.r[i]))
                    state.v[op.r[i] - Vec] = 0;
                else
                    Set(state, op.r[i], Unknown(pc, op.r[i]));
            }
            break;
        case Kind::StoreExclusive:
            Store(r[op.r[1]], op.size, value_of(Unknown(pc)), state, pc);
            Set(state, op.r[2], Unknown(pc, 1));
            break;
        case Kind::VecStore:
            Spoil(state, r[op.r[0]]);
            if (op.mode != 0)
                r[op.r[0]] = Unknown(pc);
            break;
        case Kind::VecInsert:
        case Kind::VecDup:
        case Kind::VecZero:
        case Kind::VecMove:
        case Kind::VecZip:
            state.v[op.r[0] - Vec] = Vector(op, state);
            break;
        case Kind::VecGet: {
            const unsigned at = static_cast<unsigned>(op.imm) * op.size;
            u32 value = Unknown(pc);
            for (const auto& piece : Pieces{pieces[state.v[op.r[1] - Vec]]}) {
                if (piece.at <= at && at + op.size <= unsigned{piece.at} + piece.size)
                    value = Cut(piece.content, piece.size, at - piece.at, op.size, state, pc, -1);
            }
            Set(state, op.r[0], value);
            break;
        }
        case Kind::Syscall:
            for (u32 i = 0; i < 8; ++i)
                r[i] = Unknown(pc, i);
            break;
        case Kind::Return:
            Returned(state);
            break;
        case Kind::Branch:
            if (pc == end && op.imm >= 0 && op.imm < N.code_end && op.imm != current->entry &&
                entries.contains(static_cast<u32>(op.imm))) {
                Call(state, op.imm, pc);
                Returned(state);
            }
            break;
        case Kind::BranchReg:
            if (JumpTable(pc).empty()) {
                CallThrough(state, r[op.r[0]], pc);
                Returned(state);
            }
            break;
        default:
            break;
        }
    }

    u32 Scaled(u32 value, s64 factor) {
        Alts out;
        for (const auto& alt : Alts{alternatives[value]})
            out.push_back({Mul64(alt.o, factor), AddTerms(0, alt.t, factor), alt.p});
        return Value(std::move(out));
    }

    u32 ShiftedField(const Op& op, State& state, u32 pc) {
        const unsigned width = op.wide ? 64 : 32;
        const unsigned rotate = static_cast<unsigned>(op.scale);
        const unsigned top = op.size;
        if (op.mode == 1 || rotate >= width || top >= width)
            return Unknown(pc);
        Alts out;
        for (const auto& alt : Alts{alternatives[state.r[op.r[1]]]}) {
            if (alt.t == 0) {
                u64 value = static_cast<u64>(alt.o) & LowBits(width);
                const unsigned bits = top >= rotate ? top - rotate + 1 : top + 1;
                const unsigned shift = top >= rotate ? 0 : width - rotate;
                value = (top >= rotate ? value >> rotate : value) & LowBits(bits);
                if (op.mode == 0 && (value >> (bits - 1) & 1) != 0)
                    value |= ~LowBits(bits);
                value <<= shift;
                out.push_back({static_cast<s64>(op.wide ? value : value & 0xFFFFFFFF), 0, alt.p});
            } else if (top < rotate && top >= 15) { // a shift to the left
                const s64 factor = static_cast<s64>(1ull << (width - rotate));
                out.push_back({Mul64(alt.o, factor), AddTerms(0, alt.t, factor), alt.p});
            } else if ((rotate == 0 && top == 31) ||
                       (op.wide && op.mode == 2 && top == 63 && rotate == 32)) {
                const auto& part = alternatives[CutValue(alternatives.Get({alt}),
                                                         rotate == 0 ? 0 : 4, 4, state, pc)];
                out.insert(out.end(), part.begin(), part.end());
            } else {
                return Unknown(pc);
            }
        }
        return Limited(std::move(out), pc);
    }

    u32 Vector(const Op& op, const State& state) {
        const Content none{Content::Kind::Value, zero, 0};
        const auto source = [&] { return Content{Content::Kind::Value, state.r[op.r[1]], 0}; };
        const auto low_half = [&](Reg reg) {
            Pieces out = pieces[state.v[reg - Vec]];
            std::erase_if(out, [](const Piece& p) { return p.at + p.size > 8; });
            return out;
        };
        switch (op.kind) {
        case Kind::VecInsert: {
            if (op.mode != 0)
                return op.size == 8 ? pieces.Get({{0, 8, source()}, {8, 8, none}})
                                    : pieces.Get({{0, 4, source()}, {4, 4, none}, {8, 8, none}});
            const u8 at = static_cast<u8>(op.imm * op.size);
            Pieces out = pieces[state.v[op.r[0] - Vec]];
            std::erase_if(
                out, [&](const Piece& p) { return p.at + p.size > at && p.at < at + op.size; });
            out.push_back({at, op.size, source()});
            return Filled(std::move(out));
        }
        case Kind::VecDup: {
            Pieces out;
            for (unsigned at = 0; at < 16; at += op.size)
                out.push_back({static_cast<u8>(at), op.size, source()});
            return pieces.Get(out);
        }
        case Kind::VecZero:
            return pieces.Get({{0, 8, none}, {8, 8, none}});
        case Kind::VecMove:
            return state.v[op.r[1] - Vec];
        default: {
            Pieces out = low_half(op.r[1]);
            for (auto piece : low_half(op.r[2])) {
                piece.at = static_cast<u8>(piece.at + 8);
                out.push_back(piece);
            }
            return Filled(std::move(out));
        }
        }
    }
    u32 Filled(Pieces parts) {
        std::ranges::sort(parts, {}, &Piece::at);
        Pieces out;
        unsigned at = 0;
        const auto fill = [&](unsigned until) {
            while (at < until) {
                const u8 size = at % 8 != 0 || until - at < 8 ? 4 : 8;
                out.push_back({static_cast<u8>(at), size, {}});
                at += size;
            }
        };
        for (const auto& part : parts) {
            fill(part.at);
            out.push_back(part);
            at = unsigned{part.at} + part.size;
        }
        fill(16);
        return pieces.Get(out);
    }

    // Which argument registers a function really reads.
    u16 Liveness(const Function& function) {
        std::unordered_map<u32, std::pair<u16, u16>> sets; // read first, overwritten
        for (const auto& [block, end] : function.blocks) {
            u16 used = 0, written = 0;
            const auto bits = [](const Arm64::RegList& list) {
                u16 mask = 0;
                for (const Reg reg : list)
                    mask |= reg < 9 ? static_cast<u16>(1u << reg) : u16{0};
                return mask;
            };
            for (u32 pc = block; pc <= end; pc += 4) {
                const Op& op = N.At(pc);
                const bool tail = op.kind == Kind::Branch && pc == end && op.imm >= 0 &&
                                  op.imm < N.code_end && entries.contains(static_cast<u32>(op.imm));
                if (op.kind == Kind::Call || tail) {
                    const auto callee = op.imm >= 0 && op.imm < N.code_end
                                            ? functions.find(static_cast<u32>(op.imm))
                                            : functions.end();
                    if (callee != functions.end())
                        used |= callee->second.summary.live & ~written;
                    written = 0x1FF;
                    continue;
                }
                used |= bits(Arm64::Reads(op)) & ~written;
                written |= bits(Arm64::Writes(op));
                if (op.kind == Kind::CallReg || op.kind == Kind::Syscall)
                    written = 0x1FF;
            }
            sets[block] = {used, written};
        }
        std::unordered_map<u32, u16> live;
        for (bool changed = true; changed;) {
            changed = false;
            for (auto it = function.by_order.rbegin(); it != function.by_order.rend(); ++it) {
                u16 after = 0;
                for (const u32 next : function.next.at(*it))
                    after |= live[next];
                const auto& [used, written] = sets[*it];
                const u16 now = static_cast<u16>(used | (after & ~written));
                changed |= now != live[*it];
                live[*it] = now;
            }
        }
        return live[function.entry];
    }

    // ---- The whole plugin

    void Solve() {
        std::vector<u32> order;
        std::set<u32> seen;
        for (const auto& [entry, unused] : functions) {
            if (!seen.insert(entry).second)
                continue;
            std::vector<std::pair<u32, std::vector<u32>>> path;
            const auto open = [&](u32 at) {
                const auto& calls = functions[at].calls;
                path.emplace_back(at, std::vector<u32>{calls.rbegin(), calls.rend()});
            };
            open(entry);
            while (!path.empty()) {
                auto& [at, calls] = path.back();
                if (calls.empty()) {
                    order.push_back(at);
                    path.pop_back();
                    continue;
                }
                const u32 to = calls.back();
                calls.pop_back();
                if (functions.contains(to) && seen.insert(to).second)
                    open(to);
            }
        }
        std::unordered_map<u32, u32> rank;
        std::unordered_map<u32, std::set<u32>> callers;
        for (u32 i = 0; i < order.size(); ++i)
            rank[order[i]] = i;
        for (const auto& [entry, function] : functions) {
            for (const u32 to : function.calls)
                callers[to].insert(entry);
        }
        std::set<u32> dirty{seen};
        for (unsigned round = 0; round < 8 && !dirty.empty() && !expired; ++round) {
            std::set<u32> todo;
            for (const u32 entry : dirty)
                todo.insert(rank[entry]);
            dirty.clear();
            std::set<u32> done;
            while (!todo.empty() && !expired) {
                const u32 entry = order[*todo.begin()];
                todo.erase(todo.begin());
                if (!done.insert(entry).second)
                    continue;
                Function& function = functions[entry];
                const Summary before = function.summary;
                const bool first = !function.done;
                Analyse(function);
                if (!first && before == function.summary)
                    continue;
                for (const u32 caller : callers[entry]) {
                    if (done.contains(caller))
                        dirty.insert(caller);
                    else
                        todo.insert(rank[caller]);
                }
            }
            for (const u32 cell : changed_globals) {
                for (const u32 at : {cell - 4, cell, cell + 4}) {
                    if (const auto it = readers.find(at); it != readers.end())
                        dirty.insert(it->second.begin(), it->second.end());
                }
            }
            changed_globals.clear();
            for (const u32 entry : new_calls) {
                for (const u32 to : functions[entry].calls)
                    callers[to].insert(entry);
                dirty.insert(entry);
            }
            new_calls.clear();
        }
    }

    // ---- Tables reached with an index

    struct Row {
        Alt value;
        u32 cell;
        bool sure;
    };
    using RowCallback = std::function<bool(const Row&)>; // false stops

    std::optional<s64> CountOf(u32 atom, u32 entry) const {
        const bool param = atoms[atom].kind == Atom::Kind::Param;
        const auto it = bounds.find({atom, param ? entry + 1 : 0});
        return it == bounds.end() ? std::nullopt : std::optional{it->second};
    }

    // Everything a load may give. Returns false when the callback stopped it.
    bool Expand(s64 o, u32 t, unsigned size, u32 entry, unsigned depth, const RowCallback& give) {
        const std::vector<Term> list = terms[t].list;
        const Term* load = nullptr;
        for (const auto& term : list) {
            if (atoms[term.atom].kind != Atom::Kind::Load)
                continue;
            if (load != nullptr || term.times != 1 || depth > 2)
                return true;
            load = &term;
        }
        if (load != nullptr) {
            const Atom inner = atoms[load->atom];
            const u32 rest = AddTerms(t, MakeTerms({{load->atom, 1}}), -1);
            std::size_t count = 0;
            return Expand(inner.a, inner.terms, inner.size, entry, depth + 1, [&](const Row& row) {
                if (row.value.t != self && (row.value.t != 0 || terms[rest].self != 1))
                    return count == 0 || row.sure;
                ++count;
                s64 at = Add64(o, row.value.o);
                if (row.value.t == 0 && at >= N.end)
                    at -= s64{1} << 32;
                if (at < 0 || at >= N.end)
                    return false;
                return Expand(at, AddTerms(row.value.t, rest, 1), size, entry, depth + 1, give);
            });
        }
        const auto give_cell = [&](s64 address, bool sure) {
            const auto value = Static(address, size, false);
            if (!value)
                return true;
            for (const auto& alt : Alts{alternatives[*value]}) {
                if (!give({alt, static_cast<u32>(address), sure}))
                    return false;
            }
            return true;
        };
        if (t == self)
            return give_cell(o, true);

        std::vector<Term> indexes;
        for (const auto& term : list) {
            if (term.atom != terms[self].list[0].atom)
                indexes.push_back({term.atom, term.times < 0 ? -term.times : term.times});
        }
        std::ranges::stable_sort(indexes, std::ranges::greater{}, &Term::times);
        if (terms[t].self != 1 || indexes.empty() || indexes.size() > 2 ||
            indexes.front().times > 4096 || indexes.back().times < 4 || o < 0)
            return true;
        const s64 stride = indexes[0].times;
        const auto after = std::ranges::upper_bound(objects, o + stride - 1);
        s64 segment_end = o < N.data_start ? N.constants_end : N.file_end;
        for (const u32 table : N.tables) {
            if (table > o)
                segment_end = std::min<s64>(segment_end, table);
        }
        const s64 limit = after == objects.end() ? N.file_end : *after;
        const bool sure = after != objects.end() && limit <= segment_end;
        const auto count = CountOf(indexes[0].atom, entry);
        const s64 end = count  ? std::min(segment_end, o + *count * stride)
                        : sure ? std::min(limit, segment_end)
                               : 0;
        const s64 last = std::min(segment_end, o + count.value_or(5000) * stride);
        s64 columns = 1;
        s64 step = 0;
        if (indexes.size() == 2) {
            step = indexes[1].times;
            columns = std::min(CountOf(indexes[1].atom, entry).value_or(stride / step),
                               std::max<s64>(1, stride / step));
        }
        for (s64 row = o; row < last; row += stride) {
            for (s64 column = 0; column < columns; ++column) {
                const s64 cell = row + column * step;
                if (cell + 8 <= segment_end && !give_cell(cell, cell < end))
                    return false;
            }
        }
        return true;
    }

    // Uses and steps whose number comes out of a table.
    void ExpandTables(const Effect& effect, u32 entry, PluginFlow& out) {
        if (effect.type == Effect::Type::Global)
            return;
        const bool is_step = effect.type == Effect::Type::Step;
        std::optional<Atom> table;
        bool in_step = false;
        s64 base = 0;
        const auto scan = [&](u32 t, bool second) {
            for (const auto& term : terms[t].list) {
                const Atom& atom = atoms[term.atom];
                if (atom.kind == Atom::Kind::Game || atom.kind == Atom::Kind::Alias) {
                    base += term.times;
                } else if (atom.kind == Atom::Kind::Load && !table && term.times == 1) {
                    table = atom;
                    in_step = second;
                } else {
                    return false;
                }
            }
            return true;
        };
        if (!scan(effect.t, false) || (is_step && !scan(effect.t2, true)) || !table || base != 1 ||
            (terms[table->terms].self != 1 && !terms[table->terms].load) ||
            terms[table->terms].base != 0 || (is_step && in_step && effect.times != 1))
            return;
        std::size_t rows = 0;
        Expand(table->a, table->terms, table->size, entry, 0, [&](const Row& row) {
            if (row.value.t != 0)
                return false;
            const s64 value = row.value.o;
            if (value == 0 || (value & 0xFFFFFFFF) == 0xFFFFFFFF)
                return true; // an empty cell
            const s64 address = value + effect.o + (is_step ? effect.o2 : 0);
            if (address < SmallOffset || address >= AddressLimit)
                return false; // the column has ended
            if (!row.sure) {
                out.beyond_table.insert(row.cell);
                return ++rows < 40000;
            }
            if (is_step && in_step)
                out.steps.insert({effect.site, static_cast<GameStep::Slot>(effect.kind), effect.own,
                                  effect.o, value + effect.o2, Unpack(row.value.p)});
            else if (is_step)
                out.steps.insert({effect.site, static_cast<GameStep::Slot>(effect.kind), effect.own,
                                  effect.o + value, effect.o2,
                                  effect.own ? Origin{} : Unpack(effect.p2)});
            else
                out.uses.insert({value + effect.o,
                                 effect.type == Effect::Type::Hook
                                     ? GameUse::Kind::Hook
                                     : static_cast<GameUse::Kind>(effect.kind),
                                 effect.site, effect.has_value, effect.o2, Unpack(effect.p2)});
            return ++rows < 40000;
        });
    }

    struct Sum {
        u32 a{~0u};
        u32 b{};
        s64 times{};
        u32 result{};
    };

    const PluginModule& N;
    Clock::time_point deadline;
    bool expired{};

    Interner<Atom, AtomHash> atoms;
    Interner<Terms, TermsHash> terms;
    Interner<Alts, AltsHash> alternatives; // 0 is the empty set
    Interner<Pieces, PiecesHash> pieces;   // 0 is a vector nothing is known about
    std::vector<Sum> sums = std::vector<Sum>(1 << 16);
    u32 game{};
    u32 alias{};
    u32 self{};
    u32 stack{};
    u32 zero{};

    std::set<u32> entries;
    std::set<s64> pages;
    std::set<s64> code_pointers;
    std::vector<s64> objects;
    std::map<u32, Function> functions;

    std::map<u32, std::map<u8, std::set<Alt>>> globals;
    std::unordered_map<u32, std::set<u32>> readers;
    std::set<u32> changed_globals;
    std::set<u32> new_calls;
    std::map<Bound, s64> bounds;
    std::map<std::pair<u32, u32>, s64> sequence_starts; // by loop and terms

    Function* current{};
    Found* found{};
    std::array<std::set<Alt>, 2> returns;
    std::unordered_map<u64, std::tuple<s64, u32, u64, u32>> replaced; // during one call
};

} // Anonymous namespace

PluginFlow FollowGameAddresses(const PluginModule& plugin, const StartupState& startup,
                               std::chrono::milliseconds limit) {
    return Flow{plugin, startup, Clock::now() + limit}.Run();
}

} // namespace ModTranslator
