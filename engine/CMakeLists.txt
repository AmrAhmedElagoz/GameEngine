# Engine modules, listed in dependency order (each module after everything it
# uses). ge_add_module() rejects upward dependencies; see cmake/GEModule.cmake.

# Core foundation: used by every layer, OS-free.
add_subdirectory(core/base)

# Layer 0: platform
add_subdirectory(platform/os)
add_subdirectory(platform/rhi)
if(GE_RHI_VULKAN)
    add_subdirectory(platform/rhi_vulkan)
endif()
if(GE_RHI_D3D12)
    add_subdirectory(platform/rhi_d3d12)
endif()
if(GE_RHI_NULL)
    add_subdirectory(platform/rhi_null)
endif()

# Layer 1: core (modules that need platform services)
add_subdirectory(core/jobs)
add_subdirectory(core/reflection)
add_subdirectory(core/serialization)
add_subdirectory(core/ecs)

# Layer 2: resources
add_subdirectory(resources/vfs)
add_subdirectory(resources/assets)
add_subdirectory(resources/streaming)
add_subdirectory(resources/hotreload)

# Layer 3: engine systems
add_subdirectory(systems/renderer)
add_subdirectory(systems/physics)
add_subdirectory(systems/animation)
add_subdirectory(systems/audio)
add_subdirectory(systems/ai)
add_subdirectory(systems/network)
add_subdirectory(systems/ui)
add_subdirectory(systems/world)
add_subdirectory(systems/debug)

# Layer 4: gameplay
add_subdirectory(gameplay/framework)
add_subdirectory(gameplay/abilities)
add_subdirectory(gameplay/scripting)
add_subdirectory(gameplay/scripting_csharp)
add_subdirectory(gameplay/scripting_lua)
add_subdirectory(gameplay/visual_scripting)
add_subdirectory(gameplay/runtime)
