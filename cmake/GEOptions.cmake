# Top-level build switches.

option(GE_BUILD_EDITOR  "Build the editor"                                  ON)
option(GE_BUILD_TOOLS   "Build command-line tools (header tool, cooker...)" ON)
option(GE_BUILD_TESTS   "Build unit, functional and performance tests"      ON)
option(GE_BUILD_SAMPLES "Build the sample games"                            ON)

# F0.7: one ctest test per doctest test case (cmake/GETesting.cmake). Off by default
# under an emulator: under Wine every test case took 1.5 to 3.4 s (417 s for the
# unit tests, about 0.02 s each natively), apparently because Wine's helper processes
# keep each test's output open until Wine's server idles. Off gives one test per
# test binary, unit.<name>.
if(CMAKE_CROSSCOMPILING_EMULATOR)
    set(ge_test_per_case_default OFF)
else()
    set(ge_test_per_case_default ON)
endif()
option(GE_TEST_PER_CASE "One ctest test per test case (else one per test binary)" ${ge_test_per_case_default})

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

# D11: fiber backend (F5.8, stream B). Implemented so far: fcontext, on both OSes,
# so it is the default until the engine's own assembly switch exists. Planned:
# own (the default once it passes the fiber tests, decided at M1), win32 (the
# Windows fallback) and ucontext (Linux, for correctness only).
set(GE_FIBER_BACKEND "fcontext" CACHE STRING "Fiber backend (fcontext)")
set_property(CACHE GE_FIBER_BACKEND PROPERTY STRINGS fcontext)
if(NOT GE_FIBER_BACKEND STREQUAL "fcontext")
    message(FATAL_ERROR "GE_FIBER_BACKEND=${GE_FIBER_BACKEND} is not implemented yet. "
        "A build folder from before 2026-12-21 still has the old default 'own': "
        "configure it once with -DGE_FIBER_BACKEND=fcontext")
endif()

# D25: unity builds for engine modules. CI builds unity plus one non-unity entry;
# local builds default to non-unity so one-file rebuilds stay small.
option(GE_UNITY_BUILD "Build engine modules as unity builds" OFF)

# D25: compile through sccache, which reuses the object files of earlier builds. CI
# turns it on; locally it is worth it when switching branches or build folders.
option(GE_SCCACHE "Compile through sccache (cmake/toolchain.json has the version)" OFF)
if(GE_SCCACHE)
    find_program(GE_SCCACHE_EXECUTABLE NAMES sccache
        HINTS "$ENV{GE_SCCACHE_DIR}" "$ENV{HOME}/.cache/ge-tools/sccache-0.21.0"
        DOC "sccache, for GE_SCCACHE" REQUIRED)
    # Not for assembly: a handful of files, and sccache has no support for ml64.
    set(CMAKE_C_COMPILER_LAUNCHER "${GE_SCCACHE_EXECUTABLE}")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${GE_SCCACHE_EXECUTABLE}")
    # D25: no precompiled headers with sccache (SDL has one). MSVC-style ones are not
    # cached, and with clang's -gsplit-dwarf the build fails: sccache defines a macro
    # with each object's .dwo path, which then differs from the header's.
    set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)
endif()

# F0.10 (D25): precompiled headers for the unit-test binaries: doctest, {fmt} and
# the heavy standard headers most test files include (ge_add_test(),
# GETesting.cmake; ge_precompiled_headers(), GEModule.cmake). Engine modules have
# none. Local builds only: off when the CI variable is set, and GE_SCCACHE turns
# every precompiled header off anyway (above). CI's builds without them catch a
# test file that forgot an include the precompiled header gave it.
if(DEFINED ENV{CI})
    set(ge_pch_default OFF)
else()
    set(ge_pch_default ON)
endif()
option(GE_PRECOMPILED_HEADERS "Precompiled headers for the test binaries (local builds)" ${ge_pch_default})

# Every precompiled header (the tests', and SDL's own): Clang records each input
# header's modification time and refuses the precompiled header when one differs.
# A package upgrade (Ubuntu's daily unattended upgrades reinstall libc's headers)
# gives a header an older time than the precompiled header, so Ninja does not
# rebuild it, and every compile that uses it fails. With this flag Clang compares
# the content when the time differs; only a header whose content changed still
# fails (delete the build's cmake_pch.*.pch files then; cmake/KT.md, Gotchas).
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND NOT CMAKE_DISABLE_PRECOMPILE_HEADERS)
    if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/clang:-fpch-validate-input-files-content>")
    else()
        add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-fpch-validate-input-files-content>")
    endif()
endif()

# F0.10 (D25): Clang and clang-cl write a -ftime-trace file (<object>.json) next to
# every object file, for scripts/build_report.py. Off by default: the traces cost
# about as much disk as the objects. A cached compile (GE_SCCACHE) writes no trace.
option(GE_TIME_TRACE "Write a -ftime-trace file next to every object (Clang)" OFF)
if(GE_TIME_TRACE)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "GE_TIME_TRACE needs Clang or clang-cl (-ftime-trace); this is ${CMAKE_CXX_COMPILER_ID}")
    endif()
    if(GE_SCCACHE)
        message(WARNING "GE_TIME_TRACE with GE_SCCACHE: compiles served from the cache write no trace")
    endif()
    if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/clang:-ftime-trace>")
    else()
        add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:-ftime-trace>")
    endif()
endif()

# F1.5: Tracy is built with TRACY_ON_DEMAND; turn this on to capture startup.
option(GE_TRACY_CAPTURE_STARTUP "Tracy collects from process start (no TRACY_ON_DEMAND)" OFF)

# Warnings fail the build. On in CI only, so a new compiler warning never blocks
# local work.
option(GE_WARNINGS_AS_ERRORS "Treat warnings in engine code as errors" OFF)
