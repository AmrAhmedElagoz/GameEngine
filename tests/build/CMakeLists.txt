# Build-policy tests (F0.2): the compiler policy is checked by tests, so a later
# change to the CMake files cannot silently drop a rule.

# --- D4: a throw or a typeid in engine code fails to compile -------------------
# The targets are excluded from the normal build; each test builds one and
# passes only if the compiler's own "disabled" error appears in the output.
foreach(case IN ITEMS throw rtti)
    add_executable(ge_expect_fail_${case} EXCLUDE_FROM_ALL expect_fail_${case}.cpp)
    target_link_libraries(ge_expect_fail_${case} PRIVATE ge::build_settings)
    set_target_properties(ge_expect_fail_${case} PROPERTIES FOLDER "tests/build")
endforeach()

add_test(NAME build.no_exceptions
    COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --config $<CONFIG> --target ge_expect_fail_throw)
set_tests_properties(build.no_exceptions PROPERTIES
    LABELS "build"
    # Clang/clang-cl: "cannot use 'try' with exceptions disabled";
    # GCC: "exception handling disabled"; MSVC: C4530 (an error through /we4530).
    # FAIL guards against a pass on an unrelated message after a successful build.
    PASS_REGULAR_EXPRESSION "exceptions disabled|exception handling disabled|C4530"
    FAIL_REGULAR_EXPRESSION "Linking CXX executable")

add_test(NAME build.no_rtti
    COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --config $<CONFIG> --target ge_expect_fail_rtti)
set_tests_properties(build.no_rtti PROPERTIES
    LABELS "build"
    # Clang/clang-cl: "use of typeid requires -frtti"; GCC: "cannot use 'typeid'
    # with '-fno-rtti'"; MSVC: C4541 (an error through /we4541).
    PASS_REGULAR_EXPRESSION "-fno-rtti|-frtti|C4541"
    FAIL_REGULAR_EXPRESSION "Linking CXX executable")

# --- D10: the CPU check under Intel SDE -----------------------------------------
# Runs the base unit tests on emulated CPUs. Sandy Bridge (-snb) has AVX but no
# AVX2, FMA, BMI or F16C: the check must report them and exit before any v3 code
# runs (SDE reports an invalid opcode otherwise). Haswell (-hsw) is the first
# x86-64-v3 CPU: everything must pass there.
find_program(GE_SDE_EXECUTABLE NAMES sde64 sde
    HINTS "$ENV{GE_SDE_DIR}" "$ENV{HOME}/.cache/ge-tools/sde-10.17.0"
    DOC "Intel SDE (cmake/toolchain.json), for the D10 CPU-check tests")
# Not when cross-compiling: the SDE found on the host cannot run the target's binaries.
if(GE_SDE_EXECUTABLE AND TARGET ge_test_base AND GE_CPU_BASELINE STREQUAL "v3" AND NOT CMAKE_CROSSCOMPILING)
    add_test(NAME build.cpu_check_sde_without_avx2
        COMMAND ${GE_SDE_EXECUTABLE} -snb -- $<TARGET_FILE:ge_test_base>)
    set_tests_properties(build.cpu_check_sde_without_avx2 PROPERTIES
        LABELS "build;sde"
        PASS_REGULAR_EXPRESSION "This CPU is missing:.* AVX2"
        FAIL_REGULAR_EXPRESSION "invalid opcode|SDE ERROR|test cases:")
    add_test(NAME build.cpu_check_sde_haswell
        COMMAND ${GE_SDE_EXECUTABLE} -hsw -- $<TARGET_FILE:ge_test_base>)
    # PASS needs doctest's own success line: a crash or a sanitizer abort under
    # emulation must not count as a pass.
    set_tests_properties(build.cpu_check_sde_haswell PROPERTIES
        LABELS "build;sde"
        PASS_REGULAR_EXPRESSION "Status: SUCCESS"
        FAIL_REGULAR_EXPRESSION "This CPU is missing|invalid opcode|SDE ERROR")
elseif(NOT GE_SDE_EXECUTABLE AND NOT CMAKE_CROSSCOMPILING)
    message(STATUS "GE: Intel SDE not found, the D10 CPU-check tests are skipped (set GE_SDE_DIR)")
endif()

# --- Linux binary policy (D2, D10, D12, D21, D22) --------------------------------
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET ge_test_base)
    find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
    set(static_libstdcxx 1)
    if(GE_SHARED_LIBS OR GE_SANITIZERS)
        set(static_libstdcxx 0)
    endif()
    set(mimalloc_args "")
    if(GE_ALLOCATOR STREQUAL "mimalloc")
        # Only then is mimalloc linked (and built); the target always exists.
        # llvm-nm reads ThinLTO bitcode; GNU nm cannot without the LTO plugin.
        find_program(GE_LLVM_NM NAMES llvm-nm-22 llvm-nm HINTS "${CMAKE_CXX_COMPILER}/..")
        set(nm_tool "${CMAKE_NM}")
        if(GE_LLVM_NM)
            set(nm_tool "${GE_LLVM_NM}")
        endif()
        set(mimalloc_args --mimalloc-lib $<TARGET_FILE:ge3p::mimalloc> --nm ${nm_tool})
    endif()
    set(clang 0)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        set(clang 1)
    endif()
    add_test(NAME build.binary_policy
        COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/check_binary_policy.py
            --config $<CONFIG>
            --binary $<TARGET_FILE:ge_test_base>
            --base-lib $<TARGET_FILE:ge_base>
            --test-main-lib $<TARGET_FILE:ge_test_main>
            --objdump ${CMAKE_OBJDUMP}
            --readelf ${CMAKE_READELF}
            --static-libstdcxx ${static_libstdcxx}
            --clang ${clang}
            ${mimalloc_args})
    set_tests_properties(build.binary_policy PROPERTIES LABELS "build")
endif()
