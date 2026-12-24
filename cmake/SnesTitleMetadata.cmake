include_guard(GLOBAL)
# Checks of title.json fields that become folder names or compiled strings
# (snesrecomp_add_game). Kept apart so tests run them with cmake -P.

# One string of title.json: no ';' (splits CMake lists, so a definition or path
# silently loses its tail), no '$' (expanded by the build tool or a generator
# expression) and no control character.
function(_snesrecomp_check_metadata_string metadata path value)
    set(_rule "title metadata strings must not contain ';', '$' or control characters")
    if(value MATCHES "[;$]")
        message(FATAL_ERROR "${metadata}: ${path} contains '${CMAKE_MATCH_0}'; ${_rule}")
    endif()
    foreach(_code RANGE 1 32)
        if(_code EQUAL 32)
            set(_code 127)
        endif()
        string(ASCII ${_code} _char)
        string(FIND "${value}" "${_char}" _at)
        if(NOT _at EQUAL -1)
            message(FATAL_ERROR "${metadata}: ${path} contains control character ${_code}; ${_rule}")
        endif()
    endforeach()
endfunction()

# The rule above for every string and key of the document, at any depth, so a
# field added later is covered too. Further arguments: the path walked so far.
function(_snesrecomp_check_metadata_strings metadata json)
    list(JOIN ARGN "." _path)
    string(JSON _type ERROR_VARIABLE _error TYPE "${json}" ${ARGN})
    if(_error)
        message(FATAL_ERROR "${metadata}: ${_error}")
    endif()
    if(_type STREQUAL "STRING")
        string(JSON _value GET "${json}" ${ARGN})
        _snesrecomp_check_metadata_string("${metadata}" "${_path}" "${_value}")
        return()
    elseif(NOT _type MATCHES "^(OBJECT|ARRAY)$")
        return()
    endif()
    string(JSON _count LENGTH "${json}" ${ARGN})
    if(_count EQUAL 0)
        return()
    endif()
    math(EXPR _last "${_count} - 1")
    foreach(_index RANGE ${_last})
        set(_member "${_index}")
        if(_type STREQUAL "OBJECT")
            string(JSON _member MEMBER "${json}" ${ARGN} ${_index})
            _snesrecomp_check_metadata_string("${metadata}" "a key in '${_path}'" "${_member}")
        endif()
        _snesrecomp_check_metadata_strings("${metadata}" "${json}" ${ARGN} "${_member}")
    endforeach()
endfunction()

# data_dir: one portable folder name that is not a Windows device name and
# not one of the folders the executable itself keeps beside it.
function(_snesrecomp_check_data_dir metadata name)
    string(TOUPPER "${name}" _upper)
    string(REGEX REPLACE "\\..*$" "" _stem "${_upper}")
    if(NOT name MATCHES "^[A-Za-z0-9][A-Za-z0-9_.-]*$" OR name MATCHES "\\.$" OR
       _stem MATCHES "^(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9]|CONIN\\$|CONOUT\\$)$" OR
       _upper MATCHES "^(SAVES|MODS|LOGS|ASSETS|SHADERS|FONTS|IMG)$")
        message(FATAL_ERROR "${metadata}: data_dir must be one folder name, not a device name "
            "(CON, NUL, COM1, ...) or a folder the executable keeps (saves, mods, logs, assets): '${name}'")
    endif()
endfunction()

# A folder of this title: below its own directory, never beside or above it.
function(_snesrecomp_check_inside_path metadata field value)
    if(value STREQUAL "" OR value MATCHES "^[/\\\\~]" OR value MATCHES ":" OR
       value MATCHES "(^|[/\\\\])\\.\\.([/\\\\]|$)")
        message(FATAL_ERROR "${metadata}: ${field} must be a path inside this title (no '..', "
            "not absolute): '${value}'")
    endif()
endfunction()

# Text compiled into a string definition and passed through CMake lists:
# printable ASCII without quotes, backslashes, ';' or '$'.
function(_snesrecomp_check_title_text metadata field value)
    if(value MATCHES "[^ -~]" OR value MATCHES "[\"\\\\;$]")
        message(FATAL_ERROR "${metadata}: ${field} must be printable ASCII without quotes, "
            "backslashes, ';' or '$'")
    endif()
endfunction()

# The manifest texts under <catalog>/packages as C string arrays: appends their
# definitions to <code_var> and sets <count_var>. A change reconfigures.
function(_snesrecomp_embed_manifests catalog name code_var count_var)
    set(_code "${${code_var}}")
    set(_watch CONFIGURE_DEPENDS)
    if(CMAKE_SCRIPT_MODE_FILE)
        set(_watch "")
    endif()
    file(GLOB _manifests ${_watch} "${catalog}/packages/*/*/manifest.toml")
    list(SORT _manifests)
    set(_table "")
    set(_count 0)
    foreach(_manifest IN LISTS _manifests)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_manifest}")
        file(READ "${_manifest}" _hex HEX)
        string(REGEX REPLACE "(..)" "'\\\\x\\1'," _bytes "${_hex}")
        string(APPEND _code "const char ${name}_${_count}[] = {${_bytes}0};\n")
        string(APPEND _table "${name}_${_count}, ")
        math(EXPR _count "${_count} + 1")
    endforeach()
    # Never empty: C++ has no zero-length arrays.
    string(APPEND _code "const char *const ${name}[] = {${_table}nullptr};\n")
    set(${code_var} "${_code}" PARENT_SCOPE)
    set(${count_var} ${_count} PARENT_SCOPE)
endfunction()

# builtin_mods (optional): the catalog of every built-in mod this executable's
# code implements, when the title offers fewer of them. Those in `program` and
# not in `offered` (the title's own catalog) do not exist for this executable
# (mod_runtime.h snes_mod_runtime_set_builtin_offer_c).
function(_snesrecomp_write_builtin_offer output program offered)
    set(_code "")
    _snesrecomp_embed_manifests("${program}" program _code _program_count)
    _snesrecomp_embed_manifests("${offered}" offered _code _offered_count)
    if(_program_count EQUAL 0)
        message(FATAL_ERROR "builtin_mods: no manifest under ${program}/packages")
    endif()
    file(CONFIGURE OUTPUT "${output}" CONTENT
"// Generated from title.json builtin_mods and mods (SnesTitleMetadata.cmake).
#include \"mod_runtime.h\"
namespace {
@_code@const int declared = snes_mod_runtime_set_builtin_offer_c(program, @_program_count@, offered, @_offered_count@);
}
" @ONLY)
endfunction()
