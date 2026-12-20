# Smoke tests for the third-party libraries (F0.1): each one compiles with the
# engine's flags, links, and behaves. Also the first test of the test harness.
# Tests may link a library directly; engine modules reach it only through its
# owning module (D1).
set(libs ge::build_config ge3p::unordered_dense ge3p::rapidhash ge3p::nanobench
    ge3p::fmt ge3p::tracy ge3p::sdl3 ge3p::cpptrace)
if(TARGET ge3p::fcontext)
    list(APPEND libs ge3p::fcontext)
endif()
if(GE_ALLOCATOR STREQUAL "mimalloc")
    list(APPEND libs ge3p::mimalloc)
endif()
# cpptrace throws: its test file is compiled with exceptions on, the way os's D4
# wrapper will be (EXCEPTION_SOURCES).
ge_add_test(third_party DIR "${CMAKE_CURRENT_SOURCE_DIR}" LIBS ${libs}
    EXCEPTION_SOURCES exceptions/cpptrace_test.cpp)
foreach(t ge_test_third_party ge_test_third_party_exceptions)
    if(TARGET ge3p::fcontext)
        target_compile_definitions(${t} PRIVATE GE_TEST_HAS_FCONTEXT=1)
    endif()
    if(GE_ALLOCATOR STREQUAL "mimalloc")
        target_compile_definitions(${t} PRIVATE GE_TEST_HAS_MIMALLOC=1)
    endif()
endforeach()
