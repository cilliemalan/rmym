# Tiers are compared by state digest, not by trace

Tier equivalence was to be shown by running a program under each tier policy and comparing the two traces. But the trace is built by running a hart one instruction at a time and comparing its state before and after, so a traced run under `jit-forced` would only ever execute regions of one instruction: the comparison would pass without the JIT having done anything a real run does. The alternative, compiled code that emits trace records itself, would roughly double what the code generator has to get right, for the benefit of a test.

So the tiers are compared by **state digest**: a 64-bit digest of each hart's registers, CSRs, clock and reservation, and of RAM, taken at slice boundaries. A program is run in slices whose lengths come from a seeded generator (short and long, prime and round, with single steps among them) so that boundaries fall inside regions, and every boundary's digest, with what the guest printed, must be the same under every tier policy. The trace stays as it is, driven by the interpreter.

## Consequences

A difference is found at a slice boundary, not at an instruction. To find the instruction, the run is repeated with the same seed, printing each boundary, and then stepped from the last boundary that agreed.

The same digests compare hosts with each other, and repeated runs with each other, which is how determinism is checked.

The digest is not cryptographic. Two different states could share one; a comparison at hundreds of boundaries does not rest on any one of them.
