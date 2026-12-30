#pragma once

// A generator of random guest programs (VER-TIER-003): valid and invalid
// instructions, branches and jumps to aligned, unaligned and mid-instruction
// targets, traps, and stores into the code itself. What such a program does
// is beside the point; that every tier policy does the same is the point.
// The unit tests run a few and the fuzzing target many.

#include "core/decode.hpp"
#include "core/encoding.hpp"
#include "core/machine.hpp"
#include "core/platform.hpp"

#include <cstddef>
#include <span>
#include <vector>

namespace mymtest {

/// Where a random program's parts are in RAM, which must be 1 MiB or more.
namespace random_layout {
inline constexpr mym::u64 start = mym::platform::ram_base;
/// The trap handler: it steps over whatever trapped.
inline constexpr mym::u64 handler = start + 0x100;
inline constexpr mym::u64 code = start + 0x1000;
inline constexpr mym::u64 data = start + 0x8000;
} // namespace random_layout

/// A small generator of its own, so that a seed means the same program on
/// every host.
class RandomSource {
public:
    explicit RandomSource(mym::u64 seed) : state_(seed * 0x9e37'79b9'7f4a'7c15u + 0x1234'5678) {}

    mym::u64 next() noexcept {
        state_ ^= state_ << 13;
        state_ ^= state_ >> 7;
        state_ ^= state_ << 17;
        return state_ * 0x2545'f491'4f6c'dd1du;
    }
    mym::u32 below(mym::u32 limit) noexcept { return static_cast<mym::u32>(next() >> 33) % limit; }

private:
    mym::u64 state_;
};

/// The bytes of a random program's code, to be placed at random_layout::code.
/// `choices` supplies the randomness: a generator's output, or a fuzzer's
/// input. It reads as zeroes once it runs out.
inline std::vector<mym::u8> random_code(std::span<const mym::u8> choices, std::size_t words) {
    std::size_t taken = 0;
    const auto byte = [&]() -> mym::u32 { return taken < choices.size() ? choices[taken++] : 0; };
    const auto word = [&]() -> mym::u32 {
        mym::u32 value = 0;
        for (int index = 0; index < 4; ++index) {
            value = (value << 8) | byte();
        }
        return value;
    };
    // Registers that the program is started with pointers in: x8 to data,
    // x9 into its own code, x1 and x5 to code to jump to.
    static constexpr mym::u32 pointers[] = {8, 8, 8, 9, 1, 5};

    std::vector<mym::u8> code;
    const auto emit32 = [&code](mym::u32 instruction) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            code.push_back(static_cast<mym::u8>(instruction >> shift));
        }
    };
    while (code.size() < words * 4) {
        const mym::u32 kind = byte() % 16;
        if (kind == 0) {
            emit32(word()); // anything at all
        } else if (kind == 1) {
            // Sixteen bits, which may be a compressed instruction, and put
            // what follows at an address that is not a multiple of four.
            const mym::u32 half = word();
            code.push_back(static_cast<mym::u8>(half));
            code.push_back(static_cast<mym::u8>(half >> 8));
        } else {
            // An instruction of the table, its free bits random.
            const mym::u32 number = 1 + word() % (static_cast<mym::u32>(mym::op_count) - 1);
            const mym::OpInfo& chosen = mym::op_info[number];
            mym::u32 instruction = (word() & ~chosen.mask) | chosen.match;
            const mym::u32 opcode = instruction & 0x7f;
            const bool is_load = opcode == 0x03 || opcode == 0x07;
            const bool is_store = opcode == 0x23 || opcode == 0x27;
            const bool is_branch = opcode == 0x63;
            const bool is_jalr = opcode == 0x67;
            const bool is_atomic = opcode == 0x2f;
            if ((is_load || is_store || is_jalr || is_atomic) && byte() % 4 != 0) {
                // Through a pointer, so that it mostly lands somewhere.
                const mym::u32 base = pointers[byte() % std::size(pointers)];
                instruction = (instruction & ~(31u << 15)) | (base << 15);
                if (is_load || is_jalr) {
                    instruction = (instruction & 0x000f'ffffu) | ((byte() & 0x7f) << 20);
                } else if (is_store) {
                    instruction = (instruction & 0x01ff'f07fu) | ((byte() & 0x1f) << 7) |
                                  ((byte() & 3u) << 25);
                }
            }
            if (is_branch || opcode == 0x6f) {
                // A short way, forwards or back, to an even address.
                const mym::i64 distance = (byte() & 0x3e) | 2;
                const auto offset = static_cast<mym::u32>(byte() % 3 == 0 ? -distance : distance);
                instruction =
                    is_branch
                        ? mym::encode::b_type(offset, (instruction >> 20) & 31,
                                              (instruction >> 15) & 31, (instruction >> 12) & 7,
                                              mym::opcode::branch)
                        : mym::encode::j_type(offset, (instruction >> 7) & 31, mym::opcode::jal);
            }
            emit32(instruction);
        }
    }
    return code;
}

/// Loads a random program into a fresh machine and readies the hart for it.
inline void load_random_program(mym::Machine& machine, std::span<const mym::u8> code,
                                mym::u64 seed) {
    using namespace random_layout;
    // The handler: mepc += 4; mret. It uses t6 and nothing else.
    static constexpr mym::u32 handler_words[] = {
        0x34102ff3, // csrr t6, mepc
        0x004f8f93, // addi t6, t6, 4
        0x341f9073, // csrw mepc, t6
        0x30200073, // mret
    };
    std::vector<mym::u8> bytes;
    for (const mym::u32 instruction : handler_words) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            bytes.push_back(static_cast<mym::u8>(instruction >> shift));
        }
    }
    machine.load_raw(handler, bytes);
    machine.load_raw(random_layout::code, code);
    machine.set_entry(random_layout::code);

    RandomSource random(seed);
    for (mym::u32 number = 1; number < 32; ++number) {
        // Small numbers, large ones, and ones with every bit in play.
        const mym::u64 value = random.next();
        const mym::u32 shape = random.below(4);
        machine.write_register(0, number,
                               shape == 0   ? value & 0xff
                               : shape == 1 ? value | 0xffff'ffff'0000'0000u
                               : shape == 2 ? value >> 32
                                            : value);
        machine.write_register(0, mym::reg::f0 + number, random.next());
    }
    machine.write_register(0, 8, data + 0x800);
    machine.write_register(0, 9, random_layout::code + 0x40);
    machine.write_register(0, 1, random_layout::code + 4 * random.below(64));
    machine.write_register(0, 5, random_layout::code + 2 * random.below(128));
    machine.write_csr(0, mym::csr::mtvec, handler);
    // Floating point on, so that its instructions do more than trap.
    machine.write_csr(0, mym::csr::mstatus, mym::mstatus::fs & (mym::u64{1} << 13));
}

