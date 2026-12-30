#pragma once

// Helpers for unit tests that run guest code. Guest programs are instruction
// words written in the test source (VER-UNIT-001); the functions in `rv` are a
// minimal assembler for them.

#include "core/encoding.hpp"
#include "core/hart.hpp"
#include "core/machine.hpp"
#include "core/platform.hpp"

#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <span>
#include <vector>

namespace rv {

using mym::u32;
using mym::u64;

// Register numbers by ABI name.
inline constexpr u32 zero = 0, ra = 1, sp = 2, t0 = 5, t1 = 6, t2 = 7, s0 = 8, s1 = 9, a0 = 10,
                     a1 = 11, a2 = 12, a3 = 13, a4 = 14, a5 = 15, a6 = 16, a7 = 17;

constexpr u32 imm(mym::i64 value) noexcept {
    return static_cast<u32>(value);
}

constexpr u32 lui(u32 rd, u32 upper20) noexcept {
    return mym::encode::u_type(upper20 << 12, rd, mym::opcode::lui);
}
constexpr u32 auipc(u32 rd, u32 upper20) noexcept {
    return mym::encode::u_type(upper20 << 12, rd, mym::opcode::auipc);
}
constexpr u32 addi(u32 rd, u32 rs1, mym::i64 value) noexcept {
    return mym::encode::i_type(imm(value), rs1, 0, rd, mym::opcode::op_imm);
}
constexpr u32 slli(u32 rd, u32 rs1, u32 shamt) noexcept {
    return mym::encode::i_type(shamt, rs1, 1, rd, mym::opcode::op_imm);
}
constexpr u32 li(u32 rd, mym::i64 value) noexcept {
    return addi(rd, zero, value);
}
constexpr u32 nop() noexcept {
    return addi(zero, zero, 0);
}
constexpr u32 op(u32 funct7, u32 funct3, u32 rd, u32 rs1, u32 rs2) noexcept {
    return mym::encode::r_type(funct7, rs2, rs1, funct3, rd, mym::opcode::op);
}
constexpr u32 op32(u32 funct7, u32 funct3, u32 rd, u32 rs1, u32 rs2) noexcept {
    return mym::encode::r_type(funct7, rs2, rs1, funct3, rd, mym::opcode::op_32);
}
constexpr u32 add(u32 rd, u32 rs1, u32 rs2) noexcept {
    return op(0, 0, rd, rs1, rs2);
}
constexpr u32 load(u32 funct3, u32 rd, u32 rs1, mym::i64 offset) noexcept {
    return mym::encode::i_type(imm(offset), rs1, funct3, rd, mym::opcode::load);
}
constexpr u32 store(u32 funct3, u32 rs2, u32 rs1, mym::i64 offset) noexcept {
    return mym::encode::s_type(imm(offset), rs2, rs1, funct3, mym::opcode::store);
}
constexpr u32 ld(u32 rd, u32 rs1, mym::i64 offset) noexcept {
    return load(3, rd, rs1, offset);
}
constexpr u32 sd(u32 rs2, u32 rs1, mym::i64 offset) noexcept {
    return store(3, rs2, rs1, offset);
}
constexpr u32 sw(u32 rs2, u32 rs1, mym::i64 offset) noexcept {
    return store(2, rs2, rs1, offset);
}
constexpr u32 sb(u32 rs2, u32 rs1, mym::i64 offset) noexcept {
    return store(0, rs2, rs1, offset);
}
constexpr u32 lbu(u32 rd, u32 rs1, mym::i64 offset) noexcept {
    return load(4, rd, rs1, offset);
}
constexpr u32 branch(u32 funct3, u32 rs1, u32 rs2, mym::i64 offset) noexcept {
    return mym::encode::b_type(imm(offset), rs2, rs1, funct3, mym::opcode::branch);
}
constexpr u32 beq(u32 rs1, u32 rs2, mym::i64 offset) noexcept {
    return branch(0, rs1, rs2, offset);
}
constexpr u32 bne(u32 rs1, u32 rs2, mym::i64 offset) noexcept {
    return branch(1, rs1, rs2, offset);
}
constexpr u32 jal(u32 rd, mym::i64 offset) noexcept {
    return mym::encode::j_type(imm(offset), rd, mym::opcode::jal);
}
constexpr u32 jalr(u32 rd, u32 rs1, mym::i64 offset) noexcept {
    return mym::encode::i_type(imm(offset), rs1, 0, rd, mym::opcode::jalr);
}
/// An endless loop: a jump to itself.
constexpr u32 spin() noexcept {
    return jal(zero, 0);
}
constexpr u32 csrrw(u32 rd, u32 csr, u32 rs1) noexcept {
    return mym::encode::i_type(csr, rs1, 1, rd, mym::opcode::system);
}
constexpr u32 csrrs(u32 rd, u32 csr, u32 rs1) noexcept {
    return mym::encode::i_type(csr, rs1, 2, rd, mym::opcode::system);
}
constexpr u32 csrrc(u32 rd, u32 csr, u32 rs1) noexcept {
    return mym::encode::i_type(csr, rs1, 3, rd, mym::opcode::system);
}
constexpr u32 csrrwi(u32 rd, u32 csr, u32 value) noexcept {
    return mym::encode::i_type(csr, value, 5, rd, mym::opcode::system);
}
constexpr u32 csrrsi(u32 rd, u32 csr, u32 value) noexcept {
    return mym::encode::i_type(csr, value, 6, rd, mym::opcode::system);
}
constexpr u32 csrr(u32 rd, u32 csr) noexcept {
    return csrrs(rd, csr, zero);
}
constexpr u32 csrw(u32 csr, u32 rs1) noexcept {
    return csrrw(zero, csr, rs1);
}
inline constexpr u32 ecall = 0x0000'0073;
inline constexpr u32 ebreak = 0x0010'0073;
inline constexpr u32 mret = 0x3020'0073;
inline constexpr u32 wfi = 0x1050'0073;
inline constexpr u32 sret = 0x1020'0073;
inline constexpr u32 sfence_vma = 0x1200'0073;
constexpr u32 op_imm(u32 imm12, u32 funct3, u32 rd, u32 rs1) noexcept {
    return mym::encode::i_type(imm12, rs1, funct3, rd, mym::opcode::op_imm);
}
/// A cache-block operation on the block at the address in rs1 (Zicbom, Zicboz).
constexpr u32 cbo(u32 operation, u32 rs1) noexcept {
    return mym::encode::i_type(operation, rs1, 2, 0, mym::opcode::misc_mem);
}
constexpr u32 load_fp(u32 funct3, u32 rd, u32 rs1, mym::i64 offset) noexcept {
    return mym::encode::i_type(imm(offset), rs1, funct3, rd, mym::opcode::load_fp);
}
constexpr u32 store_fp(u32 funct3, u32 rs2, u32 rs1, mym::i64 offset) noexcept {
    return mym::encode::s_type(imm(offset), rs2, rs1, funct3, mym::opcode::store_fp);
}
/// A landing pad with the given label (Zicfilp).
constexpr u32 lpad(u32 label) noexcept {
    return auipc(zero, label);
}
constexpr u32 amo(u32 funct5, u32 funct3, u32 rd, u32 rs1, u32 rs2) noexcept {
    return mym::encode::r_type(funct5 << 2, rs2, rs1, funct3, rd, mym::opcode::amo);
}
constexpr u32 op_fp(u32 funct7, u32 rm, u32 rd, u32 rs1, u32 rs2) noexcept {
    return mym::encode::r_type(funct7, rs2, rs1, rm, rd, mym::opcode::op_fp);
}

} // namespace rv

