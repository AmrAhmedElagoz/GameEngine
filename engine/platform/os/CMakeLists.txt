# Third-party code owned by os (D1: each library is linked into exactly one engine
# module): SDL3 for windows, events and input, and cpptrace (with libdwarf on
# Linux) for stack traces. Both are private: no SDL, Win32 or POSIX type appears
# in os's public headers (F5). cpptrace is built with exceptions and must only be
# called through os's noexcept wrapper, whose file is compiled with exceptions (D4).
ge_add_module(os
    LAYER platform
    DEPS base
    PRIVATE_LIBS ge3p::sdl3 ge3p::cpptrace ge3p::fcontext
        $<$<PLATFORM_ID:Windows>:synchronization>    # WaitOnAddress (F5.7)
        $<$<PLATFORM_ID:Windows>:advapi32>           # the large-page privilege (F5.10)
    EXCEPTION_SOURCES exceptions/StackTraceSymbols.cpp)  # the cpptrace wrapper (F5.14, D4)

# D11: the fiber backend, for fiber_backend_name(). fcontext is the only one so far
# (cmake/GEOptions.cmake checks the value).
target_compile_definitions(ge_os PRIVATE GE_FIBER_BACKEND_NAME="${GE_FIBER_BACKEND}")
