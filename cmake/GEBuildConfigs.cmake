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
# Profile uses exactly the Shipping optimization flags plus debug info, so
# profiles and benchmarks measure the code players run. Shipping's debug
# symbols (split files) come with phase 1 task F0.2.
if(MSVC)  # MSVC and clang-cl
    set(ge_flags_development "/O2 /Ob2")
    set(ge_flags_shipping    "/O2 /Ob2 /DNDEBUG")
    set(ge_flags_profile     "${ge_flags_shipping}")
else()
    set(ge_flags_development "-O2 -g")
    set(ge_flags_shipping    "-O3 -DNDEBUG")
    set(ge_flags_profile     "${ge_flags_shipping} -g")
endif()
foreach(lang C CXX)
    set(CMAKE_${lang}_FLAGS_DEVELOPMENT "${ge_flags_development}" CACHE STRING "" FORCE)
    set(CMAKE_${lang}_FLAGS_PROFILE     "${ge_flags_profile}"     CACHE STRING "" FORCE)
    set(CMAKE_${lang}_FLAGS_SHIPPING    "${ge_flags_shipping}"    CACHE STRING "" FORCE)
endforeach()

if(MSVC)
    # Policy CMP0141: MSVC-style debug info comes from this variable, not from
    # the flags, and CMake's default covers only Debug and RelWithDebInfo.
    set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<$<CONFIG:Debug,Development,Profile>:ProgramDatabase>")
    # /DEBUG turns /OPT:REF and /OPT:ICF off unless they are given, so Profile
    # passes them to link like Shipping.
    set(ge_link_development "/DEBUG /INCREMENTAL")
    set(ge_link_profile     "/DEBUG /INCREMENTAL:NO /OPT:REF /OPT:ICF")
    set(ge_link_shipping    "/INCREMENTAL:NO")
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
