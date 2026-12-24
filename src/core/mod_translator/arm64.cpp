// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <bit>

#include "core/mod_translator/arm64.h"

namespace ModTranslator::Arm64 {
namespace {

constexpr std::int64_t Signed(std::uint32_t value, unsigned bits) {
    const std::uint32_t sign = 1u << (bits - 1);
    return static_cast<std::int64_t>(value ^ sign) - static_cast<std::int64_t>(sign);
}

constexpr Reg OrZero(unsigned reg) {
    return static_cast<Reg>(reg == 31 ? Zr : reg);
}

constexpr Reg VecReg(unsigned reg) {
    return static_cast<Reg>(Vec + reg);
}

std::optional<std::uint64_t> BitMask(unsigned n, unsigned immr, unsigned imms, bool wide) {
    const unsigned key = (n << 6) | (~imms & 0x3F);
    const int length = static_cast<int>(std::bit_width(key)) - 1;
    if (length < 1)
        return std::nullopt;
    const unsigned size = 1u << length;
    const unsigned rotate = immr & (size - 1);
    const unsigned top = imms & (size - 1);
    if (top == size - 1)
        return std::nullopt;
    const std::uint64_t all = size == 64 ? ~0ull : (1ull << size) - 1;
    std::uint64_t element = (1ull << (top + 1)) - 1;
    if (rotate != 0)
        element = ((element >> rotate) | (element << (size - rotate))) & all;
    std::uint64_t out = 0;
    for (unsigned i = 0; i < 64; i += size)
        out |= element << i;
    return wide ? out : out & 0xFFFFFFFF;
}

Op Make(Kind kind, Reg r0 = NoReg, Reg r1 = NoReg, Reg r2 = NoReg, Reg r3 = NoReg) {
    Op op;
    op.kind = kind;
    op.r = {r0, r1, r2, r3, NoReg};
    return op;
}

Op Clobber(Reg r0, Reg r1 = NoReg) {
    Op op = Make(Kind::Clobber, r0, r1);
    op.count = static_cast<std::uint8_t>(r1 == NoReg ? 1 : 2);
    return op;
}

Op DecodeMemory(std::uint32_t w, std::int64_t pc) {
    const unsigned rt = w & 31, rn = w >> 5 & 31, rm = w >> 16 & 31;
    const bool vector = (w >> 26 & 1) != 0;
    const Reg r = vector ? VecReg(rt) : OrZero(rt);
    const Reg base = static_cast<Reg>(rn);
    const unsigned size = w >> 30;
    if ((w & 0x3B000000) == 0x18000000) {
        Op op = Make(Kind::Literal, r);
        op.imm = pc + 4 * Signed(w >> 5 & 0x7FFFF, 19);
        op.size = static_cast<std::uint8_t>(vector ? 4 << size : size == 1 ? 8 : 4);
        return !vector && size == 3 ? Make(Kind::Nop) : op;
    }
    constexpr std::array<std::uint8_t, 4> Modes{0, PostIndex, 0, PreIndex};
    if ((w & 0x3A000000) == 0x28000000) {
        const unsigned rt2 = w >> 10 & 31;
        Op op = Make((w >> 22 & 1) != 0 ? Kind::LoadPair : Kind::StorePair, r,
                     vector ? VecReg(rt2) : OrZero(rt2), base);
        op.size = static_cast<std::uint8_t>(vector ? 4 << size : size >= 2 ? 8 : 4);
        op.imm = Signed(w >> 15 & 0x7F, 7) * op.size;
        op.mode = Modes[w >> 23 & 3];
        return op;
    }
    if ((w & 0x3F000000) == 0x08000000) {
        const auto bytes = static_cast<std::uint8_t>(1u << size);
        const bool load = (w >> 22 & 1) != 0;
        const bool ordered = (w >> 23 & 1) != 0;
        const bool pair = (w >> 21 & 1) != 0;
        Op op;
        if (pair && !ordered) {
            if (load)
                return Clobber(OrZero(rt), OrZero(w >> 10 & 31));
            op = Make(Kind::StoreExclusive, Zr, base, OrZero(rm));
        } else if (pair) { // compare and swap
            op = Make(Kind::StoreExclusive, OrZero(rt), base, OrZero(rm));
        } else if (load) {
            op = Make(Kind::Load, OrZero(rt), base);
        } else if (ordered) {
            op = Make(Kind::Store, OrZero(rt), base);
        } else {
            op = Make(Kind::StoreExclusive, OrZero(rt), base, OrZero(rm));
        }
        op.size = bytes;
        return op;
    }
    if ((w & 0x3A000000) == 0x38000000) {
        const unsigned opc = w >> 22 & 3;
        std::uint8_t bytes;
        bool load;
        if (vector) {
            bytes = static_cast<std::uint8_t>(1u << (size | (opc & 2) << 1));
            load = (opc & 1) != 0;
        } else {
            bytes = static_cast<std::uint8_t>(1u << size);
            load = opc != 0;
            if (size == 3 && opc >= 2)
                return Make(Kind::Nop);
        }
        Op op = Make(load ? Kind::Load : Kind::Store, r, base);
        op.size = bytes;
        if ((w >> 24 & 1) != 0) {
            op.imm = static_cast<std::int64_t>(w >> 10 & 0xFFF) * bytes;
            return op;
        }
        const unsigned index = w >> 10 & 3;
        if ((w >> 21 & 1) == 0) {
            op.imm = Signed(w >> 12 & 0x1FF, 9);
            op.mode = Modes[index];
            return op;
        }
        if (index == 2) {
            op.kind = load ? Kind::LoadReg : Kind::StoreReg;
            op.r[2] = OrZero(rm);
            op.scale = (w >> 12 & 1) != 0 ? bytes : 1;
            return op;
        }
        if (index == 0 && !vector) { // atomic memory operation
            op = Make(Kind::StoreExclusive, OrZero(rm), base, OrZero(rt));
            op.size = bytes;
            return op;
        }
        return Clobber(r);
    }
    if ((w & 0xBE000000) == 0x0C000000) {
        const bool moves = (w >> 23 & 1) != 0;
        if ((w >> 22 & 1) != 0) {
            Op op = Make(Kind::Clobber);
            for (unsigned i = 0; i < 4; ++i)
                op.r[i] = VecReg((rt + i) & 31);
            op.count = 4;
            if (moves)
                op.r[op.count++] = base;
            return op;
        }
        Op op = Make(Kind::VecStore, base);
        op.mode = moves;
        return op;
    }
    return {};
}

Op DecodeVector(std::uint32_t w) {
    const unsigned rd = w & 31, rn = w >> 5 & 31, rm = w >> 16 & 31;
    const Reg vd = VecReg(rd), vn = VecReg(rn);
    const bool wide = (w >> 31) != 0;
    if ((w & 0x5F20FC00) == 0x1E200000) {
        const unsigned opcode = w >> 16 & 7;
        const bool high = (w >> 19 & 1) != 0;
        if (opcode == 7 || opcode == 6) {
            Op op = opcode == 7 ? Make(Kind::VecInsert, vd, OrZero(rn))
                                : Make(Kind::VecGet, OrZero(rd), vn);
            op.imm = high;
            op.size = wide ? 8 : 4;
            op.mode = !high;
            return op;
        }
        return Clobber(opcode == 2 || opcode == 3 ? vd : OrZero(rd));
    }
    if ((w & 0x5F200000) == 0x1E000000)
        return Clobber((w >> 16 & 7) <= 1 ? OrZero(rd) : vd);
    const auto lane = [&](Kind kind, Reg to, Reg from) {
        const unsigned imm5 = w >> 16 & 31;
        const unsigned shift = static_cast<unsigned>(std::countr_zero(imm5));
        if (imm5 == 0 || (shift != 2 && shift != 3))
            return Clobber(to);
        Op op = Make(kind, to, from);
        op.imm = imm5 >> (shift + 1);
        op.size = static_cast<std::uint8_t>(1u << shift);
        return op;
    };
    if ((w & 0xBFE0FC00) == 0x0E003C00)
        return lane(Kind::VecGet, OrZero(rd), vn);
    if ((w & 0xBFE0FC00) == 0x0E002C00)
        return Clobber(OrZero(rd));
    if ((w & 0xFFE0FC00) == 0x4E001C00)
        return lane(Kind::VecInsert, vd, OrZero(rn));
    if ((w & 0xBFE0FC00) == 0x0E000C00)
        return lane(Kind::VecDup, vd, OrZero(rn));
    if ((w & 0x9FF80400) == 0x0F000400 && (w & 0x703E0) == 0 && (w >> 29 & 1) == 0)
        return Make(Kind::VecZero, vd);
    if ((w & 0xBFF8FC00) == 0x2F00E400 && (w & 0x703E0) == 0)
        return Make(Kind::VecZero, vd);
    if (((w & 0xBFE0FC00) == 0x0EA01C00 && rn == rm) || (w & 0xFF3FFC00) == 0x1E204000)
        return Make(Kind::VecMove, vd, vn);
    if ((w & 0xFFE0FC00) == 0x4EC03800)
        return Make(Kind::VecZip, vd, vn, VecReg(rm));
    if ((w & 0xFFFFFC00) == 0x6E180400)
        return Make(Kind::VecZip, vd, vd, vn);
    if ((w & 0xFF20FC07) == 0x1E202000 || (w & 0xFF200C00) == 0x1E200400)
        return Make(Kind::Nop);
    return Clobber(vd);
}

} // Anonymous namespace

Op Decode(std::uint32_t w, std::int64_t pc) {
    const unsigned group = w >> 25 & 15;
    const unsigned rd = w & 31, rn = w >> 5 & 31, rm = w >> 16 & 31;
    const bool wide = (w >> 31) != 0;
    if (group == 8 || group == 9) { // with an immediate
        const unsigned k = w >> 23 & 7;
        if (k < 2) {
            const std::int64_t value = Signed((w >> 5 & 0x7FFFF) << 2 | (w >> 29 & 3), 21);
            Op op = Make(Kind::Address, OrZero(rd));
            op.imm = wide ? (pc & ~std::int64_t{0xFFF}) + value * 0x1000 : pc + value;
            return op;
        }
        if (k == 2) {
            std::int64_t imm = w >> 10 & 0xFFF;
            if ((w >> 22 & 1) != 0)
                imm <<= 12;
            if ((w >> 30 & 1) != 0)
                imm = -imm;
            Op op;
            if ((w >> 29 & 1) != 0) {
                op = Make(Kind::Compare, OrZero(rd), static_cast<Reg>(rn));
                op.imm = -imm;
            } else {
                op = Make(Kind::AddImm, static_cast<Reg>(rd), static_cast<Reg>(rn));
                op.imm = imm;
            }
            op.wide = wide;
            return op;
        }
        if (k == 4) {
            const auto mask = BitMask(w >> 22 & 1, w >> 16 & 63, w >> 10 & 63, wide);
            const unsigned opcode = w >> 29 & 3;
            if (!mask)
                return Clobber(OrZero(rd));
            Op op = Make(Kind::Logic, opcode == 3 ? OrZero(rd) : static_cast<Reg>(rd), OrZero(rn));
            op.imm = static_cast<std::int64_t>(*mask);
            op.mode = static_cast<std::uint8_t>(opcode);
            op.wide = wide;
            return op;
        }
        if (k == 5) {
            const unsigned opcode = w >> 29 & 3;
            const unsigned shift = (w >> 21 & 3) * 16;
            const std::uint64_t imm = w >> 5 & 0xFFFF;
            if (opcode == 1)
                return {};
            Op op = Make(opcode == 3 ? Kind::MoveKeep : Kind::Constant, OrZero(rd));
            op.wide = wide;
            if (opcode == 3) {
                op.imm = static_cast<std::int64_t>(imm);
                op.scale = shift;
                return op;
            }
            std::uint64_t value = imm << shift;
            if (opcode == 0)
                value = ~value & (wide ? ~0ull : 0xFFFFFFFFull);
            op.imm = static_cast<std::int64_t>(value);
            return op;
        }
        if (k == 6) {
            Op op = Make(Kind::Bitfield, OrZero(rd), OrZero(rn));
            op.mode = static_cast<std::uint8_t>(w >> 29 & 3);
            op.scale = w >> 16 & 63;
            op.size = static_cast<std::uint8_t>(w >> 10 & 63);
            op.wide = wide;
            return op;
        }
        return Clobber(OrZero(rd));
    }
    if (group == 10 || group == 11) { // branches and system
        const auto target = [&](Kind kind, unsigned shift, unsigned bits) {
            Op op = Make(kind);
            op.imm = pc + 4 * Signed(w >> shift & ((1u << bits) - 1), bits);
            return op;
        };
        if (w >> 26 == 5)
            return target(Kind::Branch, 0, 26);
        if (w >> 26 == 0x25)
            return target(Kind::Call, 0, 26);
        if (w >> 24 == 0x54) {
            Op op = target(Kind::CondBranch, 5, 19);
            op.mode = static_cast<std::uint8_t>(w & 15);
            return op;
        }
        if ((w & 0x7E000000) == 0x34000000) {
            Op op = target(Kind::CondBranch, 5, 19);
            op.r[0] = OrZero(rd);
            op.mode = TestZero;
            return op;
        }
        if ((w & 0x7E000000) == 0x36000000) {
            Op op = target(Kind::CondBranch, 5, 14);
            op.mode = TestBit;
            return op;
        }
        if (w >> 25 == 0x6B) {
            const unsigned opcode = w >> 21 & 15;
            return opcode == 0   ? Make(Kind::BranchReg, OrZero(rn))
                   : opcode == 1 ? Make(Kind::CallReg, OrZero(rn))
                                 : Make(Kind::Return);
        }
        if ((w & 0xFFE0001F) == 0xD4000001) {
            Op op = Make(Kind::Syscall);
            op.imm = w >> 5 & 0xFFFF;
            return op;
        }
        if (w >> 24 == 0xD4)
            return Make(Kind::Stop);
        if ((w & 0xFFF00000) == 0xD5300000 || (w & 0xFFF80000) == 0xD5280000)
            return Clobber(OrZero(rd));
        return Make(Kind::Nop);
    }
    if ((group & 5) == 4)
        return DecodeMemory(w, pc);
    if ((group & 7) == 5) { // between registers
        const Reg zd = OrZero(rd), zn = OrZero(rn), zm = OrZero(rm);
        const unsigned family = w >> 24 & 31;
        const unsigned amount = w >> 10 & 63;
        if (family == 0x0A) {
            const bool plain_or = (w >> 29 & 3) == 1 && (w >> 21 & 1) == 0 && (w >> 22 & 3) == 0;
            if (!plain_or)
                return Clobber(zd);
            Op op;
            if (rn != 31) {
                op = Make(Kind::Or, zd, zn, zm);
                op.scale = amount;
            } else if (amount == 0) {
                op = Make(Kind::Move, zd, zm);
            } else { // shift left
                op = Make(Kind::Bitfield, zd, zm);
                op.mode = 2;
                op.scale = (wide ? 64 : 32) - amount;
                op.size = static_cast<std::uint8_t>((wide ? 63 : 31) - amount);
            }
            op.wide = wide;
            return op;
        }
        if (family == 0x0B) {
            const std::int64_t sign = (w >> 30 & 1) != 0 ? -1 : 1;
            const bool flags = (w >> 29 & 1) != 0;
            Reg to = zd, from = zn;
            std::int64_t scale;
            if ((w >> 21 & 1) != 0) {
                scale = sign * (std::int64_t{1} << (w >> 10 & 7));
                from = static_cast<Reg>(rn);
                if (!flags)
                    to = static_cast<Reg>(rd);
            } else if ((w >> 22 & 3) != 0) {
                scale = 0;
            } else {
                scale = sign * static_cast<std::int64_t>(1ull << amount);
            }
            if (!flags && scale == 0)
                return Clobber(to);
            Op op = Make(flags ? Kind::Compare : Kind::AddReg, to, from, zm);
            op.scale = scale;
            op.wide = wide;
            return op;
        }
        if (family == 0x1B) {
            const unsigned opcode = w >> 21 & 7;
            if (opcode != 0 && opcode != 1 && opcode != 5)
                return Clobber(zd);
            Op op = Make(Kind::MultiplyAdd, zd, zn, zm, OrZero(w >> 10 & 31));
            op.scale = (w >> 15 & 1) != 0 ? -1 : 1;
            op.wide = wide;
            return op;
        }
        if ((w & 0x1FE00000) == 0x1A800000) {
            Op op = Make(Kind::Select, zd, zn, zm);
            op.mode = static_cast<std::uint8_t>((w >> 29 & 2) | (w >> 10 & 1));
            op.condition = static_cast<std::uint8_t>(w >> 12 & 15);
            return op;
        }
        if ((w & 0x1FE00000) == 0x1A400000)
            return Make(Kind::Nop);
        return Clobber(zd);
    }
    if ((group & 7) == 7)
        return DecodeVector(w);
    return {};
}

RegList Writes(const Op& op) {
    RegList out;
    switch (op.kind) {
    case Kind::Clobber:
        for (unsigned i = 0; i < op.count; ++i)
            out.Add(op.r[i]);
        break;
    case Kind::Address:
    case Kind::AddImm:
    case Kind::Compare:
    case Kind::Logic:
    case Kind::MoveKeep:
    case Kind::Constant:
    case Kind::Bitfield:
    case Kind::Move:
    case Kind::Or:
    case Kind::AddReg:
    case Kind::MultiplyAdd:
    case Kind::Select:
    case Kind::VecInsert:
    case Kind::VecGet:
    case Kind::VecDup:
    case Kind::VecZero:
    case Kind::VecMove:
    case Kind::VecZip:
    case Kind::Literal:
    case Kind::LoadReg:
        out.Add(op.r[0]);
        break;
    case Kind::Load:
        out.Add(op.r[0]);
        [[fallthrough]];
    case Kind::Store:
        if (op.mode != 0)
            out.Add(op.r[1]);
        break;
    case Kind::LoadPair:
        out.Add(op.r[0]);
        out.Add(op.r[1]);
        [[fallthrough]];
    case Kind::StorePair:
        if (op.mode != 0)
            out.Add(op.r[2]);
        break;
    case Kind::StoreExclusive:
        out.Add(op.r[2]);
        break;
    case Kind::VecStore:
        if (op.mode != 0)
            out.Add(op.r[0]);
        break;
    default:
        break;
    }
    return out;
}

RegList Reads(const Op& op) {
    RegList out;
    const auto add = [&](std::initializer_list<unsigned> list) {
        for (const unsigned i : list)
            out.Add(op.r[i]);
    };
    switch (op.kind) {
    case Kind::Move:
    case Kind::AddImm:
    case Kind::Logic:
    case Kind::Bitfield:
    case Kind::Load:
    case Kind::VecInsert:
    case Kind::VecDup:
        add({1});
        break;
    case Kind::AddReg:
    case Kind::Or:
    case Kind::Select:
    case Kind::Compare:
    case Kind::LoadReg:
        add({1, 2});
        break;
    case Kind::MultiplyAdd:
        add({1, 2, 3});
        break;
    case Kind::MoveKeep:
    case Kind::CallReg:
    case Kind::BranchReg:
    case Kind::VecStore:
    case Kind::CondBranch:
        add({0});
        break;
    case Kind::Store:
    case Kind::StoreExclusive:
        add({0, 1});
        break;
    case Kind::StoreReg:
    case Kind::StorePair:
        add({0, 1, 2});
        break;
    case Kind::LoadPair:
        add({2});
        break;
    default:
        break;
    }
    return out;
}

std::optional<std::uint32_t> EncodeAdd(unsigned rd, unsigned rn, std::int64_t imm) {
    const std::uint32_t base = imm < 0 ? 0xD1000000 : 0x91000000;
    const std::uint64_t size = static_cast<std::uint64_t>(imm < 0 ? -imm : imm);
    if (size < 0x1000)
        return base | static_cast<std::uint32_t>(size) << 10 | rn << 5 | rd;
    if ((size & 0xFFF) == 0 && size < 0x1000000)
        return base | 1u << 22 | static_cast<std::uint32_t>(size >> 12) << 10 | rn << 5 | rd;
    return std::nullopt;
}

std::optional<std::uint32_t> EncodeBranch(std::int64_t from, std::int64_t to) {
    const std::int64_t distance = to - from;
    if (distance % 4 != 0 || distance < -0x8000000 || distance >= 0x8000000)
        return std::nullopt;
    return 0x14000000u | (static_cast<std::uint32_t>(distance / 4) & 0x3FFFFFF);
}

} // namespace ModTranslator::Arm64
