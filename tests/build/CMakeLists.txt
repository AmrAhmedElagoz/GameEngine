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

# --- D13: a function a shared library does not export cannot be linked --------
# Hidden visibility makes Linux behave like a Windows DLL, so a missing GE_*_API
# fails on both OSes. The library is shared in every build, so this is checked
# in the static build too. The test passes only on the linker's own error.
add_library(ge_test_export_lib SHARED EXCLUDE_FROM_ALL missing_export/lib.cpp)
generate_export_header(ge_test_export_lib
    BASE_NAME GE_TEST_EXPORT
    EXPORT_MACRO_NAME GE_TEST_EXPORT_API
    EXPORT_FILE_NAME "${CMAKE_CURRENT_BINARY_DIR}/generated/include/ge_test_export/api.h")
target_include_directories(ge_test_export_lib PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/generated/include")
target_link_libraries(ge_test_export_lib PRIVATE ge::build_settings)
add_executable(ge_expect_fail_missing_export EXCLUDE_FROM_ALL missing_export/main.cpp)
target_link_libraries(ge_expect_fail_missing_export PRIVATE ge_test_export_lib ge::build_settings)
set_target_properties(ge_test_export_lib ge_expect_fail_missing_export PROPERTIES FOLDER "tests/build")

add_test(NAME build.missing_export
    COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --config $<CONFIG> --target ge_expect_fail_missing_export)
set_tests_properties(build.missing_export PROPERTIES
    LABELS "build"
    # lld / lld-link: "undefined symbol: ge_test_hidden_fn"; GNU ld: "undefined
    # reference to `ge_test_hidden_fn'"; MSVC link: "unresolved external symbol
    # ge_test_hidden_fn". The exported function must not be reported.
    PASS_REGULAR_EXPRESSION "(undefined|unresolved)[^\n]*ge_test_hidden_fn"
    FAIL_REGULAR_EXPRESSION "(undefined|unresolved)[^\n]*ge_test_exported_fn")

# --- D4, F1.3: discarding a Result does not compile --------------------------------
add_executable(ge_expect_fail_nodiscard EXCLUDE_FROM_ALL expect_fail_nodiscard.cpp)
target_link_libraries(ge_expect_fail_nodiscard PRIVATE ge::base ge::build_settings)
set_target_properties(ge_expect_fail_nodiscard PROPERTIES FOLDER "tests/build")
add_test(NAME build.result_nodiscard
    COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --config $<CONFIG> --target ge_expect_fail_nodiscard)
set_tests_properties(build.result_nodiscard PROPERTIES
    LABELS "build"
    # Clang: "ignoring return value of type 'Result<int>' declared with 'nodiscard'
    # attribute [-Werror,-Wunused-value]"; GCC: "... [-Werror=unused-result]";
    # MSVC: C4834 (an error by /we4834).
    PASS_REGULAR_EXPRESSION "Werror,-Wunused-(result|value)|Werror=unused-(result|value)|C4834"
    FAIL_REGULAR_EXPRESSION "Linking CXX executable")

# --- F0.5: a UBSan finding fails the run --------------------------------------------
# UBSan's default is to print the error, continue and exit with 0, so a sanitizer
# job would stay green. The build turns that off (-fno-sanitize-recover in
# cmake/GECompilerSettings.cmake). The test needs UBSan's report and must not see
# the line printed after it. UBSAN_OPTIONS is emptied so that a preset's or a
# shell's halt_on_error=1 cannot hide a missing flag.
if("undefined" IN_LIST GE_SANITIZERS)
    add_executable(ge_ubsan_stops ubsan_stops.cpp)
    target_link_libraries(ge_ubsan_stops PRIVATE ge::build_settings)
    set_target_properties(ge_ubsan_stops PROPERTIES FOLDER "tests/build")
    add_test(NAME build.ubsan_stops COMMAND ge_ubsan_stops)
    set_tests_properties(build.ubsan_stops PROPERTIES
        LABELS "build"
        ENVIRONMENT "UBSAN_OPTIONS="
        PASS_REGULAR_EXPRESSION "runtime error: signed integer overflow"
        FAIL_REGULAR_EXPRESSION "continued after undefined behavior")
endif()

# --- D10: the CPU check under Intel SDE -----------------------------------------
# Runs the base unit tests on emulated CPUs. Sandy Bridge (-snb) has AVX but no
# AVX2, FMA, BMI or F16C: the check must report them and exit before any v3 code
# runs (SDE reports an invalid opcode otherwise). Haswell (-hsw) is the first
# x86-64-v3 CPU: everything must pass there.
# GE_CPU_BASELINE=v2 (nightly) does the same one level down: Penryn (-pnr) has no
# SSE4.2, Nehalem (-nhm) is the first x86-64-v2 CPU. There every unit test runs on
# Nehalem, because CI's own CPUs would hide a v3 instruction in a v2 build.
find_program(GE_SDE_EXECUTABLE NAMES sde64 sde
    HINTS "$ENV{GE_SDE_DIR}" "$ENV{HOME}/.cache/ge-tools/sde-10.17.0"
    DOC "Intel SDE (cmake/toolchain.json), for the D10 CPU-check tests")
# Not when cross-compiling: the SDE found on the host cannot run the target's binaries.
if(GE_SDE_EXECUTABLE AND TARGET ge_test_base AND NOT CMAKE_CROSSCOMPILING)
    if(GE_CPU_BASELINE STREQUAL "v3")
        set(sde_too_old_test build.cpu_check_sde_without_avx2)
        set(sde_too_old_cpu -snb)
        set(sde_missing_feature "AVX2")
        set(sde_oldest_name haswell)
        set(sde_oldest_cpu -hsw)
        set(sde_unit_tests base)
    else()
        set(sde_too_old_test build.cpu_check_sde_without_sse42)
        set(sde_too_old_cpu -pnr)
        set(sde_missing_feature "SSE4\\.2")
        set(sde_oldest_name nehalem)
        set(sde_oldest_cpu -nhm)
        set(sde_unit_tests base os third_party)
    endif()

    # The script tries again when SDE itself fails in one known way.
    set(sde_script "${CMAKE_CURRENT_SOURCE_DIR}/run_sde.cmake")
    add_test(NAME ${sde_too_old_test}
        COMMAND ${CMAKE_COMMAND} "-DSDE=${GE_SDE_EXECUTABLE}" "-DCPU=${sde_too_old_cpu}"
            "-DPROGRAM=$<TARGET_FILE:ge_test_base>" -P "${sde_script}")
    # TIMEOUT: a run takes about a second, so a hang fails in two minutes instead
    # of blocking the job (ctest kills the whole process tree).
    set_tests_properties(${sde_too_old_test} PROPERTIES
        LABELS "build;sde"
        TIMEOUT 120
        PASS_REGULAR_EXPRESSION "This CPU is missing:.* ${sde_missing_feature}"
        FAIL_REGULAR_EXPRESSION "invalid opcode|SDE ERROR|test cases:")

    set(sde_tests ${sde_too_old_test})
    foreach(name IN LISTS sde_unit_tests)
        if(NOT TARGET ge_test_${name})
            continue()
        endif()
        if(name STREQUAL "base")
            set(sde_test build.cpu_check_sde_${sde_oldest_name})
        else()
            set(sde_test build.${name}_sde_${sde_oldest_name})
        endif()
        add_test(NAME ${sde_test}
            COMMAND ${CMAKE_COMMAND} "-DSDE=${GE_SDE_EXECUTABLE}" "-DCPU=${sde_oldest_cpu}"
                "-DPROGRAM=$<TARGET_FILE:ge_test_${name}>" -P "${sde_script}")
        # PASS needs doctest's own success line: a crash or a sanitizer abort under
        # emulation must not count as a pass.
        set_tests_properties(${sde_test} PROPERTIES
            LABELS "build;sde"
            TIMEOUT 120
            PASS_REGULAR_EXPRESSION "Status: SUCCESS"
            FAIL_REGULAR_EXPRESSION "This CPU is missing|invalid opcode|SDE ERROR")
        list(APPEND sde_tests ${sde_test})
    endforeach()
    # No death tests under SDE: each one starts a child process, which is one more
    # emulator that can fail on its own. Seen on Windows CI: "Application memory
    # management request overlapping with existing Pin mapping" in one of the ten
    # children. The unit.* tests run the death tests without SDE.
    # Tracy is not started under SDE either (profile_test.cpp): on Windows CI Pin
    # failed with the same message when Tracy started its threads and reserved
    # its memory. The unit.base tests start it without SDE.
    # GE_EMULATED_CPU: tests that compare with what the kernel reports about the host
    # CPU (its feature flags), or count the process's memory mappings (SDE's own grow
    # with every new thread), skip those checks; the unit.* tests make them natively.
    set(sde_environment "GE_SKIP_DEATH_TESTS=1" "GE_SKIP_PROFILER_START=1" "GE_EMULATED_CPU=1")
    # ASan builds: no leak check under SDE. At exit LeakSanitizer stops the
    # process with a ptrace tracer of its own, which can deadlock with Pin (SDE's
    # engine) running inside the same process: an intermittent hang that a
    # timeout cannot end, because the stopped process never receives the signal.
    # Leaks are still checked by the unit.base tests, which run the binary without SDE.
    if("address" IN_LIST GE_SANITIZERS)
        list(APPEND sde_environment "ASAN_OPTIONS=detect_leaks=0")
    endif()
    set_tests_properties(${sde_tests}
        PROPERTIES ENVIRONMENT "${sde_environment}")
elseif(NOT GE_SDE_EXECUTABLE AND NOT CMAKE_CROSSCOMPILING)
    message(STATUS "GE: Intel SDE not found, the D10 CPU-check tests are skipped (set GE_SDE_DIR)")
endif()

# --- F0.2 codegen probe: -fno-math-errno, FMA contraction, frame pointers (D10, R11)
# A program built with the engine's directory-scope flags. Every build runs it: with
# -fno-math-errno, std::sqrt(-1) leaves errno alone, and with -ffp-contract=off,
# a * b + c rounds the product (controls check that the C library's sqrt sets errno
# and that std::fma gives a different result). With -fmacro-prefix-map (U10),
# __FILE__ is relative to the source tree. On Linux, build.binary_policy also
# disassembles its probe functions (sqrtsd without a library call, no fused
# multiply-add, frame pointers). See codegen_probe.cpp.
add_executable(ge_codegen_probe codegen_probe.cpp)
target_link_libraries(ge_codegen_probe PRIVATE ge::base ge::build_settings)
_ge_link_runtime(ge_codegen_probe)
set_target_properties(ge_codegen_probe PROPERTIES FOLDER "tests/build")
add_test(NAME build.codegen_probe COMMAND ge_codegen_probe)
set_tests_properties(build.codegen_probe PROPERTIES LABELS "build")

# --- Linux binary policy (D2, D10, D12, D21, D22, R11, R14, F5.14, R32, U10) ----------------------
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET ge_test_base)
    find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
    set(static_libstdcxx 1)
    if(GE_SHARED_LIBS OR GE_SANITIZERS)
        set(static_libstdcxx 0)
    endif()
    # llvm-nm reads ThinLTO bitcode; GNU nm cannot without the LTO plugin.
    find_program(GE_LLVM_NM NAMES llvm-nm-22 llvm-nm HINTS "${CMAKE_CXX_COMPILER}/..")
    set(nm_tool "${CMAKE_NM}")
    if(GE_LLVM_NM)
        set(nm_tool "${GE_LLVM_NM}")
    endif()
    set(mimalloc_args "")
    if(GE_ALLOCATOR STREQUAL "mimalloc")
        # Only then is mimalloc linked (and built); the target always exists.
        set(mimalloc_args --mimalloc-lib $<TARGET_FILE:ge3p::mimalloc>)
    endif()
    set(clang 0)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        set(clang 1)
    endif()
    set(unwinder_args "")
    if(TARGET ge_test_os)
        set(unwinder_args --unwinder-binary $<TARGET_FILE:ge_test_os> --unwinder-lib $<TARGET_FILE:ge_os>)
    endif()
    # R32: the binaries that hold fcontext's jump. In the shared build that is
    # libge_os.so, not the test executable. ge_test_base links it for its
    # migration tests, which sanitizer builds leave out.
    set(fcontext_args "")
    if(TARGET ge_test_os AND TARGET ge3p::fcontext)
        if(GE_SHARED_LIBS)
            list(APPEND fcontext_args --fcontext-binary $<TARGET_FILE:ge_os>)
        else()
            list(APPEND fcontext_args --fcontext-binary $<TARGET_FILE:ge_test_os>)
        endif()
    endif()
    if(TARGET ge3p::fcontext AND NOT GE_SANITIZERS)
        list(APPEND fcontext_args --fcontext-binary $<TARGET_FILE:ge_test_base>)
    endif()
    add_test(NAME build.binary_policy
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_binary_policy.py
            --config $<CONFIG>
            --binary $<TARGET_FILE:ge_test_base>
            --base-lib $<TARGET_FILE:ge_base>
            --cpu-check-obj $<TARGET_OBJECTS:ge_base_baseline>
            --test-main-lib $<TARGET_FILE:ge_test_main>
            --objdump ${CMAKE_OBJDUMP}
            --readelf ${CMAKE_READELF}
            --static-libstdcxx ${static_libstdcxx}
            --clang ${clang}
            --nm ${nm_tool}
            --codegen-probe $<TARGET_FILE:ge_codegen_probe>
            --source-dir ${PROJECT_SOURCE_DIR}
            ${mimalloc_args}
            ${unwinder_args}
            ${fcontext_args})
    set_tests_properties(build.binary_policy PROPERTIES LABELS "build")

    # D1, D13, R16: one copy of each library per process, and operator new/delete
    # exported by every engine module (shared build only).
    if(GE_SHARED_LIBS)
        add_test(NAME build.shared_build
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_shared_build.py
                --config $<CONFIG>
                --readelf ${CMAKE_READELF}
                --nm ${nm_tool}
                --executable $<TARGET_FILE:ge_test_base>
                --executable $<TARGET_FILE:ge_test_third_party>)
        set_tests_properties(build.shared_build PROPERTIES LABELS "build")
    endif()
