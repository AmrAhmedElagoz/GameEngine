cmake_minimum_required(VERSION 3.28)

project(GameEngine
    VERSION 0.1.0
    DESCRIPTION "Modern cross-platform (Windows + Ubuntu) game engine"
    LANGUAGES C CXX)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(GEOptions)
include(GEBuildConfigs)
include(GECompilerSettings)
include(GEModule)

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
