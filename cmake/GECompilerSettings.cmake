# Compile settings, in three groups (phase 1 review fixes R12, R13; F0.2):
#
#  1. Codegen flags, set at directory scope below, so every target added after
#     this file is included gets them: engine modules, programs, tests and the
#     vendored dependencies (D1: dependencies get the engine's codegen, and TSan
#     reports false races on uninstrumented code). third_party/ must therefore be
#     added after this file is included.
#  2. Engine-only policy on ge_build_settings (no exceptions, no RTTI, warnings),
#     linked privately by every engine module, program and test. Dependencies
#     keep their own warnings and their exceptions.
#  3. Configuration macros on ge_build_config, linked PUBLIC by ge_base. GE_ASSERT
#     and GE_LOG expand in public headers, so every target that includes them must
#     see the same macros, or inline code differs between targets (ODR violation).

include(CheckIPOSupported)

set(CMAKE_CXX_EXTENSIONS OFF)
# D2: one language standard for everything, dependencies included. Without it a
# dependency compiles with the compiler's default (C++14 on clang-cl, C++17 on
# Clang), so a compiled library such as {fmt} and the engine code that includes
# its headers would see different standards.
set(CMAKE_CXX_STANDARD ${GE_CXX_STANDARD})
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# D25: no C++20 modules. Without this, CMake scans every C++20 source for module
# dependencies (an extra build step per file, and Ninja 1.11+ required).
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)   # modules may become shared libs (hot reload)

# Which compiler driver: clang-cl takes MSVC-style flags but is Clang (D2).
set(GE_COMPILER_CLANG_CL OFF)
set(GE_COMPILER_MSVC OFF)
set(GE_COMPILER_GNU_LIKE OFF)             # clang or gcc driver
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(GE_COMPILER_CLANG_CL ON)
elseif(MSVC)
    set(GE_COMPILER_MSVC ON)
else()
    set(GE_COMPILER_GNU_LIKE ON)
