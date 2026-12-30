/*
 * The init of a container run (INT-CTR-009, INT-CTR-010, IMP-CTR-004): the
 * first process of the guest. It is in the initramfs, never in the image.
 *
 * It mounts the root disk read-only with a tmpfs over it, mounts the usual
 * file systems and the volumes, and runs the image's command as the user,
 * in the working directory, with the environment that `mym` settled on. It
 * stays as process 1, adopts and reaps whatever is orphaned, and when the
 * command ends it powers the machine off with the command's exit code,
 * which it gives to the power device itself: Linux's own power-off has no
 * way to say one.
 *
 * What to run is in /mym-run, which `mym` appends to the initramfs
 * (INT-CTR-008): records of a name and a value, each ended by a NUL.
 *
 *   arg       an argument of the command, the first being the command
 *   env       NAME=value
 *   cwd       the working directory
 *   user      a user and perhaps a group: a number or a name, and after a
 *             colon the same for the group
 *   hostname  the host name
 *   volume    <ro|rw>:<path>: the next disk after the root, to mount there
 *
 * Built with no C library: see nolibc.h.
 */
#include "nolibc.h"

#define SETTINGS "/mym-run"
#define ROOT_DISK "/dev/vda"

/* Exit codes of the init's own (INT-CTR-010): the command could not be
 * executed, or was not found; and the init itself failed. */
#define EXIT_NOT_EXECUTABLE 126
#define EXIT_NOT_FOUND 127
#define EXIT_INIT_FAILED 125

#define POWER_DEVICE 0x100000ul
#define POWER_OFF_WITH_CODE 0x3333u
#define POWER_OFF 0x5555u

/* What the init writes to the console once it takes bytes as they are:
 * `mym` holds the command's input back until it has seen this, and takes it
 * out of what it prints (INT-CTR-011). An application program command, which
 * a terminal shows nothing of. */
#define READY "\033_mym-ready\033\\"

#define MAX_STRINGS 4096
#define MAX_VOLUMES 3

static char settings[1 << 20];
static char passwd[1 << 20];

static char *arguments[MAX_STRINGS + 1];
static char *environment[MAX_STRINGS + 4];
static int argument_count;
static int environment_count;
static const char *working_directory = "/";
static const char *user = "";
static const char *hostname = "mym";
static const char *volumes[MAX_VOLUMES];
static int volume_count;

static volatile u32 *power_device;
static volatile long command_pid;

/* Powers the machine off with an exit code, and does not return. */
static void power_off(int code) {
    syscall(SYS_sync);
    if (power_device != NULL) {
        *power_device = code == 0 ? POWER_OFF : ((u32)code << 16) | POWER_OFF_WITH_CODE;
    }
    /* Without the device there is only the kernel's power-off, which has no
     * code to give. */
    syscall(SYS_reboot, 0xfee1dead, 672274793, 0x4321fedc, 0);
    for (;;) {
    }
}

static void fail(const char *what, const char *which) {
    print(2, "mym-init: ");
    print(2, what);
    if (which != NULL) {
        print(2, " ");
        print(2, which);
    }
    print(2, "\n");
    power_off(EXIT_INIT_FAILED);
}

/* Makes a directory and those above it. Whether it could is found out by
 * whoever uses it. */
static void make_directories(const char *path) {
    static char buffer[4096];
    const size_t length = string_length(path);
    if (length >= sizeof(buffer)) {
        return;
    }
    for (size_t at = 0; at <= length; ++at) {
        buffer[at] = path[at];
        if (at != 0 && (path[at] == '/' || path[at] == 0)) {
            buffer[at] = 0;
            syscall(SYS_mkdirat, AT_FDCWD, buffer, 0755);
            buffer[at] = path[at];
        }
    }
}

static void mount_or_fail(const char *source, const char *target, const char *type,
                          unsigned long flags, const char *options) {
    make_directories(target);
    if (syscall(SYS_mount, source, target, type, flags, options) < 0) {
        fail("cannot mount", target);
    }
}

/* Reads a whole file into a buffer and ends it with a NUL. Returns its
 * length, or -1. */
static long read_file(const char *path, char *buffer, size_t capacity) {
    const long fd = syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
    size_t length = 0;
    if (fd < 0) {
        return -1;
    }
    while (length < capacity - 1) {
        const long got = syscall(SYS_read, fd, buffer + length, capacity - 1 - length);
        if (got == -EINTR) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        length += (size_t)got;
    }
    syscall(SYS_close, fd);
    buffer[length] = 0;
    return (long)length;
}

