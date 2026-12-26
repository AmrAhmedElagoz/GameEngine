# Third-party libraries (decision D1).
#
# Added from the root CMakeLists.txt after cmake/GECompilerSettings.cmake, so the
# codegen flags set at directory scope there (CPU baseline, sanitizers, ThinLTO)
# reach these libraries too (R12). Engine-only policy (warnings, no exceptions,
# no RTTI) lives on ge::build_settings, which these targets never link.
#
# Targets are named ge3p::<lib>. Includes are SYSTEM, so the libraries' own
# warnings never fail an engine build.
#
# Single-file libraries are committed here and pinned in deps.lock. The larger
# libraries (SDL3, mimalloc, Tracy, {fmt}, cpptrace with libdwarf) are
# fetched by scripts/deps.py into third_party/_src/ and get one wrapper file
# each in third_party/cmake/ (F0.1, step 3).

# MSVC: dependencies keep the compiler's default exceptions and RTTI. The root
# removes /EHsc and /GR from CMAKE_CXX_FLAGS so engine code can turn both off
# without override warnings (cmake/GECompilerSettings.cmake); they come back
# here for everything below this directory.
if(MSVC)
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/EHsc;/GR>")
endif()

# --- doctest (D5): tests only --------------------------------------------------
add_library(ge3p_doctest INTERFACE)
add_library(ge3p::doctest ALIAS ge3p_doctest)
target_include_directories(ge3p_doctest SYSTEM INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/doctest/include")
# Engine code has no exceptions (D4). Gotcha (cmake/KT.md): with this setting a
# failed REQUIRE does not stop the test; code after it still runs.
target_compile_definitions(ge3p_doctest INTERFACE
    DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS)

# --- nanobench (D16): benchmarks only -------------------------------------------
add_library(ge3p_nanobench INTERFACE)
add_library(ge3p::nanobench ALIAS ge3p_nanobench)
target_include_directories(ge3p_nanobench SYSTEM INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/nanobench/include")

# --- ankerl::unordered_dense (D6): header-only, any module ----------------------
add_library(ge3p_unordered_dense INTERFACE)
add_library(ge3p::unordered_dense ALIAS ge3p_unordered_dense)
target_include_directories(ge3p_unordered_dense SYSTEM INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/unordered_dense/include")

# --- rapidhash (D6): header-only, any module -------------------------------------
# Its output is part of cooked data: never update it without a migration plan.
add_library(ge3p_rapidhash INTERFACE)
add_library(ge3p::rapidhash ALIAS ge3p_rapidhash)
target_include_directories(ge3p_rapidhash SYSTEM INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/rapidhash/include")

# --- Boost.Context fcontext assembly (D11), x86-64 -------------------------------
# The fcontext fiber backend (GE_FIBER_BACKEND=fcontext, owned by os), on both OSes.
# Also a test-only fiber for the F1.6 thread-migration test. No Boost dependency:
# only the assembly files are vendored.
#
# BOOST_USE_TSX is Boost's own switch: a jump neither saves nor restores MXCSR and the
# x87 control word. Restoring MXCSR cost up to 48 ns per switch (65 ns on Windows)
# whenever the two sides' sticky exception flags differed, which ordinary math causes
# all the time. Every engine thread has the same control bits (D10), so a fiber runs
# with its thread's; os asserts in Debug and Development that a switch never changes
# them (os/KT.md).
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    if(NOT MSVC)
        add_library(ge3p_fcontext STATIC
            boost_context/asm/jump_x86_64_sysv_elf_gas.S
            boost_context/asm/make_x86_64_sysv_elf_gas.S
            boost_context/asm/ontop_x86_64_sysv_elf_gas.S)
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")   # clang-cl
        add_library(ge3p_fcontext STATIC
            boost_context/asm/jump_x86_64_ms_pe_clang_gas.S
            boost_context/asm/make_x86_64_ms_pe_clang_gas.S)
        # CMake knows no debug-info or runtime-library flags for clang-cl's assembler.
        set_target_properties(ge3p_fcontext PROPERTIES
            MSVC_DEBUG_INFORMATION_FORMAT "" MSVC_RUNTIME_LIBRARY "")
    else()                                           # MSVC: ml64
        add_library(ge3p_fcontext STATIC
            boost_context/asm/jump_x86_64_ms_pe_masm.asm
            boost_context/asm/make_x86_64_ms_pe_masm.asm)
        # The .asm files expect it: empty means "do not export from a DLL".
        target_compile_definitions(ge3p_fcontext PRIVATE BOOST_CONTEXT_EXPORT=)
    endif()
    target_compile_definitions(ge3p_fcontext PRIVATE BOOST_USE_TSX)
    # CET shadow stacks: fcontext's jump does not switch them (its shadow-stack code
    # needs SHADOW_STACK_SYSCALL, which is not defined), so no binary holding it may
    # say it supports them, or a process with shadow stacks on would fault at the
    # first switch (R32). Ubuntu's GCC defaults to -fcf-protection=full, which makes
    # these files mark themselves IBT and SHSTK through <cet.h>. "branch" keeps the
    # IBT mark and drops SHSTK; the linker keeps a feature only if every object has
    # it, so the executable or shared library that holds the switch has no SHSTK.
    if(NOT MSVC)
        target_compile_options(ge3p_fcontext PRIVATE $<$<COMPILE_LANGUAGE:ASM>:-fcf-protection=branch>)
    endif()
    add_library(ge3p::fcontext ALIAS ge3p_fcontext)
    set_target_properties(ge3p_fcontext PROPERTIES LINKER_LANGUAGE C FOLDER "third_party")
endif()

# ==============================================================================
# Fetched dependencies (D1): sources in third_party/_src/, checked against
# deps.lock by GEDeps.cmake, built with add_subdirectory(... SYSTEM) so they get
# the engine's codegen flags but keep their own warnings. Each one is linked into
# exactly one engine module (D1): {fmt}, Tracy, mimalloc -> ge_base;
# SDL3, cpptrace (+ libdwarf) -> ge_os.
# In the shared build (D13) every library stays static inside its owner's
# .so/.dll, so a process holds exactly one copy of each
# (tests/build/check_shared_build.py). {fmt} and Tracy are then compiled with
# their export defines, and ge_base re-exports them (engine/core/base/CMakeLists.txt).
# ==============================================================================
include(cmake/GEDeps.cmake)

# Options are forced into the cache so the libraries' own option() calls cannot
# override them; they are pinned build settings, not user choices.
macro(ge_dep_set name value)
    set(${name} ${value} CACHE INTERNAL "pinned by third_party/CMakeLists.txt")
endmacro()

# --- {fmt} (D3) ----------------------------------------------------------------
ge_dep_source_dir(fmt fmt_dir)
ge_dep_set(FMT_INSTALL OFF)
ge_dep_set(FMT_TEST OFF)
ge_dep_set(FMT_DOC OFF)
ge_dep_set(FMT_FUZZ OFF)
ge_dep_set(FMT_OS OFF)          # no OS-specific APIs: the engine has its own (os)
ge_dep_set(FMT_MODULE OFF)      # D25: no C++20 modules
ge_dep_set(FMT_UNICODE ON)      # D24: UTF-8 everywhere
add_subdirectory("${fmt_dir}" fmt EXCLUDE_FROM_ALL SYSTEM)
# D3: no exceptions (errors go to fmt's assert handler), no locale. Public, so
# every file that includes fmt sees the same configuration.
target_compile_definitions(fmt PUBLIC FMT_EXCEPTIONS=0 FMT_USE_LOCALE=0)
if(GE_SHARED_LIBS)
    target_compile_definitions(fmt PRIVATE FMT_LIB_EXPORT)   # exported by ge_base
endif()
add_library(ge3p::fmt ALIAS fmt)

# --- mimalloc (D20) -------------------------------------------------------------
ge_dep_source_dir(mimalloc mimalloc_dir)
ge_dep_set(MI_OVERRIDE OFF)       # R14: never define malloc/free
ge_dep_set(MI_OVERRIDE_CXX OFF)   # the engine replaces operator new itself (F2.3, R16)
ge_dep_set(MI_WIN_REDIRECT OFF)
ge_dep_set(MI_BUILD_SHARED OFF)
ge_dep_set(MI_BUILD_STATIC ON)
ge_dep_set(MI_BUILD_OBJECT OFF)
ge_dep_set(MI_BUILD_TESTS OFF)
ge_dep_set(MI_NO_OPT_ARCH ON)     # D10: no -march=haswell of its own; it gets the engine's
add_subdirectory("${mimalloc_dir}" mimalloc EXCLUDE_FROM_ALL SYSTEM)
# D10 (the fallback F0.2 names): mimalloc initializes itself before any engine
# code can check the CPU. On Windows from a TLS callback (.CRT$XLB) and a
# .CRT$XIB initializer, both before the CPU check's init_seg(compiler); on Linux
# with constructor(101), the CPU check's own priority, so link order decides
# (GCC's LTO put mimalloc first). Its startup must therefore run on any x86-64
# CPU: mimalloc is compiled for baseline x86-64. With Clang it stays in ThinLTO:
# Clang inlines only into callers with a superset of the callee's CPU features,
# so mi_malloc can still be inlined into the engine's v3 heap functions, never
# the reverse. GCC and MSVC (compatibility builds) keep it out of LTO.
set_target_properties(mimalloc-static PROPERTIES GE_CPU_BASELINE_CODE ON)
if(NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
    set_target_properties(mimalloc-static PROPERTIES
        INTERPROCEDURAL_OPTIMIZATION OFF
        INTERPROCEDURAL_OPTIMIZATION_PROFILE OFF
        INTERPROCEDURAL_OPTIMIZATION_SHIPPING OFF)
endif()
# GCC 12 warns falsely in src/profile/sample-profile.c, in every configuration
# (-Wstringop-overflow: "__atomic_load_8 writing 8 bytes into a region of size 0").
# mi_heap_set_profiler() loads heap->profiler after mi_heap_handle_is_valid(),
# which lets a null heap through only if _mi_heap_invalid() returns true; that
# function always returns false, but it is in another file, so GCC assumes the
# null path. Off for that file only. The file is compiled even with MI_PROFILE=0,
# and the engine doesn't use mimalloc's profiler. Out of GCC's LTO (above), the
# warning cannot come back at a link.
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    set_source_files_properties("${mimalloc_dir}/src/profile/sample-profile.c"
        TARGET_DIRECTORY mimalloc-static PROPERTIES COMPILE_OPTIONS -Wno-stringop-overflow)
endif()
add_library(ge3p::mimalloc ALIAS mimalloc-static)

# --- Tracy (F1.5, R17) -----------------------------------------------------------
# Client only. TRACY_ENABLE is set per configuration below (off in Shipping, D21).
# Tracy mangles its symbol names by these defines, so a file compiled with other
# TRACY_* values fails to link instead of misbehaving.
ge_dep_source_dir(tracy tracy_dir)
ge_dep_set(TRACY_STATIC ON)
ge_dep_set(TRACY_ENABLE OFF)
if(GE_TRACY_CAPTURE_STARTUP)
    ge_dep_set(TRACY_ON_DEMAND OFF)
else()
    ge_dep_set(TRACY_ON_DEMAND ON)          # 2.1: no events buffered without a profiler
endif()
ge_dep_set(TRACY_FIBERS ON)                 # D11
ge_dep_set(TRACY_MANUAL_LIFETIME ON)        # R17: started at its point in the startup
                                            # order; implies TRACY_DELAYED_INIT since 0.15
ge_dep_set(TRACY_NO_CRASH_HANDLER ON)       # the engine's crash handler owns signals (D23)
add_subdirectory("${tracy_dir}" tracy EXCLUDE_FROM_ALL SYSTEM)
target_compile_definitions(TracyClient PUBLIC $<$<NOT:$<CONFIG:Shipping>>:TRACY_ENABLE>)
# GCC: Tracy is built without LTO. With it, GCC 12 warns falsely at the link,
# once SetThreadName is linked (F1.5 names engine threads), that Tracy's
# thread-name list head is written out of bounds; it ignores a -Wno flag on
# Tracy's sources there, and inlined into engine code the warning is on anyway.
# Markers call Tracy's C API, so this costs at most a call per marker (2.1's zone
# budget is measured with it). Clang keeps ThinLTO for Tracy.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set_target_properties(TracyClient PROPERTIES
        INTERPROCEDURAL_OPTIMIZATION_PROFILE OFF INTERPROCEDURAL_OPTIMIZATION_SHIPPING OFF)
endif()
if(GE_SHARED_LIBS)
    target_compile_definitions(TracyClient PRIVATE TRACY_EXPORTS)   # exported by ge_base
endif()
add_library(ge3p::tracy ALIAS TracyClient)

# --- SDL3 (platform layer, F5) ----------------------------------------------------
ge_dep_source_dir(sdl3 sdl3_dir)
ge_dep_set(SDL_SHARED OFF)
ge_dep_set(SDL_STATIC ON)
ge_dep_set(SDL_TEST_LIBRARY OFF)
ge_dep_set(SDL_TESTS OFF)
ge_dep_set(SDL_EXAMPLES OFF)
ge_dep_set(SDL_INSTALL OFF)
# Subsystems: only what the platform layer needs (F0.1): video and events,
# joystick/gamepad, haptic, HIDAPI. Audio is the engine's own mixer (phase 4).
foreach(sub AUDIO GPU RENDER CAMERA POWER SENSOR DIALOG TRAY)
    ge_dep_set(SDL_${sub} OFF)
endforeach()
foreach(sub VIDEO JOYSTICK HAPTIC HIDAPI)
    ge_dep_set(SDL_${sub} ON)
endforeach()
ge_dep_set(SDL_OPENGL OFF)          # phase 2 renders with Vulkan (D3D12 optional)
ge_dep_set(SDL_OPENGLES OFF)
ge_dep_set(SDL_VULKAN ON)           # window surfaces for the phase 2 RHI
ge_dep_set(SDL_OFFSCREEN ON)        # F7.2 scripted input test, G3 smoke test
ge_dep_set(SDL_DUMMYVIDEO ON)
ge_dep_set(SDL_KMSDRM OFF)          # no console-mode displays
ge_dep_set(SDL_LIBURING OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    ge_dep_set(SDL_X11 ON)          # D15: Wayland first, X11 fallback, both required
    ge_dep_set(SDL_WAYLAND ON)
    ge_dep_set(SDL_DEPS_SHARED ON)  # X11/Wayland libraries are loaded at run time, so
                                    # shipped binaries still need only glibc (D2)
endif()
set(sdl3_bin "${CMAKE_CURRENT_BINARY_DIR}/sdl3")
add_subdirectory("${sdl3_dir}" "${sdl3_bin}" EXCLUDE_FROM_ALL SYSTEM)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # SDL silently drops a video backend whose development headers are missing.
    # The gate needs both (G3, D15), so a build without one stops here.
    file(READ "${sdl3_bin}/CMakeFiles/SDL_build_config.h.intermediate" sdl_config)
    foreach(driver X11 WAYLAND)
        if(NOT sdl_config MATCHES "#define SDL_VIDEO_DRIVER_${driver} 1")
            message(FATAL_ERROR "GE: SDL3 was configured without its ${driver} video driver. "
                "Install the development packages listed in third_party/README.md.")
        endif()
    endforeach()
endif()
add_library(ge3p::sdl3 ALIAS SDL3-static)

# --- cpptrace + libdwarf (D12, R20) -----------------------------------------------
# cpptrace calls find_package(libdwarf) when CPPTRACE_USE_EXTERNAL_LIBDWARF is on;
# a redirect config file answers it with the pinned libdwarf target, so nothing is
# fetched at configure time. libdwarf is built without decompression support:
# that would need zlib and zstd, and the engine never compresses debug sections.
# Windows uses DbgHelp and needs neither.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    ge_dep_source_dir(libdwarf libdwarf_dir)
    ge_dep_set(BUILD_NON_SHARED ON)
    ge_dep_set(BUILD_SHARED OFF)
    ge_dep_set(BUILD_DWARFDUMP OFF)
    ge_dep_set(BUILD_DWARFEXAMPLE OFF)
    ge_dep_set(BUILD_DWARFGEN OFF)
    ge_dep_set(DO_TESTING OFF)
    ge_dep_set(ENABLE_DECOMPRESSION OFF)
    ge_dep_set(PIC_ALWAYS ON)
    add_subdirectory("${libdwarf_dir}" libdwarf EXCLUDE_FROM_ALL SYSTEM)
    file(WRITE "${CMAKE_FIND_PACKAGE_REDIRECTS_DIR}/libdwarf-config.cmake"
        "# Generated by third_party/CMakeLists.txt: libdwarf comes from the pinned\n"
        "# sources (target libdwarf::dwarf-static), never from the system.\n"
        "set(libdwarf_FOUND TRUE)\n")
    ge_dep_set(CPPTRACE_USE_EXTERNAL_LIBDWARF ON)
endif()
ge_dep_source_dir(cpptrace cpptrace_dir)
ge_dep_set(CPPTRACE_PROVIDE_EXPORT_SET OFF)  # the pinned libdwarf has no export set
ge_dep_set(CPPTRACE_STD_FORMAT OFF)          # D3: no std::format (GCC 12 has none)
ge_dep_set(CPPTRACE_BUILD_TESTING OFF)
ge_dep_set(CPPTRACE_BUILD_TOOLS OFF)
ge_dep_set(CPPTRACE_DISABLE_CXX_20_MODULES ON)  # D25: no C++20 modules
add_subdirectory("${cpptrace_dir}" cpptrace EXCLUDE_FROM_ALL SYSTEM)
add_library(ge3p::cpptrace ALIAS cpptrace-lib)

# Shipping has no in-process symbolizer: cpptrace's symbol back end is "nothing"
# there, and libdwarf (LGPL-2.1, linked statically) is not linked at all. Shipping
# never needs one: its crash handler records module, offset and build ID, and
# traces are symbolized after a restart (D12, D23). Unwinding and object frames
# (module + offset) still work. Debug, Development and Profile keep symbols.
# cpptrace picks its back end with one configure-time option for all
# configurations, so its definition and link are rewritten here per
# configuration; the check stops configure if a cpptrace update renames them.
# tests/build/check_binary_policy.py (R24) fails if a dwarf_ symbol reaches a
# Shipping binary.
function(ge_cpptrace_no_symbols_in_shipping symbols_define)
    set(not_shipping "$<NOT:$<CONFIG:Shipping>>")
    get_target_property(defs cpptrace-lib COMPILE_DEFINITIONS)
    list(FIND defs "${symbols_define}" index)
    if(index EQUAL -1)
        message(FATAL_ERROR "cpptrace no longer defines ${symbols_define}; "
            "update the Shipping symbol rewrite in third_party/CMakeLists.txt")
    endif()
    list(TRANSFORM defs REPLACE "^${symbols_define}$"
        "$<IF:${not_shipping},${symbols_define},CPPTRACE_GET_SYMBOLS_WITH_NOTHING>")
    set_property(TARGET cpptrace-lib PROPERTY COMPILE_DEFINITIONS "${defs}")
    if(TARGET libdwarf::dwarf-static)
        get_target_property(libs cpptrace-lib LINK_LIBRARIES)
        get_target_property(interface_libs cpptrace-lib INTERFACE_LINK_LIBRARIES)
        list(FIND libs "libdwarf::dwarf-static" index)
        if(index EQUAL -1)
            message(FATAL_ERROR "cpptrace no longer links libdwarf::dwarf-static; "
                "update the Shipping symbol rewrite in third_party/CMakeLists.txt")
        endif()
        list(TRANSFORM libs REPLACE "^libdwarf::dwarf-static$"
            "$<${not_shipping}:libdwarf::dwarf-static>")
        list(TRANSFORM interface_libs REPLACE "^\\$<LINK_ONLY:libdwarf::dwarf-static>$"
            "$<LINK_ONLY:$<${not_shipping}:libdwarf::dwarf-static>>")
        set_property(TARGET cpptrace-lib PROPERTY LINK_LIBRARIES "${libs}")
        set_property(TARGET cpptrace-lib PROPERTY INTERFACE_LINK_LIBRARIES "${interface_libs}")
    endif()
endfunction()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    ge_cpptrace_no_symbols_in_shipping(CPPTRACE_GET_SYMBOLS_WITH_LIBDWARF)
else()
    # DbgHelp stays linked: cpptrace also unwinds with it on Windows.
    ge_cpptrace_no_symbols_in_shipping(CPPTRACE_GET_SYMBOLS_WITH_DBGHELP)
endif()
