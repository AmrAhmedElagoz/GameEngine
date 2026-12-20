# Engine module and program helpers.
#
# Every module lives in its own folder with this layout:
#   <module>/CMakeLists.txt     ge_add_module(<name> LAYER <layer> DEPS ...)
#   <module>/include/ge/<name>/ public headers   (#include "ge/<name>/...")
#   <module>/src/               private sources and headers
#   <module>/README.md          scope
#
# Layer rule (blueprint principle 1): a module may only depend on modules in its
# own layer or a lower one. The one exception is the core layer, which the
# blueprint marks "used by every layer": any module may use it, so platform code
# can use containers, logging and asserts. Core modules that need OS services
# (e.g. jobs -> threads/fibers) may depend on platform; `base` must stay OS-free.

set(GE_LAYERS platform core resources systems gameplay tools)

# ge_split_debug(<target>)
#
# D21: on Linux, Profile and Shipping binaries keep their DWARF in a separate
# <binary>.debug file, linked back with a .gnu_debuglink section; the binary
# keeps its symbol table (for profilers) and its build ID (D12). Debug and
# Development already split at compile time (-gsplit-dwarf). Windows writes
# PDBs, so this is a no-op there.
function(ge_split_debug target)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_OBJCOPY)
        return()
    endif()
    set(bin "$<TARGET_FILE:${target}>")
    set(split "$<CONFIG:Profile,Shipping>")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "$<IF:${split},${CMAKE_OBJCOPY};--only-keep-debug;${bin};${bin}.debug,${CMAKE_COMMAND};-E;true>"
        COMMAND "$<IF:${split},${CMAKE_OBJCOPY};--strip-debug;--add-gnu-debuglink=${bin}.debug;${bin},${CMAKE_COMMAND};-E;true>"
        COMMAND_EXPAND_LISTS
        VERBATIM)
endfunction()

function(_ge_layer_rank layer out_var)
    list(FIND GE_LAYERS "${layer}" rank)
    if(rank EQUAL -1)
        message(FATAL_ERROR "Unknown layer '${layer}'. Valid layers: ${GE_LAYERS}")
    endif()
    set(${out_var} ${rank} PARENT_SCOPE)
endfunction()

function(_ge_check_deps name rank)
    foreach(dep IN LISTS ARGN)
        get_property(dep_layer GLOBAL PROPERTY GE_MODULE_LAYER_${dep})
        if(NOT dep_layer)
            message(FATAL_ERROR
                "'${name}' depends on '${dep}', which is not defined yet. "
                "Modules are added bottom-up; check the dependency name and layer.")
        endif()
        _ge_layer_rank(${dep_layer} dep_rank)
        if(dep_rank GREATER rank AND NOT dep_layer STREQUAL "core")
            list(GET GE_LAYERS ${rank} own_layer)
            message(FATAL_ERROR
                "Layer violation: '${name}' (${own_layer}) depends on '${dep}' (${dep_layer}). "
                "A layer may only call the layers beneath it.")
        endif()
    endforeach()
endfunction()

