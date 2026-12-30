# A disk completes a request while the driver notifies it

A real disk answers a request some time after it is asked. Ours answers at once: a request is carried out in full, and its interrupt raised, while the hart that notified the queue performs that store. When the store has retired, the data has moved and the request is in the used ring.

The alternatives were to complete a request a fixed number of ticks later, which is as deterministic and nearer to hardware, and to carry requests out on a thread of their own, which is how an emulator built for throughput does it.

A delay in guest time needs requests that are in flight between instructions and between slices: a place to keep them, a section of the snapshot for them, and a point on some hart's clock at which each completes. With several harts that point is on one hart's clock and seen from another's. A thread of its own would complete requests when the host got round to it, which guest time must never depend on (BEH-TIME-001).

## Consequences

Nothing is in flight. A snapshot of a disk is its registers, its queue and its delta; there is no request to record, and nothing for `Machine::settle` to finish.

A disk takes no guest time. A guest that measures its storage measures nothing, and one that times out waiting for it never does.

The hart's thread waits on the host's file I/O, and holds the disk's lock while it does. Other harts go on running, and one that notifies the same disk waits its turn. The order in which two harts' requests are carried out is as unspecified as anything else between harts (BEH-DET-004).

A guest never sees concurrency in a disk: its requests complete in the order it made them, before it can make another from the same hart. A fault in a driver that shows only when completion is delayed, or out of order, will not show on mym. Software built for mym is what mym is for, so we accept that.

A write to the notification register is an instruction that can do a great deal: move megabytes, write guest RAM, raise an interrupt. Compiled code leaves such a store to the interpreter, as it does every store to a device, and what the request writes to RAM retires the code compiled from it (IMP-VIO-003).
