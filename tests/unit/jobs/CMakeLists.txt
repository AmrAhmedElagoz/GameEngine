# Unit tests of ge_jobs. A CMakeLists.txt of its own because worker_plan_test.cpp
# includes the module's private header WorkerPlan.h (header-only, so it needs no export
# in the shared build).
ge_add_test(jobs DIR "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(ge_test_jobs PRIVATE "${PROJECT_SOURCE_DIR}/engine/core/jobs/src")
