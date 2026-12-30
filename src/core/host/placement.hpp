#pragma once

/// MYM_CACHE_LINE_ALIGNED, before the definition of a function, starts the
/// function on a cache-line boundary where the compiler can be told to.
///
/// It is for the interpreter's loop. That loop is a few hundred bytes of
/// branches that the processor predicts and caches by address, and it ran a
/// fifth slower when code added elsewhere in the library moved it sixteen
/// bytes: same instructions, different place. Fixing where it starts takes
/// the rest of the library out of the measurement (VER-PERF-001). MSVC has no
/// way to say this for one function, and is left to place it as it will.
#if defined(__GNUC__) || defined(__clang__)
#define MYM_CACHE_LINE_ALIGNED __attribute__((aligned(64)))
#else
#define MYM_CACHE_LINE_ALIGNED
#endif
