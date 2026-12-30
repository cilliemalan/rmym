#!/usr/bin/env python3
"""The container test (VER-SYS-005): runs container images with `mym run
--container` and checks from outside what each run did.

    container_test.py <path to mym> <directory guest/container/build.py wrote to>

The images are OCI image layouts made here, by tests/oci_layout.py, around
one program: `probe`, which build.py compiles from probe.c beside this file.
No container tooling and no registry are needed, and the test is the same on
every host. The directory also holds the kernel and the initramfs with the
init, built with no C library (IMP-CTR-004), which every image here is run on;
the runs find them through MYM_SHARE (INT-CTR-006). It holds an ext4 file
system for the runs to use as a volume.
"""

import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent.parent))

import oci_layout  # noqa: E402  (found by the path above)

FAILURE = 125  # mym's own exit status


class Test:
    def __init__(self, mym, share, directory):
        self.mym = mym
        self.share = share
        self.directory = pathlib.Path(directory)
        self.cache = self.directory / "cache"
        self.failures = 0
        probe = (share / "probe").read_bytes()
        passwd = b"root:x:0:0:root:/root:/bin/sh\napp:x:1000:1000:An app:/home/app:/bin/sh\n"
        group = b"root:x:0:\nstaff:x:50:app\napp:x:1000:\n"
        self.layers = [
            [("dir", "bin"), ("file", "bin/probe", probe, 0o755),
             ("hardlink", "bin/also-probe", "bin/probe"),
             ("file", "etc/passwd", passwd), ("file", "etc/group", group),
             ("dir", "data"), ("file", "data/hello", b"hello from the image\n"),
             ("file", "data/gone", b"gone\n"), ("symlink", "data/link", "hello"),
             ("file", "data/not-a-program", b"just text\n", 0o644),
             ("file", "data/secret", b"for root\n", 0o600),
             ("dir", "old"), ("file", "old/left-behind", b"old\n")],
            [("whiteout", "data/gone"), ("opaque", "old"), ("file", "old/new", b"new\n"),
             ("file", "data/later", b"from the second layer\n")],
        ]
        self.config = oci_layout.image_config(
            entrypoint=["/bin/probe"], cmd=["report"],
            env=["GREETING=hello", "PATH=/bin"], working_dir="/srv", user="app")
        self.layout = self.directory / "image"
        oci_layout.make_layout(self.layout, self.layers, self.config)

    def run(self, *arguments, layout=None, stdin=b"", environment=None, before=()):
        variables = dict(os.environ, MYM_SHARE=str(self.share), MYM_CACHE=str(self.cache))
        variables.update(environment or {})
        return subprocess.run(
            [self.mym, "run", *before, "--container", str(layout or self.layout), *arguments],
            input=stdin, capture_output=True, timeout=300, env=variables)

    def check(self, name, condition, detail=""):
        if condition:
            print(f"ok   {name}")
        else:
            self.failures += 1
            print(f"FAIL {name}: {detail}")

    def expect(self, name, result, code, stdout=None, stdout_has=(), stderr_has=None):
        problems = []
        if result.returncode != code:
            problems.append(f"exit status {result.returncode}, expected {code}")
        if stdout is not None and result.stdout != stdout:
            problems.append(f"stdout {result.stdout!r}, expected {stdout!r}")
        for line in stdout_has:
            if line not in result.stdout.split(b"\n"):
                problems.append(f"stdout lacks the line {line!r}")
        if stderr_has is not None and stderr_has not in result.stderr:
            problems.append(f"stderr lacks {stderr_has!r}")
        if problems:
            problems.append(f"stdout {result.stdout[-2000:]!r}, stderr {result.stderr[-2000:]!r}")
        self.check(name, not problems, "; ".join(problems))

    # INT-CTR-001, INT-CTR-007, INT-CTR-009, INT-CTR-011: the image's command
    # is run with the image's environment, working directory and user, and
    # what it prints is all that is printed.
    def runs_the_image(self):
        result = self.run()
        self.expect("the image's command runs as the image says", result, 0, stdout_has=[
            b"arg[0]=/bin/probe", b"arg[1]=report", b"env[0]=GREETING=hello", b"env[1]=PATH=/bin",
            b"env[2]=HOME=/home/app", b"cwd=/srv", b"uid=1000", b"gid=1000"])
        self.check("and nothing else is printed", result.stdout.startswith(b"arg[0]=") and
                   result.stdout.count(b"\n") == 9 and b"arg[2]" not in result.stdout,
                   repr(result.stdout))
        self.check("it is not the first process, which is the init",
                   b"pid=1\n" not in result.stdout, repr(result.stdout))
        self.expect("on several harts", self.run(before=["--harts", "2"]), 0,
                    stdout_has=[b"cwd=/srv"])

    # INT-CTR-007: what the command line gives is in place of the image's.
    def takes_the_command_line_over_the_image(self):
        self.expect("arguments replace Cmd", self.run("cat", "/data/hello"), 0,
                    b"hello from the image\n")
        self.expect("after --, an argument may look like an option",
                    self.run("--", "stderr", "--not-an-option"), 0, b"--not-an-option")
        result = self.run("--entrypoint", "/bin/also-probe")
        self.expect("--entrypoint replaces Entrypoint, and Cmd with it", result, 0,
                    stdout_has=[b"arg[0]=/bin/also-probe"])
        self.check("so that there is no argument", b"arg[1]" not in result.stdout)
        self.expect("a command with no slash is looked for along PATH",
                    self.run("--entrypoint", "probe", "report"), 0,
                    stdout_has=[b"arg[0]=probe", b"arg[1]=report"])
        self.expect("--env is over the image's, and adds to it",
                    self.run("--env", "GREETING=good day", "--env", "MORE=1", "--env", "EMPTY="),
                    0, stdout_has=[b"env[0]=PATH=/bin", b"env[1]=GREETING=good day",
                                   b"env[2]=MORE=1", b"env[3]=EMPTY="])
        self.expect("--workdir, which is made if it is not there",
                    self.run("--workdir", "/tmp/made/for/it"), 0,
                    stdout_has=[b"cwd=/tmp/made/for/it"])
        self.expect("--user by number", self.run("--user", "0"), 0,
                    stdout_has=[b"uid=0", b"gid=0", b"env[2]=HOME=/root"])
        self.expect("--user by number, with a group by name",
                    self.run("--user", "1234:staff"), 0, stdout_has=[b"uid=1234", b"gid=50"])
        self.expect("--user by name, with a group by number", self.run("--user", "app:7"), 0,
                    stdout_has=[b"uid=1000", b"gid=7"])
        self.expect("a user the image does not have", self.run("--user", "nobody-at-all"), 124,
                    stdout_has=[b"mym-init: the image has no user nobody-at-all"])
        self.expect("the user is who the command is: a file for root alone",
                    self.run("cat", "/data/secret"), 1)
        self.expect("which root reads", self.run("--user", "root", "cat", "/data/secret"), 0,
                    b"for root\n")

    # INT-CTR-010, INT-CLI-004: the run's exit code is the command's.
    def exits_with_the_command_s_code(self):
        self.expect("an exit code", self.run("exit", "7"), 7, b"")
        self.expect("one above 124 is 124", self.run("exit", "200"), 124, b"")
        self.expect("a command killed by a signal", self.run("signal"), 124, b"")
        self.expect("a command that is not there",
                    self.run("--entrypoint", "/bin/nothing"), 124,
                    stdout_has=[b"mym-init: cannot run /bin/nothing: not found"])
        self.expect("a command that cannot be executed",
                    self.run("--entrypoint", "/data/not-a-program"), 124,
                    stdout_has=[b"mym-init: cannot run /data/not-a-program: cannot be executed"])
        self.expect("the command's end is the run's, whatever it left running",
                    self.run("orphan"), 3, b"")

    # INT-CTR-003, INT-CTR-009: the image's files, its layers applied, and
    # over them a place to write that is gone with the machine.
    def has_the_image_s_files(self):
        self.expect("a file of the second layer", self.run("cat", "/data/later"), 0,
                    b"from the second layer\n")
        self.expect("a symbolic link", self.run("cat", "/data/link"), 0, b"hello from the image\n")
        self.expect("a file a whiteout took away", self.run("cat", "/data/gone"), 1)
        self.expect("a directory made opaque", self.run("cat", "/old/left-behind"), 1)
        self.expect("and what its layer put there", self.run("cat", "/old/new"), 0, b"new\n")
        disk = next((self.cache / "root-disks-1").glob("*.erofs"))
        before = disk.read_bytes()
        self.expect("the command writes where the image's files are",
                    self.run("--user", "0", "write", "/data/hello", "changed"), 0)
        self.expect("and the next run has the image's files as they were",
                    self.run("cat", "/data/hello"), 0, b"hello from the image\n")
        self.check("the root disk is never written", disk.read_bytes() == before)

    # INT-CTR-011: the console is the command's input, output and error, byte
    # for byte.
    def connects_the_console(self):
        self.expect("standard error is on the one stream", self.run("stderr", "to stderr\n"), 0,
                    b"to stderr\n")
        typed = b"line one\nand\ttwo\r\n\x01\x7f\x03q"
        self.expect("standard input reaches the command as it is, and its output us",
                    self.run("echo", stdin=typed, before=["--stdin-first"]), 0, typed)
        result = self.run("--verbose", "exit", "0")
        self.check("--verbose lets the kernel's messages through",
                   result.returncode == 0 and b"Linux version" in result.stdout,
                   repr(result.stdout[:300]))

    # INT-CTR-012: a volume is a disk mounted at a path, and keeps what is
    # written to it.
    def keeps_what_is_written_to_a_volume(self):
        pristine = self.share / "volume.img"
        if not pristine.exists():
            print("skip the volumes: build.py made no volume.img")
            return
        volume = self.directory / "volume.img"
        shutil.copyfile(pristine, volume)
        self.expect("a command writes to a volume",
                    self.run("--volume", f"{volume}:/vol/deep", "--user", "0", "write",
                             "/vol/deep/kept", "kept across runs"), 0)
        self.check("which is committed when it ends", volume.read_bytes() != pristine.read_bytes())
        self.expect("the next run finds it there",
                    self.run("--volume", f"{volume}:/elsewhere", "cat", "/elsewhere/kept"), 0,
                    b"kept across runs")
        before = volume.read_bytes()
        self.expect("a read-only volume is read",
                    self.run("--volume", f"{volume}:/vol:ro", "cat", "/vol/kept"), 0,
                    b"kept across runs")
        self.expect("and not written",
                    self.run("--volume", f"{volume}:/vol:ro", "--user", "0", "write", "/vol/more",
                             "x"), 1)
        self.check("and its file is as it was", volume.read_bytes() == before)
        second = self.directory / "second.img"
        shutil.copyfile(pristine, second)
        self.expect("two volumes, each where it was asked for",
                    self.run("--volume", f"{second}:/b", "--volume", f"{volume}:/a:ro", "cat",
                             "/a/kept"), 0, b"kept across runs")
        self.expect("four are one too many",
                    self.run(*["--volume", f"{volume}:/v"] * 4), FAILURE, b"",
                    stderr_has=b"at most three")
        self.expect("a volume with no path", self.run("--volume", str(volume)), FAILURE, b"",
                    stderr_has=b"--volume needs")

    # INT-CTR-005: a root disk is made once, kept by the image's digest, and
    # used again; --no-cache neither reads nor writes there.
    def keeps_root_disks(self):
        disks = sorted((self.cache / "root-disks-1").glob("*"))
        self.check("the image's root disk is in the cache, and nothing else",
                   len(disks) == 1 and disks[0].suffix == ".erofs", str(disks))
        stamp = disks[0].stat().st_mtime_ns
        self.expect("a run with the disk there", self.run("exit", "0"), 0)
        self.check("uses it as it is", disks[0].stat().st_mtime_ns == stamp)
        elsewhere = self.directory / "empty-cache"
        self.expect("--no-cache runs all the same",
                    self.run("--no-cache", "cat", "/data/hello",
                             environment={"MYM_CACHE": str(elsewhere)}), 0,
                    b"hello from the image\n")
        self.check("and keeps nothing", not elsewhere.exists())
        archive = self.directory / "image.tar"
        oci_layout.make_layout(archive, self.layers, self.config, archive=True)
        self.expect("a layout that is a tar archive is the same image",
                    self.run("cat", "/data/hello", layout=archive), 0, b"hello from the image\n")
        self.check("with the same root disk",
                   sorted((self.cache / "root-disks-1").glob("*")) == disks)

    # INT-CTR-002, INT-CTR-006, INT-CLI-008: what cannot be run is refused
    # before there is a machine.
    def refuses_what_it_cannot_run(self):
        other = self.directory / "amd64"
        oci_layout.make_layout(other, self.layers, oci_layout.image_config(architecture="amd64"))
        self.expect("an image for another machine", self.run(layout=other), FAILURE, b"",
                    stderr_has=b"linux/riscv64")
        no_command = self.directory / "no-command"
        oci_layout.make_layout(no_command, self.layers, oci_layout.image_config())
        self.expect("an image with no command", self.run(layout=no_command), FAILURE, b"",
                    stderr_has=b"no command")
        self.expect("which runs when it is given one",
                    self.run("/bin/probe", "exit", "5", layout=no_command), 5)
        nowhere = self.directory / "no-share"
        nowhere.mkdir()
        result = self.run(environment={"MYM_SHARE": str(nowhere)})
        if b"build.py" in result.stderr:
            self.expect("no kernel to boot", result, FAILURE, b"", stderr_has=b"there is no kernel")
        else:
            # An installed mym has its own beside it, and runs.
            self.expect("the kernel beside mym", result, 0)
        self.expect("--container with a disk",
                    self.run(before=["--disk", str(self.share / "probe")]), FAILURE, b"",
                    stderr_has=b"--container is not given with")
        self.expect("an option of a container run without one",
                    subprocess.run([self.mym, "run", "--env", "A=b", "--kernel",
                                    str(self.share / "kernel")], capture_output=True),
                    FAILURE, b"", stderr_has=b"--container")
        self.expect("--env that names nothing", self.run("--env", "novalue"), FAILURE, b"",
                    stderr_has=b"--env needs")


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    share = pathlib.Path(sys.argv[2]).resolve()
    for name in ("kernel", "initramfs", "probe"):
        if not (share / name).exists():
            sys.exit(f"container_test: {share} has no {name}; guest/container/build.py makes it")
    with tempfile.TemporaryDirectory() as directory:
        test = Test(sys.argv[1], share, directory)
        for part in (test.runs_the_image, test.takes_the_command_line_over_the_image,
                     test.exits_with_the_command_s_code, test.has_the_image_s_files,
                     test.connects_the_console, test.keeps_what_is_written_to_a_volume,
                     test.keeps_root_disks, test.refuses_what_it_cannot_run):
            part()
        print(f"{test.failures} failures")
        return 1 if test.failures else 0


if __name__ == "__main__":
    sys.exit(main())