endif()

# Python checks name the interpreter by path, not as the Python3::Interpreter
# target: when cross-compiling, CMake would run a target through the emulator
# (Wine), which cannot run the host's Python.

# --- F1.1: every public engine header compiles on its own ------------------------
# One generated file per header, each including only that header, built as part
# of the normal build (an OBJECT library). A header that relies on an include
# made by another header fails to compile here. Unity builds stay off: they
# would put the files together and hide exactly this.
find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
get_property(ge_modules GLOBAL PROPERTY GE_MODULES)
set(header_checks "")
set(header_check_modules "")
foreach(module IN LISTS ge_modules)
    get_property(module_dir GLOBAL PROPERTY GE_MODULE_DIR_${module})
    file(GLOB_RECURSE module_headers CONFIGURE_DEPENDS RELATIVE "${module_dir}/include"
        "${module_dir}/include/*.h" "${module_dir}/include/*.hpp")
    foreach(header IN LISTS module_headers)
        string(MAKE_C_IDENTIFIER "${header}" id)
        set(out "${CMAKE_CURRENT_BINARY_DIR}/header_check/${id}.cpp")
        file(CONFIGURE OUTPUT "${out}"
            CONTENT "// Generated by tests/build/CMakeLists.txt: ${header} must compile on its own (F1.1).\n#include \"${header}\"\n")
        list(APPEND header_checks "${out}")
    endforeach()
    if(module_headers)
        list(APPEND header_check_modules ge::${module})
    endif()
