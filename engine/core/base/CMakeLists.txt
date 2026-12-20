# ge::build_config carries the configuration macros (GE_BUILD_*, GE_ENABLE_ASSERTS,
# GE_ENABLE_PROFILING, GE_CPU_BASELINE_*). It is public here because base's public
# headers expand them (GE_ASSERT, GE_LOG), so every target that includes them sees
# the same values (phase 1 review fix R13).
ge_add_module(base
    LAYER core
    LIBS ge::build_config)

# --- D10 CPU check (src/cpu_check.cpp) ---------------------------------------
# Compiled for baseline x86-64 and without LTO, so no AVX instruction can reach
# it, not even through inlining at link time. Source options come after the
# directory-wide -march=x86-64-v3 and -flto=thin on the command line, and the
# last one wins. Kept out of unity builds because its flags differ.
# The MSVC compatibility build cannot lower /arch per file without a D9025
# override warning, so there the check itself is built for AVX2; it is only a
# compatibility build (D2).
set(cpu_check_options "")
if(GE_COMPILER_GNU_LIKE)
    set(cpu_check_options -march=x86-64 -fno-lto)
elseif(GE_COMPILER_CLANG_CL)
    set(cpu_check_options /clang:-march=x86-64 /clang:-fno-lto)
endif()
set_source_files_properties(src/cpu_check.cpp PROPERTIES
    COMPILE_OPTIONS "${cpu_check_options}"
    SKIP_UNITY_BUILD_INCLUSION ON)
if(GE_SHARED_LIBS)
    # Inside a DLL the check runs under the loader lock: no LoadLibraryA (R18).
    set_property(SOURCE src/cpu_check.cpp APPEND PROPERTY COMPILE_DEFINITIONS GE_CPU_CHECK_IN_DLL=1)
endif()

# A static-library member nothing references is never linked, and the check
# would silently not run. Every binary that links ge_base keeps it.
if(MSVC)
    target_link_options(ge_base INTERFACE /INCLUDE:ge_cpu_check_passed)
else()
    target_link_options(ge_base INTERFACE -Wl,--undefined=ge_cpu_check_passed)
endif()
