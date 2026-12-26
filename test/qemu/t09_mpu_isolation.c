/* Phase 09: ARMv7-M hardware MPU sandbox, .mini_os_syscalls SVC gate, and MemManage isolation. */
#include "tst.h"

static volatile uint32_t          s_kernel_secret = 0x12345678u;
static mini_os_semaphore_t*       s_mpu_done;
static mini_os_topic_t*           s_mpu_topic;
static mini_os_mbox_t*            s_mpu_mbox;
static volatile uint32_t          s_fault_count;
static volatile uint32_t          s_last_mmfar;
static volatile mini_os_thread_t* s_last_fault_thread;
static volatile uint32_t          s_unpriv_ctrl_seen;
static volatile mini_os_err_t     s_unpriv_op_err;
static volatile uint32_t          s_unpriv_topic_val;
static volatile uint32_t          s_unpriv_mbox_byte;

static void mpu_test_fault_hook(mini_os_thread_t* thread, mini_os_uint32_t mmfar, mini_os_uint32_t cfsr, mini_os_uint32_t pc, void* context)
{
    (void)cfsr;
    (void)pc;
    (void)context;
    s_fault_count++;
    s_last_mmfar = mmfar;
    s_last_fault_thread = thread;
    (void)mini_os_semaphore_give_isr(s_mpu_done);
}

/* Shared test state window mapped into Region 1 so unprivileged workers can record diagnostics
 * while still strictly blocked from touching kernel .bss / s_kernel_secret. */
typedef struct
{
    mini_os_uint32_t     ctrl;
    mini_os_err_t        err;
    mini_os_uint32_t     rx_val;
    mini_os_uint8_t      mbox_byte;
    mini_os_uint8_t      pad[3];
    mini_os_semaphore_t* done_sem;
    mini_os_topic_t*     topic;
    mini_os_mbox_t*      mbox;
    mini_os_uint32_t     pad2;
} mpu_shared_diag_t;

static mpu_shared_diag_t s_diag __attribute__((aligned(32)));

/* 1. Compliant unprivileged worker: communicates via .mini_os_syscalls gate */
static void unpriv_compliant_worker(void* arg)
{
    mini_os_uint32_t ctrl = 0u;
    mini_os_uint32_t rx = 0u;
    mini_os_err_t    deputy_err;
    mini_os_err_t    forge_err;
    mini_os_err_t    mmio_err;
    mini_os_err_t    type_err;
    mini_os_queue_t  forged_q;

    (void)arg;
    ctrl = mini_os_control_get();
    s_diag.ctrl = ctrl;

    /* Confused-deputy probe: pass &s_kernel_secret (outside user MPU) to normal API -> must return ERR_PERM */
    deputy_err = mini_os_topic_read(s_diag.topic, (void*)&s_kernel_secret, 0u);

    /* Forged object handle probe: queue struct on user stack or MMIO address -> must return ERR_PERM */
    memset(&forged_q, 0, sizeof(forged_q));
    forged_q.msg_size = 4u;
    forged_q.max_depth = 1u;
    forged_q.msg_base = (void*)&s_kernel_secret;
    forge_err = mini_os_queue_receive(&forged_q, &rx, 0u);
    mmio_err = mini_os_semaphore_give((mini_os_semaphore_t*)(uintptr_t)0xE000ED00u);
    type_err = mini_os_queue_receive((mini_os_queue_t*)(void*)s_diag.topic, &rx, 0u);

    /* Legitimate topic read into user's own stack variable using standard API */
    (void)mini_os_topic_read(s_diag.topic, &rx, 50u);
    s_diag.rx_val = rx;
    s_diag.err = (deputy_err == MINI_OS_ERR_PERM && forge_err == MINI_OS_ERR_PERM && mmio_err == MINI_OS_ERR_PERM && type_err == MINI_OS_ERR_PERM) ? MINI_OS_ERR_PERM : MINI_OS_ERR_STATE;
    (void)mini_os_semaphore_give(s_diag.done_sem);
}

