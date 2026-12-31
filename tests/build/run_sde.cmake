# Runs a program under Intel SDE, for the D10 CPU-check tests (tests/build/CMakeLists.txt):
#
#   cmake -DSDE=<sde> -DCPU=-hsw -DPROGRAM=<program> -P run_sde.cmake
#
# Pin, the engine inside SDE, sometimes stops at a random point because its own memory
# overlaps with what the program asks for (seen on Windows CI). That says nothing about
# the program, and the next run gets other addresses. So exactly that message, and no
# other failure, is worth another try; not when a check failed first (doctest's
# "ERROR:"), which another try could hide. All output is passed on, that of failed
# tries too, and the test's regular expressions judge it.
cmake_minimum_required(VERSION 3.28)

set(tries 3)
foreach(try RANGE 1 ${tries})
    execute_process(COMMAND "${SDE}" ${CPU} -- "${PROGRAM}"
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE output
        ECHO_OUTPUT_VARIABLE
        ECHO_ERROR_VARIABLE)
    if(NOT output MATCHES "overlapping with existing Pin mapping" OR output MATCHES "ERROR: ")
        break()
    endif()
    message("run_sde.cmake: Pin's own memory was in the way (try ${try} of ${tries})")
endforeach()

if(NOT result EQUAL 0)
    message("run_sde.cmake: the last try ended with ${result}")
endif()
