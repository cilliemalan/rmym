# Zicfilp is implemented as ratified, and the JIT does not depend on it

ADR-0001 hard-wired landing-pad enforcement on so the JIT could assume indirect jumps land only on `lpad`. We reversed it because stock OpenSBI and a stock Linux kernel must run without source patches, and neither can execute its own code under enforcement: mainline Linux supports landing pads for user mode only, and OpenSBI has no pads in M-mode code.

Zicfilp now follows the specification: enable bits are writable and off at reset. The JIT compiles regions starting at any entry point that execution reaches often enough, and an indirect jump to a target with no compiled entry runs in the interpreter. Landing pads are only a hint for choosing entry points early.

## Consequences

mym matches unpatched reference simulators from reset, and upstream test suites run unmodified.
