# Compile settings, in three groups (phase 1 review fixes R12, R13):
#
#  1. Codegen flags, set at directory scope below, so every target added after
#     this file is included gets them: engine modules, programs, tests and the
#     vendored dependencies (D1: dependencies get the engine's codegen, and TSan
#     reports false races on uninstrumented code). third_party/ must therefore be
#     added after this file is included. F0.2 adds the CPU baseline,
#     -ffp-contract=off, frame pointers and ThinLTO
#     (CMAKE_INTERPROCEDURAL_OPTIMIZATION_<CONFIG>) here.
#  2. Engine-only policy on ge_build_settings (warnings; F0.2 adds no exceptions,
#     no RTTI), linked privately by every engine module and program. Dependencies
#     keep their own warnings.
#  3. Configuration macros on ge_build_config, linked PUBLIC by ge_base. GE_ASSERT
#     and GE_LOG expand in public headers, so every target that includes them must
#     see the same macros, or inline code differs between targets (ODR violation).

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)   # modules may become shared libs (hot reload)

# --- 1. Codegen flags (directory scope) -------------------------------------

if(GE_SANITIZERS AND NOT MSVC)
    list(JOIN GE_SANITIZERS "," ge_san)
    add_compile_options(
        "$<$<COMPILE_LANGUAGE:C,CXX>:-fsanitize=${ge_san};-fno-omit-frame-pointer>")
    add_link_options(-fsanitize=${ge_san})
endif()

# --- 2. Engine-only policy -------------------------------------------------

add_library(ge_build_settings INTERFACE)
add_library(ge::build_settings ALIAS ge_build_settings)

target_compile_features(ge_build_settings INTERFACE cxx_std_${GE_CXX_STANDARD})

if(MSVC)
    target_compile_options(ge_build_settings INTERFACE
        /W4 /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor /MP)
else()
    target_compile_options(ge_build_settings INTERFACE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
endif()

# --- 3. Configuration macros (public on ge_base) ---------------------------

add_library(ge_build_config INTERFACE)
add_library(ge::build_config ALIAS ge_build_config)

target_compile_definitions(ge_build_config INTERFACE
    $<$<CONFIG:Debug>:GE_BUILD_DEBUG=1>
    $<$<CONFIG:Development>:GE_BUILD_DEVELOPMENT=1>
    $<$<CONFIG:Profile>:GE_BUILD_PROFILE=1>
    $<$<CONFIG:Shipping>:GE_BUILD_SHIPPING=1>
    # Asserts only in Debug and Development: Profile checks exactly what Shipping
    # checks, so profiles measure what players run (phase 1 decision D21).
    $<$<CONFIG:Debug,Development>:GE_ENABLE_ASSERTS=1>
    # Profiling markers everywhere except Shipping.
    $<$<NOT:$<CONFIG:Shipping>>:GE_ENABLE_PROFILING=1>)