endforeach()
if(header_checks)
    add_library(ge_check_headers OBJECT ${header_checks})
    target_link_libraries(ge_check_headers PRIVATE ${header_check_modules} ge::build_settings)
    set_target_properties(ge_check_headers PROPERTIES UNITY_BUILD OFF FOLDER "tests/build")
endif()

# --- D19, D24, R18: the source rules (scripts/check_source.py, F0.9) --------------
# base's header policy, an OS-free base, OS-free os public headers and no
# locale-dependent functions. The self-test checks that every rule still fires.
add_test(NAME build.source_policy
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/check_source.py --root ${PROJECT_SOURCE_DIR})
add_test(NAME build.source_policy_self_test
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/check_source.py --self-test)
set_tests_properties(build.source_policy build.source_policy_self_test PROPERTIES LABELS "build")

# --- D21, R24: no debug-only code in Profile and Shipping (scripts/check_symbols.py) --
# Every configuration: Shipping has no Tracy, assert, debug-allocator or libdwarf
# symbols, Profile no assert or debug-allocator symbols; the other configurations
# are the positive controls. ELF symbols come from llvm-nm (it reads ThinLTO
# bitcode too), PE symbols from the PDB through llvm-pdbutil; without it (an MSVC
# machine with no LLVM) the test is skipped. The shared build adds the engine's
# libraries, where Tracy and the assert functions live.
if(TARGET ge_test_base)
    get_filename_component(symbol_compiler_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    set(symbol_args "")
    if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
        find_program(GE_LLVM_PDBUTIL NAMES llvm-pdbutil-22 llvm-pdbutil
            HINTS "${symbol_compiler_dir}" "C:/LLVM/bin" "$ENV{ProgramFiles}/LLVM/bin" /usr/lib/llvm-22/bin)
        if(GE_LLVM_PDBUTIL)
            set(symbol_args --pdbutil ${GE_LLVM_PDBUTIL})
        endif()
    else()
        find_program(GE_LLVM_NM NAMES llvm-nm-22 llvm-nm HINTS "${symbol_compiler_dir}" /usr/lib/llvm-22/bin)
        if(GE_LLVM_NM)
            set(symbol_args --nm ${GE_LLVM_NM})
        elseif(CMAKE_NM)
            set(symbol_args --nm ${CMAKE_NM})
        endif()
    endif()
    set(symbol_binaries $<TARGET_FILE:ge_test_base>)
    foreach(target IN ITEMS ge_test_third_party ge_test_os ge_test_jobs)
        if(TARGET ${target})
            list(APPEND symbol_binaries $<TARGET_FILE:${target}>)
        endif()
    endforeach()
    if(GE_SHARED_LIBS)
        foreach(module IN ITEMS base os jobs)
            get_target_property(module_type ge_${module} TYPE)
            if(module_type STREQUAL "SHARED_LIBRARY")
                list(APPEND symbol_binaries $<TARGET_FILE:ge_${module}>)
            endif()
        endforeach()
    endif()
    if(symbol_args)
        add_test(NAME build.symbol_policy
            COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/check_symbols.py
                --config $<CONFIG> ${symbol_args} ${symbol_binaries})
        set_tests_properties(build.symbol_policy PROPERTIES LABELS "build")
    else()
        message(STATUS "GE: no llvm-pdbutil or nm found, build.symbol_policy is skipped")
    endif()
endif()

# --- D19: ge::move, ge::forward and the other utilities cost no call in Debug ----
# The object is built in every configuration; its symbols are checked in Debug
# and Development (Profile and Shipping objects are LTO bitcode). MSVC's /Od
# ignores __forceinline, so there only move and forward, which are
# [[msvc::intrinsic]], are expected inline in Debug.
add_library(ge_check_utility_inline OBJECT inline_check/utility_inline.cpp)
target_link_libraries(ge_check_utility_inline PRIVATE ge::base ge::build_settings)
set_target_properties(ge_check_utility_inline PROPERTIES UNITY_BUILD OFF FOLDER "tests/build")

get_filename_component(compiler_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
if(MSVC AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    find_program(GE_SYMBOL_TOOL NAMES dumpbin HINTS "${compiler_dir}")
else()
    find_program(GE_SYMBOL_TOOL NAMES llvm-nm-22 llvm-nm HINTS "${compiler_dir}" /usr/lib/llvm-22/bin)
    if(NOT GE_SYMBOL_TOOL)
        set(GE_SYMBOL_TOOL "${CMAKE_NM}")
    endif()
endif()
set(inline_all "move;forward;swap;min;max;bit_cast")
if(MSVC AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(inline_functions "$<IF:$<CONFIG:Debug>,move$<SEMICOLON>forward,${inline_all}>")
else()
    set(inline_functions "${inline_all}")
endif()
if(GE_SYMBOL_TOOL)
    add_test(NAME build.utility_inlined
        CONFIGURATIONS Debug Development
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_inlined.py
            --tool ${GE_SYMBOL_TOOL}
            --object $<TARGET_OBJECTS:ge_check_utility_inline>
            "--functions=${inline_functions}")
    set_tests_properties(build.utility_inlined PROPERTIES LABELS "build")
else()
    message(STATUS "GE: no symbol tool (llvm-nm, nm or dumpbin) found, build.utility_inlined is skipped")
endif()

# --- F1.6, R15: a tag lookup on the inline accessor path contains no call --------
# Disassembles ge_test_tag_lookup (tests/unit/base/fiber_context_test.cpp). On
# Linux in the linked ge_test_base, every configuration (ThinLTO included). On
# clang-cl in the objects, Debug and Development (Windows executables carry no
# symbol table; Profile and Shipping objects are bitcode). Not on the call path
# (MSVC, shared builds), which calls by design, nor in sanitizer builds, whose
# instrumentation adds calls (__ubsan_handle_*, __tsan_*).
if(NOT GE_FIBER_CONTEXT_ACCESS STREQUAL "call" AND NOT GE_SANITIZERS AND TARGET ge_test_base)
    find_program(GE_LLVM_OBJDUMP NAMES llvm-objdump-22 llvm-objdump HINTS "${compiler_dir}" /usr/lib/llvm-22/bin)
    set(objdump_tool "${GE_LLVM_OBJDUMP}")
    if(NOT objdump_tool)
        set(objdump_tool "${CMAKE_OBJDUMP}")
    endif()
    if(GE_FIBER_CONTEXT_ACCESS STREQUAL "sysv" AND objdump_tool)
        add_test(NAME build.fiber_context_no_call
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_no_call.py
                --objdump ${objdump_tool} --symbol ge_test_tag_lookup --expect "%fs"
                $<TARGET_FILE:ge_test_base>)
        set_tests_properties(build.fiber_context_no_call PROPERTIES LABELS "build")
    elseif(GE_FIBER_CONTEXT_ACCESS STREQUAL "win64" AND GE_LLVM_OBJDUMP)
        add_test(NAME build.fiber_context_no_call
            CONFIGURATIONS Debug Development
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_no_call.py
                --objdump ${GE_LLVM_OBJDUMP} --symbol ge_test_tag_lookup --expect "%gs:0x58"
                $<TARGET_OBJECTS:ge_test_base>
            COMMAND_EXPAND_LISTS)
        set_tests_properties(build.fiber_context_no_call PROPERTIES LABELS "build")
    endif()
endif()

# --- F1.6, R15: the out-of-line accessor stays out of sight of its callers ------
# ge_fiber_context_get / _set are safe only while compiled without LTO and never
# inlined (NO_LTO_SOURCES). Every build: the nolto objects must be native code.
# Linux: the probe ge_test_out_of_line_read must call the function in the linked
# ge_test_base, every configuration; clang-cl: in the objects, Debug and
# Development. MSVC: the objects only (no objdump).
if(TARGET ge_base_nolto AND TARGET ge_test_base)
    if(NOT GE_LLVM_OBJDUMP)
        find_program(GE_LLVM_OBJDUMP NAMES llvm-objdump-22 llvm-objdump HINTS "${compiler_dir}" /usr/lib/llvm-22/bin)
    endif()
    set(opaque_args --nolto-objects $<TARGET_OBJECTS:ge_base_nolto>)
    set(opaque_configs "")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND (GE_LLVM_OBJDUMP OR CMAKE_OBJDUMP))
        set(tool "${GE_LLVM_OBJDUMP}")
        if(NOT tool)
            set(tool "${CMAKE_OBJDUMP}")
        endif()
        list(APPEND opaque_args --objdump ${tool} --binary $<TARGET_FILE:ge_test_base>)
    elseif(GE_COMPILER_CLANG_CL AND GE_LLVM_OBJDUMP)
        # The object check for the call needs native objects: Debug, Development.
        add_test(NAME build.fiber_context_call_opaque_objects
            CONFIGURATIONS Debug Development
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_opaque_call.py
                ${opaque_args} --objdump ${GE_LLVM_OBJDUMP} --binary $<TARGET_OBJECTS:ge_test_base>
            COMMAND_EXPAND_LISTS)
        set_tests_properties(build.fiber_context_call_opaque_objects PROPERTIES LABELS "build")
    endif()
    add_test(NAME build.fiber_context_call_opaque
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_opaque_call.py ${opaque_args}
        COMMAND_EXPAND_LISTS)
    set_tests_properties(build.fiber_context_call_opaque PROPERTIES LABELS "build")
endif()

# --- F1.6, R15: the inline accessors link on their own ------------------------------
# A program whose only use of the per-fiber context is the inline accessor: its link
# fails in Profile and Shipping (GCC, clang-cl) if the file defining the variable is
# ever compiled with LTO again. Built in every configuration, so the build itself
# fails; the test also runs it.
add_executable(ge_fiber_context_inline_only fiber_context_inline_only.cpp)
target_link_libraries(ge_fiber_context_inline_only PRIVATE ge::base ge::build_settings)
_ge_link_runtime(ge_fiber_context_inline_only)
set_target_properties(ge_fiber_context_inline_only PROPERTIES FOLDER "tests/build")
add_test(NAME build.fiber_context_inline_only COMMAND ge_fiber_context_inline_only)
set_tests_properties(build.fiber_context_inline_only PROPERTIES LABELS "build")

# --- Interfaces under review ---------------------------------------------------------
# Usage examples of headers that have no implementation yet: compiled, not linked, so
# every compiler checks the header. Each moves to tests/unit/ once it can run.
add_library(ge_api_draft OBJECT
    api_draft/jobs_example.cpp           # F6.1
    api_draft/task_graph_example.cpp     # F6.11
    api_draft/time_example.cpp)          # F5.9
target_link_libraries(ge_api_draft PRIVATE ge::jobs ge::os ge3p::doctest ge::build_settings)
set_target_properties(ge_api_draft PROPERTIES FOLDER "tests/build")
