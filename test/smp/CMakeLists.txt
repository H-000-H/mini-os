cmake_minimum_required(VERSION 3.22)

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR arm)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(CMAKE_C_COMPILER arm-none-eabi-gcc)
set(CMAKE_CXX_COMPILER arm-none-eabi-g++)
set(CMAKE_ASM_COMPILER arm-none-eabi-gcc)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

project(mini_os_smp C CXX ASM)

get_filename_component(MINI_OS_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

set(TEST_CASES "" CACHE STRING "Comma-separated SMP test case names (empty = all)")

set(CPU_FLAGS "-mcpu=cortex-m7 -mthumb -mfloat-abi=hard -mfpu=fpv5-d16")
set(WARN_FLAGS "-Wall -Wextra -Werror")
set(OPT_FLAGS "-Os -g -ffunction-sections -fdata-sections -fno-common")

set(CMAKE_C_FLAGS "${CPU_FLAGS} ${OPT_FLAGS} ${WARN_FLAGS}")
set(CMAKE_CXX_FLAGS "${CPU_FLAGS} ${OPT_FLAGS} ${WARN_FLAGS} -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit")
set(CMAKE_ASM_FLAGS "${CPU_FLAGS} -g")
set(CMAKE_EXE_LINKER_FLAGS "${CPU_FLAGS}")

set(MINI_OS_KERNEL_SRC
    ${MINI_OS_ROOT}/src/event.c
    ${MINI_OS_ROOT}/src/mbox.c
    ${MINI_OS_ROOT}/src/memory.c
    ${MINI_OS_ROOT}/src/mpu.c
    ${MINI_OS_ROOT}/src/mutex.c
    ${MINI_OS_ROOT}/src/permission.c
    ${MINI_OS_ROOT}/src/queue.c
    ${MINI_OS_ROOT}/src/schedule.c
    ${MINI_OS_ROOT}/src/semaphore.c
    ${MINI_OS_ROOT}/src/thread.c
    ${MINI_OS_ROOT}/src/timer.c
    ${MINI_OS_ROOT}/src/topic.c
    ${MINI_OS_ROOT}/src/workqueue.c
    ${MINI_OS_ROOT}/arch/arm/cortex-m/port/port.c
    ${MINI_OS_ROOT}/arch/arm/cortex-m/port/port.S
)

add_library(mini_os_kernel STATIC
    ${MINI_OS_KERNEL_SRC}
)

target_include_directories(mini_os_kernel PUBLIC
    ${MINI_OS_ROOT}/inc
)

target_compile_definitions(mini_os_kernel PUBLIC
    CONFIG_MINI_OS_CPU_CLOCK_HZ=320000000
    CONFIG_ARCH=3
    CONFIG_MINI_OS_SMP=1
    CONFIG_MINI_OS_CPU_NUM=4
    CONFIG_MINI_OS_SMP_PER_CORE_SYSTICK=1
    CONFIG_MINI_OS_SMP_CACHE_COHERENT=1
    CONFIG_MINI_OS_USE_FPU=1
    CONFIG_MINI_OS_EVENT=1
    CONFIG_MINI_OS_TIMER=1
    CONFIG_MINI_OS_THREAD_DETACH=1
    CONFIG_MINI_OS_FIND_BY_NAME=1
    CONFIG_MINI_OS_THREAD_EDF=1
    CONFIG_MINI_OS_THREAD_DEADLINE=1
    CONFIG_MINI_OS_LONG_TIME=1
    CONFIG_MINI_OS_STACK_OVERFLOW_CHECK=1
    CONFIG_MINI_OS_PERMISSION=1
    CONFIG_MINI_OS_MPU=1
    CONFIG_MINI_OS_MPU_FLASH_BASE=0x00000000u
    CONFIG_MINI_OS_MPU_FLASH_SIZE=0x01000000u
    CONFIG_MINI_OS_WORKQUEUE=1
    CONFIG_MINI_OS_DEFAULT_IDLE_STACK_SIZE=2048
    CONFIG_MINI_OS_TIMER_THREAD_STACK_SIZE=2048
    TEST_CASES="${TEST_CASES}"
)

add_subdirectory(board)
add_subdirectory(common)
add_subdirectory(cases)
add_subdirectory(app)
