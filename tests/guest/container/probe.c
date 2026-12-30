/*
 * The program the container test runs in its images (VER-SYS-005). It says
 * what it was started with and does what its first argument asks, so that
 * the test can tell from outside what a container run gave it.
 *
 *   probe report            print the arguments, the environment, the working
 *                           directory, and the user and group
 *   probe exit <code>       exit with a code
 *   probe signal            die of a signal
 *   probe cat <file>        print a file
 *   probe write <file> <text>
 *                           write text to a file
 *   probe echo              copy standard input to standard output, to a 'q'
 *   probe stderr <text>     print to standard error
 *   probe orphan            leave a child running, and exit with 3
 *
 * Built with no C library: see guest/container/nolibc.h.
 */
#include "nolibc.h"

static void print_strings(const char *what, char **strings) {
    for (int index = 0; strings[index] != NULL; ++index) {
        print(1, what);
        print(1, "[");
        print_number(1, index);
        print(1, "]=");
        print(1, strings[index]);
        print(1, "\n");
    }
}

int main(int argc, char **argv, char **envp) {
    static char buffer[65536];
    const char *const what = argc > 1 ? argv[1] : "report";
    if (string_equal(what, "report")) {
        print_strings("arg", argv);
        print_strings("env", envp);
        if (syscall(SYS_getcwd, buffer, sizeof(buffer)) > 0) {
            print(1, "cwd=");
            print(1, buffer);
            print(1, "\n");
        }
        print(1, "uid=");
        print_number(1, syscall(SYS_getuid));
        print(1, "\ngid=");
        print_number(1, syscall(SYS_getgid));
        print(1, "\npid=");
        print_number(1, syscall(SYS_getpid));
        print(1, "\n");
        return 0;
    }
    if (string_equal(what, "exit") && argc > 2) {
        return (int)parse_number(argv[2]);
    }
    if (string_equal(what, "signal")) {
        const long self = syscall(SYS_getpid);
        syscall(SYS_kill, self, SIGKILL);
        return 1;
    }
    if (string_equal(what, "cat") && argc > 2) {
        const long fd = syscall(SYS_openat, AT_FDCWD, argv[2], O_RDONLY);
        long got;
        if (fd < 0) {
            print(2, "probe: cannot read ");
            print(2, argv[2]);
            print(2, "\n");
            return 1;
        }
        while ((got = syscall(SYS_read, fd, buffer, sizeof(buffer))) > 0) {
            write_all(1, buffer, (size_t)got);
        }
        return 0;
    }
    if (string_equal(what, "write") && argc > 3) {
        const long fd = syscall(SYS_openat, AT_FDCWD, argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            print(2, "probe: cannot write ");
            print(2, argv[2]);
            print(2, "\n");
            return 1;
        }
        write_all((int)fd, argv[3], string_length(argv[3]));
        syscall(SYS_close, fd);
        return 0;
    }
    if (string_equal(what, "echo")) {
        for (;;) {
            const long got = syscall(SYS_read, 0, buffer, sizeof(buffer));
            if (got <= 0) {
                return 2;
            }
            write_all(1, buffer, (size_t)got);
            for (long index = 0; index < got; ++index) {
                if (buffer[index] == 'q') {
                    return 0;
                }
            }
        }
    }
    if (string_equal(what, "stderr") && argc > 2) {
        print(2, argv[2]);
        return 0;
    }
    if (string_equal(what, "orphan")) {
        if (syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0) == 0) {
            for (;;) {
                syscall(SYS_wait4, -1, NULL, 0, NULL); /* nothing to wait for: it spins */
            }
        }
        return 3;
    }
    print(2, "probe: nothing to do\n");
    return 64;
}
