include_guard(GLOBAL)

# Settings that belong to single engine source files rather than to a target:
#
#   snesrecomp_source_definitions(SOURCES <file>... DEFINITIONS <def>...)
#
# CMake keeps source file properties per directory: only targets created in the
# directory that sets them are compiled with them. The engine is loaded once
# per configure, so a title nested in a derived title's project (TITLE_BUILD.md
# "base_title") would otherwise compile the same engine sources without any of
# them -- mostly silently, on the fallbacks in the code. Every definition is
# therefore also recorded, and snesrecomp_apply_source_definitions() gives the
# calling directory the ones it does not have yet. SnesGame.cmake does that for
# every directory that includes it and snesrecomp_add_game() for every
# directory that creates a title.
function(snesrecomp_source_definitions)
    cmake_parse_arguments(SRC "" "" "SOURCES;DEFINITIONS" ${ARGN})
    if(SRC_UNPARSED_ARGUMENTS OR NOT SRC_SOURCES OR NOT SRC_DEFINITIONS)
        message(FATAL_ERROR "snesrecomp_source_definitions: SOURCES <file>... DEFINITIONS <def>...")
    endif()
    foreach(_source IN LISTS SRC_SOURCES)
        # A relative path would name another file in another directory.
        if(NOT IS_ABSOLUTE "${_source}")
            message(FATAL_ERROR "snesrecomp_source_definitions: not an absolute path: ${_source}")
        endif()
        get_property(_known GLOBAL PROPERTY SNESRECOMP_DEFINED_SOURCES)
        if(NOT _source IN_LIST _known)
            set_property(GLOBAL APPEND PROPERTY SNESRECOMP_DEFINED_SOURCES "${_source}")
        endif()
        get_property(_recorded GLOBAL PROPERTY "SNESRECOMP_SOURCE_DEFINITIONS:${_source}")
        foreach(_definition IN LISTS SRC_DEFINITIONS)
            if(NOT _definition IN_LIST _recorded)
                set_property(GLOBAL APPEND PROPERTY
                    "SNESRECOMP_SOURCE_DEFINITIONS:${_source}" "${_definition}")
            endif()
        endforeach()
    endforeach()
    snesrecomp_apply_source_definitions()
endfunction()

function(snesrecomp_apply_source_definitions)
    get_property(_sources GLOBAL PROPERTY SNESRECOMP_DEFINED_SOURCES)
    foreach(_source IN LISTS _sources)
        get_property(_recorded GLOBAL PROPERTY "SNESRECOMP_SOURCE_DEFINITIONS:${_source}")
        get_property(_present SOURCE "${_source}" PROPERTY COMPILE_DEFINITIONS)
        foreach(_definition IN LISTS _recorded)
            if(NOT _definition IN_LIST _present)
                set_property(SOURCE "${_source}" APPEND PROPERTY
                    COMPILE_DEFINITIONS "${_definition}")
            endif()
        endforeach()
    endforeach()
endfunction()
