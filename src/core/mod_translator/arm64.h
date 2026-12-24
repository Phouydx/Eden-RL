// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace ModTranslator::Arm64 {

// Register numbers: 0-30 general, 31 the stack pointer, 32 the zero register, 33-64 vectors.
using Reg = std::uint8_t;
constexpr Reg Sp = 31;
constexpr Reg Zr = 32;
constexpr Reg Vec = 33;
constexpr Reg NoReg = 0xFF;

enum class Kind : std::uint8_t {
    Undefined,
    Nop,
    Stop,
    Clobber,  // r[0..count): registers that get an unknown value
    Address,  // r0 = plugin address imm
    AddImm,   // r0 = r1 + imm
    Compare,  // r0 = r1 - imm, or r1 + scale * r2; sets the flags
    Logic,    // r0 = r1 (and, or, xor, and) imm, chosen by mode
    MoveKeep, // 16 bits of r0 at bit `scale` = imm
    Constant, // r0 = imm
    Bitfield, // r0 = r1, mode 0 signed, 1 insert, 2 unsigned; scale = rotate, size = top bit
    Branch,
    Call,
    CondBranch, // mode: condition, or TestZero / TestBit
    BranchReg,
    CallReg,
    Return,
    Syscall,
    Move,        // r0 = r1
    Or,          // r0 = r1 | r2 << scale
    AddReg,      // r0 = r1 + scale * r2
    MultiplyAdd, // r0 = r3 + scale * r1 * r2
    Select,      // r0 = r1 or r2, changed as mode says
    VecInsert,   // lane imm of r0 = r1; mode 1 clears the rest
    VecGet,      // r0 = lane imm of r1
    VecDup,
    VecZero,
    VecMove,
    VecZip,
    Literal,        // r0 = memory at imm
    Load,           // r0 = [r1 + imm]
    Store,          // [r1 + imm] = r0
    LoadPair,       // r0, r1 = [r2 + imm]
    StorePair,      // [r2 + imm] = r0, r1
    LoadReg,        // r0 = [r1 + scale * r2]
    StoreReg,       // [r1 + scale * r2] = r0
    StoreExclusive, // [r1] = r0, r2 = result
    VecStore,       // several registers at [r0]; mode 1 moves r0
};

constexpr std::uint8_t TestZero = 0x80;
constexpr std::uint8_t TestBit = 0x81;

// How a memory access moves its base register.
constexpr std::uint8_t PreIndex = 1;
constexpr std::uint8_t PostIndex = 2;

struct Op {
    Kind kind{Kind::Undefined};
    std::array<Reg, 5> r{NoReg, NoReg, NoReg, NoReg, NoReg};
    std::uint8_t count{};
    std::uint8_t size{};
    std::uint8_t mode{};
    std::uint8_t condition{};
    bool wide{};
    std::int64_t imm{};
    std::int64_t scale{};
};

// Only what following an address through a program needs. Every other instruction is reported as
// the registers it overwrites. Addresses are relative to the module.
Op Decode(std::uint32_t word, std::int64_t pc);

struct RegList {
    std::array<Reg, 5> regs{};
    std::uint8_t count{};

    void Add(Reg reg) {
        if (reg != Zr && reg != NoReg)
            regs[count++] = reg;
    }
    bool Has(Reg reg) const {
        for (unsigned i = 0; i < count; ++i) {
            if (regs[i] == reg)
                return true;
        }
        return false;
    }
    const Reg* begin() const {
        return regs.data();
    }
    const Reg* end() const {
        return regs.data() + count;
    }
};

RegList Writes(const Op& op);
RegList Reads(const Op& op);

// Instruction words. Empty when the values do not fit.
std::optional<std::uint32_t> EncodeAdd(unsigned rd, unsigned rn, std::int64_t imm);
std::optional<std::uint32_t> EncodeBranch(std::int64_t from, std::int64_t to);

} // namespace ModTranslator::Arm64
