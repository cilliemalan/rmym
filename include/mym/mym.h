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
    /* A virtual address does not translate: the access would fault. */
    MYM_ERROR_NOT_MAPPED = 7,
    /* A snapshot is malformed, or holds a state no machine could be in. */
    MYM_ERROR_INVALID_SNAPSHOT = 8,
    /* The host failed an operation on a disk file. */
    MYM_ERROR_HOST_FAILURE = 9,
    /* A disk file is not the one a snapshot was taken with. */
    MYM_ERROR_DISK_MISMATCH = 10,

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

/* What a disk is: bits of mym_disk_config.flags. */
/* The guest may only read the disk. It has no delta. */
#define MYM_DISK_READ_ONLY 1u
/* The disk may be committed. Its file is then opened for writing as well. */
#define MYM_DISK_COMMIT 2u

/* The most disks a machine may have. */
#define MYM_MAX_DISKS 4u

/*
 * A disk of a machine: a virtio block device that holds the bytes of a disk
 * file, a raw file of the host whose size is a whole number of 512-byte
 * sectors. The guest never changes the file. What it writes goes to the
 * disk's delta, which the machine holds in memory until
 * mym_machine_disk_commit writes it into the file. Nothing else may write
 * the file while a machine has it.
 */
typedef struct mym_disk_config {
    /* The disk file. UTF-8 on every host, NUL-terminated. */
    const char* path;
    /* MYM_DISK_READ_ONLY or MYM_DISK_COMMIT, or neither; not both. */
    uint32_t flags;
    /*
     * How many bytes the guest may write before a commit: a whole number of
     * 4096-byte blocks, counted as the blocks written to. A write past it
     * fails in the guest as an I/O error. 0 is the default, 1 GiB. Not looked
     * at for a read-only disk.
     */
    uint64_t write_capacity;
} mym_disk_config;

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
    /* Number of harts, 1 to 64. Default 1. */
    uint32_t hart_count;
    /* Timer ticks advance once per this many retired instructions. Default 100. */
    uint32_t instructions_per_tick;
    /* RAM size in mebibytes, 1 to 65536. Default 256. */
    uint64_t ram_mib;
    /* Default MYM_TIER_AUTO. */
    mym_tier_policy tier_policy;
    /* Background compilation threads, of which at most 16 are started; 0
       derives it from the host. Default 0. */
    uint32_t jit_threads;
    /*
     * The disks, which the guest finds in the first virtio-mmio slots in this
     * order, so that the first is its /dev/vda. At most MYM_MAX_DISKS.
     * Default none. The array and its paths need only last for the call.
     */
    const mym_disk_config* disks;
    uint32_t disk_count;
} mym_machine_config;

/* Sets every field of *config to its default. NULL is allowed. */
MYM_API void mym_machine_config_init(mym_machine_config* config);

/*
 * Creates a machine from *config, or from the defaults if config is NULL, and
 * stores it in *out. On failure *out is set to NULL and nothing is created:
 * MYM_ERROR_INVALID_ARGUMENT if a field is out of range, MYM_ERROR_UNSUPPORTED
 * if this build cannot provide what is asked, MYM_ERROR_HOST_FAILURE if a
 * disk file cannot be opened, and MYM_ERROR_INVALID_IMAGE if one is empty or
 * not whole sectors. Release with mym_machine_destroy.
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
 * Loads a kernel and makes this a kernel boot: the machine starts the kernel
 * itself, in S-mode, and answers its SBI calls, so that no firmware is needed.
 * A machine that is given no kernel is a firmware boot, in which the images
 * are everything that runs.
 *
 * The kernel is a flat RISC-V boot image, the `Image` file a Linux build
 * produces, uncompressed. The machine places it where its header asks, and at
 * reset hart 0 is at its first instruction in S-mode, with a0 holding the
 * hart id, a1 the address of the device tree, satp zero and interrupts off.
 * Any other harts are stopped, for the kernel to start. An environment call
 * from S-mode is then answered as the RISC-V SBI specification, version 2.0,
 * describes, with the base, timer, system reset, debug console, IPI, remote
 * fence and hart state management extensions and no other. A trap that would be taken in
 * M-mode, which nothing the kernel does causes, ends the slice with
 * MYM_STOP_FATAL_ERROR.
 *
 * Allowed when images are, and leaves the machine in its reset state, as
 * mym_machine_reset does. Another kernel replaces the first. Fails with
 * MYM_ERROR_INVALID_IMAGE if the data has no such header, or the kernel does
 * not fit in RAM clear of what is already loaded, and with
 * MYM_ERROR_INVALID_STATE if the machine has an ELF image or a stated entry
 * point, which belong to a firmware boot; those two fail the same way once a
 * kernel is loaded. Raw images may accompany a kernel, outside its memory.
 */
