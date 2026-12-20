# Every folder here is one test binary: tests/unit/<name>/*.cpp -> ge_test_<name>,
# linked with ge::<name> when that module exists (cmake/GETesting.cmake).
# A folder with its own CMakeLists.txt is added as a subdirectory instead, for
# tests that need extra libraries or definitions.

file(GLOB children LIST_DIRECTORIES true RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/*")
list(SORT children)
foreach(child IN LISTS children)
    if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/${child}")
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${child}/CMakeLists.txt")
            add_subdirectory(${child})
        else()
            ge_add_test(${child} DIR "${CMAKE_CURRENT_SOURCE_DIR}/${child}")
        endif()
    endif()
endforeach()
