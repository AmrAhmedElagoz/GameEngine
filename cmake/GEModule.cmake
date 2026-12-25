# Engine module and program helpers.
#
# Every module lives in its own folder with this layout:
#   <module>/CMakeLists.txt     ge_add_module(<name> LAYER <layer> DEPS ...)
#   <module>/include/ge/<name>/ public headers   (#include "ge/<name>/...")
#   <module>/src/               private sources and headers
#   <module>/src/windows|linux/ the same, compiled on that OS only
#   <module>/README.md          scope
#
# Layer rule (blueprint principle 1): a module may only depend on modules in its
# own layer or a lower one. The one exception is the core layer, which the
# blueprint marks "used by every layer": any module may use it, so platform code
# can use containers, logging and asserts. Core modules that need OS services
# (e.g. jobs -> threads/fibers) may depend on platform; `base` must stay OS-free.

set(GE_LAYERS platform core resources systems gameplay tools)

include(GenerateExportHeader)

# Export macros and the shared build (D13, F0.3).
#   Every compiled module gets a generated header ge/<name>/api.h with
#   GE_<NAME>_API (and GE_<NAME>_NO_EXPORT, GE_<NAME>_DEPRECATED). Mark each
#   function and class a module exports with it:
#       #include "ge/base/api.h"
#       GE_BASE_API void* heap_new(std::size_t size) noexcept;
#   In the static build GE_<NAME>_STATIC is defined and the macros are empty. In
#   the shared build (GE_SHARED_LIBS) they mean dllexport/dllimport on Windows
#   and default visibility on Linux, where everything else is hidden, so a
#   missing export fails to link on both OSes.
#   INTERFACE modules (no sources yet) have no api.h: they export nothing.

# _ge_link_runtime(<executable>)
# What every executable needs from base, as OBJECT libraries (engine/core/base):
#   ge_new_delete  the global operator new/delete replacement (D20, R16); not in
#                  sanitizer builds. An OBJECT library because a definition in a
#                  static library would win over the standard library's only by
#                  link order.
#   ge_exe_init    Windows shared build only: FTZ/DAZ again for the main thread,
#                  which the loader resets after ge_base.dll's CPU check (D10).
function(_ge_link_runtime target)
    if(GE_REPLACE_NEW_DELETE)
        target_link_libraries(${target} PRIVATE ge_new_delete ge::base)
    endif()
    if(TARGET ge_exe_init)
        target_link_libraries(${target} PRIVATE ge_exe_init ge::base)
    endif()
endfunction()

