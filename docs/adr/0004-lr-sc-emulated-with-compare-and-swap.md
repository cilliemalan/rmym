# LR/SC is emulated with compare-and-swap

Because harts run on parallel host threads (ADR-0003), a store-conditional is implemented as a host compare-and-swap against the value the load-reserved read. Exact reservation tracking was rejected because it puts a check on every guest store in every tier.

## Consequences

This is weaker than RISC-V in one case: SC succeeds if another hart changed the value and changed it back (ABA). Compiler-generated atomics, the Linux kernel and standard libraries are unaffected; hand-written LR/SC code that relies on detecting ABA can misbehave. AMO instructions map to host atomics and are exact.
