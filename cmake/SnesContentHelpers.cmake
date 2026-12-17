function(snesrecomp_target_content_helpers target metadata)
    string(JSON _count ERROR_VARIABLE _none LENGTH "${metadata}" content_helpers)
    if(_none OR _count EQUAL 0)
        return()
    endif()
    if(ANDROID)
        # Frozen host utilities accompany desktop distributions. Mobile
        # frontends use their existing native import hooks.
        return()
    endif()
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    math(EXPR _last "${_count} - 1")
    foreach(_i RANGE 0 ${_last})
        string(JSON _name GET "${metadata}" content_helpers ${_i} name)
        string(JSON _entry GET "${metadata}" content_helpers ${_i} entry)
        if(NOT _name MATCHES "^[A-Za-z0-9_-]+$" OR IS_ABSOLUTE "${_entry}" OR
           _entry MATCHES "(^|/)\\.\\.(/|$)" OR _entry MATCHES "[\\\\:]" OR
           NOT _entry MATCHES "\\.py$")
            message(FATAL_ERROR "Invalid declared content helper")
        endif()
        get_filename_component(_source_dir "${CMAKE_CURRENT_SOURCE_DIR}/${_entry}" DIRECTORY)
        file(GLOB_RECURSE _inputs CONFIGURE_DEPENDS "${_source_dir}/*.py")
        string(JSON _compression ERROR_VARIABLE _no_compression GET "${metadata}" content_helpers ${_i} compression)
        if(NOT _no_compression AND _compression)
            set(_core "${SNESRECOMP_FRAMEWORK_ROOT}/external/shared-cores/recomp-compression-core")
            file(GLOB _decoder_sources CONFIGURE_DEPENDS "${_core}/tools/*.py"
                "${_core}/python/*.py" "${_core}/src/*.rs")
            list(APPEND _inputs ${_decoder_sources} "${_core}/Cargo.lock" "${_core}/Cargo.toml" "${_core}/LICENSE")
        endif()
        string(JSON _data_count ERROR_VARIABLE _no_data LENGTH "${metadata}" content_helpers ${_i} data)
        if(NOT _no_data AND _data_count GREATER 0)
            math(EXPR _last_data "${_data_count} - 1")
            foreach(_d RANGE 0 ${_last_data})
                string(JSON _path GET "${metadata}" content_helpers ${_i} data ${_d} path)
                string(JSON _source ERROR_VARIABLE _title_source GET "${metadata}" content_helpers ${_i} data ${_d} source)
                if(_source STREQUAL "engine")
                    list(APPEND _inputs "${SNESRECOMP_FRAMEWORK_ROOT}/${_path}")
                else()
                    list(APPEND _inputs "${CMAKE_CURRENT_SOURCE_DIR}/${_path}")
                endif()
            endforeach()
        endif()
        string(JSON _declaration GET "${metadata}" content_helpers ${_i})
        set(_declaration_file "${CMAKE_CURRENT_BINARY_DIR}/content-helpers/${_name}-declaration.json")
        file(GENERATE OUTPUT "${_declaration_file}" CONTENT "${_declaration}\n")
        set(_output "${CMAKE_CURRENT_BINARY_DIR}/${_name}${CMAKE_EXECUTABLE_SUFFIX}")
        add_custom_command(OUTPUT "${_output}"
            "${CMAKE_CURRENT_BINARY_DIR}/content-helpers/${_name}.json"
            COMMAND "${Python3_EXECUTABLE}" "${SNESRECOMP_FRAMEWORK_ROOT}/tools/build_content_helper.py"
                --title "${CMAKE_CURRENT_SOURCE_DIR}" --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --name "${_name}"
                --declaration "${_declaration_file}"
            DEPENDS ${_inputs} "${_declaration_file}"
                "${SNESRECOMP_FRAMEWORK_ROOT}/tools/build_content_helper.py"
                "${SNESRECOMP_FRAMEWORK_ROOT}/tools/content_helpers.py" VERBATIM)
        add_custom_target(${target}_${_name} DEPENDS "${_output}")
        add_dependencies(${target} ${target}_${_name})
    endforeach()
endfunction()