static void unpriv_mbox_reader_worker(void* arg)
{
    const uint8_t* ro_ptr = NULL;
    mini_os_size_t len = 0u;
    mini_os_err_t  err;

    (void)arg;
    err = mini_os_mbox_claim(s_diag.mbox, (const void**)&ro_ptr, &len, 50u);
    if (err == MINI_OS_OK && ro_ptr != NULL && len == 16u)
    {
        s_diag.mbox_byte = ro_ptr[0];
        s_diag.err = mini_os_mbox_release(s_diag.mbox);
    }
    else
    {
        s_diag.err = err;
    }
    (void)mini_os_semaphore_give(s_diag.done_sem);
}

/* 2. Rogue unprivileged worker: tries to spoof SVC #0xFE and write kernel memory directly */
static void unpriv_rogue_kernel_writer(void* arg)
{
    (void)arg;
    /* Attempt unauthorized SVC #0xFE from outside .mini_os_syscalls: must NOT gain privilege */
    mini_os_svc_raise_privilege();
    s_diag.ctrl = mini_os_control_get();

    /* Direct write to kernel secret -> triggers hardware MemManage Fault before write hits RAM */
    s_kernel_secret = 0xDEADBEEFu;
}

/* 3. Rogue unprivileged mbox reader: casts away const on claimed RO buffer and writes */
static void unpriv_rogue_mbox_ro_writer(void* arg)
{
    const uint8_t* ro_ptr = NULL;
    mini_os_size_t len = 0u;

    (void)arg;
    if (mini_os_mbox_claim(s_diag.mbox, (const void**)&ro_ptr, &len, 50u) == MINI_OS_OK)
    {
        /* Hardware MPU Region is RO: cast write MUST fault on the bus before corrupting byte 0! */
        *(volatile uint8_t*)(uintptr_t)ro_ptr = 0x99u;
    }
}

/* 4. Rogue unprivileged mbox sender: posts parcel, then tries to touch stale pointer */
static void unpriv_rogue_mbox_stale_sender(void* arg)
{
    uint8_t* tx_ptr = NULL;

    (void)arg;
    if (mini_os_mbox_acquire_send(s_diag.mbox, (void**)&tx_ptr, 50u) == MINI_OS_OK)
    {
        tx_ptr[0] = 0x7Au;
        if (mini_os_mbox_post(s_diag.mbox, 8u, NULL) == MINI_OS_OK)
        {
            /* post() closed the hardware MPU window: dereferencing tx_ptr now MUST fault! */
            *(volatile uint8_t*)tx_ptr = 0xBBu;
        }
    }
}

static void t09_reap_cb(void* arg)
{
    (void)mini_os_semaphore_give_isr((mini_os_semaphore_t*)arg);
    (void)mini_os_schedule_yield_isr();
}