endif()
set(GE_LINUX OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(GE_LINUX ON)
endif()

# MSVC's default CMAKE_CXX_FLAGS carry /EHsc and /GR for every target. Engine
# code turns both off (D4, group 2); dependencies get them back at directory
# scope in third_party/CMakeLists.txt. Removing them here avoids "overriding
# /EHs with /EHs-" warnings on every engine file.
if(MSVC)
    string(REGEX REPLACE "/EH[a-z]*" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    string(REGEX REPLACE "/GR( |$)" "\\1" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()

# --- 1. Codegen flags (directory scope) -------------------------------------

set(ge_c_cxx "$<COMPILE_LANGUAGE:C,CXX>")

# D10: CPU baseline and floating point. No fast-math; FMA only through explicit
# intrinsics, never by contraction. Targets with the GE_CPU_BASELINE_CODE
# property (the D10 CPU check, ge_add_module's BASELINE_SOURCES) are compiled for
# baseline x86-64 instead: they must run on any x86-64 CPU. A target property,
# not a later flag on the same command line, so it works on every compiler (MSVC
# cannot lower /arch for one file without a D9025 warning).
# -fno-math-errno (Clang, GCC, clang-cl): math functions never set errno, so sqrt
# is one instruction with no errno branch, and loops that call it vectorize. It
# changes no result (D26); nothing reads errno after a math call. The MSVC
# compatibility build has no such switch.
set(ge_v3_code "$<AND:${ge_c_cxx},$<NOT:$<BOOL:$<TARGET_PROPERTY:GE_CPU_BASELINE_CODE>>>>")
set(ge_baseline_code "$<AND:${ge_c_cxx},$<BOOL:$<TARGET_PROPERTY:GE_CPU_BASELINE_CODE>>>")
if(GE_COMPILER_GNU_LIKE)
    add_compile_options(
        "$<${ge_v3_code}:-march=x86-64-${GE_CPU_BASELINE}>"
        "$<${ge_baseline_code}:-march=x86-64>"
        "$<${ge_c_cxx}:-ffp-contract=off;-fno-math-errno>")
elseif(GE_COMPILER_CLANG_CL)
    add_compile_options(
        "$<${ge_v3_code}:/clang:-march=x86-64-${GE_CPU_BASELINE}>"
        "$<${ge_baseline_code}:/clang:-march=x86-64>"
        "$<${ge_c_cxx}:/clang:-ffp-contract=off;/clang:-fno-math-errno>")
else()  # MSVC compatibility build; its default /arch is the SSE2 baseline
    if(GE_CPU_BASELINE STREQUAL "v3")
        add_compile_options("$<${ge_v3_code}:/arch:AVX2>")
    endif()
    add_compile_options("$<${ge_c_cxx}:/fp:precise>")
endif()

# R11: frame pointers in every configuration, Shipping included, so Profile has
# Shipping's codegen and sampling profilers can walk stacks by frame pointer. Crash
# and assert traces don't use them (DWARF tables on Linux, .pdata on Windows).
# Leaf functions keep theirs too: in a leaf without one, a sample loses the leaf's
# caller. Measured in Shipping (cmake/KT.md, 2026-12-24): 0.18 % more code, no
# speed difference. Clang 22 already keeps leaf frame pointers with
# -fno-omit-frame-pointer; the second flag says so. GCC builds no frame in a leaf
# that needs no stack either way. Windows x64 unwinds from .pdata, no flag.
if(GE_COMPILER_GNU_LIKE)
    add_compile_options("$<${ge_c_cxx}:-fno-omit-frame-pointer;-mno-omit-leaf-frame-pointer>")
endif()

# U10: __FILE__ is relative to the source tree (engine/core/base/...), so no binary
# carries the build machine's folders in its log, assert or profiler strings, and
# messages don't depend on where the tree is (clang-cl writes backslashes). Macros
# only: -ffile-prefix-map would also rewrite the debug info, and local debuggers would
# stop finding the sources. It changes no generated code. MSVC has no documented
# equivalent and keeps full paths. Checked by build.codegen_probe and, on Linux,
# build.binary_policy.
# Exception: outside Shipping, EXCEPTION_SOURCES targets (GE_EXCEPTIONS) keep the full
# path. The stack trace wrapper is one, and it takes the source root from its own
# __FILE__ to shorten the paths it reads from the debug info. Shipping has no
# symbols to look up (R24), so there the flag reaches every target.
set(ge_relative_file "$<AND:${ge_c_cxx},$<NOT:$<AND:$<BOOL:$<TARGET_PROPERTY:GE_EXCEPTIONS>>,$<NOT:$<CONFIG:Shipping>>>>>")
if(GE_COMPILER_GNU_LIKE)
    add_compile_options("$<${ge_relative_file}:-fmacro-prefix-map=${PROJECT_SOURCE_DIR}/=>")
elseif(GE_COMPILER_CLANG_CL)
    add_compile_options("$<${ge_relative_file}:/clang:-fmacro-prefix-map=${PROJECT_SOURCE_DIR}/=>")
endif()

# Sanitizers (F0.5). They reach the dependencies too. Without
# -fno-sanitize-recover UBSan prints its finding and the program still exits with
# 0, so the tests would pass (checked by build.ubsan_stops).
if(GE_SANITIZERS AND NOT MSVC)
    list(JOIN GE_SANITIZERS "," ge_san)
    add_compile_options(
        "$<${ge_c_cxx}:-fsanitize=${ge_san};-fno-sanitize-recover=all;-fno-omit-frame-pointer>")
    add_link_options(-fsanitize=${ge_san})
endif()

# D22: ThinLTO in Profile and Shipping only (ThinLTO on Clang and clang-cl; the
# compatibility compilers use their own LTO there).
check_ipo_supported(RESULT ge_ipo_ok OUTPUT ge_ipo_error LANGUAGES C CXX)
if(ge_ipo_ok)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_PROFILE ON)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_SHIPPING ON)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "GE: ThinLTO is required with Clang (D22) but not supported: ${ge_ipo_error}")
else()
    message(WARNING "GE: LTO not supported by this compiler, Profile and Shipping build without it")
