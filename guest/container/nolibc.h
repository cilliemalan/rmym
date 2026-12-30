/*
 * What a guest program of mym's needs of a C library, and no more: the
 * system calls of Linux on RISC-V, a few functions on strings and memory,
 * and the start of a program. The init of a container run is built with
 * this and nothing else (IMP-CTR-004), and so is the program the container
 * test runs: neither needs a C library to be found, built or trusted.
 *
 * One file, to be included once by a program of one source file.
 */
#ifndef MYM_NOLIBC_H
#define MYM_NOLIBC_H

typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;

#define NULL ((void*)0)

/* ---- System calls -------------------------------------------------------- */

#define SYS_dup3 24
#define SYS_ioctl 29
#define SYS_mkdirat 34
#define SYS_umount2 39
#define SYS_mount 40
#define SYS_chdir 49
#define SYS_chroot 51
#define SYS_openat 56
#define SYS_close 57
#define SYS_getdents64 61
#define SYS_read 63
#define SYS_write 64
#define SYS_newfstatat 79
#define SYS_sync 81
#define SYS_exit_group 94
#define SYS_kill 129
#define SYS_rt_sigaction 134
#define SYS_reboot 142
#define SYS_setgid 144
#define SYS_setuid 146
#define SYS_setsid 157
#define SYS_setgroups 159
#define SYS_sethostname 161
#define SYS_getpid 172
#define SYS_getuid 174
#define SYS_getgid 176
#define SYS_getcwd 17
#define SYS_clone 220
#define SYS_execve 221
#define SYS_mmap 222
#define SYS_wait4 260

#define AT_FDCWD (-100)
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2
#define O_CREAT 0100
#define O_TRUNC 01000
#define O_APPEND 02000
#define O_SYNC 04010000
#define O_CLOEXEC 02000000

#define ENOENT 2
#define EINTR 4
#define EACCES 13
#define EEXIST 17
#define ENOTDIR 20

#define SIGINT 2
#define SIGKILL 9
#define SIGTERM 15
#define SIGCHLD 17

#define MS_RDONLY 1
#define MS_MOVE 8192

/* A system call: the number in a7, the arguments in a0 to a5, and the result
 * in a0, which is the negative of an error number if it failed. */
static inline long syscall6(long number, long a, long b, long c, long d, long e, long f) {
    register long a7 __asm__("a7") = number;
    register long a0 __asm__("a0") = a;
    register long a1 __asm__("a1") = b;
    register long a2 __asm__("a2") = c;
    register long a3 __asm__("a3") = d;
    register long a4 __asm__("a4") = e;
    register long a5 __asm__("a5") = f;
    __asm__ volatile("ecall"
                     : "+r"(a0)
                     : "r"(a7), "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a5)
                     : "memory");
    return a0;
}

#define syscall(number, ...) syscall_n(number, ##__VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define syscall_n(number, a, b, c, d, e, f, ...)                                                   \
    syscall6((number), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

/* ---- Memory and strings -------------------------------------------------- */

/* Not every program uses every one of these. */
#define MAYBE_UNUSED __attribute__((unused))

/* The compiler may call these for what the source writes as an assignment. */
__attribute__((used)) void* memcpy(void* to, const void* from, size_t count) {
    u8* out = to;
    const u8* in = from;
    while (count-- != 0) {
        *out++ = *in++;
    }
    return to;
}

__attribute__((used)) void* memset(void* to, int value, size_t count) {
    u8* out = to;
    while (count-- != 0) {
        *out++ = (u8)value;
    }
    return to;
}

__attribute__((used)) void* memmove(void* to, const void* from, size_t count) {
    u8* out = to;
    const u8* in = from;
    if (out <= in) {
        while (count-- != 0) {
            *out++ = *in++;
        }
    } else {
        while (count-- != 0) {
            out[count] = in[count];
        }
    }
    return to;
}

__attribute__((used)) int memcmp(const void* a, const void* b, size_t count) {
    const u8* x = a;
    const u8* y = b;
    for (; count-- != 0; ++x, ++y) {
        if (*x != *y) {
            return *x < *y ? -1 : 1;
        }
    }
    return 0;
}

MAYBE_UNUSED static size_t string_length(const char* text) {
    size_t length = 0;
    while (text[length] != 0) {
        ++length;
    }
    return length;
}

MAYBE_UNUSED static int string_equal(const char* a, const char* b) {
    while (*a != 0 && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

/* Whether `text` begins with `prefix`. */
MAYBE_UNUSED static int string_begins(const char* text, const char* prefix) {
    while (*prefix != 0) {
        if (*text++ != *prefix++) {
            return 0;
        }
    }
    return 1;
}

/* A decimal number that is all of `text`, or -1. */
MAYBE_UNUSED static long parse_number(const char* text) {
    long value = 0;
    if (*text == 0) {
        return -1;
    }
    for (; *text != 0; ++text) {
        if (*text < '0' || *text > '9' || value > 0x7fffffff) {
            return -1;
        }
        value = value * 10 + (*text - '0');
    }
    return value;
}

/* Writes all of some bytes to a file descriptor. */
MAYBE_UNUSED static void write_all(int fd, const char* bytes, size_t count) {
    while (count != 0) {
        const long wrote = syscall(SYS_write, fd, bytes, count);
        if (wrote <= 0) {
            if (wrote == -EINTR) {
                continue;
            }
            return;
        }
        bytes += wrote;
        count -= (size_t)wrote;
    }
}

MAYBE_UNUSED static void print(int fd, const char* text) {
    write_all(fd, text, string_length(text));
}

MAYBE_UNUSED static void print_number(int fd, long value) {
    char digits[24];
    int at = sizeof(digits);
    const int negative = value < 0;
    unsigned long rest = negative ? 0ul - (unsigned long)value : (unsigned long)value;
    do {
        digits[--at] = (char)('0' + rest % 10);
        rest /= 10;
    } while (rest != 0);
    if (negative) {
        digits[--at] = '-';
    }
    write_all(fd, digits + at, sizeof(digits) - (size_t)at);
}

/* ---- The start of a program ---------------------------------------------- */

int main(int argc, char** argv, char** envp);

/* The kernel leaves the count of the arguments at the stack pointer, the
 * arguments after it, a null, and then the environment. */
__attribute__((used)) static void start_c(long* stack) {
    const int argc = (int)stack[0];
    char** const argv = (char**)(stack + 1);
    syscall(SYS_exit_group, main(argc, argv, argv + argc + 1));
    for (;;) {
    }
}

__attribute__((naked, noreturn)) void _start(void) {
    __asm__("mv a0, sp\n"
            "andi sp, sp, -16\n"
            "call start_c\n");
}

#endif /* MYM_NOLIBC_H */
