# Build configurations from the blueprint:
#   Debug        no optimization, all checks
#   Development  optimized, asserts and debug info kept (day-to-day work)
#   Profile      exactly the Shipping optimization, plus profiler markers and symbols
#   Shipping     fully optimized, no asserts, no profiling
#
# Editor and Server are separate *targets* (apps/editor, apps/server), not configs.

set(GE_CONFIGS Debug Development Profile Shipping)

get_property(GE_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(GE_MULTI_CONFIG)
    set(CMAKE_CONFIGURATION_TYPES "${GE_CONFIGS}" CACHE STRING "Build configurations" FORCE)
else()
    if(NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE Development CACHE STRING "Build configuration" FORCE)
    endif()
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS ${GE_CONFIGS})
endif()

# Flags per configuration (decision D21). Debug keeps CMake's defaults.
# Profile uses exactly the Shipping flags, so profiles and benchmarks measure
# the code players run. Every configuration has debug info, kept in separate
# files: PDBs on Windows; on Linux .dwo files in Debug and Development and
# .debug files split off after linking in Profile and Shipping (ge_split_debug).
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # clang-cl: /O2 is Clang's -O2, but Linux Profile and Shipping use -O3, and
    # D2 wants one optimizer with one meaning on both OSes (F0.2 decision).
    set(ge_flags_development "/O2 /Ob2")
    set(ge_flags_shipping    "/O2 /Ob2 /clang:-O3 /DNDEBUG")
elseif(MSVC)
    set(ge_flags_development "/O2 /Ob2")
    set(ge_flags_shipping    "/O2 /Ob2 /DNDEBUG")
else()
    set(ge_flags_development "-O2 -g")
    set(ge_flags_shipping    "-O3 -DNDEBUG -g")
endif()
set(ge_flags_profile "${ge_flags_shipping}")
foreach(lang C CXX)
    set(CMAKE_${lang}_FLAGS_DEVELOPMENT "${ge_flags_development}" CACHE STRING "" FORCE)
    set(CMAKE_${lang}_FLAGS_PROFILE     "${ge_flags_profile}"     CACHE STRING "" FORCE)
    set(CMAKE_${lang}_FLAGS_SHIPPING    "${ge_flags_shipping}"    CACHE STRING "" FORCE)
endforeach()

if(MSVC)
    # Policy CMP0141: MSVC-style debug info comes from this variable, not from
    # the flags, and CMake's default covers only Debug and RelWithDebInfo.
    # Embedded (/Z7): each object file carries its own debug info, and the linker
    # writes the same PDB from it. With /Zi, MSVC writes one PDB shared by many
    # objects, which sccache cannot cache (D25). For clang-cl the two are the same.
    set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "Embedded")
    # /DEBUG turns /OPT:REF and /OPT:ICF off unless they are given, so Profile
    # and Shipping pass them. The PDB is a separate file; the binary keeps only
    # its signature, which matches crash reports to symbols (D12).
    set(ge_link_development "/DEBUG /INCREMENTAL")
    set(ge_link_shipping    "/DEBUG /INCREMENTAL:NO /OPT:REF /OPT:ICF")
    set(ge_link_profile     "${ge_link_shipping}")
else()
    set(ge_link_development "")
    set(ge_link_profile     "")
    set(ge_link_shipping    "")
endif()
foreach(kind EXE SHARED MODULE)
    set(CMAKE_${kind}_LINKER_FLAGS_DEVELOPMENT "${ge_link_development}" CACHE STRING "" FORCE)
    set(CMAKE_${kind}_LINKER_FLAGS_PROFILE     "${ge_link_profile}"     CACHE STRING "" FORCE)
    set(CMAKE_${kind}_LINKER_FLAGS_SHIPPING    "${ge_link_shipping}"    CACHE STRING "" FORCE)
endforeach()
foreach(config DEVELOPMENT PROFILE SHIPPING)
    set(CMAKE_STATIC_LINKER_FLAGS_${config} "" CACHE STRING "" FORCE)
endforeach()

# Only Debug links the debug C runtime on MSVC.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
