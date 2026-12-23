# Benchmarks. Minimal until ge_add_benchmark() exists (F0.8): plain programs that print
# their results. Built everywhere, run by hand or by a CI step, never by ctest.
# Use the Profile or Shipping configuration.

add_executable(ge_bench_os_locks os/lock_benchmark.cpp)
target_link_libraries(ge_bench_os_locks PRIVATE ge::os ge::build_settings)
set_target_properties(ge_bench_os_locks PROPERTIES FOLDER "tests/performance")
_ge_link_runtime(ge_bench_os_locks)

# F5.8, plan 2.1: the bare fiber switch, including the MXCSR case (os/KT.md).
add_executable(ge_bench_os_fiber os/fiber_benchmark.cpp)
target_link_libraries(ge_bench_os_fiber PRIVATE ge::os ge::build_settings)
set_target_properties(ge_bench_os_fiber PROPERTIES FOLDER "tests/performance")
_ge_link_runtime(ge_bench_os_fiber)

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

# F2.2: the heap path with tag counting, against raw mimalloc where the build links
# mimalloc statically (the same copy ge_base uses).
add_executable(ge_bench_base_heap base/heap_benchmark.cpp)
target_link_libraries(ge_bench_base_heap PRIVATE ge::base ge::build_settings)
if(GE_ALLOCATOR STREQUAL "mimalloc" AND NOT GE_SHARED_LIBS)
    target_link_libraries(ge_bench_base_heap PRIVATE ge3p::mimalloc)
    target_compile_definitions(ge_bench_base_heap PRIVATE GE_BENCH_RAW_MIMALLOC=1)
endif()
set_target_properties(ge_bench_base_heap PROPERTIES FOLDER "tests/performance")
_ge_link_runtime(ge_bench_base_heap)
