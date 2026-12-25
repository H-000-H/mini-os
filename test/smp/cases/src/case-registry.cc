#include "case-registry.hh"
#include "smp-cases.hh"

namespace smp_test::cases
{
    namespace
    {
        const CaseEntry s_cases[] = {
            {"case_smp_bringup", "4-core MC_ME bringup, MSCM IDs, MPU & sentinel init", case_smp_bringup},
            {"case_ipi_cross_core", "MSCM directed IRQ IPI mailbox ring across all 4 cores", case_ipi_cross_core},
            {"case_workqueue_cross_core", "4-core lock-free MPSC bottom-half workqueue dispatch", case_workqueue_cross_core},
            {"case_spinlock_basic", "Basic 4-core spinlock & hierarchical SMP lock conflict", case_spinlock_basic},
            {"case_mutex_basic_race", "Basic 4-core mutex & recursive mutex contention", case_mutex_basic_race},
            {"case_thread_storm_locks", "32-thread heavy lock storm + FPU + heap across 4 cores", case_thread_storm_locks},
            {"case_mutex_pi_chain_smp", "Cross-core transitive mutex PI chain + timeout restore", case_mutex_pi_chain_smp},
            {"case_sem_queue_event_storm", "24-thread MPMC queue + counting sem + event ring storm", case_sem_queue_event_storm},
            {"case_mbox_topic_perm_storm", "16-thread topic/mbox + permission ACL + FNV-1a verify + tamper", case_mbox_topic_perm_storm},
            {"case_sched_migrate_dl", "20-thread idle pull, live affinity ping-pong & per-core SCHED_DEADLINE", case_sched_migrate_dl},
            {"case_memory_heap_timer_storm", "24-thread 4-pool/heap storm + 16 HARD/SOFT timers", case_memory_heap_timer_storm},
            {"case_teardown_kill_race", "Cross-core enable_kill teardown, suspend/delete force unlock & leak check", case_teardown_kill_race},
        };
    }

    const CaseEntry* case_table(std::size_t& out_count) noexcept
    {
        out_count = sizeof(s_cases) / sizeof(s_cases[0]);
        return s_cases;
    }
}
