// The test kernel (VER-SYS-001): a small guest that exercises what an
// operating system relies on, and powers off with exit code 0 if all of it
// works, or with the number of the first check that failed.
//
// It starts in M-mode (entry.S), which sets up PMP and delegation and enters
// the kernel in S-mode. The kernel turns on Sv39 paging and checks page and
// access faults, PMP, a user program in U-mode with its environment calls
// and faults, the supervisor timer (Sstc), a software interrupt, and the
// UART's interrupt through the PLIC. What it prints goes to the UART.
//
// Covers BEH-ISA-003 (S and U modes, Sv39, PMP, Sstc), BEH-ARCH-004,
// BEH-ARCH-007, BEH-DEV-001, BEH-DEV-020, BEH-DEV-030 and BEH-TIME-005.

typedef unsigned long u64;
typedef unsigned int u32;
typedef unsigned char u8;

#define CSR_READ(name)                                                                             \
    ({                                                                                             \
        u64 value_;                                                                                \
        __asm__ volatile("csrr %0, " #name : "=r"(value_));                                        \
        value_;                                                                                    \
    })
#define CSR_WRITE(name, value) __asm__ volatile("csrw " #name ", %0" : : "r"((u64)(value)))
#define CSR_SET(name, value) __asm__ volatile("csrs " #name ", %0" : : "r"((u64)(value)))
#define CSR_CLEAR(name, value) __asm__ volatile("csrc " #name ", %0" : : "r"((u64)(value)))

#define SSTATUS_SIE (1UL << 1)
#define SSTATUS_SPP (1UL << 8)
#define SSTATUS_SUM (1UL << 18)
#define SIE_SSIE (1UL << 1)
#define SIE_STIE (1UL << 5)
#define SIE_SEIE (1UL << 9)
#define INTERRUPT (1UL << 63)

enum {
    CAUSE_FETCH_ACCESS = 1,
    CAUSE_ILLEGAL = 2,
    CAUSE_LOAD_ACCESS = 5,
    CAUSE_STORE_ACCESS = 7,
    CAUSE_USER_ECALL = 8,
    CAUSE_FETCH_PAGE_FAULT = 12,
    CAUSE_LOAD_PAGE_FAULT = 13,
    CAUSE_STORE_PAGE_FAULT = 15,
};

// Devices (BEH-MEM-001).
#define UART ((volatile u8 *)0x10000000UL)
#define UART_INTERRUPT 10
#define PLIC_PRIORITY(source) ((volatile u32 *)(0x0c000000UL + 4 * (source)))
#define PLIC_S_ENABLE ((volatile u32 *)0x0c002080UL)
#define PLIC_S_THRESHOLD ((volatile u32 *)0x0c201000UL)
#define PLIC_S_CLAIM ((volatile u32 *)0x0c201004UL)

// Page-table entry bits.
#define PTE_V 0x01UL
#define PTE_R 0x02UL
#define PTE_W 0x04UL
#define PTE_X 0x08UL
#define PTE_U 0x10UL
#define PTE_A 0x40UL
#define PTE_D 0x80UL
#define PAGE 4096UL
#define GIGAPAGE (1UL << 30)

// Where the user program and the pages used for the checks are mapped: in
// the gigapage after the devices', which nothing else uses.
#define USER_CODE 0x40000000UL
#define USER_DATA 0x40001000UL
#define ALIAS 0x40002000UL
#define READ_ONLY 0x40003000UL
#define NOT_ACCESSED 0x40004000UL
#define UNMAPPED 0x40005000UL

extern void supervisor_trap(void);
extern long run_user(u64 entry, u64 stack, u64 argument);
extern void leave_user(long value) __attribute__((noreturn));
extern u64 probe_read(u64 address);
extern void probe_write(u64 address, u64 value);
extern void probe_execute(u64 address);
extern char user_program[];

static u64 root_table[512] __attribute__((aligned(4096)));
static u64 middle_table[512] __attribute__((aligned(4096)));
static u64 leaf_table[512] __attribute__((aligned(4096)));
static u64 user_data[512] __attribute__((aligned(4096)));
static u64 shared_page[512] __attribute__((aligned(4096)));
u64 forbidden_page[512] __attribute__((aligned(4096)));

// What the trap handler has seen since the kernel last looked.
#define MAX_EVENTS 16
static volatile u64 event_cause[MAX_EVENTS];
static volatile u64 event_value[MAX_EVENTS];
static volatile u32 event_count;
static volatile u32 timer_interrupts;
static volatile u32 software_interrupts;
static volatile u32 external_interrupts;
static volatile u32 claimed_source;
static volatile u8 uart_cause;

// --- Console ------------------------------------------------------------------

static void put_char(char c) {
    while ((UART[5] & 0x20) == 0) {
    }
    UART[0] = (u8)c;
}

static void print(const char *text) {
    for (; *text != '\0'; ++text) {
        put_char(*text);
    }
}

static void print_hex(u64 value) {
    print("0x");
    for (int shift = 60; shift >= 0; shift -= 4) {
        put_char("0123456789abcdef"[(value >> shift) & 15]);
    }
}

static u64 environment_call(u64 service, u64 argument) {
    register u64 a0 __asm__("a0") = argument;
    register u64 a7 __asm__("a7") = service;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a7) : "memory");
    return a0;
}

