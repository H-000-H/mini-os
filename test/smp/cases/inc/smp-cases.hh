#pragma once

namespace smp_test::cases
{
    void case_smp_bringup();
    void case_ipi_cross_core();
    void case_workqueue_cross_core();
    void case_spinlock_basic();
    void case_mutex_basic_race();
    void case_thread_storm_locks();
    void case_mutex_pi_chain_smp();
    void case_sem_queue_event_storm();
    void case_mbox_topic_perm_storm();
    void case_sched_migrate_dl();
    void case_memory_heap_timer_storm();
    void case_teardown_kill_race();
}
