# Disks and container runs

What was decided, on 30 December 2026, about giving a machine storage and
about running a container image in one. It is the record of that discussion:
each decision as it was put and accepted, with the reason given for it. The
specification ([`docs/spec`](../spec)) and the decision records
([`docs/adr`](../adr)) are written from it and are what the code is held to;
where they come to differ from this, they are right.

## What is wanted

Two kinds of storage:

- an ordinary virtual disk, in whatever format suits this machine best, and
- an OCI container image, so that `mym` can run one directly.

What matters is software built for mym. Running what was built for another
RISC-V machine is welcome where it costs nothing, and is not a goal.

## What the specification already said

- One virtio block device over virtio-mmio exposes a host file, read-only or
  read-write (BEH-DEV-060).
- The machine process opens that file at creation and no other host resource
  on the guest's behalf (IMP-PROC-001).
- A snapshot holds all the state of a machine and is portable between hosts
  (INT-SNAP-001, INT-SNAP-002).
- No kernel or firmware is shipped with mym.
- **Image** already means guest code or data loaded into memory before the
  first slice.
- The power device takes an exit code from the guest (BEH-DEV-001), and
  `mym run` exits with it, capped at 124 (INT-CLI-004).

## The disk

| Decision | Reason |
|---|---|
| The guest sees virtio-blk over virtio-mmio. No device of our own. | Linux has the driver, and a kernel built for mym only enables it. A device of our own would buy a driver to maintain. |
| The transport is the modern interface only (version 2). The device offers read, write, flush and the read-only feature, 512-byte sectors and one queue. No discard, write-zeroes or multiqueue. | Linux needs no more, and each feature offered is more guest-controlled input to check and fuzz. Discard is the first to add, since it would let a delta shrink. |
| A disk file is raw: byte *n* of the file is byte *n* of the disk. VHD, VHDX and qcow2 are not read. Its size is a multiple of 512 bytes, or creation fails. | Every tool reads and writes raw, and converts the others to it. The container formats would put a parser of untrusted metadata in the machine process for features the delta gives us better. |
| A disk says how large a request may be, 254 buffers of at most 64 KiB, and answers a larger one with an I/O error. (Settled while the disk was built.) | Without it one notification could have the host copy as much as the guest cared to describe. |
| A machine has up to four disks, each with a path, a read-only flag and a write capacity. They take the virtio-mmio slots in the order configured, so the first is `/dev/vda`. Only occupied slots are in the device tree; an empty one reads as device ID 0. Paths are UTF-8 on every host. | One is too few for a root and data; four leaves four slots for the other virtio devices. A fixed order lets a guest name its disks. |
| The guest never writes a disk file. Its writes go to a disk delta, which the machine holds in memory in 4 KiB blocks. | A run from the same disk file is the same run every time, and a snapshot can hold what the guest wrote. |
| A delta is bounded by the disk's write capacity, 1 GiB unless configured. A write past it fails to the guest as an I/O error. | A guest must not be able to exhaust host memory (BEH-SEC-002). A scratch file would add a host resource to IMP-PROC-002. |
| A commit writes a delta into its disk file and empties it. It is an operation of the C API with a control-protocol request, allowed between slices, on a disk that is not read-only. | Persistence is an explicit step of the frontend's. |
| Whether a disk may be committed is said in its configuration, and its file is opened for writing only then. (Settled while the specification was written.) | Every file is opened at creation and none later (IMP-PROC-001), and a disk whose writes are to be discarded must work from a file that cannot be written. |
| A flush from the guest succeeds and does nothing on the host. Only a commit writes and syncs the file. | The delta is in memory. A guest's data is as durable as the next commit. |
| A request is carried out in full, and its interrupt raised, while the hart that notified the queue performs that store. | It is deterministic, with nothing to schedule and nothing in flight for a snapshot to capture. |
| A snapshot holds each disk's size, read-only flag, write capacity, delta and a digest of its disk file, and no path. Whoever restores names the files again, and a restore is refused where a size or a digest differs. | A path means nothing on another host. |
| A disk file is hashed (SHA-256) only when a snapshot is taken and when one is restored. | Hashing a large file at creation would make every run pay for what few use. |
| A machine reset keeps the deltas. | A reboot keeps what is on a disk. |
| The deltas are part of the state digest. | The tiers are then compared on what they wrote to disk. |
| With several harts, requests from different harts are carried out one at a time, in an unspecified order. | BEH-DET-004 already allows it. |
| A failed or short read of a disk file ends the slice with a stop reason of its own, a host error, after which the machine runs no further. A failed commit reports an error and keeps the delta. A guest's own bad request gets an ordinary I/O error status. | An I/O error given to the guest for a host failure would make host state visible to it. The fatal error is defined as a mym defect, which this is not. |