# _ge_add_object_part(<module_target> <suffix> <sources> <layer> <libs> <property> <value>...)
# An object library <module_target>_<suffix> with its own target properties, whose
# objects become part of the module. Used for BASELINE_SOURCES and EXCEPTION_SOURCES.
function(_ge_add_object_part target suffix sources layer libs)
    set(part ${target}_${suffix})
    add_library(${part} OBJECT ${sources})
    set_target_properties(${part} PROPERTIES ${ARGN} UNITY_BUILD OFF FOLDER "engine/${layer}")
    target_link_libraries(${part} PRIVATE ${libs} ge::build_settings)
    target_include_directories(${part} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_sources(${target} PRIVATE $<TARGET_OBJECTS:${part}>)
endfunction()

# ge_add_module(<name> LAYER <layer> [DEPS <modules>...] [PRIVATE_DEPS <modules>...]
#               [LIBS <targets>...] [PRIVATE_LIBS <targets>...]
#               [BASELINE_SOURCES <files>...] [EXCEPTION_SOURCES <files>...])
#
# Creates target ge_<name> with alias ge::<name>. DEPS name other engine modules;
# LIBS name third-party targets. A module with no sources yet becomes an
# INTERFACE target, so the dependency graph exists before the code does.
# BASELINE_SOURCES are compiled for baseline x86-64 and without LTO, in an object
# library ge_<name>_baseline whose objects become part of the module (D10: code
# that must run on any x86-64 CPU, such as the CPU check). Keep them outside src/,
# which is globbed for the normal sources.
# EXCEPTION_SOURCES are compiled with exceptions on (target property GE_EXCEPTIONS)
# in an object library ge_<name>_exceptions: the D4 noexcept wrappers around
# third-party code that throws, such as cpptrace. Also keep them outside src/.
function(ge_add_module name)
    cmake_parse_arguments(ARG "" "LAYER" "DEPS;PRIVATE_DEPS;LIBS;PRIVATE_LIBS;BASELINE_SOURCES;EXCEPTION_SOURCES" ${ARGN})
    if(NOT ARG_LAYER)
        message(FATAL_ERROR "ge_add_module(${name}): LAYER is required")
    endif()

    _ge_layer_rank(${ARG_LAYER} rank)
    _ge_check_deps(${name} ${rank} ${ARG_DEPS} ${ARG_PRIVATE_DEPS})
    set_property(GLOBAL PROPERTY GE_MODULE_LAYER_${name} ${ARG_LAYER})
    set_property(GLOBAL APPEND PROPERTY GE_MODULES ${name})

    list(TRANSFORM ARG_DEPS         PREPEND "ge::" OUTPUT_VARIABLE pub_deps)
    list(TRANSFORM ARG_PRIVATE_DEPS PREPEND "ge::" OUTPUT_VARIABLE priv_deps)

    set(target ge_${name})
    file(GLOB_RECURSE sources CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c")

    if(sources OR ARG_BASELINE_SOURCES OR ARG_EXCEPTION_SOURCES)
        file(GLOB_RECURSE headers CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp")
        add_library(${target} ${sources} ${headers})
        target_include_directories(${target}
            PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include"
            PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(${target}
            PUBLIC  ${pub_deps} ${ARG_LIBS}
            PRIVATE ${priv_deps} ${ARG_PRIVATE_LIBS} ge::build_settings)
        target_compile_features(${target} PUBLIC cxx_std_${GE_CXX_STANDARD})

        # Sources that need other compile rules than the module: each group is an
        # object library whose objects become part of the module.
        if(ARG_BASELINE_SOURCES)
            _ge_add_object_part(${target} baseline "${ARG_BASELINE_SOURCES}" "${ARG_LAYER}"
                "${pub_deps};${ARG_LIBS};${priv_deps};${ARG_PRIVATE_LIBS}"
                GE_CPU_BASELINE_CODE ON                 # baseline -march / no /arch:AVX2
                INTERPROCEDURAL_OPTIMIZATION OFF        # no LTO: nothing v3 can be
                INTERPROCEDURAL_OPTIMIZATION_PROFILE OFF  # inlined into it at link time
                INTERPROCEDURAL_OPTIMIZATION_SHIPPING OFF)
        endif()
        if(ARG_EXCEPTION_SOURCES)
            _ge_add_object_part(${target} exceptions "${ARG_EXCEPTION_SOURCES}" "${ARG_LAYER}"
                "${pub_deps};${ARG_LIBS};${priv_deps};${ARG_PRIVATE_LIBS}"
                GE_EXCEPTIONS ON)                       # D4: exceptions on, RTTI still off
        endif()

        # Blueprint rule: no OS #ifdefs outside the platform layer. Only platform
        # modules get the GE_PLATFORM_* macros.
        if(ARG_LAYER STREQUAL "platform")
            target_compile_definitions(${target} PRIVATE
                $<$<PLATFORM_ID:Windows>:GE_PLATFORM_WINDOWS=1>
                $<$<PLATFORM_ID:Linux>:GE_PLATFORM_LINUX=1>)
        endif()
        set_target_properties(${target} PROPERTIES
            FOLDER "engine/${ARG_LAYER}"
            UNITY_BUILD ${GE_UNITY_BUILD})          # D25
        get_target_property(type ${target} TYPE)
        if(type STREQUAL "SHARED_LIBRARY")
            ge_split_debug(${target})
        endif()
    else()
        add_library(${target} INTERFACE)
        target_include_directories(${target} INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(${target} INTERFACE ${pub_deps} ${priv_deps} ${ARG_LIBS} ${ARG_PRIVATE_LIBS})
    endif()

    add_library(ge::${name} ALIAS ${target})
endfunction()

# ge_add_program(<name> [DEPS <modules>...] [LIBS <targets>...])
#
# Creates an executable from src/ once sources exist; until then it is skipped.
function(ge_add_program name)
    cmake_parse_arguments(ARG "" "" "DEPS;LIBS" ${ARGN})
    file(GLOB_RECURSE sources CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c")
    if(NOT sources)
        message(STATUS "GE: program '${name}' has no sources yet, skipped")
        return()
    endif()
    list(TRANSFORM ARG_DEPS PREPEND "ge::" OUTPUT_VARIABLE deps)
    add_executable(${name} ${sources})
    target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(${name} PRIVATE ${deps} ${ARG_LIBS} ge::build_settings)
    ge_split_debug(${name})
endfunction()
