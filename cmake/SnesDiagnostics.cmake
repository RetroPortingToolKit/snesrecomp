# One configuration property owns all forensic histories. Functional health
# counters, replay recording, mod hooks and writes remain available to players.
add_compile_definitions(SNESRECOMP_TRACE=$<BOOL:${SNESRECOMP_DEBUG_RINGS}>)
option(SNESRECOMP_GAMEPLAY_CONTROL
    "Keep gameplay TCP controls in optimized developer/review builds, without histories" OFF)
if(SNESRECOMP_GAMEPLAY_CONTROL AND NOT SNESRECOMP_BUILD_PURPOSE STREQUAL "developer")
    message(FATAL_ERROR "Gameplay TCP controls require developer purpose")
endif()
set(SNESRECOMP_CONTROL_SERVER "$<AND:$<STREQUAL:${SNESRECOMP_BUILD_PURPOSE},developer>,$<OR:${SNESRECOMP_DEBUG_RINGS},$<BOOL:${SNESRECOMP_GAMEPLAY_CONTROL}>>>")
add_compile_definitions(SNESRECOMP_CONTROL_SERVER=$<BOOL:${SNESRECOMP_CONTROL_SERVER}>)
list(APPEND SNESRECOMP_RUNNER_SOURCES
    "$<${SNESRECOMP_CONTROL_SERVER}:${SNESRECOMP_RUNNER_ROOT}/src/debug_server.c>"
    "$<${SNESRECOMP_DEBUG_RINGS}:${SNESRECOMP_RUNNER_ROOT}/src/desktop/post_mortem.c>")
if(EXISTS "${SNESRECOMP_RUNNER_ROOT}/src/emu_oracle_cmds.c")
    list(APPEND SNESRECOMP_RUNNER_SOURCES
        "$<${SNESRECOMP_DEBUG_RINGS}:${SNESRECOMP_RUNNER_ROOT}/src/emu_oracle_cmds.c>")
endif()
if(WIN32)
    list(APPEND SNESRECOMP_RUNNER_LIBRARIES
        "$<${SNESRECOMP_CONTROL_SERVER}:ws2_32>"
        "$<${SNESRECOMP_DEBUG_RINGS}:dbghelp>")
endif()
snesrecomp_source_definitions(SOURCES
        "${SNESRECOMP_RUNNER_ROOT}/src/common_rtl.c"
        "${SNESRECOMP_RUNNER_ROOT}/src/debug_server.c"
    DEFINITIONS SNESRECOMP_FRAME_FINGERPRINTS=$<BOOL:${SNESRECOMP_DEBUG_RINGS}>)
snesrecomp_source_definitions(SOURCES "${SNESRECOMP_RUNNER_ROOT}/src/ppu_dma_trace.c"
    DEFINITIONS SNESRECOMP_PPU_DMA_HISTORY=$<BOOL:${SNESRECOMP_DEBUG_RINGS}>)
snesrecomp_source_definitions(SOURCES "${SNESRECOMP_RUNNER_ROOT}/src/cpu_state.c"
    DEFINITIONS
        SNESRECOMP_DISPATCH_HISTORY=$<BOOL:${SNESRECOMP_DEBUG_RINGS}>
        SNESRECOMP_CPU_HW_DIAGNOSTICS=$<BOOL:${SNESRECOMP_DEBUG_RINGS}>)
snesrecomp_source_definitions(SOURCES "${SNESRECOMP_RUNNER_ROOT}/src/common_cpu_infra.c"
    DEFINITIONS
        SNESRECOMP_FUNC_SNAPSHOT=$<BOOL:${SNESRECOMP_DEBUG_RINGS}>
        SNESRECOMP_STACK_BALANCE_DIAGNOSTICS=$<BOOL:${SNESRECOMP_DEBUG_RINGS}>
        SNESRECOMP_BOOT_WATCHDOG_DIAGNOSTICS=$<BOOL:${SNESRECOMP_DEBUG_RINGS}>)
snesrecomp_source_definitions(SOURCES "${SNESRECOMP_RUNNER_ROOT}/src/snes/apu.c"
    DEFINITIONS SNESRECOMP_SPC_DIAGNOSTICS=$<BOOL:${SNESRECOMP_DEBUG_RINGS}>)
snesrecomp_source_definitions(SOURCES "${SNESRECOMP_RUNNER_ROOT}/src/audio_trace.c"
    DEFINITIONS SNESRECOMP_AUDIO_TRACE_HISTORY=$<IF:${SNESRECOMP_DEBUG_RINGS},2,0>)

# A private optimized panel needs controls, never the forensic server or rings.
list(APPEND SNESRECOMP_RUNNER_SOURCES
    "$<$<BOOL:${SNESRECOMP_PRIVATE_REVIEW}>:${SNESRECOMP_RUNNER_ROOT}/src/desktop/review_control.c>")
snesrecomp_source_definitions(SOURCES
        "${SNESRECOMP_RUNNER_ROOT}/src/desktop/host_main.c"
        "${SNESRECOMP_RUNNER_ROOT}/src/desktop/review_control.c"
        "${SNESRECOMP_RUNNER_ROOT}/src/snes/cx4.c"
        "${SNESRECOMP_RUNNER_ROOT}/src/snes/superfx.c"
    DEFINITIONS SNESRECOMP_PRIVATE_REVIEW=$<BOOL:${SNESRECOMP_PRIVATE_REVIEW}>)
