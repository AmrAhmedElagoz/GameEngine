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
# libraries (SDL3, mimalloc, Tracy, {fmt}, cpptrace with libdwarf and zstd) are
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

# --- Boost.Context fcontext assembly (D11): Linux x86-64 only --------------------
# The Linux fallback fiber backend (GE_FIBER_BACKEND=fcontext, owned by os) and a
# test-only fiber for the F1.6 thread-migration test. No Boost dependency: only
# the three System V assembly files are vendored.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    add_library(ge3p_fcontext STATIC
        boost_context/asm/jump_x86_64_sysv_elf_gas.S
        boost_context/asm/make_x86_64_sysv_elf_gas.S
        boost_context/asm/ontop_x86_64_sysv_elf_gas.S)
    add_library(ge3p::fcontext ALIAS ge3p_fcontext)
    set_target_properties(ge3p_fcontext PROPERTIES LINKER_LANGUAGE C FOLDER "third_party")
endif()
