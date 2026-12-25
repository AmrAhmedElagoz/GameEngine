# One ctest test per doctest test case (F0.7). Runs inside ctest, not at configure
# time: ge_add_test() (cmake/GETesting.cmake) puts a small include file per test
# binary into the directory's TEST_INCLUDE_FILES, which sets the variables below and
# includes this script every time ctest reads its tests (also with -N).
#
#   ge_test_prefix    the ctest name prefix, such as unit.base
#   ge_test_label     the ctest label of every test case, such as unit
#   ge_test_program   the test binary of this configuration
#   ge_test_emulator  CROSSCOMPILING_EMULATOR (Wine for the xwin presets), or empty
#   ge_test_include   the include file itself (configuration-specific)
#   ge_test_cases     where the list of test cases is kept for this configuration
#   ge_test_cmake     the cmake program, for the entries that report a problem
#
# The binary is asked for its test cases (--list-test-cases, doctest's XML) only when
# it is newer than the kept list (with --no-skip, so skipped ones are listed too),
# so a new TEST_CASE needs no CMake edit and no reconfigure, and nothing runs at
# build time (Wine, sanitizers). Each test case is
# run as `<program> --test-case=<name> --case-sensitive=true`; its output must say
# that exactly one test case ran, so a filter that matches none or several fails
# instead of passing quietly. Skipped test cases (doctest::skip()) are DISABLED.
# A problem (not built, listing failed, a name used twice) becomes a test that fails
# and prints why.

cmake_policy(VERSION 3.28)  # include() gave this script its own policy scope

# Appends to <out> a test <name> that always fails, printing <reason>.
function(_ge_failing_test out name reason)
    set(text "${${out}}")
    string(APPEND text "add_test([===[${name}]===] [==[${ge_test_cmake}]==] -E echo [===[${reason}]===])\n"
                       "set_tests_properties([===[${name}]===] PROPERTIES WILL_FAIL TRUE "
                       "LABELS [==[${ge_test_label}]==])\n")
    set(${out} "${text}" PARENT_SCOPE)
endfunction()

if(NOT EXISTS "${ge_test_program}")
    set(ge_test_text "")
    _ge_failing_test(ge_test_text "${ge_test_prefix}.NOT_BUILT" "${ge_test_program} is not built")
    cmake_language(EVAL CODE "${ge_test_text}")
    return()
endif()

# A list is fresh while it is newer than the binary, this script and the include
# file (IS_NEWER_THAN is also true for equal times and for a missing file).
set(ge_test_fresh FALSE)
if(EXISTS "${ge_test_cases}"
   AND NOT "${ge_test_program}" IS_NEWER_THAN "${ge_test_cases}"
   AND NOT "${CMAKE_CURRENT_LIST_FILE}" IS_NEWER_THAN "${ge_test_cases}"
   AND NOT "${ge_test_include}" IS_NEWER_THAN "${ge_test_cases}")
    set(ge_test_fresh TRUE)
endif()

