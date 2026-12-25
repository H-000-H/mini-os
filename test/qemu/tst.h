/* Shared test harness for mini-os QEMU kernel test suite. */
#ifndef MINI_OS_TST_H
#define MINI_OS_TST_H

#include "event.h"
#include "mbox.h"
#include "memory.h"
#include "mpu.h"
#include "mutex.h"
#include "permission.h"
#include "port.h"
#include "queue.h"
#include "schedule.h"
#include "semaphore.h"
#include "spinlock.h"
#include "thread.h"
#include "timer.h"
#include "topic.h"
#include "workqueue.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern int g_pass;
extern int g_fail;

static inline uint32_t tst_now_tick(void)
{
    mini_os_tick_t t = 0;
    (void)mini_os_get_tick(&t);
    return (uint32_t)t;
}

#define CHECK(name, cond)                                  \
    do                                                     \
    {                                                      \
        if (cond)                                          \
        {                                                  \
            g_pass++;                                      \
            printf("  [ok]   %s\n", (name));               \
        }                                                  \
        else                                               \
        {                                                  \
            g_fail++;                                      \
            printf("  [FAIL] %s (%s:%d)\n",                \
                   (name), __FILE__, __LINE__);            \
        }                                                  \
    } while (0)

void t00_port_and_memory(void);
void t01_thread_and_sched(void);
void t02_time_and_deadline(void);
void t03_semaphore(void);
void t04_mutex(void);
void t05_queue(void);
void t06_event(void);
void t07_timer_and_stress(void);
void t08_permission_and_ipc(void);
void t09_mpu_isolation(void);
void t10_ipi_and_workqueue(void);

#endif /* MINI_OS_TST_H */
