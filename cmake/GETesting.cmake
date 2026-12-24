# Test helpers.
#
# ---------------------------------------------------------------------------
# NOTE FOR STREAM C (owner of F0.7, the test harness): this is a MINIMAL version,
# written by stream A on 2026-12-20 so the F0-F2 work can be tested from
# its first commit. It is yours to replace or extend; keep ge_add_test()'s
# signature or update its callers.
# Added by stream A for F1.2 (2026-12-20), first versions, also yours:
#   - the death-test helper GE_EXPECT_DEATH (D5) and the GE_ENSURE recorder
#     ge::test::EnsureRecorder (D4): tests/support/include/ge/test/DeathTest.h
#     and tests/support/DeathTest.cpp (posix_spawn / CreateProcess, the child
#     filtered to the current test case);
#   - tests/support/test_main.cpp: a listener that records the running test
#     case, death-test mode in the child, and on Windows SetErrorMode,
#     _CrtSetReportMode and _set_abort_behavior for every run.
# Still missing from F0.7:
#   - one ctest entry per test case (today: one entry per test binary).
# ge_add_benchmark() (F0.8) is below.
# Details and the log are in cmake/KT.md.
# ---------------------------------------------------------------------------
#
# Layout: tests/unit/<name>/*.cpp becomes the test binary ge_test_<name> and the
# ctest test "unit.<name>". Adding a test file or a folder needs no CMake edit.
# If an engine module ge::<name> exists, the binary links it automatically.

# ge_add_test(<name> DIR <dir> [DEPS <modules>...] [LIBS <targets>...]
#             [EXCEPTION_SOURCES <files>...])
# EXCEPTION_SOURCES (absolute or relative to DIR) are compiled with exceptions on,
# like a module's D4 wrapper files; every other file has them off.
function(ge_add_test name)
    cmake_parse_arguments(ARG "" "DIR" "DEPS;LIBS;EXCEPTION_SOURCES" ${ARGN})
    if(NOT ARG_DIR)
        set(ARG_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    file(GLOB_RECURSE sources CONFIGURE_DEPENDS "${ARG_DIR}/*.cpp")
    set(eh_sources "")
    foreach(file IN LISTS ARG_EXCEPTION_SOURCES)
        cmake_path(ABSOLUTE_PATH file BASE_DIRECTORY "${ARG_DIR}")
        list(APPEND eh_sources "${file}")
        list(REMOVE_ITEM sources "${file}")
    endforeach()
    if(NOT sources AND NOT eh_sources)
        return()
    endif()

    set(target ge_test_${name})
    add_executable(${target} ${sources})

    set(deps ${ARG_DEPS})
    if(TARGET ge::${name})
        list(APPEND deps ${name})
    endif()
    list(REMOVE_DUPLICATES deps)
    list(TRANSFORM deps PREPEND "ge::")

    target_link_libraries(${target} PRIVATE
        ge_test_main ge3p::doctest ge::build_settings ${deps} ${ARG_LIBS})
    if(eh_sources)
        add_library(${target}_exceptions OBJECT ${eh_sources})
        set_target_properties(${target}_exceptions PROPERTIES GE_EXCEPTIONS ON FOLDER "tests/unit")
        target_link_libraries(${target}_exceptions PRIVATE
            ge3p::doctest ge::build_settings ${deps} ${ARG_LIBS})
        target_sources(${target} PRIVATE $<TARGET_OBJECTS:${target}_exceptions>)
    endif()
    set_target_properties(${target} PROPERTIES FOLDER "tests/unit")
    if(GE_COMPILER_MSVC)
        # C4702 "unreachable code": the statement of a GE_EXPECT_DEATH is meant
        # never to return, so the macro's code after it is unreachable by design.
        target_compile_options(${target} PRIVATE /wd4702)
    endif()
    _ge_link_runtime(${target})   # D20, R16: tests run on the engine's operator new
    ge_split_debug(${target})

    add_test(NAME unit.${name} COMMAND ${target})
    set_tests_properties(unit.${name} PROPERTIES LABELS "unit")
endfunction()

# ge_add_benchmark(<module> <name> SOURCES <files>... [LIBS <targets>...] [NIGHTLY])
#
# F0.8 (D16, D17): tests/performance/<module>/<name>_benchmark.cpp becomes the program
# ge_bench_<module>_<name>, linked with the harness (ge/bench/Bench.h: nanobench,
# pinning, large pages off, JSON), ge::<module> if it exists, and LIBS. Its results
# are named "<module>_<name>". It is also the ctest test bench.<module>.<name>
# (label "benchmark"), which runs it with --smoke: every benchmark keeps working in
# every configuration, sanitizers included.
#
# NIGHTLY keeps the program out of the per-PR instruction counts (D17): fibers
# (callgrind would need every fiber stack registered) and programs that measure
# threads, whose counts depend on scheduling. scripts/bench.py reads the list from
# <build>/benchmarks/<config>.json, which ge_write_benchmark_manifest() writes.
function(ge_add_benchmark module name)
    cmake_parse_arguments(ARG "NIGHTLY" "" "SOURCES;LIBS" ${ARGN})
    if(NOT ARG_SOURCES)
        message(FATAL_ERROR "ge_add_benchmark(${module} ${name}): no SOURCES")
    endif()
    set(target ge_bench_${module}_${name})
    add_executable(${target} ${ARG_SOURCES})
    set(module_target "")
    if(TARGET ge::${module})
        set(module_target ge::${module})
    endif()
    target_link_libraries(${target} PRIVATE ge_bench_support ge::build_settings ${module_target} ${ARG_LIBS})
    set_target_properties(${target} PROPERTIES FOLDER "tests/performance")
    _ge_link_runtime(${target})   # D20: the engine's operator new, as in a game
    ge_split_debug(${target})     # also keeps valgrind 3.18 away from Clang's DWARF 5

    # --no-pin: ctest runs tests in parallel, and every benchmark would pick the same CPU.
    add_test(NAME bench.${module}.${name} COMMAND ${target} --smoke --no-pin)
    set_tests_properties(bench.${module}.${name} PROPERTIES LABELS "benchmark")

    set(nightly 0)
    if(ARG_NIGHTLY)
        set(nightly 1)
    endif()
    set_property(GLOBAL APPEND PROPERTY GE_BENCHMARKS "${module}_${name}|${target}|${nightly}")
endfunction()

# ge_write_benchmark_manifest()
#
# Writes <build>/benchmarks/<config>.json for scripts/bench.py: every benchmark of
# ge_add_benchmark(), its program for that configuration, and whether it is nightly
# only. Call once, after the last ge_add_benchmark().
function(ge_write_benchmark_manifest)
    get_property(entries GLOBAL PROPERTY GE_BENCHMARKS)
    set(json "{\n  \"benchmarks\": [")
    set(separator "")
    foreach(entry IN LISTS entries)
        string(REPLACE "|" ";" fields "${entry}")
        list(GET fields 0 bench_name)
        list(GET fields 1 target)
        list(GET fields 2 nightly)
        set(nightly_json false)
        if(nightly)
            set(nightly_json true)
        endif()
        string(APPEND json "${separator}\n    {\"name\": \"${bench_name}\", \"program\": \"$<TARGET_FILE:${target}>\", "
                           "\"nightly_only\": ${nightly_json}}")
        set(separator ",")
    endforeach()
    string(APPEND json "\n  ]\n}\n")
    file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/benchmarks/$<CONFIG>.json" CONTENT "${json}")
endfunction()
