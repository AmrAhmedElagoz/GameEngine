// The per-fiber context pointer (F1.6). See ge/base/FiberContext.h.
//
// A NO_LTO_SOURCES file of ge_base (engine/core/base/CMakeLists.txt). The inline
// accessors name this variable only inside asm text, which the optimizer cannot
// see, so a program that uses only them references it from nothing LTO knows
// about. Defined in an LTO object, the variable is then either dropped or its
// object is pulled from the archive too late: Profile and Shipping links failed
// with GCC ("undefined reference to ge_current_fiber_context") and clang-cl ("LTO
// object file ge_base.lib(FiberContext.cpp.obj) linked in after doing LTO
// compilation"). As native code it links like any C variable.
// build.fiber_context_inline_only (tests/build) checks it.

#include "ge/base/FiberContext.h"

extern "C" {

// GE_USED: keeps the definition in every case where the compiler sees no use of
// it (without it, the week 2 ThinLTO prototype failed with "undefined symbol").
// constinit: every thread starts with null.
GE_USED constinit thread_local ge::FiberContext* ge_current_fiber_context = nullptr;

}  // extern "C"
