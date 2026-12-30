CMAKE_MINIMUM_REQUIRED (VERSION 3.18)

set(EXECUTABLE_OUTPUT_PATH ${PROJECT_BINARY_DIR}/Release)

# Treat warnings as errors
# set(CMAKE_COMPILE_WARNING_AS_ERROR ON)
include_directories(${CMAKE_CURRENT_LIST_DIR})

add_subdirectory(decimation)
add_subdirectory(interpolation)

set(COMMON_IQPLAYER_SOURCE
    _main.c
    crt0.s
    afe_pipeline.c
    dfe.c
    l1-trace.c
    receiver.c
    transmitter.c
    vspa_memorymap.c
    phytimer.c
    proxy_data.c
    tdd.c
    nco_correlator.sx
    nco_mixer.sx
    tone_generator.sx
)

# CMake does not recognize .sx as assembly, only .s or .asm
set_source_files_properties(
    crt0.s
    nco_correlator.sx
    nco_mixer.sx
    tone_generator.sx
    PROPERTIES LANGUAGE C
)

set(LA9310_LINKER_SCRIPT ${PROJECT_SOURCE_DIR}/LCF/la9310_iqplayer.lcf)
set(COMMON_LINK_OPTIONS -mem ${LA9310_LINKER_SCRIPT} -nostartup-files)

add_executable(limesdr-micro-iqplayer
    ${COMMON_IQPLAYER_SOURCE}
)

target_link_options(limesdr-micro-iqplayer PUBLIC ${COMMON_LINK_OPTIONS}
    LINKER:-Map,${EXECUTABLE_OUTPUT_PATH}/limesdr-micro-iqplayer.map
)
target_link_libraries(limesdr-micro-iqplayer PUBLIC
    vspa-kernel
    vspa-sdk
    decimator
    interpolator
)
set_target_properties(limesdr-micro-iqplayer PROPERTIES LINK_DEPENDS ${LA9310_LINKER_SCRIPT})

# Build for sample rates above 122.88 MS/s: no decimation and interpolation, Tx samples read from host memory on two DMA
# channels (fw_config.h, VSPA_HIGH_RATE)
add_executable(limesdr-micro-iqplayer-hr
    ${COMMON_IQPLAYER_SOURCE}
)
target_compile_definitions(limesdr-micro-iqplayer-hr PRIVATE VSPA_HIGH_RATE)
target_link_options(limesdr-micro-iqplayer-hr PUBLIC ${COMMON_LINK_OPTIONS}
    LINKER:-Map,${EXECUTABLE_OUTPUT_PATH}/limesdr-micro-iqplayer-hr.map
)
target_link_libraries(limesdr-micro-iqplayer-hr PUBLIC
    vspa-kernel
    vspa-sdk
)
set_target_properties(limesdr-micro-iqplayer-hr PROPERTIES LINK_DEPENDS ${LA9310_LINKER_SCRIPT})

# High rate build with two Rx pipes, Rx samples packed to 12 bits for the host, Rx only (fw_config.h, VSPA_RX_PACK12)
add_executable(limesdr-micro-iqplayer-hr2rx
    ${COMMON_IQPLAYER_SOURCE}
)
target_compile_definitions(limesdr-micro-iqplayer-hr2rx PRIVATE VSPA_HIGH_RATE VSPA_RX_PACK12)
target_link_options(limesdr-micro-iqplayer-hr2rx PUBLIC ${COMMON_LINK_OPTIONS}
    LINKER:-Map,${EXECUTABLE_OUTPUT_PATH}/limesdr-micro-iqplayer-hr2rx.map
)
target_link_libraries(limesdr-micro-iqplayer-hr2rx PUBLIC
    vspa-kernel
    vspa-sdk
)
set_target_properties(limesdr-micro-iqplayer-hr2rx PROPERTIES LINK_DEPENDS ${LA9310_LINKER_SCRIPT})
