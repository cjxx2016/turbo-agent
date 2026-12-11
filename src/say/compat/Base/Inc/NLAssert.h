#pragma once

#include <stdexcept>

// NLSay uses pub_assert for interpreter invariants. In the embedded runtime a
// violated invariant is a script/runtime error, not a process-level abort.
#define pub_assert(x)                                                   \
    do {                                                                \
        if (!(x)) {                                                     \
            throw std::runtime_error("NLSay assertion failed: " #x);    \
        }                                                               \
    } while (0)

#define pub_assert_debug(x) pub_assert(x)