Accepted with these:

- A crash of the machine process or the host loses what was written since the
  last commit.
- A commit invalidates every earlier snapshot of that disk, because the digest
  of its file changes.
- The frontend's side of the contract is that nothing else writes a disk file
  while a machine has it open.
- A hart's thread waits on host file I/O, and a guest never sees concurrency
  in a disk: a driver's fault that shows only with delayed completion will not
  show on mym.

## The container run

| Decision | Reason |
|---|---|
| The core knows nothing of OCI. `mym` flattens a container image's layers into one read-only filesystem, a root disk, and the machine sees an ordinary disk. | The alternatives are archive parsers inside the machine process, or a shared-directory device that gives the guest live access to host files. |
| `mym run --container <image>` boots a kernel, mounts the root disk, runs the image's entrypoint as the only workload, connects it to the console, and exits with its exit code. No container runtime runs in the guest. | The machine is the container's isolation. |
| A container image is read from a local OCI image layout, a directory or a tar of one. `mym` pulls nothing from a registry. | It keeps TLS and credentials out of mym, and a run reproducible. |
| The flattening is in `mym` itself, in C++ in `src/cli`, with zlib, zstd and a JSON library fetched by CMake. Nothing on the host is invoked. | It is the same on Linux, Windows and macOS. The dependencies are the command line's, never the core's. |
| As built: only the decompressors of zlib and zstd are fetched, and built by rules of ours; the JSON reader is mym's own. (Settled while it was built.) | The libraries' own build systems would have had to agree with ours on three hosts, and the JSON an image needs is little. |
| Every blob of an image is checked against the digest it is named by, and a root disk of more than 64 GiB is refused. (Settled while it was built.) | A root disk is cached by the manifest's digest, so the digest has to be true; and an image must not fill the host's disk by what it claims to hold. |
| The root disk is an uncompressed EROFS filesystem, written by a writer of our own. | It is the simplest of the read-only formats to write and to make reproducible byte for byte. |
| Flattening applies whiteouts and opaque directories, and keeps hard and symbolic links, owners, modes, modification times and extended attributes. Device nodes are dropped. Nothing is extracted to the host filesystem. | The guest's `/dev` is a devtmpfs. With nothing extracted there is no path to traverse on the host, and no host privilege is needed to keep owners. |
| `mym` takes the `linux/riscv64` manifest of an index and refuses an image that has none. It honours Entrypoint, Cmd, Env, WorkingDir and User; arguments on the command line replace Cmd, and `--entrypoint`, `--env`, `--workdir` and `--user` override the rest. ExposedPorts, Volumes, Healthcheck and StopSignal are ignored. There is no network. | It is what one process needs. Networking waits for milestone 5 to specify it. |
| Root disks are cached under the user's cache directory, by the digest of the manifest. `mym image flatten <layout> -o <file>` makes one explicitly, and `--no-cache` passes the cache by. Nothing is deleted from the cache by `mym` itself. | Flattening a large image at every run would be slow. |
| A container run is always a kernel boot. | One file fewer to supply, and one way to boot to test. |
| No kernel is shipped. The repository holds a kernel configuration for container runs and a script that builds the kernel and the initramfs. `mym` finds them from `--kernel` and `--initrd`, then in the directory `MYM_SHARE` names, then in `share/mym` beside the executable's `bin`. | Shipping a kernel brings the GPL's obligations and a release pipeline; it is to be decided on its own. The last place looked in is where a release would carry one. |
| PID 1 is an init of our own, in C with no C library, in the initramfs, built by the RISC-V Clang the guest tests use. It is never a file in the user's image. | The image stays untouched, so its digest still names it. |
| The init mounts `/proc`, `/sys`, `/dev` and a tmpfs on `/tmp` and `/run`, sets the hostname, mounts the volumes, resolves a user given by name from the image's `/etc/passwd`, reaps orphans, passes the interrupt and terminate signals on to the entrypoint, and powers off as soon as the entrypoint exits. | It is what `docker run --init` does. |
| The root is an overlayfs: the root disk below and a tmpfs above. What a container writes is in guest RAM and gone at power-off. | A container's writable layer is scratch. |
| `--volume <file>:<path>` attaches a disk that the init mounts at the path. The file is raw and holds an ext4 filesystem that the user made. It is committed at power-off unless told otherwise. `mym` neither creates nor formats one. | Lasting data is in a file the user names. |
| The settings of a run (the command, the environment, the working directory, the user, the volumes) reach the init as a file in a second cpio archive that `mym` appends to the initrd. | The command line is too short and awkward to quote, and the root disk must not change from run to run. |
| The console is the UART: the entrypoint's standard input, output and error. Output and error are therefore one stream. The kernel is booted quiet, and `--verbose` shows its messages. | The machine has one UART. |
| The init gives the exit code to the power device, which it maps through `/dev/mem`, after syncing and unmounting the volumes. An entrypoint killed by a signal is 128 plus the signal's number. | Linux's own power-off always reports 0, and the SBI takes no call that Linux does not need. |
| `mym run` goes on reporting a guest's code above 124 as 124. The C API and the control protocol carry it whole. | One rule for `mym run`. |

