cmake_minimum_required(VERSION 3.28)

project(GameEngine
    VERSION 0.1.0
    DESCRIPTION "Modern cross-platform (Windows + Ubuntu) game engine"
    LANGUAGES C CXX)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Assembly: the D11 fiber switch, the F1.6 per-fiber accessor fallback and the
# vendored fcontext files. Enabled here because a language must be enabled in the
# highest directory that uses it. clang-cl assembles .S files itself; MSVC has no
# such mode and uses ml64 with .asm files. Not llvm-ml: it turns a label's address
# (lea rcx, label) into a 32-bit absolute one, which cannot link into a 64-bit
# image (seen with LLVM 22.1.8 on make_x86_64_ms_pe_masm.asm).
if(MSVC AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    enable_language(ASM_MASM)
else()
    enable_language(ASM)
endif()

include(GEOptions)
include(GEBuildConfigs)
include(GECompilerSettings)
include(GEModule)

# After GECompilerSettings: the directory-scope codegen flags must reach the
# dependencies (D1, R12).
add_subdirectory(third_party)

# Layers are added bottom-up so every dependency is defined before its users.
add_subdirectory(engine)      # platform -> core -> resources -> systems -> gameplay

if(GE_BUILD_TOOLS)
    add_subdirectory(tools)   # header tool, shader compiler, asset pipeline, cooker
endif()

if(GE_BUILD_EDITOR)
    add_subdirectory(editor)
endif()

add_subdirectory(plugins)
add_subdirectory(apps)        # game launcher, editor executable, dedicated server

if(GE_BUILD_SAMPLES)
    add_subdirectory(samples)
endif()

if(GE_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
