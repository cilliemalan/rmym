/*
 * The public C interface of libmym. This header must stay valid C99.
 *
 * A machine is used by one thread at a time. The only function that may be
 * called on a machine while another call on it is in progress is
 * mym_machine_request_stop. Different machines are independent.
 *
 * Every function that can fail returns a mym_status. On failure the machine is
 * unchanged and output parameters are set to zero.
 */
#ifndef MYM_MYM_H
#define MYM_MYM_H

#include <stddef.h>
#include <stdint.h>

/*
 * MYM_BUILDING_LIBRARY: defined while compiling libmym itself.
 * MYM_STATIC: defined when the C API is compiled straight into a program.
 */
#if defined(MYM_STATIC)
#define MYM_API
#elif defined(_WIN32)
#if defined(MYM_BUILDING_LIBRARY)
#define MYM_API __declspec(dllexport)
#else
#define MYM_API __declspec(dllimport)
#endif
#else
#define MYM_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Values are part of the ABI: append new ones, never renumber. */
typedef enum mym_status {
    MYM_OK = 0,
    MYM_ERROR_INVALID_ARGUMENT = 1,
    MYM_ERROR_OUT_OF_MEMORY = 2,
    MYM_ERROR_INTERNAL = 3,
    /* The machine is not in a state that allows the operation. */
    MYM_ERROR_INVALID_STATE = 4,
    /* The request is valid but this build of mym cannot carry it out. */
    MYM_ERROR_UNSUPPORTED = 5,
    /* An image is malformed, of the wrong kind, or does not fit in RAM. */
    MYM_ERROR_INVALID_IMAGE = 6,

    /* Not a status. Keeps the enum 32 bits wide as values are added. */
    MYM_STATUS_MAX_ENUM = 0x7fffffff
} mym_status;

/* An emulated machine. Opaque; owned by the caller. */
typedef struct mym_machine mym_machine;

/* The library version, e.g. "0.1.0". Static storage; do not free. */
MYM_API const char* mym_version(void);

/* A description of a status, never NULL. Static storage; do not free. */
MYM_API const char* mym_status_string(mym_status status);

/* ---- Configuration and lifecycle ---------------------------------------- */

/* Which tier may execute guest code. Never visible to the guest. */
typedef enum mym_tier_policy {
    MYM_TIER_AUTO = 0,
    MYM_TIER_INTERPRETER_ONLY = 1,
    /* For testing. Fails at creation where there is no JIT. */
    MYM_TIER_JIT_FORCED = 2,

    MYM_TIER_POLICY_MAX_ENUM = 0x7fffffff
} mym_tier_policy;

/*
 * What a machine is created from. It cannot change afterwards.
 *
 * Fill it with mym_machine_config_init, then change what you need. Fields are
 * only ever added at the end; struct_size tells the library which ones the
 * caller knows about.
 */
typedef struct mym_machine_config {
    /* sizeof(mym_machine_config) as the caller was compiled. */
    size_t struct_size;
    /* Number of harts. Default 1. */
    uint32_t hart_count;
    /* Timer ticks advance once per this many retired instructions. Default 100. */
    uint32_t instructions_per_tick;
    /* RAM size in mebibytes, 1 to 65536. Default 256. */
    uint64_t ram_mib;
    /* Default MYM_TIER_AUTO. */
    mym_tier_policy tier_policy;
    /* Background compilation threads; 0 derives it from the host. Default 0. */
    uint32_t jit_threads;
} mym_machine_config;

/* Sets every field of *config to its default. NULL is allowed. */
MYM_API void mym_machine_config_init(mym_machine_config* config);

/*
 * Creates a machine from *config, or from the defaults if config is NULL, and
 * stores it in *out. On failure *out is set to NULL and nothing is created:
 * MYM_ERROR_INVALID_ARGUMENT if a field is out of range, MYM_ERROR_UNSUPPORTED
 * if this build cannot provide what is asked. Release with mym_machine_destroy.
 */
MYM_API mym_status mym_machine_create(const mym_machine_config* config, mym_machine** out);

/* Destroys a machine. NULL is allowed and does nothing. */
MYM_API void mym_machine_destroy(mym_machine* machine);

/*
 * Images may be loaded, and the entry point set, only while no slice has run
 * since the machine was created or last reset; otherwise these fail with
 * MYM_ERROR_INVALID_STATE. An image that is refused changes nothing. The
 * machine keeps its own copy of every image.
 */

/*
 * Loads a 64-bit little-endian RISC-V ELF executable from memory. The first
 * ELF loaded provides the entry point.
 */
MYM_API mym_status mym_machine_load_elf(mym_machine* machine, const void* data, size_t size);

/* Loads raw bytes at a guest physical address. */
MYM_API mym_status mym_machine_load_raw(mym_machine* machine, uint64_t address, const void* data,
                                        size_t size);

/* Overrides the entry point. Without it, and without an ELF, it is the start of RAM. */
MYM_API mym_status mym_machine_set_entry(mym_machine* machine, uint64_t address);

/*
 * Returns the machine to its reset state: RAM zeroed and the images loaded
 * again, every hart at the entry point in M-mode with a0 holding its hart id
 * and a1 the address of the device tree, guest time zero. Allowed in any state,
 * including after power-off. UART output not yet read is kept.
 */