MYM_API mym_status mym_machine_load_kernel(mym_machine* machine, const void* data, size_t size);

/*
 * The initrd and the command line are for a guest that reads them from the
 * device tree, as Linux does. The machine holds one of each: giving another
 * replaces the first. Both are allowed when images are, and leave the machine
 * in its reset state, as mym_machine_reset does, because the device tree
 * changes and may move. Either fails with MYM_ERROR_INVALID_IMAGE, changing
 * nothing, if it would leave no room in RAM for an image already loaded.
 */

/*
 * Supplies the initial RAM disk. The machine chooses where it goes, at the top
 * of RAM below the device tree, and says so in the tree's /chosen node. A size
 * of zero removes it.
 */
MYM_API mym_status mym_machine_load_initrd(mym_machine* machine, const void* data, size_t size);

/*
 * Sets the command line, the `bootargs` of the device tree's /chosen node,
 * from a NUL-terminated string of at most 65536 bytes. NULL or an empty string
 * removes it; the machine adds nothing of its own.
 */
MYM_API mym_status mym_machine_set_command_line(mym_machine* machine, const char* text);

/*
 * Returns the machine to its reset state: RAM zeroed and the images loaded
 * again, every hart at the entry point in M-mode with a0 holding its hart id
 * and a1 the address of the device tree, guest time zero. In a kernel boot the
 * hart is at the kernel instead, as mym_machine_load_kernel describes. Allowed
 * in any state, including after power-off. UART output not yet read is kept.
 */
MYM_API mym_status mym_machine_reset(mym_machine* machine);

/*
 * Commits a disk, named by its place in the configuration from 0: writes its
 * delta into its disk file, has the host make that durable, and empties the
 * delta. The guest sees no change. Allowed between slices in any state but
 * after a fatal error, after a power-off in particular.
 *
 * Fails with MYM_ERROR_INVALID_ARGUMENT for a disk the machine does not
 * have, with MYM_ERROR_INVALID_STATE for one that was not configured with
 * MYM_DISK_COMMIT, and with MYM_ERROR_HOST_FAILURE if the host fails, in
 * which case the delta is whole and the commit can be made again. A snapshot
 * taken before a commit can no longer be restored with the file as the
 * commit left it.
 */
MYM_API mym_status mym_machine_disk_commit(mym_machine* machine, uint32_t disk);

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
    /*
     * The instruction trace is on and holds MYM_TRACE_BUFFER_LIMIT unread
     * bytes. Read it with mym_machine_trace_read and run again.
     */
    MYM_STOP_TRACE_FULL = 7,
    /*
     * The host failed the machine: a disk file could not be read. Neither a
     * defect in mym nor an error of the guest. The machine will not run again
     * until reset.
     */
    MYM_STOP_HOST_ERROR = 8,

    MYM_STOP_REASON_MAX_ENUM = 0x7fffffff
} mym_stop_reason;

