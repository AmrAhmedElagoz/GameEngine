# Benchmarks (F0.8, D16, D17): one program per tests/performance/<module>/<name>_benchmark.cpp,
# built with ge_add_benchmark() (cmake/GETesting.cmake) on the harness in support/.
# scripts/bench.py runs them, writes JSON and compares with a baseline; ctest only
# smoke-tests them (bench.<module>.<name>). Measure in Profile (plan 2.1).

# The harness: ge/bench/Bench.h, nanobench's implementation.
add_library(ge_bench_support STATIC support/Bench.cpp support/nanobench.cpp)
target_include_directories(ge_bench_support PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/support/include")
target_link_libraries(ge_bench_support PUBLIC ge3p::nanobench ge::base ge::os PRIVATE ge::build_settings)
set_target_properties(ge_bench_support PROPERTIES FOLDER "tests/performance")

# --- base ---------------------------------------------------------------------------

# F3.1: Array against std::vector.
ge_add_benchmark(base array SOURCES base/array_benchmark.cpp)

# F3.2: RingBuffer, BitArray and IntrusiveList against std::deque, std::vector<bool>
# and std::list.
ge_add_benchmark(base containers SOURCES base/containers_benchmark.cpp)

# F3.5: ge::hash against std::hash and unordered_dense's hash (F3.3's backend).
ge_add_benchmark(base hash SOURCES base/hash_benchmark.cpp LIBS ge3p::unordered_dense)

# F3.3: HashMap against its backend used directly (plan 2.1's find budget).
ge_add_benchmark(base hash_map SOURCES base/hash_map_benchmark.cpp LIBS ge3p::unordered_dense)

# F3.4: SparseSet against std::unordered_set (and HashSet, for scale).
ge_add_benchmark(base sparse_set SOURCES base/sparse_set_benchmark.cpp)

# F2.2, F2.3: the heap path with tag counting, against raw mimalloc where the build
# links mimalloc statically (the same copy ge_base uses).
ge_add_benchmark(base heap SOURCES base/heap_benchmark.cpp)
if(GE_ALLOCATOR STREQUAL "mimalloc" AND NOT GE_SHARED_LIBS)
    target_link_libraries(ge_bench_base_heap PRIVATE ge3p::mimalloc)
    target_compile_definitions(ge_bench_base_heap PRIVATE GE_BENCH_RAW_MIMALLOC=1)
endif()

# F2.7: frame and stack arenas with arrays that grow and blocks of 1 MB.
ge_add_benchmark(base arena SOURCES base/arena_benchmark.cpp)

# F2.6: Pool and SharedPool against the heap. Per PR, instructions are counted for the
# single-threaded cases only.
ge_add_benchmark(base pool SOURCES base/pool_benchmark.cpp)

# F1.4: logging, caller side; a writer thread runs. Per PR, instructions are
# counted for the disabled case only, with no other thread started.
ge_add_benchmark(base log SOURCES base/log_benchmark.cpp)

# F1.5: Tracy markers with and without a profiler started.
ge_add_benchmark(base profile SOURCES base/profile_benchmark.cpp)

# --- os -----------------------------------------------------------------------------

# F5.8, plan 2.1: the bare fiber switch, including the MXCSR case (os/KT.md).
ge_add_benchmark(os fiber SOURCES os/fiber_benchmark.cpp NIGHTLY)

# F5.7: Mutex against the OS's lock, 1 to N threads.
ge_add_benchmark(os locks SOURCES os/lock_benchmark.cpp NIGHTLY)

# --- jobs ---------------------------------------------------------------------------

# F6, plan 2.1: what a job costs, all on one worker, so that instructions are counted per PR.
ge_add_benchmark(jobs overhead SOURCES jobs/overhead_benchmark.cpp)

# F6, plan 2.1: the speedup of parallel_for, against one thread and against bare threads.
ge_add_benchmark(jobs scaling SOURCES jobs/scaling_benchmark.cpp NIGHTLY)

# F6.6, plan 2.1: starting a job on a sleeping worker, and the CPU use of an idle game.
ge_add_benchmark(jobs wake SOURCES jobs/wake_benchmark.cpp NIGHTLY)

# R35, plan 4 (frame rates): the same frame at 30 to 240 FPS and without a limit.
ge_add_benchmark(jobs frame SOURCES jobs/frame_benchmark.cpp NIGHTLY)

# F7.3, G6: the stress test, a program of its own and not a benchmark.
add_subdirectory(jobs)

ge_write_benchmark_manifest()
