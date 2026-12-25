set(APP_TARGET_NAME mini_os_smp_renode)

set(APP_COMPONENT_INC
    ${CMAKE_CURRENT_SOURCE_DIR}/inc
)

set(APP_COMPONENT_HEADS
    ${CMAKE_CURRENT_SOURCE_DIR}/inc/app-runner.hh
)

set(APP_COMPONENT_SRC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app-runner.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/main.cc
)

add_executable(${APP_TARGET_NAME}
    ${APP_COMPONENT_SRC}
    ${APP_COMPONENT_HEADS}
)

target_include_directories(${APP_TARGET_NAME} PRIVATE
    ${APP_COMPONENT_INC}
)

target_link_libraries(${APP_TARGET_NAME} PRIVATE
    cases_component
    common_component
    board_component
    mini_os_kernel
    m
)

set(SMP_LINKER_SCRIPT "${CMAKE_SOURCE_DIR}/board/ld/s32k388.ld")

target_link_options(${APP_TARGET_NAME} PRIVATE
    -T${SMP_LINKER_SCRIPT}
    -Wl,--gc-sections
    -Wl,-Map=${CMAKE_BINARY_DIR}/${APP_TARGET_NAME}.map
    --specs=nano.specs
    --specs=nosys.specs
    -nostartfiles
    -Wl,-e,Reset_Handler
)

set_target_properties(${APP_TARGET_NAME} PROPERTIES
    LINK_DEPENDS "${SMP_LINKER_SCRIPT}"
)