void t09_mpu_isolation(void)
{
    size_t            heap0 = mini_os_heap_free_space();
    mini_os_thread_t* self = mini_os_thread_get_current();
    mini_os_thread_t *t_ok, *t_rogue;
    uint32_t          pub_val = 0x5A5A1234u;
    uint8_t*          tx_ptr = NULL;
    const uint8_t*    ro_ptr = NULL;
    mini_os_size_t    rx_len = 0u;
    void*             aligned_ptr;

    /* 1. Power-of-2 aligned allocator test */
    aligned_ptr = mini_os_malloc_aligned(512u, 200u);
    CHECK("mini_os_malloc_aligned returns 512-byte aligned pointer and frees cleanly", aligned_ptr != NULL && (((uintptr_t)aligned_ptr & 511u) == 0u) && mini_os_free(aligned_ptr) == MINI_OS_OK && mini_os_heap_free_space() == heap0);

    s_mpu_done = mini_os_semaphore_create("mpu_d", 8u, 0u);
    s_mpu_topic = mini_os_topic_create("mpu_t", sizeof(uint32_t), MINI_OS_VERIFY_NONE);
    s_mpu_mbox = mini_os_mbox_create("mpu_m", 64u, MINI_OS_VERIFY_NONE);
    (void)mini_os_permission_enable(&s_mpu_topic->obj, 4u);
    (void)mini_os_permission_enable(&s_mpu_mbox->obj, 4u);
    (void)mini_os_permission_add(&s_mpu_topic->obj, self, MINI_OS_PERM_RW);
    (void)mini_os_permission_add(&s_mpu_mbox->obj, self, MINI_OS_PERM_RW);

    /* Expose s_diag via Region 1 so unprivileged workers can report control/status */
    CHECK("configure Region 1 shared diagnostic window & MemManage fault hook", mini_os_mpu_set_shared_region(&s_diag, sizeof(s_diag), MINI_OS_PERM_RW) == MINI_OS_OK && mini_os_mpu_set_fault_hook(mpu_test_fault_hook, NULL) == MINI_OS_OK);

    /* 2. Compliant unprivileged worker via .mini_os_syscalls gate */
    (void)mini_os_topic_publish(s_mpu_topic, &pub_val);
    memset(&s_diag, 0, sizeof(s_diag));
    s_diag.done_sem = s_mpu_done;
    s_diag.topic = s_mpu_topic;
    s_diag.mbox = s_mpu_mbox;
    t_ok = mini_os_thread_create_unprivileged("u_ok", 512u, 6u, unpriv_compliant_worker, NULL);
    (void)mini_os_permission_add(&s_mpu_topic->obj, t_ok, MINI_OS_PERM_READ);
    (void)mini_os_semaphore_take(s_mpu_done, 100u);
    CHECK("unprivileged thread runs with nPRIV=1, blocks deputy ptr, reads topic via SVC gate", (s_diag.ctrl & 1u) == 1u && s_diag.err == MINI_OS_ERR_PERM && s_diag.rx_val == 0x5A5A1234u);

    /* 3. Compliant unprivileged zero-copy mbox claim + release */
    (void)mini_os_mbox_acquire_send(s_mpu_mbox, (void**)&tx_ptr, 0u);
    tx_ptr[0] = 0x3Cu;
    (void)mini_os_mbox_post(s_mpu_mbox, 16u, NULL);
    memset(&s_diag, 0, sizeof(s_diag));
    s_diag.done_sem = s_mpu_done;
    s_diag.topic = s_mpu_topic;
    s_diag.mbox = s_mpu_mbox;
    t_ok = mini_os_thread_create_unprivileged("u_mb", 512u, 6u, unpriv_mbox_reader_worker, NULL);
    (void)mini_os_permission_add(&s_mpu_mbox->obj, t_ok, MINI_OS_PERM_READ);
    (void)mini_os_semaphore_take(s_mpu_done, 100u);
    CHECK("unprivileged thread claims RO mbox window, reads byte, releases cleanly via SVC", s_diag.mbox_byte == 0x3Cu && s_diag.err == MINI_OS_OK);

    /* 4. Rogue unprivileged thread: SVC #0xFE spoof rejected + direct kernel write caught by MemManage */
    s_fault_count = 0u;
    s_last_mmfar = 0u;
    s_last_fault_thread = NULL;
    s_kernel_secret = 0x12345678u;
    memset(&s_diag, 0, sizeof(s_diag));
    t_rogue = mini_os_thread_create_unprivileged("u_rogue", 512u, 3u, unpriv_rogue_kernel_writer, NULL);
    (void)mini_os_semaphore_take(s_mpu_done, 100u);
    CHECK("spoofed SVC rejected, hardware MemManage kills rogue thread, kernel secret untouched",
          (s_diag.ctrl & 1u) == 1u && s_fault_count == 1u && s_last_fault_thread == t_rogue && s_last_mmfar == (uint32_t)(uintptr_t)&s_kernel_secret && s_kernel_secret == 0x12345678u);

    /* 5. Rogue mbox reader casting away const on RO MPU window -> hardware MemManage kills before SRAM write! */
    (void)mini_os_mbox_acquire_send(s_mpu_mbox, (void**)&tx_ptr, 0u);
    tx_ptr[0] = 0x55u;
    (void)mini_os_mbox_post(s_mpu_mbox, 16u, NULL);
    s_fault_count = 0u;
    s_last_mmfar = 0u;
    s_diag.mbox = s_mpu_mbox;
    t_rogue = mini_os_thread_create_unprivileged("u_ro_w", 512u, 6u, unpriv_rogue_mbox_ro_writer, NULL);
    (void)mini_os_permission_add(&s_mpu_mbox->obj, t_rogue, MINI_OS_PERM_READ);
    (void)mini_os_semaphore_take(s_mpu_done, 100u);
    CHECK("hardware MPU blocks const-cast write on claimed mbox buffer (data stays 0x55)", s_fault_count == 1u && s_last_mmfar == (uint32_t)(uintptr_t)s_mpu_mbox->buf_base && ((const uint8_t*)s_mpu_mbox->buf_base)[0] == 0x55u);
    /* Dead-holder recovery: s_mpu_mbox automatically reclaims back to FREE without enable_kill */
    CHECK("dead-holder mbox auto-recovers to FREE and deletes cleanly",
          mini_os_mbox_acquire_send(s_mpu_mbox, (void**)&tx_ptr, 0u) == MINI_OS_OK && mini_os_mbox_release(s_mpu_mbox) == MINI_OS_OK && mini_os_mbox_delete(s_mpu_mbox) == MINI_OS_OK);

    /* 6. Rogue mbox sender dereferencing stale pointer after post() -> hardware MemManage kills immediately */
    s_mpu_mbox = mini_os_mbox_create("mpu_m2", 64u, MINI_OS_VERIFY_NONE);
    s_diag.mbox = s_mpu_mbox;
    (void)mini_os_permission_enable(&s_mpu_mbox->obj, 4u);
    (void)mini_os_permission_add(&s_mpu_mbox->obj, self, MINI_OS_PERM_RW);
    s_fault_count = 0u;
    s_last_mmfar = 0u;
    t_rogue = mini_os_thread_create_unprivileged("u_stale", 512u, 6u, unpriv_rogue_mbox_stale_sender, NULL);
    (void)mini_os_permission_add(&s_mpu_mbox->obj, t_rogue, MINI_OS_PERM_WRITE);
    (void)mini_os_semaphore_take(s_mpu_done, 100u);
    CHECK("hardware MPU blocks stale sender write after post(), posted byte 0x7A intact",
          s_fault_count == 1u && s_last_mmfar == (uint32_t)(uintptr_t)s_mpu_mbox->buf_base && mini_os_mbox_claim(s_mpu_mbox, (const void**)&ro_ptr, &rx_len, 0u) == MINI_OS_OK && ro_ptr[0] == 0x7Au && mini_os_mbox_release(s_mpu_mbox) == MINI_OS_OK);

    (void)mini_os_mpu_set_fault_hook(NULL, NULL);
    (void)mini_os_mpu_set_shared_region(NULL, 0u, 0u);
    (void)mini_os_topic_delete(s_mpu_topic);
    (void)mini_os_mbox_delete(s_mpu_mbox);
    (void)mini_os_semaphore_delete(s_mpu_done);

    /* Let idle reap terminated unprivileged TCBs + aligned stacks */
    {
        mini_os_semaphore_t* r_sem = mini_os_binary_semaphore_create("r_s");
        mini_os_timer_t*     r_tmr;

        r_tmr = mini_os_timer_create("r_t", t09_reap_cb, r_sem, 3u, MINI_OS_TIMER_FLAG_ONE_SHOT, MINI_OS_TIMER_FLAG_HARD);
        (void)mini_os_timer_start(r_tmr);
        (void)mini_os_semaphore_take(r_sem, 50u);
        (void)mini_os_timer_delete(r_tmr);
        (void)mini_os_semaphore_delete(r_sem);
    }
    CHECK("phase 09 zero net kernel heap leak across MPU sandbox & fault isolation", mini_os_heap_free_space() == heap0);
}
