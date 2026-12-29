---
status: superseded by ADR-0005
---

# Landing pads are always enforced

Zicfilp landing-pad enforcement is hard-wired on in every privilege mode, M included: the enable bits read as 1 and cannot be cleared. The ratified extension leaves enforcement off at reset and lets software enable it per mode; we deviate so that the JIT can rely on indirect jumps landing only on `lpad` instructions (returns and `x7` jumps stay exempt, as ratified).

## Consequences

All guest software, including firmware and the Linux kernel, must be built for mym with landing pads. Binaries built for other RISC-V machines are not expected to run, and that is accepted.