typedef struct mym_run_result {
    mym_stop_reason reason;
    /*
     * The hart concerned: the one that reached the breakpoint, or that asked
     * for the power-off or the reset.
     */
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

/* The kinds of memory access, for mym_machine_translate. */
typedef enum mym_access {
    MYM_ACCESS_READ = 1,
    MYM_ACCESS_WRITE = 2,
    MYM_ACCESS_EXECUTE = 4,

    MYM_ACCESS_MAX_ENUM = 0x7fffffff
} mym_access;

/*
 * Translates a guest virtual address to a physical one, as an access of the
 * given kind by the hart would be translated now: with its privilege mode,
 * page tables and physical memory protection. Changes nothing. Fails with
 * MYM_ERROR_NOT_MAPPED if the access would fault.
 */
MYM_API mym_status mym_machine_translate(mym_machine* machine, uint32_t hart, uint64_t address,
                                         mym_access access, uint64_t* physical);

/*
 * The instruction trace. While it is on, the machine records every retired
 * instruction and every trap, and runs much more slowly. Turning it on or off
 * never changes what the guest does. Records accumulate inside the machine
 * until read; turning the trace off keeps those not yet read.
 *
 * A record is a 24-byte header followed by its changes, 24 bytes each. All
 * fields are little-endian.
 *
 *   Header                                  Change
 *   uint32  size of the record, in bytes    uint8   kind (MYM_TRACE_CHANGE_*)
 *   uint8   kind (MYM_TRACE_RETIRED, _TRAP) uint8   bytes stored, for memory; else 8
 *   uint8   privilege mode before: 0, 1, 3  uint16  register number or CSR address
 *   uint16  hart                            uint32  zero
 *   uint64  program counter                 uint64  virtual address, for memory; else 0
 *   uint32  instruction bits                uint64  new value
 *   uint32  number of changes
 *
 * A trap record is an exception or an interrupt taken at the program counter;
 * its instruction bits are those found there, or zero if they could not be
 * fetched, and its changes include the trap CSRs. Changes are listed for
 * integer registers, floating-point registers, CSRs that hold state of their
 * own (not views such as sstatus, and not the counters), and memory.
 */
#define MYM_TRACE_RETIRED 0u
#define MYM_TRACE_TRAP 1u
#define MYM_TRACE_CHANGE_X 0u
#define MYM_TRACE_CHANGE_F 1u
#define MYM_TRACE_CHANGE_CSR 2u
#define MYM_TRACE_CHANGE_MEMORY 3u
#define MYM_TRACE_HEADER_SIZE 24u
#define MYM_TRACE_CHANGE_SIZE 24u
/* No record is longer than this. */
#define MYM_TRACE_RECORD_MAX 4096u
/* A slice ends with MYM_STOP_TRACE_FULL once this many bytes are unread. */
#define MYM_TRACE_BUFFER_LIMIT 1048576u

/* Turns the trace on (non-zero) or off (zero). */
MYM_API mym_status mym_machine_set_trace(mym_machine* machine, int enabled);

/*
 * Takes whole trace records, oldest first, up to `capacity` bytes, and stores
 * the number of bytes in *size. Fails with MYM_ERROR_INVALID_ARGUMENT if a
 * record is waiting and capacity is too small for it; MYM_TRACE_RECORD_MAX
 * is always enough.
 */
MYM_API mym_status mym_machine_trace_read(mym_machine* machine, void* buffer, size_t capacity,
                                          size_t* size);

/*
 * Snapshots. A snapshot is the complete state of a machine: its
 * configuration, its images, its harts, RAM and devices, UART bytes not yet
 * read among them. Of a disk it holds the delta and a SHA-256 digest of the
 * disk file, for which the file is read whole, and neither the file nor its
 * path. It holds nothing derived, such as compiled code, and
 * nothing that is the caller's and not the machine's: the trace, breakpoints
 * and a pending mym_machine_request_stop are not in it. It is portable
 * between hosts, and is to be read by the version of mym that wrote it.
 *
 * mym_machine_snapshot takes one of the machine as it is, between slices,
 * and keeps it inside the machine, in place of whatever was left unread of an
 * earlier one; it stores the snapshot's size in bytes in *size. The caller
 * then collects it with mym_machine_snapshot_read, which takes its next bytes,
 * up to `capacity` of them, and stores how many in *size: none once it has
 * all been read, when the machine no longer holds it. Taking a snapshot does
 * not change the machine. It fails with MYM_ERROR_INVALID_STATE after a
 * fatal error or a host error, and with MYM_ERROR_HOST_FAILURE if a disk
 * file cannot be read.
 */
MYM_API mym_status mym_machine_snapshot(mym_machine* machine, uint64_t* size);
MYM_API mym_status mym_machine_snapshot_read(mym_machine* machine, void* buffer, size_t capacity,
                                             size_t* size);

/*
 * Creates a machine from a snapshot, in the state the snapshot was taken in:
 * a machine of one hart then goes on exactly as the original would have. The
 * snapshot says how many harts and how much RAM the machine has and what a
 * tick is. `config` says the rest, which is no part of a machine's state: the
 * tier policy and the JIT threads, and the disk files: `disks` names a file
 * for each disk of the snapshot, in order, with MYM_DISK_COMMIT in its flags
 * if it may be committed. Whether a disk is read-only and its write capacity
 * are the snapshot's. The other fields are ignored, and NULL means the
 * defaults and no disks. Files that are not as many as the snapshot's disks,
 * or are not the files the snapshot was taken with, by their size and their
 * digest, fail with MYM_ERROR_DISK_MISMATCH.
 *
 * The snapshot is not trusted. One that is malformed, or holds a state no
 * machine could be in, fails with MYM_ERROR_INVALID_SNAPSHOT, and one whose
 * format this version of mym does not read with MYM_ERROR_UNSUPPORTED; either
 * way nothing is created and *machine is NULL.
 */
MYM_API mym_status mym_machine_restore(const mym_machine_config* config, const void* snapshot,
                                       size_t size, mym_machine** machine);

#ifdef __cplusplus
}
#endif

#endif /* MYM_MYM_H */
