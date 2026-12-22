// F1.6, R15: a program that reaches the per-fiber context only through the inline
// accessors must link in every configuration. They name ge_current_fiber_context
// inside asm text, which LTO cannot see, so nothing else in this program pulls in
// the file that defines it. That file is therefore compiled without LTO
// (engine/core/base/nolto/FiberContext.cpp): defined in an LTO object instead, the
// Profile and Shipping links failed with GCC ("undefined reference to
// ge_current_fiber_context") and clang-cl ("LTO object file ... linked in after
// doing LTO compilation"). Run by build.fiber_context_inline_only.

#include "ge/base/FiberContext.h"

int main()
{
    ge::FiberContext context;
    context.memory_tag = 7;
    ge::set_current_fiber_context(&context);
    const bool seen = ge::current_fiber_context() == &context && ge::current_memory_tag() == 7;
    ge::set_current_fiber_context(nullptr);
    return seen ? 0 : 1;
}
