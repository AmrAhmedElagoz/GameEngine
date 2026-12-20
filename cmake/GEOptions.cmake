# Top-level build switches.

option(GE_BUILD_EDITOR  "Build the editor"                                  ON)
option(GE_BUILD_TOOLS   "Build command-line tools (header tool, cooker...)" ON)
option(GE_BUILD_TESTS   "Build unit, functional and performance tests"      ON)
option(GE_BUILD_SAMPLES "Build the sample games"                            ON)

# RHI backends. Vulkan is primary on both OSes; D3D12 is an optional second
# backend on Windows; the null backend serves dedicated servers and tests.
option(GE_RHI_VULKAN "Build the Vulkan RHI backend" ON)
option(GE_RHI_NULL   "Build the null RHI backend"   ON)
if(WIN32)
    option(GE_RHI_D3D12 "Build the D3D12 RHI backend" OFF)
else()
    set(GE_RHI_D3D12 OFF CACHE BOOL "D3D12 is Windows-only" FORCE)
endif()

set(GE_CXX_STANDARD 20 CACHE STRING "C++ standard (20 or 23)")
set_property(CACHE GE_CXX_STANDARD PROPERTY STRINGS 20 23)

# Semicolon-separated list, e.g. "address;undefined" or "thread". GCC/Clang only.
set(GE_SANITIZERS "" CACHE STRING "Sanitizers to enable (address;undefined | thread)")
