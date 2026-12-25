# ge::build_config carries the configuration macros (GE_BUILD_*, GE_ENABLE_ASSERTS,
# GE_ENABLE_PROFILING, GE_CPU_BASELINE_*). It is public here because base's public
# headers expand them (GE_ASSERT, GE_LOG), so every target that includes them sees
# the same values (phase 1 review fix R13).
#
# baseline/cpu_check.cpp is the D10 CPU check. BASELINE_SOURCES compiles it for
# baseline x86-64 and without LTO, in its own object library (ge_base_baseline)
# whose object becomes part of ge_base, so no AVX instruction can reach it on any
# compiler, not even through inlining at link time (cmake/GEModule.cmake).
#
# Third-party code owned by base (D1: each library is linked into exactly one
# engine module): {fmt} and Tracy are public, because base's public headers use
# fmt/base.h and TracyC.h; mimalloc is private, the backend of HeapAlloc (D20),
# and is left out when GE_ALLOCATOR is "system" (sanitizer builds).
#
# Shared build (D13, R18): ge_base must not depend on any shared library built
# with the engine's v3 flags. The loader initializes a library's dependencies
# first, so their static initializers would run before the CPU check and crash
# on an old CPU before it could report. {fmt} and Tracy therefore stay static
# inside ge_base, linked whole (every exported symbol present, even those base
# itself does not call), and ge_base re-exports them: compiled with
# FMT_LIB_EXPORT / TRACY_EXPORTS, used by everyone else with FMT_SHARED /
# TRACY_IMPORTS. Every other module depends on ge_base, so the check runs first.
# ge3p::unordered_dense: public, header-only, for the opt-in HashMap.h (F3.3, D6, D19).
set(base_libs ge::build_config ge3p::fmt ge3p::tracy ge3p::unordered_dense)
set(base_private_libs ge3p::rapidhash)   # F3.5: only src/hash/Hash.cpp includes it
if(GE_SHARED_LIBS)
    set(base_libs ge::build_config $<COMPILE_ONLY:fmt> $<COMPILE_ONLY:TracyClient> ge3p::unordered_dense)
    # Not in Shipping (F1.5, 2.1: no Tracy symbols there). Linked whole, even
    # Tracy's thread-naming file, which is built without TRACY_ENABLE too, would
    # land in the library; the static build links only what is referenced.
    list(APPEND base_private_libs $<LINK_LIBRARY:WHOLE_ARCHIVE,fmt>
        $<$<NOT:$<CONFIG:Shipping>>:$<LINK_LIBRARY:WHOLE_ARCHIVE,TracyClient>>)
endif()
if(GE_ALLOCATOR STREQUAL "mimalloc")
    list(APPEND base_private_libs ge3p::mimalloc)
endif()
ge_add_module(base
    LAYER core
    LIBS ${base_libs}
    PRIVATE_LIBS ${base_private_libs}
    BASELINE_SOURCES baseline/cpu_check.cpp
    NO_LTO_SOURCES nolto/FiberContext.cpp nolto/FiberContextCalls.cpp)

# F1.6, R15: the per-fiber context accessors. CMake picks one of three versions
# of ge/base/detail/FiberContextAccess.h, so C++ needs no ABI macro:
#   sysv   inline asm, initial-exec TLS: static Clang/GCC builds on Linux
#   win64  inline asm, _tls_index + SECREL32: static clang-cl builds
#   call   ge_fiber_context_get/_set: MSVC (no x64 inline asm), shared builds
#          (a DLL cannot export a thread_local; each DLL has its own TLS index)
if(GE_SHARED_LIBS OR GE_COMPILER_MSVC)
    set(GE_FIBER_CONTEXT_ACCESS call)
elseif(WIN32)
    set(GE_FIBER_CONTEXT_ACCESS win64)
else()
    set(GE_FIBER_CONTEXT_ACCESS sysv)
endif()
set(GE_FIBER_CONTEXT_ACCESS ${GE_FIBER_CONTEXT_ACCESS} CACHE INTERNAL "per-fiber context accessor (F1.6)")
target_include_directories(ge_base PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/abi/${GE_FIBER_CONTEXT_ACCESS}/include")
# The object parts compile ge_base's sources but do not link it.
target_include_directories(ge_base_nolto PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/abi/${GE_FIBER_CONTEXT_ACCESS}/include")
# The heap backend (src/memory/Heap.cpp): mimalloc, or the system allocator.
if(GE_ALLOCATOR STREQUAL "mimalloc")
    target_compile_definitions(ge_base PRIVATE GE_ALLOCATOR_MIMALLOC=1)
endif()
if(GE_SHARED_LIBS)
    target_compile_definitions(ge_base
        PRIVATE FMT_LIB_EXPORT TRACY_EXPORTS
        INTERFACE FMT_SHARED TRACY_IMPORTS)
endif()

# The global operator new/delete replacement (F0.3; D13, D20, R16): an OBJECT
# library that cmake/GEModule.cmake links into every executable and, in the
# shared build, every module. It forwards to src/memory/GlobalHeap.cpp. Its
# functions keep default visibility on Linux (one definition per process, which
# libstdc++.so must use too). Not built in sanitizer builds.
if(GE_REPLACE_NEW_DELETE)
    add_library(ge_new_delete OBJECT new_delete/new_delete.cpp)
    target_link_libraries(ge_new_delete PRIVATE ge::build_settings)
    set_target_properties(ge_new_delete PROPERTIES
        CXX_VISIBILITY_PRESET default
        VISIBILITY_INLINES_HIDDEN OFF
        UNITY_BUILD OFF
        FOLDER "engine/core")
endif()

# Windows shared build: executables turn FTZ/DAZ on again for the main thread,
# which the loader resets after ge_base.dll's CPU check ran (exe_init/float_mode.cpp).
if(GE_SHARED_LIBS AND WIN32)
    add_library(ge_exe_init OBJECT exe_init/float_mode.cpp)
    target_link_libraries(ge_exe_init PRIVATE ge::build_settings)
    set_target_properties(ge_exe_init PROPERTIES UNITY_BUILD OFF FOLDER "engine/core")
endif()

if(GE_SHARED_LIBS)
    # Inside a DLL the check runs under the loader lock: no LoadLibraryA (R18).
    target_compile_definitions(ge_base_baseline PRIVATE GE_CPU_CHECK_IN_DLL=1)
endif()

# A static-library member nothing references is never linked, and the check
# would silently not run. Every binary that links ge_base keeps it.
if(MSVC)
    target_link_options(ge_base INTERFACE /INCLUDE:ge_cpu_check_passed)
else()
    target_link_options(ge_base INTERFACE -Wl,--undefined=ge_cpu_check_passed)
endif()