static void power_off(u64 code) {
    environment_call(0, code);
    for (;;) {
    }
}

static u32 check_number;

/// Counts a check, and powers off with its number if it failed.
static void check(int passed, const char *what) {
    ++check_number;
    if (!passed) {
        print("FAIL ");
        print(what);
        print("\n  last trap: cause ");
        print_hex(event_count != 0 ? event_cause[event_count - 1] : 0);
        print(" value ");
        print_hex(event_count != 0 ? event_value[event_count - 1] : 0);
        print("\n");
        power_off(check_number);
    }
}

// --- Traps --------------------------------------------------------------------

static void record(u64 cause, u64 value) {
    if (event_count < MAX_EVENTS) {
        event_cause[event_count] = cause;
        event_value[event_count] = value;
        ++event_count;
    }
}

/// Whether exactly one trap was recorded since reset_events, with this cause
/// and value.
static int saw(u64 cause, u64 value) {
    return event_count == 1 && event_cause[0] == cause && event_value[0] == value;
}

static void reset_events(void) { event_count = 0; }

/// Called from supervisor_trap with the saved registers; returns where to
/// resume. `frame[10]` is a0 and `frame[17]` is a7.
u64 handle_trap(u64 cause, u64 epc, u64 value, u64 *frame) {
    if ((cause & INTERRUPT) != 0) {
        switch (cause & 0xff) {
        case 1:
            CSR_CLEAR(sip, SIE_SSIE);
            ++software_interrupts;
            break;
        case 5:
            CSR_WRITE(stimecmp, ~0UL); // no more until the next one is asked for
            ++timer_interrupts;
            break;
        case 9:
            claimed_source = *PLIC_S_CLAIM;
            uart_cause = UART[2]; // reading the cause acknowledges it
            UART[1] = 0;          // and the interrupt is then switched off
            *PLIC_S_CLAIM = claimed_source;
            ++external_interrupts;
            break;
        default:
            record(cause, value);
            break;
        }
        return epc;
    }
    if (cause == CAUSE_USER_ECALL) {
        record(cause, frame[10]);
        if (frame[17] == 2) {
            leave_user((long)frame[10]);
        }
        return epc + 4;
    }
    // A fault. Every instruction that is expected to fault is four bytes
    // long, and is stepped over. A jump to somewhere that cannot be executed
    // returns to its caller instead.
    record(cause, value);
    if (cause == CAUSE_FETCH_PAGE_FAULT || cause == CAUSE_FETCH_ACCESS) {
        return frame[0]; // ra
    }
    return epc + 4;
}

// --- Checks -------------------------------------------------------------------

static u64 leaf(u64 physical, u64 flags) { return ((physical >> 12) << 10) | flags | PTE_V; }

static void map_page(u64 address, u64 physical, u64 flags) {
    leaf_table[(address >> 12) & 511] = leaf(physical, flags);
}

