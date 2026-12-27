cmake_minimum_required(VERSION 3.22)

# Standalone mini-os kernel test suite on QEMU mps2-an500 (Cortex-M7).
set(CMAKE_C_STANDARD 11)
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR arm)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(MINI_OS_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." CACHE PATH "lib/mini-os root")

set(CMAKE_C_COMPILER arm-none-eabi-gcc)
set(CMAKE_ASM_COMPILER arm-none-eabi-gcc)

project(mini_os_qemu C ASM)

set(CPU_FLAGS "-mcpu=cortex-m7 -mthumb -mfloat-abi=hard -mfpu=fpv5-d16")
set(CMAKE_C_FLAGS "${CPU_FLAGS} -Os -g -Wall -Wextra -ffunction-sections -fdata-sections -fno-common")
set(CMAKE_ASM_FLAGS "${CPU_FLAGS} -g")
set(CMAKE_EXE_LINKER_FLAGS "${CPU_FLAGS} -T${CMAKE_CURRENT_LIST_DIR}/mps2_an500.ld -Wl,--gc-sections -Wl,-Map=mini_os_qemu.map --specs=nano.specs --specs=nosys.specs -nostartfiles -Wl,-e,Reset_Handler")

set(TEST_PHASES "" CACHE STRING "Comma-separated phase IDs to run, e.g. 00,03,07 (empty = all)")

add_definitions(
    -DMINI_OS_CPU_CLOCK_HZ=25000000
    -DCONFIG_ARCH=3
    -DCONFIG_MINI_OS_USE_FPU=1
    -DCONFIG_MINI_OS_EVENT=1
    -DCONFIG_MINI_OS_TIMER=1
    -DCONFIG_MINI_OS_THREAD_DETACH=1
    -DCONFIG_MINI_OS_TIME_SLICE=1
    -DCONFIG_MINI_OS_FIND_BY_NAME=1
    -DCONFIG_MINI_OS_THREAD_EDF=1
    -DCONFIG_MINI_OS_THREAD_DEADLINE=1
    -DCONFIG_MINI_OS_LONG_TIME=1
    -DCONFIG_MINI_OS_STACK_OVERFLOW_CHECK=1
    -DCONFIG_MINI_OS_PERMISSION=1
    -DCONFIG_MINI_OS_MPU=1
    -DCONFIG_MINI_OS_WORKQUEUE=1
    -DCONFIG_MINI_OS_TICKLESS_IDLE=1
    -DTEST_PHASES="${TEST_PHASES}"
)

include_directories(${MINI_OS_ROOT}/inc ${CMAKE_CURRENT_LIST_DIR})

add_executable(mini_os_qemu
    board.c
    main.c
    t00_port_and_memory.c
    t01_thread_and_sched.c
    t02_time_and_deadline.c
    t03_semaphore.c
    t04_mutex.c
    t05_queue.c
    t06_event.c
    t07_timer_and_stress.c
    t08_permission_and_ipc.c
    t09_mpu_isolation.c
    t10_ipi_and_workqueue.c
    ${MINI_OS_ROOT}/src/memory.c
    ${MINI_OS_ROOT}/src/queue.c
    ${MINI_OS_ROOT}/src/schedule.c
    ${MINI_OS_ROOT}/src/thread.c
    ${MINI_OS_ROOT}/src/mutex.c
    ${MINI_OS_ROOT}/src/semaphore.c
    ${MINI_OS_ROOT}/src/event.c
    ${MINI_OS_ROOT}/src/timer.c
    ${MINI_OS_ROOT}/src/permission.c
    ${MINI_OS_ROOT}/src/topic.c
    ${MINI_OS_ROOT}/src/mbox.c
    ${MINI_OS_ROOT}/src/mpu.c
    ${MINI_OS_ROOT}/src/workqueue.c
    ${MINI_OS_ROOT}/arch/arm/cortex-m/port/port.c
    ${MINI_OS_ROOT}/arch/arm/cortex-m/port/port.S
)

target_link_libraries(mini_os_qemu m)
set_target_properties(mini_os_qemu PROPERTIES
    LINK_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/mps2_an500.ld")