if(NOT ge_test_fresh)
    execute_process(
        COMMAND ${ge_test_emulator} "${ge_test_program}" --list-test-cases --reporters=xml --no-skip=true --no-version=true
        OUTPUT_VARIABLE ge_test_output
        ERROR_VARIABLE ge_test_errors
        RESULT_VARIABLE ge_test_result
        TIMEOUT 300)
    if(NOT ge_test_result EQUAL 0 OR NOT ge_test_output MATCHES "<doctest ")
        # No list is kept, so the next ctest run asks again.
        set(ge_test_text "")
        _ge_failing_test(ge_test_text "${ge_test_prefix}.LIST_FAILED"
            "${ge_test_program} --list-test-cases failed (${ge_test_result}): ${ge_test_output} ${ge_test_errors}")
        cmake_language(EVAL CODE "${ge_test_text}")
        return()
    endif()

    # ';' would split CMake lists: it becomes the unit separator (never in XML) while
    # the names are handled, and comes back when they are written.
    string(ASCII 31 ge_test_sc)
    string(REPLACE ";" "${ge_test_sc}" ge_test_output "${ge_test_output}")
    # Whole quoted attributes: doctest escapes '<', '&' and '"' in a value, not '>'.
    string(REGEX MATCHALL "<TestCase( [A-Za-z_]+=\"[^\"]*\")+ */?>" ge_test_entries "${ge_test_output}")

    set(ge_test_emulator_args "")
    foreach(ge_test_arg IN LISTS ge_test_emulator)
        string(APPEND ge_test_emulator_args " [==[${ge_test_arg}]==]")
    endforeach()
    # doctest pads the count: "test cases:  1 |". Anything but 1 fails.
    set(ge_test_fail_regex "test cases: +([02-9]|[1-9][0-9]+) +\\|")

    set(ge_test_seen "")
    set(ge_test_text "# Test cases of ${ge_test_program}, listed by cmake/GETestCases.cmake.\n")
    foreach(ge_test_entry IN LISTS ge_test_entries)
        if(NOT ge_test_entry MATCHES " name=\"([^\"]*)\"")
            continue()
        endif()
        set(ge_test_name "${CMAKE_MATCH_1}")
        foreach(ge_test_pair "&lt${ge_test_sc}|<" "&gt${ge_test_sc}|>" "&quot${ge_test_sc}|\"" "&apos${ge_test_sc}|'"
                             "&amp${ge_test_sc}|&")
            string(FIND "${ge_test_pair}" "|" ge_test_bar)
            string(SUBSTRING "${ge_test_pair}" 0 ${ge_test_bar} ge_test_from)
            math(EXPR ge_test_bar "${ge_test_bar} + 1")
            string(SUBSTRING "${ge_test_pair}" ${ge_test_bar} -1 ge_test_to)
            string(REPLACE "${ge_test_from}" "${ge_test_to}" ge_test_name "${ge_test_name}")
        endforeach()

        set(ge_test_id "${ge_test_prefix}.${ge_test_name}")
        string(REPLACE "${ge_test_sc}" ";" ge_test_id_out "${ge_test_id}")
        if(ge_test_name IN_LIST ge_test_seen OR ge_test_id MATCHES "]==]")
            # doctest allows two test cases of one name; ctest and the filter do not.
            _ge_failing_test(ge_test_text "${ge_test_id_out} (RENAME)"
                "two test cases are called '${ge_test_name}', or the name contains ]==]: rename one")
            continue()
        endif()
        list(APPEND ge_test_seen "${ge_test_name}")

        # The same filter as the death-test child's (tests/support/DeathTest.cpp): doctest
        # splits filters at ',' and treats '*' and '?' as wildcards; '?' matches the
        # character it replaces. '\' and '"' would need quoting on Windows command lines.
        string(REGEX REPLACE "[,*?\\\\\"]" "?" ge_test_filter "${ge_test_name}")
        string(REPLACE "${ge_test_sc}" ";" ge_test_filter "${ge_test_filter}")

        string(APPEND ge_test_text
            "add_test([==[${ge_test_id_out}]==]${ge_test_emulator_args} [==[${ge_test_program}]==] "
            "[==[--test-case=${ge_test_filter}]==] --case-sensitive=true)\n"
            "set_tests_properties([==[${ge_test_id_out}]==] PROPERTIES LABELS [==[${ge_test_label}]==] "
            "FAIL_REGULAR_EXPRESSION [==[${ge_test_fail_regex}]==]")
        if(ge_test_entry MATCHES " skipped=\"true\"")
            string(APPEND ge_test_text " DISABLED TRUE")
        endif()
        string(APPEND ge_test_text ")\n")
    endforeach()
    if(NOT ge_test_seen)
        _ge_failing_test(ge_test_text "${ge_test_prefix}.NO_TEST_CASES" "${ge_test_program} lists no test case")
    endif()
    file(WRITE "${ge_test_cases}" "${ge_test_text}")
endif()

include("${ge_test_cases}")