static void enable_paging(void) {
    // Gigapages that map the devices and RAM where they are, for the kernel
    // only, and a table of 4 KiB pages at USER_CODE.
    root_table[0] = leaf(0, PTE_R | PTE_W | PTE_A | PTE_D);
    root_table[2] = leaf(2 * GIGAPAGE, PTE_R | PTE_W | PTE_X | PTE_A | PTE_D);
    root_table[1] = ((u64)middle_table >> 12) << 10 | PTE_V;
    middle_table[0] = ((u64)leaf_table >> 12) << 10 | PTE_V;
    map_page(USER_CODE, (u64)user_program, PTE_U | PTE_R | PTE_X | PTE_A);
    map_page(USER_DATA, (u64)user_data, PTE_U | PTE_R | PTE_W | PTE_A | PTE_D);
    map_page(ALIAS, (u64)shared_page, PTE_R | PTE_W | PTE_A | PTE_D);
    map_page(READ_ONLY, (u64)shared_page, PTE_R | PTE_A | PTE_D);
    map_page(NOT_ACCESSED, (u64)shared_page, PTE_R | PTE_W);
    CSR_WRITE(satp, (8UL << 60) | ((u64)root_table >> 12));
    __asm__ volatile("sfence.vma");
}

static void check_paging(void) {
    shared_page[3] = 0x1111;
    check(probe_read(ALIAS + 24) == 0x1111, "a second mapping reads the same memory");
    probe_write(ALIAS + 32, 0x2222);
    check(shared_page[4] == 0x2222 && event_count == 0, "and writes it");

    reset_events();
    probe_read(UNMAPPED + 8);
    check(saw(CAUSE_LOAD_PAGE_FAULT, UNMAPPED + 8), "load from an unmapped page");
    reset_events();
    probe_write(READ_ONLY, 1);
    check(saw(CAUSE_STORE_PAGE_FAULT, READ_ONLY), "store to a read-only page");
    check(shared_page[0] == 0, "which stored nothing");
    reset_events();
    probe_execute(ALIAS);
    check(saw(CAUSE_FETCH_PAGE_FAULT, ALIAS), "execute a page that is not executable");

    // BEH-ARCH-004: the machine never sets the accessed and dirty bits.
    reset_events();
    probe_read(NOT_ACCESSED);
    check(saw(CAUSE_LOAD_PAGE_FAULT, NOT_ACCESSED), "load from a page not marked accessed");
    map_page(NOT_ACCESSED, (u64)shared_page, PTE_R | PTE_W | PTE_A);
    __asm__ volatile("sfence.vma");
    reset_events();
    check(probe_read(NOT_ACCESSED + 24) == 0x1111 && event_count == 0, "then marked accessed");
    probe_write(NOT_ACCESSED, 1);
    check(saw(CAUSE_STORE_PAGE_FAULT, NOT_ACCESSED), "store to a page not marked dirty");

    // The kernel reaches user pages only with SUM set, and never executes them.
    reset_events();
    probe_read(USER_DATA);
    check(saw(CAUSE_LOAD_PAGE_FAULT, USER_DATA), "user memory without SUM");
    CSR_SET(sstatus, SSTATUS_SUM);
    reset_events();
    probe_write(USER_DATA + 8, 0x3333);
    check(event_count == 0 && user_data[1] == 0x3333, "user memory with SUM");
    probe_execute(USER_CODE);
    check(saw(CAUSE_FETCH_PAGE_FAULT, USER_CODE), "the kernel does not execute user pages");
    CSR_CLEAR(sstatus, SSTATUS_SUM);
}

static void check_pmp(void) {
    // M-mode took this page away from S and U mode. It is mapped, so the
    // fault is an access fault, not a page fault.
    reset_events();
    probe_read((u64)forbidden_page + 16);
    check(saw(CAUSE_LOAD_ACCESS, (u64)forbidden_page + 16), "load from a page PMP denies");
    reset_events();
    probe_write((u64)forbidden_page, 1);
    check(saw(CAUSE_STORE_ACCESS, (u64)forbidden_page), "store to a page PMP denies");
    reset_events();
    probe_read((u64)forbidden_page + PAGE);
    probe_read((u64)forbidden_page - 8);
    check(event_count == 0, "its neighbours are open");
    reset_events();
    probe_read((u64)forbidden_page - 4);
    // The address reported is that of the part of the access that faulted.
    check(saw(CAUSE_LOAD_ACCESS, (u64)forbidden_page), "a load that runs into it");
    // A page table that PMP denies cannot be walked.
    middle_table[1] = ((u64)forbidden_page >> 12) << 10 | PTE_V;
    reset_events();
    probe_read(USER_CODE + 2 * 1024 * 1024);
    check(saw(CAUSE_LOAD_ACCESS, USER_CODE + 2 * 1024 * 1024), "a page table PMP denies");
    middle_table[1] = 0;
}

