# Unit tests of ge_jobs. A CMakeLists.txt of its own because the tests include the
# module's private headers: WorkerPlan.h and JobQueue.h are header-only, and FiberPool.h
# and Scheduler.h export what the tests use, so they also work in the shared build.
ge_add_test(jobs DIR "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(ge_test_jobs PRIVATE "${PROJECT_SOURCE_DIR}/engine/core/jobs/src")
