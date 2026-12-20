# Executables. Editor and Server are targets, not build configurations.
add_subdirectory(game)
if(GE_BUILD_EDITOR)
    add_subdirectory(editor)
endif()
if(GE_RHI_NULL)
    add_subdirectory(server)
endif()
