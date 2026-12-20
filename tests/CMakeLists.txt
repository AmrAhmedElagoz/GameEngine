# Test suites (framework: doctest, decision D5).
#   unit/         one folder per module: tests/unit/<module>/*.cpp (see cmake/GETesting.cmake)
#   functional/   levels that run automatically
#   rendering/    screenshot comparison against golden images
#   performance/  benchmarks and stress tests (F0.8)

include(GETesting)

# The doctest main() shared by every unit-test binary. Minimal harness, see the
# note for Jane in cmake/GETesting.cmake.
add_library(ge_test_main STATIC support/test_main.cpp)
target_link_libraries(ge_test_main PUBLIC ge3p::doctest PRIVATE ge::build_settings)
set_target_properties(ge_test_main PROPERTIES FOLDER "tests")

add_subdirectory(unit)
add_subdirectory(build)   # build-policy tests (F0.2), after unit: they use ge_test_base