MYM_API mym_status mym_machine_reset(mym_machine* machine);

/* ---- Running ------------------------------------------------------------- */

/* Values are part of the ABI: append new ones, never renumber. */
typedef enum mym_stop_reason {
    /* The slice ran to its end. */
    MYM_STOP_BUDGET_EXHAUSTED = 0,
    /*
     * The slice ran to its end with every hart waiting for an interrupt and no
     * timer set: nothing will happen until the caller supplies input.
     */
    MYM_STOP_IDLE = 1,
    /* A hart reached a breakpoint, or mym_machine_step completed. */
    MYM_STOP_BREAKPOINT = 2,
    /* The guest powered off. The machine will not run again until reset. */
    MYM_STOP_POWER_OFF = 3,
    /* The guest asked for a reset, which has been carried out. */
    MYM_STOP_RESET = 4,
    /* mym_machine_request_stop was called. */
    MYM_STOP_REQUESTED = 5,
    /* A defect in mym. The machine will not run again until reset. */
    MYM_STOP_FATAL_ERROR = 6,

    MYM_STOP_REASON_MAX_ENUM = 0x7fffffff
} mym_stop_reason;

typedef struct mym_run_result {
    mym_stop_reason reason;
    /* The hart concerned, for MYM_STOP_BREAKPOINT. */
    uint32_t hart;
    /* The guest's exit code, for MYM_STOP_POWER_OFF. */
    uint32_t exit_code;
    /* Timer ticks that passed. Less than asked for if the slice ended early. */
    uint64_t ticks;
} mym_run_result;

/*
 * Runs one slice of `ticks` timer ticks and blocks until it ends. The timer
 * nominally ticks at 10 MHz; guest time depends only on instructions retired,
 * never on the host clock. result may be NULL.
 *
 * Fails with MYM_ERROR_INVALID_STATE after power-off or a fatal error.
 */
MYM_API mym_status mym_machine_run(mym_machine* machine, uint64_t ticks, mym_run_result* result);

/*
 * Ends the slice in progress at the next instruction boundary, or the next
 * slice as it starts if none is running. May be called from any thread and
 * from a signal handler, at any time before mym_machine_destroy.
 */
MYM_API void mym_machine_request_stop(mym_machine* machine);

/* ---- Devices ------------------------------------------------------------- */

/* Queues bytes for the guest to receive on its UART. Nothing is dropped. */
MYM_API mym_status mym_machine_uart_write(mym_machine* machine, const void* data, size_t size);

/*
 * Takes up to `capacity` bytes the guest has transmitted on its UART, in
 * order, and stores how many in *size. Bytes not taken are kept.
 */
MYM_API mym_status mym_machine_uart_read(mym_machine* machine, void* buffer, size_t capacity,
                                         size_t* size);

/* ---- Inspection and debugging -------------------------------------------- */

/*
 * Register numbers: 0 to 31 are x0 to x31, 32 to 63 are f0 to f31 as raw
 * 64-bit patterns, and 64 is the program counter.
 */
#define MYM_REGISTER_X0 0u
#define MYM_REGISTER_F0 32u
#define MYM_REGISTER_PC 64u

MYM_API mym_status mym_machine_read_register(mym_machine* machine, uint32_t hart, uint32_t number,
                                             uint64_t* value);
MYM_API mym_status mym_machine_write_register(mym_machine* machine, uint32_t hart, uint32_t number,
                                              uint64_t value);

/*
 * Reads or writes a CSR by its 12-bit address, as M-mode code in the guest
 * would: a write is legalised the same way, and a CSR the guest could not
 * access fails with MYM_ERROR_INVALID_ARGUMENT.
 */
MYM_API mym_status mym_machine_read_csr(mym_machine* machine, uint32_t hart, uint32_t address,
                                        uint64_t* value);
MYM_API mym_status mym_machine_write_csr(mym_machine* machine, uint32_t hart, uint32_t address,
                                         uint64_t value);

/*
 * Reads or writes guest physical memory. The whole range must be RAM, which
 * starts at 0x80000000; device registers cannot be reached this way.
 */
MYM_API mym_status mym_machine_read_memory(mym_machine* machine, uint64_t address, void* buffer,
                                           size_t size);
MYM_API mym_status mym_machine_write_memory(mym_machine* machine, uint64_t address,
                                            const void* data, size_t size);

/*
 * Adds or removes a breakpoint. A slice ends with MYM_STOP_BREAKPOINT before
 * a hart executes the instruction at a breakpoint, except the first
 * instruction of the slice. Breakpoints are invisible to the guest. Removing
 * one that does not exist fails with MYM_ERROR_INVALID_ARGUMENT.
 */
MYM_API mym_status mym_machine_add_breakpoint(mym_machine* machine, uint32_t hart,
                                              uint64_t address);
MYM_API mym_status mym_machine_remove_breakpoint(mym_machine* machine, uint32_t hart,
                                                 uint64_t address);

/*
 * Runs one hart until it has retired one instruction or taken one trap, and
 * reports MYM_STOP_BREAKPOINT unless something else stopped it. result may be
 * NULL.
 */
MYM_API mym_status mym_machine_step(mym_machine* machine, uint32_t hart, mym_run_result* result);

#ifdef __cplusplus
}
#endif

#endif /* MYM_MYM_H */
