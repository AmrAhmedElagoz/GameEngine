# Test helpers.
#
# ---------------------------------------------------------------------------
# NOTE FOR JANE (owner of F0.7, the test harness): this is a MINIMAL version,
# written by stream A (Amr) on 2026-12-20 so the F0-F2 work can be tested from
# its first commit. It is yours to replace or extend; keep ge_add_test()'s
# signature or update its callers. Still missing from F0.7:
#   - the death-test helper for GE_ASSERT / GE_VERIFY (D5): re-run the test
#     binary in a child process filtered to one test case, with Windows error
#     dialogs off (SetErrorMode, WER, _CrtSetReportMode, _set_abort_behavior);
#     stream A needs it for F1.2 in week 2 and will add a first version there
#     unless yours lands first;
#   - the GE_ENSURE record-and-continue handler (needs F1.2's asserts);
#   - one ctest entry per test case (today: one entry per test binary);
#   - ge_add_benchmark() (F0.8).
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
    _ge_link_runtime(${target})   # D20, R16: tests run on the engine's operator new
    ge_split_debug(${target})

    add_test(NAME unit.${name} COMMAND ${target})
    set_tests_properties(unit.${name} PROPERTIES LABELS "unit")
endfunction()
