# Top-level build switches.

option(GE_BUILD_EDITOR  "Build the editor"                                  ON)
option(GE_BUILD_TOOLS   "Build command-line tools (header tool, cooker...)" ON)
option(GE_BUILD_TESTS   "Build unit, functional and performance tests"      ON)
option(GE_BUILD_SAMPLES "Build the sample games"                            ON)

# RHI backends. Vulkan is primary on both OSes; D3D12 is an optional second
# backend on Windows; the null backend serves dedicated servers and tests.
option(GE_RHI_VULKAN "Build the Vulkan RHI backend" ON)
option(GE_RHI_NULL   "Build the null RHI backend"   ON)
if(WIN32)
    option(GE_RHI_D3D12 "Build the D3D12 RHI backend" OFF)
else()
    set(GE_RHI_D3D12 OFF CACHE BOOL "D3D12 is Windows-only" FORCE)
endif()

set(GE_CXX_STANDARD 20 CACHE STRING "C++ standard (20 or 23)")
set_property(CACHE GE_CXX_STANDARD PROPERTY STRINGS 20 23)

# Semicolon-separated list, e.g. "address;undefined" or "thread". GCC/Clang only.
set(GE_SANITIZERS "" CACHE STRING "Sanitizers to enable (address;undefined | thread)")

# --- Phase 1 options (F0.2, 2026-12-20) -----------------------------------------

# D10: CPU baseline for the engine and its dependencies. v3 = AVX2, FMA, BMI1/2,
# F16C, LZCNT, MOVBE. v2 builds a compatibility binary if market data asks for it.
set(GE_CPU_BASELINE "v3" CACHE STRING "x86-64 CPU baseline (v3 or v2)")
set_property(CACHE GE_CPU_BASELINE PROPERTY STRINGS v3 v2)
if(NOT GE_CPU_BASELINE MATCHES "^v[23]$")
    message(FATAL_ERROR "GE_CPU_BASELINE must be v3 or v2, not '${GE_CPU_BASELINE}'")
endif()

# D20: general allocator backend. Sanitizer builds always use the system
# allocator and keep the standard operator new/delete, so the sanitizers see
# every allocation.
set(GE_ALLOCATOR "mimalloc" CACHE STRING "General allocator backend (mimalloc or system)")
set_property(CACHE GE_ALLOCATOR PROPERTY STRINGS mimalloc system)
if(GE_SANITIZERS AND NOT GE_ALLOCATOR STREQUAL "system")
    message(STATUS "GE: GE_SANITIZERS is set, so GE_ALLOCATOR is forced to 'system' (D20)")
    set(GE_ALLOCATOR "system" CACHE STRING "General allocator backend (mimalloc or system)" FORCE)
endif()
# D20, R16: the global operator new/delete are replaced (the ge_new_delete OBJECT
# library, F0.3) and go to the engine heap, except with the system allocator,
# which only the sanitizer builds use: there the sanitizers' own operator new
# must see every allocation.
if(GE_ALLOCATOR STREQUAL "mimalloc")
    set(GE_REPLACE_NEW_DELETE ON)
else()
    set(GE_REPLACE_NEW_DELETE OFF)
endif()

# D13: build the engine modules as shared libraries (a development build, for
# phase 3 hot reload). Static by default: shipping builds keep cross-module
# inlining and LTO. See cmake/GEModule.cmake (export macros, ge_new_delete).
option(GE_SHARED_LIBS "Build engine modules as shared libraries" OFF)

# D11: fiber backend. 'own' is the engine's assembly switch; the others are the
# fallback ladder (win32 on Windows, fcontext on Linux, ucontext for correctness
# only). Implemented by F5.8 (stream B).
set(GE_FIBER_BACKEND "own" CACHE STRING "Fiber backend (own, win32, fcontext, ucontext)")
set_property(CACHE GE_FIBER_BACKEND PROPERTY STRINGS own win32 fcontext ucontext)

# D25: unity builds for engine modules. CI builds unity plus one non-unity entry;
# local builds default to non-unity so one-file rebuilds stay small.
option(GE_UNITY_BUILD "Build engine modules as unity builds" OFF)

# F1.5: Tracy is built with TRACY_ON_DEMAND; turn this on to capture startup.
option(GE_TRACY_CAPTURE_STARTUP "Tracy collects from process start (no TRACY_ON_DEMAND)" OFF)

# Warnings fail the build. On in CI only, so a new compiler warning never blocks
# local work.
option(GE_WARNINGS_AS_ERRORS "Treat warnings in engine code as errors" OFF)
