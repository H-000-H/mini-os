set(COMMON_COMPONENT_NAME common_component)

set(COMMON_COMPONENT_INC
    ${CMAKE_CURRENT_SOURCE_DIR}/inc
)

set(COMMON_COMPONENT_HEADS
    ${CMAKE_CURRENT_SOURCE_DIR}/inc/log.hh
    ${CMAKE_CURRENT_SOURCE_DIR}/inc/harness.hh
)

set(COMMON_COMPONENT_SRC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/log.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/harness.cc
)

add_library(${COMMON_COMPONENT_NAME} STATIC
    ${COMMON_COMPONENT_SRC}
    ${COMMON_COMPONENT_HEADS}
)

target_include_directories(${COMMON_COMPONENT_NAME} PUBLIC
    ${COMMON_COMPONENT_INC}
)

target_link_libraries(${COMMON_COMPONENT_NAME} PUBLIC
    board_component
    mini_os_kernel
)
