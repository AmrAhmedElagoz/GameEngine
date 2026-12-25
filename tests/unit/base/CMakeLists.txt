# Unit tests of ge_base. A CMakeLists.txt of its own because the fiber and heap
# migration tests (F1.6, D11) need a test-only fiber: the vendored Boost.Context
# fcontext on Linux, Win32 fibers on Windows (which links fcontext too, unused).
# Sanitizer builds skip them: the bare switch has no ASan/TSan annotations (the
# engine's switch gets them, D11). The heap migration test also calls mimalloc's own
# API, so it runs where ge_base links mimalloc statically (the same copy).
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
if(GE_ALLOCATOR STREQUAL "mimalloc" AND NOT GE_SHARED_LIBS)
    target_link_libraries(ge_test_base PRIVATE ge3p::mimalloc)
    target_compile_definitions(ge_test_base PRIVATE GE_TEST_HEAP_MIMALLOC=1)
endif()
