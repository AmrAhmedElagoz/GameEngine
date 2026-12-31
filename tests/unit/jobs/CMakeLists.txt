# Unit tests of ge_jobs. A CMakeLists.txt of its own because the tests include the
# module's private headers: WorkerPlan.h is header-only, and FiberPool.h exports what
# fiber_pool_test.cpp calls, so both also work in the shared build.
ge_add_test(jobs DIR "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(ge_test_jobs PRIVATE "${PROJECT_SOURCE_DIR}/engine/core/jobs/src")
