#pragma once

// CRNS_ASSERT: a no-allocation, no-syscall, no-formatting assertion.
//
// In debug builds, a failed assert calls __builtin_trap(), which is one
// instruction on every target we care about and integrates with
// debuggers cleanly. In release builds it compiles to nothing (and the
// condition is not evaluated).
//
// Rationale: we have no exceptions, no I/O, and no PAL access at this
// layer. A failed invariant is a programmer bug, not a runtime
// condition; we want it loud in development and absent in shipping
// code. A future PAL hook may replace __builtin_trap() with a
// platform-specific panic handler; until then, trap is correct and
// sufficient.

#if defined(NDEBUG)
#define CRNS_ASSERT(cond) ((void)0)
#else
#define CRNS_ASSERT(cond)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            __builtin_trap();                                                                      \
        }                                                                                          \
    } while (0)
#endif
