function(snesrecomp_target_content_helpers target metadata)
    string(JSON _count ERROR_VARIABLE _none LENGTH "${metadata}" content_helpers)
    if(_none OR _count EQUAL 0)
        return()
    endif()
    if(ANDROID)
        message(FATAL_ERROR "Python content helpers require a desktop target")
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
        string(JSON _declaration GET "${metadata}" content_helpers ${_i})
        set(_declaration_file "${CMAKE_CURRENT_BINARY_DIR}/content-helpers/${_name}-declaration.json")
        file(GENERATE OUTPUT "${_declaration_file}" CONTENT "${_declaration}\n")
        set(_output "${CMAKE_CURRENT_BINARY_DIR}/${_name}${CMAKE_EXECUTABLE_SUFFIX}")
        add_custom_command(OUTPUT "${_output}"
            "${CMAKE_CURRENT_BINARY_DIR}/content-helpers/${_name}.json"
            COMMAND "${Python3_EXECUTABLE}" "${SNESRECOMP_FRAMEWORK_ROOT}/tools/build_content_helper.py"
                --title "${CMAKE_CURRENT_SOURCE_DIR}" --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --name "${_name}"
            DEPENDS ${_inputs} "${_declaration_file}"
                "${SNESRECOMP_FRAMEWORK_ROOT}/tools/build_content_helper.py"
                "${SNESRECOMP_FRAMEWORK_ROOT}/tools/content_helpers.py" VERBATIM)
        add_custom_target(${target}_${_name} DEPENDS "${_output}")
        add_dependencies(${target} ${target}_${_name})
    endforeach()
endfunction()