endif()

if(GE_LINUX AND GE_COMPILER_GNU_LIKE)
    # D2: lld with Clang. GCC (a compatibility build) keeps its default linker,
    # because lld cannot read GCC's LTO objects.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        add_link_options(-fuse-ld=lld)
    endif()
    # D12, R6: crash traces are matched to binaries by build ID.
    add_link_options(-Wl,--build-id=sha1)
    # D2: executables of the static build need only glibc. Not in the shared
    # build (one libstdc++ per .so would be wrong) or sanitizer builds.
    if(NOT GE_SHARED_LIBS AND NOT GE_SANITIZERS)
        add_link_options(
            "$<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:-static-libstdc++;-static-libgcc>")
    endif()
    # D21: symbols in separate files. Debug and Development split the DWARF into
    # .dwo files at compile time (fast links); Profile and Shipping are split
    # after linking by ge_split_debug() (cmake/GEModule.cmake).
    add_compile_options("$<$<AND:${ge_c_cxx},$<CONFIG:Debug,Development>>:-gsplit-dwarf>")
endif()

# D13: hidden visibility, so a missing export fails on Linux as it does on
# Windows. Applies to every target type (policy CMP0063).
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

# D13: the shared build (GE_SHARED_LIBS, a development build). Everything is
# position-independent, because static dependencies end up inside a module's
# .so/.dll. Every binary goes to one folder (bin/<config>), so Windows finds the
# DLLs next to the executables without PATH changes. On Linux a shared library
# with an unresolved symbol fails to link, as a DLL does on Windows (not with
# sanitizers, whose runtime lives in the executable).
if(GE_SHARED_LIBS)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    if(GE_LINUX AND NOT GE_SANITIZERS)
        add_link_options("$<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,SHARED_LIBRARY>:-Wl,--no-undefined>")
    endif()
endif()

# --- 2. Engine-only policy -------------------------------------------------

add_library(ge_build_settings INTERFACE)
add_library(ge::build_settings ALIAS ge_build_settings)

target_compile_features(ge_build_settings INTERFACE cxx_std_${GE_CXX_STANDARD})

