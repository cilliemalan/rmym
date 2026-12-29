# Floating point uses host arithmetic

Guest floating-point instructions execute on the host FPU instead of a software IEEE model, because performance matters more to mym than bit-exact RISC-V floating-point behaviour, and RISC-V rounding-mode control is expensive to reproduce on x86-64 and AArch64.

Guaranteed: round-to-nearest-even arithmetic is IEEE-correct; float-to-integer conversions honour their static rounding mode and give the specified results for out-of-range and NaN inputs; NaN-boxing, comparisons, sign injection, classify and moves are exact. Best effort only: dynamic `frm`, non-RNE static rounding on arithmetic, accrued `fflags`, NaN payloads, and fused multiply-add on hosts without it.

## Consequences

Floating-point results are reproducible only on the same host architecture. Verification never asserts on the best-effort items.