namespace mymtest {

inline constexpr mym::u64 ram_base = mym::platform::ram_base;

/// A configuration with a small RAM, so that tests are cheap.
inline mym::MachineConfig small_config() {
    mym::MachineConfig config;
    config.ram_mib = 1;
    return config;
}

/// The bytes of a sequence of 32-bit instruction words.
inline std::vector<mym::u8> bytes_of(std::initializer_list<mym::u32> words) {
    std::vector<mym::u8> bytes;
    for (const mym::u32 word : words) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            bytes.push_back(static_cast<mym::u8>(word >> shift));
        }
    }
    return bytes;
}

/// The size of the header a kernel begins with, and so where the first of
/// its instructions is.
inline constexpr std::size_t kernel_header_size = 64;

/// A kernel for a kernel boot: the RISC-V boot image header, which begins
/// with a jump over itself, and then the given instructions. `load_offset` is
/// where it asks to be, from the start of RAM, and `image_size` the memory it
/// claims, which a loader takes to be at least the file.
inline std::vector<mym::u8> kernel_image(std::initializer_list<mym::u32> code, mym::u64 load_offset,
                                         mym::u64 image_size = 0, mym::u64 flags = 0) {
    std::vector<mym::u8> file(kernel_header_size);
    mym::store_le<mym::u32>(file.data(), rv::jal(rv::zero, kernel_header_size));
    mym::store_le<mym::u64>(file.data() + 8, load_offset);
    mym::store_le<mym::u64>(file.data() + 16, image_size);
    mym::store_le<mym::u64>(file.data() + 24, flags);
    mym::store_le<mym::u32>(file.data() + 32, 2); // header version 0.2
    std::memcpy(file.data() + 48, "RISCV\0\0", 8);
    std::memcpy(file.data() + 56, "RSC\x05", 4);
    const std::vector<mym::u8> words = bytes_of(code);
    file.insert(file.end(), words.begin(), words.end());
    return file;
}