/// The bytes a seed chooses a program by.
inline std::vector<mym::u8> random_choices(mym::u64 seed, std::size_t count) {
    RandomSource random(seed);
    std::vector<mym::u8> choices(count);
    for (mym::u8& byte : choices) {
        byte = static_cast<mym::u8>(random.next() >> 56);
    }
    return choices;
}

/// Runs a random program under one tier policy for `ticks` instructions, cut
/// into slices of awkward lengths, and returns the state digest, RAM
/// included, at every slice boundary (VER-TIER-001). The JIT is given a
/// small code cache, so that it fills, and under `auto` compiles at once.
inline std::vector<mym::u64> run_random_program(mym::TierPolicy policy,
                                                std::span<const mym::u8> code, mym::u64 seed,
                                                mym::u64 ticks) {
    static constexpr mym::u64 slices[] = {1, 3, 64, 2, 7, 1, 257, 5, 11, 100};
    mym::MachineConfig config;
    config.ram_mib = mym::platform::min_ram_mib;
    config.instructions_per_tick = 1;
    config.tier_policy = policy;
    config.jit_threshold = 1;
    config.jit_threads = 1;
    config.jit_cache_kib = 128;
    mym::Machine machine(config);
    load_random_program(machine, code, seed);
    std::vector<mym::u64> digests;
    mym::u64 done = 0;
    for (std::size_t index = 0; done < ticks; ++index) {
        const mym::u64 slice = slices[index % std::size(slices)];
        const mym::RunResult result = machine.run(slice);
        done += slice;
        digests.push_back(machine.digest(true));
        if (result.reason != mym::StopReason::budget_exhausted &&
            result.reason != mym::StopReason::idle) {
            break; // powered off, reset, or failed: the same in every tier
        }
    }
    return digests;
}

} // namespace mymtest
