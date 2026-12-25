set(CASES_COMPONENT_NAME cases_component)

set(CASES_COMPONENT_INC
    ${CMAKE_CURRENT_SOURCE_DIR}/inc
)

set(CASES_COMPONENT_HEADS
    ${CMAKE_CURRENT_SOURCE_DIR}/inc/case-registry.hh
    ${CMAKE_CURRENT_SOURCE_DIR}/inc/smp-cases.hh
)

set(CASES_COMPONENT_SRC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/case-bringup-and-ipi.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/case-basic-contention.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/case-heavy-lock-storm.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/case-ipc-race.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/case-sched-migrate-dl.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/case-teardown-and-memory.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/case-registry.cc
)

add_library(${CASES_COMPONENT_NAME} STATIC
    ${CASES_COMPONENT_SRC}
    ${CASES_COMPONENT_HEADS}
)

target_include_directories(${CASES_COMPONENT_NAME} PUBLIC
    ${CASES_COMPONENT_INC}
)

target_link_libraries(${CASES_COMPONENT_NAME} PUBLIC
    common_component
    board_component
    mini_os_kernel
)
