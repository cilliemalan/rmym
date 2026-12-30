# A container image is flattened into a disk, outside the core

`mym` is to run an OCI container image directly: `mym run --container`. A container image is a manifest, a configuration and a stack of compressed tar archives, each layer adding to, replacing or removing files of the ones below. Something has to turn that into what a guest can mount.

We do it before a machine exists. `mym`, the command line, reads the image, applies the layers in order and writes one read-only filesystem, the root disk. The machine is then given an ordinary disk (ADR-0010), and the core knows nothing of containers.

The alternatives:

- **A device that shares a host directory** (virtio-fs, 9p), with the image unpacked on the host. The guest would have live access to host files, which is a far larger thing to defend than a block device (BEH-SEC-001); what it read would depend on the host's filesystem; and unpacking needs host privilege to keep owners, and care with every name in every archive.
- **The layers given to the guest**, as archives for it to unpack. The guest then needs the tools, the time and the RAM, on every boot.
- **A script** that calls `skopeo`, `umoci` and `mkfs`. It is less code of ours, and does not exist on Windows.

The root disk is an uncompressed EROFS filesystem, written by a writer of our own. EROFS is read-only by design, has been in Linux since 5.4, and without compression has a layout simple enough to write correctly and the same every time. ext4 is far more to get right, and squashfs is built around compressed blocks.

The machine is the container. `mym` boots a kernel in a kernel boot (ADR-0008), with a small init of ours in an initramfs as the first process: it mounts the root disk under a tmpfs, runs the image's command with its environment, working directory and user, and powers the machine off with the command's exit code. There is no container runtime in the guest: it would be a second isolation inside the first.

## Consequences

The command line gains its first dependencies, the decompressors of zlib and zstd, and readers of untrusted archives and JSON, which are fuzzed. The JSON reader was to be a library's too; what an image's index, manifest and configuration need of JSON turned out to be two hundred lines, which is less to answer for than a dependency. None of it is in `mymcore` or `libmym`, and none of it runs in a machine process that a frontend started.

Nothing of an image is ever created as a file on the host. A name in a layer cannot reach outside the image, because there is nowhere for it to reach, and owners and modes are kept without host privilege.

A root disk depends on the image alone, so it is kept in a cache, named by the digest of the manifest, and is the same on every host. What differs from run to run (the command, the environment, the volumes) travels in a second cpio archive appended to the initramfs, not in the root disk and not on the kernel's command line.

A container image is read from an OCI image layout on the host. `mym` fetches nothing: no TLS, no credentials, and a run that depends only on bytes the user already has. `skopeo copy` and `docker save` produce a layout.

A container image has no kernel, and mym ships none (ADR-0008). The repository has the kernel configuration, the init and a script that builds both; a container run finds them where the script put them or where it is told. Building them needs the RISC-V toolchain. A release that carries them is a later decision, with the obligations of distributing a kernel.

What a container writes is in guest RAM, and gone at power-off. Lasting data goes to a volume: a further disk, mounted where the user says and committed at power-off.

Linux's own power-off reports no exit code, and the SBI takes no call that Linux does not need. The init therefore writes the code to the power device itself, through `/dev/mem`. A root process in the container can do the same, to its own machine.

The machine has one UART, so a command's output and error are one stream.

### Left for later

- **A release that carries a kernel and an initramfs.**
- **A volume the init formats when it is empty.** Until then a volume is an ext4 filesystem the user made, which is awkward on Windows and macOS.
- **A scratch disk as the upper layer**, for a workload that writes more than RAM should hold.
- **A network.**

### Not done

- Fetching from a registry.
- A container runtime in the guest, or more than one container in a machine.
