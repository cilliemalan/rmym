# Harts run on parallel host threads

Each hart runs on its own host thread, for performance. The alternative, interleaving all harts deterministically on one thread, was rejected even though it would make every run reproducible.

## Consequences

A machine with one hart is fully deterministic (floating point aside, see ADR-0002). With several harts, each hart is deterministic given the values it reads from memory, but the interleaving between harts is not, so multi-hart runs are not reproducible. Guest time advances in slices so that each hart's timer interrupts still fire at a deterministic retired-instruction count on that hart.
