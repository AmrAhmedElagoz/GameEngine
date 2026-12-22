# Unit tests of ge_base. A CMakeLists.txt of its own because the fiber migration
# test (F1.6) needs a test-only fiber: the vendored Boost.Context fcontext on
# Linux, Win32 fibers on Windows (which links fcontext too, unused). Sanitizer builds skip that test: the bare
# switch has no ASan/TSan annotations (the engine's switch gets them, D11).
set(libs "")
if(TARGET ge3p::fcontext)
    list(APPEND libs ge3p::fcontext)
endif()
ge_add_test(base DIR "${CMAKE_CURRENT_SOURCE_DIR}" LIBS ${libs})
if(TARGET ge3p::fcontext)
    target_compile_definitions(ge_test_base PRIVATE GE_TEST_HAS_FCONTEXT=1)
endif()
if(GE_SANITIZERS)
    target_compile_definitions(ge_test_base PRIVATE GE_TEST_SANITIZED=1)
endif()
