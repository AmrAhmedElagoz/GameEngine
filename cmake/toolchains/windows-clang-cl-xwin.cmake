# Cross-compile the Windows x64 build on Linux with the pinned clang-cl, lld-link
# and llvm-lib (D2), against a Windows SDK and MSVC CRT unpacked by xwin, and run
# the tests under Wine. Used by the "windows-clang-cl-xwin" preset.
#
# This is a convenience for checking Windows code from Linux, not a replacement
# for a real Windows run: Wine differs from Windows in exactly the places phase 1
# cares about (TIB fields, SEH, fibers, crash dialogs). CI and a Windows machine
# remain the proof (cmake/KT.md).
#
# Setup (once; xwin accepts Microsoft's license for the SDK and CRT):
#   xwin --accept-license splat --use-winsysroot-style --include-debug-libs \
#        --output ~/.cache/ge-tools/winsysroot
# Override the locations with the GE_WINSYSROOT and GE_LLVM_BIN environment
# variables.

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR AMD64)

set(GE_WINSYSROOT "$ENV{GE_WINSYSROOT}")
if(NOT GE_WINSYSROOT)
    set(GE_WINSYSROOT "$ENV{HOME}/.cache/ge-tools/winsysroot")
endif()
if(NOT EXISTS "${GE_WINSYSROOT}/VC/Tools/MSVC")
    message(FATAL_ERROR "GE: no xwin sysroot at '${GE_WINSYSROOT}' (see cmake/toolchains/windows-clang-cl-xwin.cmake)")
endif()

set(GE_LLVM_BIN "$ENV{GE_LLVM_BIN}")
if(NOT GE_LLVM_BIN)
    set(GE_LLVM_BIN "/usr/lib/llvm-22/bin")
endif()

set(CMAKE_C_COMPILER   "${GE_LLVM_BIN}/clang-cl")
set(CMAKE_CXX_COMPILER "${GE_LLVM_BIN}/clang-cl")
set(CMAKE_LINKER       "${GE_LLVM_BIN}/lld-link" CACHE FILEPATH "")
set(CMAKE_AR           "${GE_LLVM_BIN}/llvm-lib" CACHE FILEPATH "")
set(CMAKE_RC_COMPILER  "${GE_LLVM_BIN}/llvm-rc"  CACHE FILEPATH "")
set(CMAKE_MT           "${GE_LLVM_BIN}/llvm-mt"  CACHE FILEPATH "")

# Headers: clang-cl's /winsysroot reads the xwin layout directly.
set(CMAKE_C_FLAGS_INIT   "/winsysroot ${GE_WINSYSROOT}")
set(CMAKE_CXX_FLAGS_INIT "/winsysroot ${GE_WINSYSROOT}")

# Libraries: xwin names the architecture folder x86_64 where lld-link's
# /winsysroot expects Microsoft's x64, so the library folders are passed
# explicitly (newest CRT and SDK versions present).
file(GLOB ge_msvc_versions LIST_DIRECTORIES true "${GE_WINSYSROOT}/VC/Tools/MSVC/*")
file(GLOB ge_sdk_versions LIST_DIRECTORIES true "${GE_WINSYSROOT}/Windows Kits/10/Lib/*")
list(SORT ge_msvc_versions COMPARE NATURAL ORDER DESCENDING)
list(SORT ge_sdk_versions COMPARE NATURAL ORDER DESCENDING)
list(GET ge_msvc_versions 0 ge_msvc)
list(GET ge_sdk_versions 0 ge_sdk)
set(ge_libpaths
    "/libpath:\"${ge_msvc}/lib/x86_64\""
    "/libpath:\"${ge_sdk}/um/x86_64\""
    "/libpath:\"${ge_sdk}/ucrt/x86_64\"")
list(JOIN ge_libpaths " " ge_libpaths)
foreach(kind EXE SHARED MODULE)
    set(CMAKE_${kind}_LINKER_FLAGS_INIT "${ge_libpaths}")
endforeach()

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)

# ctest runs the .exe files through Wine, in a prefix of its own so the user's
# ~/.wine is never touched. Mono and Gecko prompts are suppressed.
set(GE_WINEPREFIX "$ENV{HOME}/.cache/ge-tools/wineprefix")
set(CMAKE_CROSSCOMPILING_EMULATOR
    /usr/bin/env "WINEPREFIX=${GE_WINEPREFIX}" "WINEDEBUG=-all"
    "WINEDLLOVERRIDES=mscoree,mshtml=" wine)
