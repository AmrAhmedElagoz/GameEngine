// The per-fiber context pointer (F1.6). See ge/base/FiberContext.h.

#include "ge/base/FiberContext.h"

extern "C" {

// GE_USED: the inline accessors name this variable only inside asm text, which
// the optimizer cannot see; without it ThinLTO drops the definition and the
// Profile and Shipping links fail ("undefined symbol: ge_current_fiber_context",
// shown by the week 2 prototype). constinit: every thread starts with null.
GE_USED constinit thread_local ge::FiberContext* ge_current_fiber_context = nullptr;

}  // extern "C"
