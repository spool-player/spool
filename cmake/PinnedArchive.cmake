# Fetch one digest-pinned source archive into the shared download cache.
# GitHub release assets fail transiently (5xx, or 618 for an expired signed
# redirect), which FetchContent's own download step does not retry. Retry
# with backoff here and hand FetchContent the verified local file. CI restores
# the cache directory (SPOOL_DOWNLOAD_DIR, default build/downloads/fetchcontent)
# keyed on the pins; locally the Nix shells share one directory between
# worktrees, so concurrent configures download to their own temporary names.
function(spool_pinned_archive name url sha256 out_var)
    if(NOT "$ENV{SPOOL_DOWNLOAD_DIR}" STREQUAL "")
        file(TO_CMAKE_PATH "$ENV{SPOOL_DOWNLOAD_DIR}" directory)
    else()
        set(directory "${CMAKE_SOURCE_DIR}/build/downloads/fetchcontent")
    endif()
    # Keep the archive extension: FetchContent extracts by file name.
    string(REGEX MATCH "\\.(tar\\.gz|tar\\.xz|tar\\.bz2|tgz|zip)$" extension "${url}")
    set(archive "${directory}/${name}-${sha256}${extension}")
    if(EXISTS "${archive}")
        file(SHA256 "${archive}" actual)
        if(actual STREQUAL sha256)
            set(${out_var} "${archive}" PARENT_SCOPE)
            return()
        endif()
        file(REMOVE "${archive}")
    endif()

    string(RANDOM LENGTH 8 token)
    set(partial "${archive}.part-${token}")
    set(attempts 5)
    set(delay 5)
    foreach(attempt RANGE 1 ${attempts})
        file(DOWNLOAD "${url}" "${partial}" STATUS status LOG log
            INACTIVITY_TIMEOUT 60 TIMEOUT 600)
        list(GET status 0 code)
        if(code EQUAL 0)
            file(SHA256 "${partial}" actual)
            if(actual STREQUAL sha256)
                file(RENAME "${partial}" "${archive}")
                set(${out_var} "${archive}" PARENT_SCOPE)
                return()
            endif()
            set(status "checksum mismatch")
        endif()
        file(REMOVE "${partial}")
        if(attempt LESS attempts)
            message(STATUS "Pinned ${name} download attempt ${attempt}/${attempts} failed (${status}); "
                "retrying in ${delay}s")
            execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep ${delay})
            math(EXPR delay "${delay} * 2")
        endif()
    endforeach()
    # Keep the HTTP status but not the signed redirect URLs from the log. The
    # indented lines are preformatted, so CMake never wraps the status.
    string(REGEX MATCH "The requested URL returned error: [0-9]+" http "${log}")
    message(FATAL_ERROR "Pinned ${name} download failed after ${attempts} attempts.\n"
        "  status: ${status}\n  ${http}")
endfunction()