static void read_settings(void) {
    const long length = read_file(SETTINGS, settings, sizeof(settings));
    long at = 0;
    if (length < 0) {
        fail("there is no", SETTINGS);
    }
    while (at < length) {
        char *const name = settings + at;
        char *value;
        at += (long)string_length(name) + 1;
        if (at >= length) {
            break;
        }
        value = settings + at;
        at += (long)string_length(value) + 1;
        if (string_equal(name, "arg") && argument_count < MAX_STRINGS) {
            arguments[argument_count++] = value;
        } else if (string_equal(name, "env") && environment_count < MAX_STRINGS) {
            environment[environment_count++] = value;
        } else if (string_equal(name, "cwd")) {
            working_directory = value;
        } else if (string_equal(name, "user")) {
            user = value;
        } else if (string_equal(name, "hostname")) {
            hostname = value;
        } else if (string_equal(name, "volume") && volume_count < MAX_VOLUMES) {
            volumes[volume_count++] = value;
        }
    }
    if (argument_count == 0) {
        fail("the image has no command, and none was given", NULL);
    }
}

/* The value of a variable of the environment, or NULL. */
static const char *environment_of(const char *name) {
    const size_t length = string_length(name);
    for (int index = 0; index < environment_count; ++index) {
        if (string_begins(environment[index], name) && environment[index][length] == '=') {
            return environment[index] + length + 1;
        }
    }
    return NULL;
}

/* Looks a name up in /etc/passwd or /etc/group: lines of fields between
 * colons, the first the name. Leaves the line's fields in `fields`, each
 * ended by a NUL, and returns how many there are; 0 if the name is not
 * there. The file is read anew each time, into one buffer. */
static int look_up(const char *file, const char *name, char **fields, int capacity) {
    long length = read_file(file, passwd, sizeof(passwd));
    char *line = passwd;
    if (length < 0) {
        return 0;
    }
    while (*line != 0) {
        char *end = line;
        int count = 0;
        char *field = line;
        while (*end != 0 && *end != '\n') {
            ++end;
        }
        const int last = *end == 0;
        *end = 0;
        for (char *at = line;; ++at) {
            if (*at == ':' || *at == 0) {
                const int done = *at == 0;
                *at = 0;
                if (count < capacity) {
                    fields[count++] = field;
                }
                field = at + 1;
                if (done) {
                    break;
                }
            }
        }
        if (count > 0 && string_equal(fields[0], name)) {
            return count;
        }
        if (last) {
            break;
        }
        line = end + 1;
    }
    return 0;
}

/* Who the command runs as (INT-CTR-007): the user and the group, each a
 * number or a name that the image's own files resolve, and the home
 * directory of a user those files know. */
static void resolve_user(long *uid, long *gid, const char **home) {
    static char name[256];
    static char home_buffer[4096];
    char *fields[8];
    const char *group = NULL;
    size_t at = 0;
    *uid = 0;
    *gid = 0;
    *home = NULL;
    for (; user[at] != 0 && user[at] != ':' && at < sizeof(name) - 1; ++at) {
        name[at] = user[at];
    }
    name[at] = 0;
    if (user[at] == ':') {
        group = user + at + 1;
    }
    if (name[0] != 0) {
        *uid = parse_number(name);
        if (*uid < 0) {
            /* name:password:uid:gid:comment:home:shell */
            if (look_up("/etc/passwd", name, fields, 8) < 4 ||
                (*uid = parse_number(fields[2])) < 0 || (*gid = parse_number(fields[3])) < 0) {
                fail("the image has no user", name);
            }
        }
    }
    /* The home directory, and for a user given by number the group too,
     * from the line with that number, if there is one. */
    {
        long length = read_file("/etc/passwd", passwd, sizeof(passwd));
        char *line = passwd;
        while (length > 0 && *line != 0) {
            char *cursor = line;
            char *parts[7] = {0};
            int count = 0;
            parts[count++] = cursor;
            while (*cursor != 0 && *cursor != '\n') {
                if (*cursor == ':' && count < 7) {
                    *cursor = 0;
                    parts[count++] = cursor + 1;
                }
                ++cursor;
            }
            const int last = *cursor == 0;
            *cursor = 0;
            if (count >= 6 && parse_number(parts[2]) == *uid) {
                size_t size = string_length(parts[5]);
                if (size < sizeof(home_buffer)) {
                    memcpy(home_buffer, parts[5], size + 1);
                    *home = home_buffer;
                }
                if (parse_number(name) >= 0 && parse_number(parts[3]) >= 0) {
                    *gid = parse_number(parts[3]);
                }
                break;
            }
            if (last) {
                break;
            }
            line = cursor + 1;
        }
    }
    if (group != NULL && group[0] != 0) {
        *gid = parse_number(group);
        if (*gid < 0) {
            /* name:password:gid:members */
            if (look_up("/etc/group", group, fields, 8) < 3 ||
                (*gid = parse_number(fields[2])) < 0) {
                fail("the image has no group", group);
            }
        }
    }
}

