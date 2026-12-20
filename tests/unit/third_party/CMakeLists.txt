# Smoke tests for the vendored single-file libraries (F0.1): each one compiles
# with the engine's flags and works. Also the first test of the test harness.
set(libs ge3p::unordered_dense ge3p::rapidhash ge3p::nanobench)
if(TARGET ge3p::fcontext)
    list(APPEND libs ge3p::fcontext)
endif()
ge_add_test(third_party DIR "${CMAKE_CURRENT_SOURCE_DIR}" LIBS ${libs})
if(TARGET ge3p::fcontext)
    target_compile_definitions(ge_test_third_party PRIVATE GE_TEST_HAS_FCONTEXT=1)
endif()
