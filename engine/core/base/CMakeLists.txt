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
set(base_private_libs "")
if(GE_ALLOCATOR STREQUAL "mimalloc")
    set(base_private_libs ge3p::mimalloc)
endif()
ge_add_module(base
    LAYER core
    LIBS ge::build_config ge3p::fmt ge3p::tracy
    PRIVATE_LIBS ${base_private_libs}
    BASELINE_SOURCES baseline/cpu_check.cpp)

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