/* Executes the command: as it is if its name has a slash in it, and else
 * from each directory of PATH in turn. Returns only if it could not, with
 * the exit code that says why (INT-CTR-010). */
static int execute(void) {
    static char candidate[8192];
    const char *const name = arguments[0];
    const char *path = environment_of("PATH");
    int found = 0;
    for (const char *at = name; *at != 0; ++at) {
        if (*at == '/') {
            const long error = syscall(SYS_execve, name, arguments, environment);
            return error == -ENOENT || error == -ENOTDIR ? EXIT_NOT_FOUND : EXIT_NOT_EXECUTABLE;
        }
    }
    if (path == NULL) {
        path = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";
    }
    while (*path != 0) {
        size_t length = 0;
        while (path[length] != 0 && path[length] != ':') {
            ++length;
        }
        if (length != 0 && length + 1 + string_length(name) < sizeof(candidate)) {
            long error;
            memcpy(candidate, path, length);
            candidate[length] = '/';
            memcpy(candidate + length + 1, name, string_length(name) + 1);
            error = syscall(SYS_execve, candidate, arguments, environment);
            if (error != -ENOENT && error != -ENOTDIR) {
                found = 1;
            }
        }
        path += length;
        if (*path == ':') {
            ++path;
        }
    }
    return found ? EXIT_NOT_EXECUTABLE : EXIT_NOT_FOUND;
}

/* INT-CTR-009: an interrupt or a termination sent to the init is the
 * command's. */
static void pass_on(int signal) {
    if (command_pid > 0) {
        syscall(SYS_kill, command_pid, signal);
    }
}

struct kernel_sigaction {
    void (*handler)(int);
    unsigned long flags;
    unsigned long mask;
};

/* The console as a pipe would be: every byte as it is, both ways. A
 * terminal's own habits (echoing, turning a newline into two characters,
 * reading by the line) would change what the command reads and writes
 * (INT-CTR-011). */
static void make_console_raw(void) {
    struct {
        u32 input, output, control, local;
        u8 line;
        u8 characters[19];
    } terminal;
    if (syscall(SYS_ioctl, 0, 0x5401 /* TCGETS */, &terminal) < 0) {
        return;
    }
    terminal.input &= ~(0001u | 0002u | 0010u | 0040u | 0100u | 0200u | 0400u | 02000u);
    terminal.output &= ~0001u;                                     /* no processing of output */
    terminal.local &= ~(0001u | 0002u | 0010u | 0100u | 0100000u); /* no signals, lines, echo */
    terminal.characters[6] = 1;                                    /* a read waits for one byte */
    terminal.characters[5] = 0;
    syscall(SYS_ioctl, 0, 0x5402 /* TCSETS */, &terminal);
}