# ge_precompiled_headers(<target> <header>...)
#
# F0.10 (D25): precompiles the headers for the target's C++ files when
# GE_PRECOMPILED_HEADERS is on (local builds; cmake/GEOptions.cmake). Only heavy
# third-party or standard headers belong here, never engine headers: a precompiled
# header is included first in every file, so it hides a missing include that CI,
# which builds without them, then reports. Used by ge_add_test(); engine modules
# have none (measured: <fmt/base.h> saved nothing a rebuild could see).
# (-fpch-validate-input-files-content, for every precompiled header: GEOptions.cmake.)
function(ge_precompiled_headers target)
    if(GE_PRECOMPILED_HEADERS)
        foreach(header IN LISTS ARGN)
            target_precompile_headers(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${header}>")
        endforeach()
    endif()
endfunction()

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
#               [BASELINE_SOURCES <files>...] [EXCEPTION_SOURCES <files>...]
#               [NO_LTO_SOURCES <files>...])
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
# NO_LTO_SOURCES are compiled without LTO, in ge_<name>_nolto: functions that must
# stay opaque to their callers even in ThinLTO builds, such as the out-of-line
# per-fiber accessor (F1.6, R15). Also keep them outside src/.
function(ge_add_module name)
    cmake_parse_arguments(ARG "" "LAYER" "DEPS;PRIVATE_DEPS;LIBS;PRIVATE_LIBS;BASELINE_SOURCES;EXCEPTION_SOURCES;NO_LTO_SOURCES" ${ARGN})
    if(NOT ARG_LAYER)
        message(FATAL_ERROR "ge_add_module(${name}): LAYER is required")
    endif()

    _ge_layer_rank(${ARG_LAYER} rank)
    _ge_check_deps(${name} ${rank} ${ARG_DEPS} ${ARG_PRIVATE_DEPS})
    set_property(GLOBAL PROPERTY GE_MODULE_LAYER_${name} ${ARG_LAYER})
    set_property(GLOBAL APPEND PROPERTY GE_MODULES ${name})
    set_property(GLOBAL PROPERTY GE_MODULE_DIR_${name} "${CMAKE_CURRENT_SOURCE_DIR}")

    list(TRANSFORM ARG_DEPS         PREPEND "ge::" OUTPUT_VARIABLE pub_deps)
    list(TRANSFORM ARG_PRIVATE_DEPS PREPEND "ge::" OUTPUT_VARIABLE priv_deps)

    set(target ge_${name})
    file(GLOB_RECURSE sources CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c")
    # src/windows/ and src/linux/ are compiled on their own OS only (F5).
    foreach(os IN ITEMS windows linux)
        string(TOLOWER "${CMAKE_SYSTEM_NAME}" target_os)
        if(NOT os STREQUAL target_os)
            file(GLOB_RECURSE other_os_sources CONFIGURE_DEPENDS
                "${CMAKE_CURRENT_SOURCE_DIR}/src/${os}/*.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/${os}/*.c")
            list(REMOVE_ITEM sources ${other_os_sources})
        endif()
    endforeach()

    if(sources OR ARG_BASELINE_SOURCES OR ARG_EXCEPTION_SOURCES OR ARG_NO_LTO_SOURCES)
        file(GLOB_RECURSE headers CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp")
        if(GE_SHARED_LIBS)
            set(type SHARED)
            set(own_api_define ${target}_EXPORTS)   # CMake's DEFINE_SYMBOL default
        else()
            set(type STATIC)
            string(TOUPPER "GE_${name}_STATIC" own_api_define)
        endif()
        add_library(${target} ${type} ${sources} ${headers})

        # D13: ge/<name>/api.h, generated into the build tree.
        string(TOUPPER "GE_${name}" macro_base)
        set(api_dir "${CMAKE_CURRENT_BINARY_DIR}/generated/include")
        generate_export_header(${target}
            BASE_NAME ${macro_base}
            EXPORT_MACRO_NAME ${macro_base}_API
            NO_EXPORT_MACRO_NAME ${macro_base}_NO_EXPORT
            DEPRECATED_MACRO_NAME ${macro_base}_DEPRECATED
            STATIC_DEFINE ${macro_base}_STATIC
            EXPORT_FILE_NAME "${api_dir}/ge/${name}/api.h")
        if(NOT GE_SHARED_LIBS)
            target_compile_definitions(${target} PUBLIC ${own_api_define})
        endif()

        target_include_directories(${target}
            PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include" "${api_dir}"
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
        if(ARG_NO_LTO_SOURCES)
            _ge_add_object_part(${target} nolto "${ARG_NO_LTO_SOURCES}" "${ARG_LAYER}"
                "${pub_deps};${ARG_LIBS};${priv_deps};${ARG_PRIVATE_LIBS}"
                INTERPROCEDURAL_OPTIMIZATION OFF        # native code: callers never
                INTERPROCEDURAL_OPTIMIZATION_PROFILE OFF  # see inside these functions
                INTERPROCEDURAL_OPTIMIZATION_SHIPPING OFF)
        endif()
        # The parts are compiled as part of the module: they export with its macro.
        foreach(part IN ITEMS ${target}_baseline ${target}_exceptions ${target}_nolto)
            if(TARGET ${part})
                target_include_directories(${part} PRIVATE "${api_dir}")
                target_compile_definitions(${part} PRIVATE ${own_api_define})
            endif()
        endforeach()

        # D13, R16: in the shared build every module carries its own copy of the
        # operator new/delete replacement; all copies forward to ge_base's heap.
        if(GE_SHARED_LIBS AND GE_REPLACE_NEW_DELETE)
            target_sources(${target} PRIVATE $<TARGET_OBJECTS:ge_new_delete>)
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
    _ge_link_runtime(${name})
    ge_split_debug(${name})
endfunction()
