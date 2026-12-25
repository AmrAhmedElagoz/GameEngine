# Fetched dependencies (D1): configure-time checks, never a download.
#
# scripts/deps.py fetches each "fetched" entry of third_party/deps.lock into
# third_party/_src/<name>/, verifies its tree hash and writes a stamp file
# (.ge-dep.json) with the commit and hashes (upstream, and patched if the entry has
# patches). Configure only compares that stamp
# with the lock: a missing or outdated dependency stops the configure step with
# the command to run. Nothing reaches the network here.

set(GE_DEPS_LOCK "${CMAKE_CURRENT_LIST_DIR}/../deps.lock")
set(GE_DEPS_SRC "${CMAKE_CURRENT_LIST_DIR}/../_src")
cmake_path(NORMAL_PATH GE_DEPS_LOCK)
cmake_path(NORMAL_PATH GE_DEPS_SRC)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GE_DEPS_LOCK}")

# ge_dep_source_dir(<name> <out_var>)
# Sets <out_var> to the verified source directory of fetched dependency <name>.
function(ge_dep_source_dir name out_var)
    file(READ "${GE_DEPS_LOCK}" lock)
    string(JSON count LENGTH "${lock}" dependencies)
    math(EXPR last "${count} - 1")
    set(commit "")
    foreach(i RANGE ${last})
        string(JSON dep_name GET "${lock}" dependencies ${i} name)
        if(dep_name STREQUAL name)
            string(JSON commit GET "${lock}" dependencies ${i} commit)
            string(JSON tree GET "${lock}" dependencies ${i} tree_sha256)
            string(JSON version GET "${lock}" dependencies ${i} version)
            # Only entries with patches have it; the tree on disk is the patched one.
            string(JSON patched ERROR_VARIABLE no_patches GET "${lock}" dependencies ${i} patched_tree_sha256)
            if(no_patches)
                set(patched "")
            endif()
        endif()
    endforeach()
    if(NOT commit)
        message(FATAL_ERROR "GE: '${name}' is not a dependency in third_party/deps.lock")
    endif()

    set(dir "${GE_DEPS_SRC}/${name}")
    set(stamp_file "${dir}/.ge-dep.json")
    set(fix "Run: python3 scripts/deps.py fetch")
    if(NOT EXISTS "${stamp_file}")
        message(FATAL_ERROR "GE: dependency '${name}' ${version} is not fetched. ${fix}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${stamp_file}")
    file(READ "${stamp_file}" stamp)
    string(JSON stamp_commit GET "${stamp}" commit)
    string(JSON stamp_tree GET "${stamp}" tree_sha256)
    string(JSON stamp_patched ERROR_VARIABLE stamp_unpatched GET "${stamp}" patched_tree_sha256)
    if(stamp_unpatched)
        set(stamp_patched "")
    endif()
    if(NOT stamp_commit STREQUAL commit OR NOT stamp_tree STREQUAL tree OR NOT stamp_patched STREQUAL patched)
        message(FATAL_ERROR "GE: dependency '${name}' on disk is not the version in deps.lock "
            "(${version}, ${commit}). ${fix}")
    endif()
    set(${out_var} "${dir}" PARENT_SCOPE)
endfunction()