/// A kernel that writes 'K' to the SBI's debug console and then shuts the
/// system down through the SBI: a whole kernel boot in a dozen instructions.
inline std::vector<mym::u8> greeting_kernel(mym::u64 load_offset) {
    return kernel_image(
        {
            rv::lui(rv::a7, 0x44424), // "DBCN"
            rv::addi(rv::a7, rv::a7, 0x34e),
            rv::li(rv::a6, 2), // write a byte
            rv::li(rv::a0, 'K'),
            rv::ecall,
            rv::lui(rv::a7, 0x53525), // "SRST"
            rv::addi(rv::a7, rv::a7, 0x354),
            rv::li(rv::a6, 0),
            rv::li(rv::a0, 0), // shutdown
            rv::li(rv::a1, 0), // for no reason
            rv::ecall,
            rv::spin(),
        },
        load_offset);
}

/// Loads instruction words at the start of RAM, where a machine without an
/// ELF starts executing.
inline void load_program(mym::Machine& machine, std::initializer_list<mym::u32> words,
                         mym::u64 address = ram_base) {
    machine.load_raw(address, bytes_of(words));
}

/// A machine with a small RAM and the given program at the start of it.
struct TestMachine {
    explicit TestMachine(std::initializer_list<mym::u32> words,
                         const mym::MachineConfig& config = small_config())
        : machine(config), hart(machine.hart(0)) {
        load_program(machine, words);
    }

    /// Steps `count` times: each step is one instruction or one trap.
    void step(unsigned count = 1) {
        for (unsigned index = 0; index < count; ++index) {
            machine.step(0);
        }
    }

    mym::u64 read64(mym::u64 address) {
        mym::u8 bytes[8];
        machine.read_memory(address, bytes);
        return mym::load_le<mym::u64>(bytes);
    }

    void write64(mym::u64 address, mym::u64 value) {
        mym::u8 bytes[8];
        mym::store_le(bytes, value);
        machine.write_memory(address, bytes);
    }

    /// Puts the hart in a privilege mode, as an xRET would.
    void enter(mym::u32 mode) {
        hart.privilege = mode;
        hart.context_changed();
    }

    mym::Machine machine;
    mym::Hart& hart;
};

/// Builds Sv39 page tables in guest RAM for tests. Tables are taken in turn
/// from `next_table` on; the first is the root.
struct PageTables {
    static constexpr mym::u64 valid = 1, read = 2, write = 4, execute = 8, user = 16, accessed = 64,
                              dirty = 128;
    /// Everything a kernel page needs so that no access faults.
    static constexpr mym::u64 kernel = valid | read | write | execute | accessed | dirty;

    PageTables(TestMachine& test_machine, mym::u64 first_table)
        : m(test_machine), root(first_table), next_table(first_table + 0x1000) {}

    /// Maps the page (level 0), megapage (1) or gigapage (2) at `address`.
    void map(mym::u64 address, mym::u64 physical, mym::u64 flags, int level = 0) {
        mym::u64 table = root;
        for (int at = 2; at > level; --at) {
            const mym::u64 entry = table + ((address >> (12 + 9 * at)) & 0x1ff) * 8;
            mym::u64 pte = m.read64(entry);
            if ((pte & valid) == 0) {
                pte = ((next_table >> 12) << 10) | valid;
                next_table += 0x1000;
                m.write64(entry, pte);
            }
            table = (pte >> 10) << 12;
        }
        m.write64(table + ((address >> (12 + 9 * level)) & 0x1ff) * 8,
                  ((physical >> 12) << 10) | flags);
    }

    /// The satp value that turns these tables on.
    mym::u64 satp() const { return (mym::u64{8} << 60) | (root >> 12); }

    TestMachine& m;
    mym::u64 root;
    mym::u64 next_table;
};

} // namespace mymtest