static void check_machine_call(void) {
    check(environment_call(1, 41) == 42, "environment call to M-mode and back");
}

static void check_user_mode(void) {
    reset_events();
    const long result = run_user(USER_CODE, USER_DATA + PAGE, USER_DATA);
    check(result == 42, "the user program's exit value");
    check((CSR_READ(sstatus) & SSTATUS_SPP) != 0, "back in the kernel");
    const u64 expected[][2] = {
        {CAUSE_USER_ECALL, 0x1234},          // it read back what it stored
        {CAUSE_LOAD_PAGE_FAULT, 0x80000000}, // kernel memory is not the user's
        {CAUSE_ILLEGAL, 0x10200073},         // sret
        {CAUSE_ILLEGAL, 0x10002373},         // csrr t1, sstatus
        {CAUSE_ILLEGAL, 0x10500073},         // wfi
        {CAUSE_USER_ECALL, 0x5678},          {CAUSE_USER_ECALL, 42},
    };
    const u32 count = sizeof(expected) / sizeof(expected[0]);
    check(event_count == count, "the number of traps from user mode");
    for (u32 index = 0; index < count; ++index) {
        check(event_cause[index] == expected[index][0] && event_value[index] == expected[index][1],
              "a trap from user mode");
    }
    check(user_data[0] == 0x1234, "what the user program stored");
}

static void check_interrupts(void) {
    // A software interrupt, raised by the kernel itself.
    CSR_SET(sie, SIE_SSIE);
    CSR_SET(sstatus, SSTATUS_SIE);
    CSR_SET(sip, SIE_SSIE);
    check(software_interrupts == 1, "supervisor software interrupt");

    // The supervisor timer (Sstc). Waiting costs no instructions: guest time
    // jumps to the deadline (BEH-TIME-005).
    const u64 start = CSR_READ(time);
    const u64 instructions = CSR_READ(instret);
    CSR_WRITE(stimecmp, start + 5000); // before enabling: it is zero at reset, so pending
    CSR_SET(sie, SIE_STIE);
    while (timer_interrupts == 0) {
        __asm__ volatile("wfi");
    }
    check(timer_interrupts == 1, "supervisor timer interrupt");
    check(CSR_READ(time) - start >= 5000, "which came at its deadline");
    check(CSR_READ(instret) - instructions < 1000, "and waiting for it retired almost nothing");

    // The UART's transmitter-empty interrupt, through the PLIC.
    *PLIC_PRIORITY(UART_INTERRUPT) = 1;
    *PLIC_S_ENABLE = 1U << UART_INTERRUPT;
    *PLIC_S_THRESHOLD = 0;
    CSR_SET(sie, SIE_SEIE);
    UART[1] = 0x02;
    for (int spin = 0; spin < 100 && external_interrupts == 0; ++spin) {
    }
    check(external_interrupts == 1, "external interrupt");
    check(claimed_source == UART_INTERRUPT, "claimed from the PLIC as the UART's");
    check((uart_cause & 0x0f) == 0x02, "and the UART says why");
    check(*PLIC_S_CLAIM == 0, "nothing is left to claim");
    CSR_CLEAR(sstatus, SSTATUS_SIE);
}

void kernel_main(void) {
    CSR_WRITE(stvec, (u64)supervisor_trap);
    CSR_WRITE(sscratch, 0);
    print("mym test kernel\n");

    reset_events();
    enable_paging();
    print("paging\n");
    check_paging();
    print("pmp\n");
    check_pmp();
    print("machine call\n");
    check_machine_call();
    print("user mode\n");
    check_user_mode();
    print("interrupts\n");
    check_interrupts();

    print("PASS\n");
    power_off(0);
}
