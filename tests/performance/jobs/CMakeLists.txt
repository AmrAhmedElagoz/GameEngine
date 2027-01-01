# F7.3, G6: the job system's stress test (stress/main.cpp). Every build runs it once, which
# is more than a million jobs; --seconds keeps it going for longer. It includes the module's
# private Scheduler.h, as the unit tests do, to have idle threads sleep at once.
add_executable(ge_stress_jobs stress/main.cpp stress/StressJobs.cpp stress/Workload.cpp)
target_include_directories(ge_stress_jobs PRIVATE "${PROJECT_SOURCE_DIR}/engine/core/jobs/src")
target_link_libraries(ge_stress_jobs PRIVATE ge::base ge::os ge::jobs ge::build_settings)
set_target_properties(ge_stress_jobs PROPERTIES FOLDER "tests/performance")
_ge_link_runtime(ge_stress_jobs)   # D20: the engine's operator new, as in a game
ge_split_debug(ge_stress_jobs)

add_test(NAME stress.jobs COMMAND ge_stress_jobs)
# It keeps every CPU busy: ctest -j starts fewer tests beside it.
set_tests_properties(stress.jobs PROPERTIES LABELS "stress" PROCESSORS 4)
