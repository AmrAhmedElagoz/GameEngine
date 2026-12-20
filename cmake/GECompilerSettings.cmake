# Shared compile settings, carried by the ge_build_settings interface target that
# every engine module links privately.

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)   # modules may become shared libs (hot reload)

add_library(ge_build_settings INTERFACE)
add_library(ge::build_settings ALIAS ge_build_settings)

target_compile_features(ge_build_settings INTERFACE cxx_std_${GE_CXX_STANDARD})

target_compile_definitions(ge_build_settings INTERFACE
    $<$<CONFIG:Debug>:GE_BUILD_DEBUG=1>
    $<$<CONFIG:Development>:GE_BUILD_DEVELOPMENT=1>
    $<$<CONFIG:Profile>:GE_BUILD_PROFILE=1>
    $<$<CONFIG:Shipping>:GE_BUILD_SHIPPING=1>
    # Asserts only in Debug and Development: Profile checks exactly what Shipping
    # checks, so profiles measure what players run (phase 1 decision D21).
    $<$<CONFIG:Debug,Development>:GE_ENABLE_ASSERTS=1>
    # Profiling markers everywhere except Shipping.
    $<$<NOT:$<CONFIG:Shipping>>:GE_ENABLE_PROFILING=1>)

if(MSVC)
    target_compile_options(ge_build_settings INTERFACE
        /W4 /permissive- /utf-8 /Zc:__cplusplus /Zc:preprocessor /MP)
else()
    target_compile_options(ge_build_settings INTERFACE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
endif()

if(GE_SANITIZERS AND NOT MSVC)
    list(JOIN GE_SANITIZERS "," ge_san)
    target_compile_options(ge_build_settings INTERFACE -fsanitize=${ge_san} -fno-omit-frame-pointer)
    target_link_options(ge_build_settings INTERFACE -fsanitize=${ge_san})
endif()