Settled while it was built:

- The console passes every byte as it is: the init sets it so, and says when
  it has, with a word that `mym` waits for before it sends input and takes
  out of what it prints. Otherwise input that came before the init was ready
  went through a terminal's echo and line editing. There is no terminal for
  an interactive program, and no way to say that input has ended.
- `MYM_CACHE` names another directory for root disks.
- The kernel has sockets between processes and the loopback interface, and
  pseudo-terminals, which ordinary programs expect. It still has no network
  device.
- An init that cannot do its work powers off with 125.

Accepted with these:

- A workload that writes much needs the RAM for it.
- On Windows and macOS there is no easy way to make an ext4 volume. The init
  formatting a volume that is all zeroes is the next thing to add.
- Building what a container run needs takes the RISC-V toolchain.
- A root process in the container can reach `/dev/mem` too. It can harm only
  its own machine.

## The command line

- `mym run --disk <file>[,ro|,commit]`: a disk. With neither word its writes
  are kept in the delta and discarded when `mym` exits; `ro` makes it
  read-only to the guest; `commit` commits it when the guest powers off.
- `mym run --container <layout> [--volume <file>:<path>] [--entrypoint ...]
  [--env ...] [--workdir ...] [--user ...] [--verbose] [--no-cache] [args...]`.
- `mym image flatten <layout> -o <file>`.

A container's root disk is always attached read-only.

## The words

**Image** keeps its meaning. Added to the glossary:

- **Disk**: a block device of a machine, as the guest sees it.
- **Disk file**: the host file a disk reads. Not "disk image".
- **Disk delta**: the blocks the guest has written to a disk, which the
  machine holds until a commit. Not "overlay", which is the guest's overlayfs.
- **Commit**: writing a disk delta into its disk file.
- **Container image**: an OCI image, always in both words.
- **Root disk**: the disk file flattened from a container image.
- **Volume**: a disk that a container run mounts at a path.

## How it is verified

- Unit tests of the transport and the block device, driven as a guest drives
  them, with hostile descriptor chains among them.
- A fuzzing target for the handling of the virtqueue, and one for the readers
  of OCI layouts and tar archives.
- Tier equivalence and snapshot round trips, in the guest tests, of a machine
  with a disk.
- The Linux boot test, extended to mount a disk and write to it.
- A container test whose fixture is an OCI layout that a script in the
  repository assembles from a static test program of ours, so that CI needs no
  Docker and no registry.

## The order of work

Each step is a commit to `main` with its changes to the specification, its
tests and its glossary entries.

1. The specification, and three decision records: raw disk files with a delta
   that the snapshot holds; requests completed at the notification; container
   images flattened outside the core.
2. The virtio-mmio transport and the block device, read-only, with its fuzzing
   target.
3. The delta, writes, the configuration's disks, the snapshot sections, the
   changed restore, and the commit in the C API and the control protocol.
4. `mym run --disk`, and the Linux boot test mounting and writing a disk.
5. The OCI reader and the EROFS writer, `mym image flatten`, and their fuzzing
   target.
6. The init, the kernel configuration for container runs, and the script that
   builds them.
7. `mym run --container`, with volumes and the cache, and the container test.

Steps 1 to 4 are the first piece of milestone 5 and are useful alone. Steps 5
to 7 are the container run, which belongs to no milestone, as kernel boot
belonged to none.

## Left for later

- Discard, so that a delta can shrink.
- A released `mym` that carries a kernel and an initramfs.
- A volume that the init formats when it is empty.
- A scratch disk as the upper layer of a container's root.
- Standard error apart from standard output, which needs a second channel.
- `mym image prune`.
- Networking for a container, with milestone 5.
