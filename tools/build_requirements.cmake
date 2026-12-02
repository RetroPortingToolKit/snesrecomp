# Called by build_game.py. CMake's process lock serializes installation into
# a shared, requirements-addressed environment without an elapsed kill limit.
file(LOCK "${VENV_DIR}.lock" GUARD PROCESS)
file(SHA256 "${REQUIREMENTS}" _wanted)
if(EXISTS "${VENV_DIR}/requirements.sha256")
    file(READ "${VENV_DIR}/requirements.sha256" _installed)
    if(_installed STREQUAL _wanted AND EXISTS "${VENV_PYTHON}")
        return()
    endif()
endif()
if(NOT EXISTS "${VENV_PYTHON}")
    execute_process(COMMAND "${BASE_PYTHON}" -B -m venv "${VENV_DIR}"
        COMMAND_ERROR_IS_FATAL ANY)
endif()
execute_process(COMMAND "${VENV_PYTHON}" -B -m pip install
    --disable-pip-version-check --cache-dir "${PIP_CACHE}"
    --requirement "${REQUIREMENTS}" COMMAND_ERROR_IS_FATAL ANY)
file(WRITE "${VENV_DIR}/requirements.sha256" "${_wanted}")
