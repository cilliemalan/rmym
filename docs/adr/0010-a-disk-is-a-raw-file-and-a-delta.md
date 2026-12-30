# A disk is a raw file, and what the guest writes is a delta the machine holds

A machine needed storage. The specification had one virtio block device that exposed a host file, read-only or read-write, and said nothing of what the file was or of what a snapshot did about it. We decided three things together, because each leans on the others.

**The guest sees virtio-blk.** mym is for software built for mym, so a block device of our own was possible. It would have needed a driver in every guest kernel, and Linux already has this one.

**A disk file is raw.** Byte *n* of the file is byte *n* of the disk. VHD, VHDX and qcow2 are not read. What those formats add (sparseness, backing files, their own snapshots) comes with allocation tables, logs and metadata that the machine process would have to parse from a file it cannot trust, and the next decision gives us what we wanted of them. Sparseness is the host filesystem's. Every tool reads and writes raw, and converts the others to it.

**The guest never writes the file.** Its writes go to a disk delta: the blocks it has changed, which the machine holds in memory. A read finds a block in the delta or else in the file. The delta is state of the machine, so it is in a snapshot and in the state digest; the file is an input, like an image, and is in neither. A commit, which only the frontend asks for, writes the delta into the file and empties it.

The alternatives for a disk and a snapshot were:

- **The disk outside the snapshot.** A snapshot would record the device and no more, and restoring beside a file that had since changed would be the frontend's problem. A restored machine then does not go on as the original would have (INT-SNAP-003), and nothing says so.
- **The delta in a second host file.** It bounds memory, at the price of another host resource for the machine process (IMP-PROC-002) and of a snapshot that is two things which must be kept together.

## Consequences

A run from the same disk file is the same run every time, whatever an earlier run wrote. Determinism (BEH-DET-002) needed nothing new: the file is one more input.

A snapshot is still one self-contained thing, and still portable: it holds no path. Whoever restores names the files again, and the snapshot holds a SHA-256 digest of each to refuse the wrong one by. Hashing a large file is slow, so it is done only when a snapshot is taken and when one is restored; a machine that is never snapshotted pays nothing.

Persistence is an explicit step, and a commit is the only time mym writes a disk file. What the guest wrote since the last commit is lost if the machine process or the host fails. A flush from the guest cannot change that and is answered as done: a guest's data is as durable as the next commit, and no more.

A commit changes the file, and so the digest: every earlier snapshot of that disk can no longer be restored with it. Keeping a copy is the frontend's affair.

A guest must not be able to take the host's memory, so a delta is bounded by a write capacity set in the configuration, 1 GiB unless stated. A write past it fails to the guest as an I/O error, at the same point in every run. A frontend that needs more raises the capacity or commits.

A disk configured read-only has no delta and shows the guest a read-only device. One that may be committed has its file opened for writing when the machine is created; no file is opened later.

A failure of the host to read a disk file cannot be given to the guest as an I/O error, which would show it something of the host. It ends the slice with a stop reason of its own, the host error, and the machine runs no further.

Nothing else may write a disk file while a machine has it. mym does not check, except by the digest at a restore.

### Left for later

- **Discard**, so that a delta can shrink.