int main(int argc, char **argv, char **envp) {
    long uid, gid, status = 0, child;
    const char *home;
    int code;
    struct kernel_sigaction action = {pass_on, 0x10000000ul /* restart system calls */, 0};
    (void)argc;
    (void)argv;
    (void)envp;

    /* The devices, and among them memory, through which the power device
     * is reached: it is mapped now and kept. */
    mount_or_fail("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    {
        const long memory = syscall(SYS_openat, AT_FDCWD, "/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
        if (memory >= 0) {
            const long mapped = syscall(SYS_mmap, 0, 4096, 3 /* read and write */, 1 /* shared */,
                                        memory, POWER_DEVICE);
            if (mapped > 0 || mapped < -4095) {
                power_device = (volatile u32 *)mapped;
            }
            syscall(SYS_close, memory);
        }
    }
    make_console_raw();
    print(1, READY);
    read_settings();

    /* The root: the root disk, which nothing writes, below a tmpfs, which
     * is where everything the container writes goes. */
    mount_or_fail(ROOT_DISK, "/lower", "erofs", MS_RDONLY, NULL);
    mount_or_fail("tmpfs", "/scratch", "tmpfs", 0, "mode=0755");
    make_directories("/scratch/upper");
    make_directories("/scratch/work");
    mount_or_fail("overlay", "/root", "overlay", 0,
                  "lowerdir=/lower,upperdir=/scratch/upper,workdir=/scratch/work");
    /* It becomes the root of everything, as an initramfs is left. */
    if (syscall(SYS_chdir, "/root") < 0 || syscall(SYS_mount, ".", "/", NULL, MS_MOVE, NULL) < 0 ||
        syscall(SYS_chroot, ".") < 0 || syscall(SYS_chdir, "/") < 0) {
        fail("cannot enter the image's root", NULL);
    }

    mount_or_fail("proc", "/proc", "proc", 0, NULL);
    mount_or_fail("sysfs", "/sys", "sysfs", 0, NULL);
    mount_or_fail("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount_or_fail("tmpfs", "/tmp", "tmpfs", 0, "mode=1777");
    mount_or_fail("tmpfs", "/run", "tmpfs", 0, "mode=0755");

    /* The volumes: the disks after the root, in order (INT-CTR-012). */
    for (int index = 0; index < volume_count; ++index) {
        static char device[] = "/dev/vdb";
        const int read_only = string_begins(volumes[index], "ro:");
        device[7] = (char)('b' + index);
        mount_or_fail(device, volumes[index] + 3, "ext4", read_only ? MS_RDONLY : 0, NULL);
    }
    syscall(SYS_sethostname, hostname, string_length(hostname));

    resolve_user(&uid, &gid, &home);
    if (environment_of("PATH") == NULL) {
        environment[environment_count++] =
            "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";
    }
    if (environment_of("HOME") == NULL) {
        static char variable[4200] = "HOME=";
        const char *const where = home != NULL ? home : "/";
        memcpy(variable + 5, where, string_length(where) + 1);
        environment[environment_count++] = variable;
    }
    arguments[argument_count] = NULL;
    environment[environment_count] = NULL;

    syscall(SYS_rt_sigaction, SIGINT, &action, NULL, 8);
    syscall(SYS_rt_sigaction, SIGTERM, &action, NULL, 8);

    child = syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
    if (child < 0) {
        fail("cannot start a process", NULL);
    }
    if (child == 0) {
        /* The command: in its working directory, which is made if it is
         * not there, as itself and no longer as root. */
        make_directories(working_directory);
        if (syscall(SYS_chdir, working_directory) < 0) {
            print(2, "mym-init: cannot enter the working directory ");
            print(2, working_directory);
            print(2, "\n");
            syscall(SYS_exit_group, EXIT_NOT_EXECUTABLE);
        }
        if (syscall(SYS_setgroups, 1, &gid) < 0 || syscall(SYS_setgid, gid) < 0 ||
            syscall(SYS_setuid, uid) < 0) {
            print(2, "mym-init: cannot become the user\n");
            syscall(SYS_exit_group, EXIT_NOT_EXECUTABLE);
        }
        code = execute();
        print(2, "mym-init: cannot run ");
        print(2, arguments[0]);
        print(2, code == EXIT_NOT_FOUND ? ": not found\n" : ": cannot be executed\n");
        syscall(SYS_exit_group, code);
    }
    command_pid = child;

    /* Whatever ends is reaped, and when it is the command, that is the end
     * of the run (INT-CTR-010), whatever else is still going. */
    for (;;) {
        const long ended = syscall(SYS_wait4, -1, &status, 0, NULL);
        if (ended == child) {
            break;
        }
        if (ended < 0 && ended != -EINTR) {
            fail("lost the command", NULL);
        }
    }
    command_pid = 0;
    code = (status & 0x7f) == 0 ? (int)((status >> 8) & 0xff) : 128 + (int)(status & 0x7f);

    /* Nothing is left running, so that the volumes can be let go whole. */
    syscall(SYS_kill, -1, SIGKILL);
    while (syscall(SYS_wait4, -1, NULL, 0, NULL) > 0) {
    }
    syscall(SYS_sync);
    for (int index = volume_count; index-- > 0;) {
        syscall(SYS_umount2, volumes[index] + 3, 0);
    }
    power_off(code);
    return 0;
}