# D4: exceptions are off in engine code, except in targets with the GE_EXCEPTIONS
# property: the noexcept wrappers around third-party code that throws (cpptrace).
# ge_add_module's EXCEPTION_SOURCES builds such a target (cmake/GEModule.cmake).
set(ge_no_eh "$<NOT:$<BOOL:$<TARGET_PROPERTY:GE_EXCEPTIONS>>>")
# D19: windows.h macros must not break ge::min / ge::max. Engine code only:
# dependencies never see engine headers, and some define these themselves.
if(WIN32)
    target_compile_definitions(ge_build_settings INTERFACE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

if(MSVC)
    target_compile_options(ge_build_settings INTERFACE
        /W4 /permissive- /utf-8 /Zc:__cplusplus
        # D4: no exceptions (except GE_EXCEPTIONS targets), no RTTI.
        "$<$<COMPILE_LANGUAGE:CXX>:$<IF:${ge_no_eh},/EHs-c-,/EHsc>;/GR->")
    # _HAS_STATIC_RTTI=0: MSVC's STL stops using typeid (std::function::target_type,
    # std::any), so it compiles with RTTI really off.
    target_compile_definitions(ge_build_settings INTERFACE
        $<${ge_no_eh}:_HAS_EXCEPTIONS=0> _HAS_STATIC_RTTI=0)
    # D4: a discarded [[nodiscard]] value (a Result, F1.3) is an error, not a
    # warning: an ignored error is a bug. MSVC: C4834; clang-cl: Clang's flags
    # (it reports a [[nodiscard]] class type under -Wunused-value).
    if(GE_COMPILER_CLANG_CL)
        target_compile_options(ge_build_settings INTERFACE /clang:-Werror=unused-result /clang:-Werror=unused-value)
    else()
        target_compile_options(ge_build_settings INTERFACE /we4834)
    endif()
    if(GE_COMPILER_CLANG_CL)
        # clang-cl maps /GR- to -fno-rtti-data: no RTTI tables, but typeid and
        # dynamic_cast still compile, as on MSVC. D4 wants them rejected, as on
        # Linux, so clang-cl gets Clang's real -fno-rtti too.
        target_compile_options(ge_build_settings INTERFACE $<$<COMPILE_LANGUAGE:CXX>:/clang:-fno-rtti>)
    endif()
    if(GE_COMPILER_MSVC)
        # Standard-conforming preprocessor. MSVC only: clang-cl's preprocessor
        # already conforms and warns that the flag is unused.
        target_compile_options(ge_build_settings INTERFACE /Zc:preprocessor)
        # MSVC only warns on a throw with exceptions off (C4530) and on typeid
        # of a polymorphic type with RTTI off (C4541); make both errors, as they
        # are on Clang. (MSVC ignores /MP under Ninja, so it is gone.)
        target_compile_options(ge_build_settings INTERFACE /we4530 /we4541)
        # C4324 "structure was padded due to alignment specifier" reports exactly
        # what alignas(GE_CACHE_LINE) is for (F1.1): data written by different
        # threads kept on separate cache lines. clang-cl has no such warning.
        target_compile_options(ge_build_settings INTERFACE /wd4324)
        # C4127 "conditional expression is constant" (/W4) fires on every assert
        # whose condition the compiler can compute, such as
        # GE_ASSERT(sizeof(T) <= N) in a template. That is correct code, and
        # rewriting it as `if constexpr` is not possible inside GE_ASSERT.
        target_compile_options(ge_build_settings INTERFACE /wd4127)
        # D25: drop unreferenced COMDATs (inline functions and template
        # instantiations whose calls were all inlined) at compile time, as Clang
        # and GCC do, instead of leaving them for the linker: smaller objects and
        # faster links. Off by default on the command line. clang-cl already
        # behaves this way.
        target_compile_options(ge_build_settings INTERFACE /Zc:inline)
    endif()
    if(GE_WARNINGS_AS_ERRORS)
        target_compile_options(ge_build_settings INTERFACE /WX)
    endif()
else()
    target_compile_options(ge_build_settings INTERFACE
        -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion
        # D4: a discarded [[nodiscard]] value (a Result, F1.3) is an error. GCC
        # reports it under -Wunused-result, Clang under -Wunused-value for a
        # [[nodiscard]] class type; the latter also catches `a == b;` typos.
        -Werror=unused-result -Werror=unused-value
        # D4: no exceptions (except GE_EXCEPTIONS targets), no RTTI.
        "$<$<AND:$<COMPILE_LANGUAGE:CXX>,${ge_no_eh}>:-fno-exceptions>"
        $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
    if(GE_WARNINGS_AS_ERRORS)
        target_compile_options(ge_build_settings INTERFACE -Werror)
    endif()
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
    $<$<NOT:$<CONFIG:Shipping>>:GE_ENABLE_PROFILING=1>
    # D10: the baseline the CPU check verifies.
    $<$<STREQUAL:${GE_CPU_BASELINE},v3>:GE_CPU_BASELINE_V3=1>
    $<$<STREQUAL:${GE_CPU_BASELINE},v2>:GE_CPU_BASELINE_V2=1>
    # D20, R16: the global operator new/delete go to the engine heap
    # (ge_new_delete); not in sanitizer builds.
    $<$<BOOL:${GE_REPLACE_NEW_DELETE}>:GE_REPLACE_NEW_DELETE=1>)
