# Benchmarks. Minimal until ge_add_benchmark() exists (F0.8): plain programs that print
# their results. Built everywhere, run by hand or by a CI step, never by ctest.
# Use the Profile or Shipping configuration.

add_executable(ge_bench_os_locks os/lock_benchmark.cpp)
target_link_libraries(ge_bench_os_locks PRIVATE ge::os ge::build_settings)
set_target_properties(ge_bench_os_locks PROPERTIES FOLDER "tests/performance")
_ge_link_runtime(ge_bench_os_locks)

add_executable(ge_bench_base_log base/log_benchmark.cpp)
target_link_libraries(ge_bench_base_log PRIVATE ge::base ge::os ge::build_settings)
set_target_properties(ge_bench_base_log PROPERTIES FOLDER "tests/performance")
_ge_link_runtime(ge_bench_base_log)

add_executable(ge_bench_base_profile base/profile_benchmark.cpp)
target_link_libraries(ge_bench_base_profile PRIVATE ge::base ge::build_settings)
set_target_properties(ge_bench_base_profile PROPERTIES FOLDER "tests/performance")
_ge_link_runtime(ge_bench_base_profile)

add_executable(ge_bench_base_array base/array_benchmark.cpp)
target_link_libraries(ge_bench_base_array PRIVATE ge::base ge::build_settings)
set_target_properties(ge_bench_base_array PROPERTIES FOLDER "tests/performance")
_ge_link_runtime(ge_bench_base_array)
