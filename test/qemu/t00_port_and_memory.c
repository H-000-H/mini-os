/* Phase 00: Cortex-M port (CPUID, SVC, FPU, L1 cache), spinlock, global heap, and memory pool. */
#include "tst.h"

/* --- SVC callback probe --- */
static volatile uint8_t  s_svc_num;
static volatile uint32_t s_svc_r0;
static volatile void*    s_svc_arg;

static void svc_probe_cb(mini_os_uint32_t* frame, void* arg)
{
    s_svc_num = mini_os_svc_get_num(frame);
    s_svc_r0 = frame[0];
    s_svc_arg = arg;
}

static void test_port_cpu_and_svc(void)
{
    void* marker = (void*)(uintptr_t)0xCAFEBABEu;

    CHECK("cpu probe matches compiled arch", mini_os_cpu_probe() == MINI_OS_OK);
#if MINI_OS_STACK_OVERFLOW_CHECK
    mini_os_stack_overflow_check();
    CHECK("stack overflow sentinel intact", 1);
#endif

    s_svc_num = 0u;
    s_svc_r0 = 0u;
    s_svc_arg = NULL;
    mini_os_svc_set_callback(svc_probe_cb, marker);
    {
        register uint32_t r0 __asm("r0") = 0x12345678u;
        __asm volatile("svc #0x42" : "+r"(r0) : : "memory");
    }
    mini_os_svc_set_callback(NULL, NULL);
    CHECK("svc callback extracts imm8 and frame", s_svc_num == 0x42u && s_svc_r0 == 0x12345678u && s_svc_arg == marker);
}

/* --- FPU context preservation across switches --- */
#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
static mini_os_semaphore_t* s_fpu_done;
static volatile int         s_fpu_err;

static void fpu_worker(void* param)
{
    const float bias = (float)(intptr_t)param;
    float       a0 = 1.0f + bias, a1 = 2.0f + bias, a2 = 3.0f + bias, a3 = 4.0f + bias;
    float       a4 = 5.0f + bias, a5 = 6.0f + bias, a6 = 7.0f + bias, a7 = 8.0f + bias;
    float       a8 = 9.0f + bias, a9 = 10.0f + bias, a10 = 11.0f + bias, a11 = 12.0f + bias;
    float       a12 = 13.0f + bias, a13 = 14.0f + bias, a14 = 15.0f + bias, a15 = 16.0f + bias;
    const float expected = 136.0f + 16.0f * bias;

    for (int i = 0; i < 200; i++)
    {
        float sum = a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7 +
                    a8 + a9 + a10 + a11 + a12 + a13 + a14 + a15;
        if (sum != expected)
            s_fpu_err++;
        (void)mini_os_thread_yield();
    }
    (void)mini_os_semaphore_give(s_fpu_done);
}
#endif

static void test_port_fpu(void)
{
#if MINI_OS_ARCH_HAS_FPU && MINI_OS_USE_FPU
    mini_os_thread_t *a, *b;

    s_fpu_err = 0;
    s_fpu_done = mini_os_semaphore_create("fpud", 2U, 0U);
    a = mini_os_thread_create("fpua", 768U, 4U, fpu_worker, (void*)(intptr_t)1);
    b = mini_os_thread_create("fpub", 768U, 4U, fpu_worker, (void*)(intptr_t)3);
    CHECK("fpu worker threads created", s_fpu_done && a && b);
    (void)mini_os_semaphore_take(s_fpu_done, 500U);
    (void)mini_os_semaphore_take(s_fpu_done, 500U);
    CHECK("fpu registers preserved across 400 switches", s_fpu_err == 0);
    (void)mini_os_semaphore_delete(s_fpu_done);
#endif
}

/* --- Cortex-M7 L1 cache maintenance & AAPCS preservation --- */
#if MINI_OS_ARCH == MINI_OS_ARCH_M7
__attribute__((noinline)) static int verify_aapcs_callee_saved(void (*fn)(void))
{
    register void (*fn_r1)(void) __asm("r1") = fn;
    register uint32_t bad __asm("r0") = 0;

    __asm volatile(
        "push {r4-r11, lr}\n"
        "ldr  r4,  =0xA4A4A4A4\n"
        "ldr  r5,  =0xA5A5A5A5\n"
        "ldr  r6,  =0xA6A6A6A6\n"
        "ldr  r7,  =0xA7A7A7A7\n"
        "mov  r8,  r4\n"
        "mov  r9,  r5\n"
        "mov  r10, r6\n"
        "mov  r11, r7\n"
        "blx  r1\n"
        "movs r0,  #0\n"
        "ldr  r2,  =0xA4A4A4A4\n"
        "cmp  r4,  r2\n"
        "it   ne\n"
        "movne r0, #1\n"
        "cmp  r8,  r2\n"
        "it   ne\n"
        "movne r0, #1\n"
        "ldr  r2,  =0xA5A5A5A5\n"
        "cmp  r5,  r2\n"
        "it   ne\n"
        "movne r0, #1\n"
        "cmp  r9,  r2\n"
        "it   ne\n"
        "movne r0, #1\n"
        "ldr  r2,  =0xA6A6A6A6\n"
        "cmp  r6,  r2\n"
        "it   ne\n"
        "movne r0, #1\n"
        "cmp  r10, r2\n"
        "it   ne\n"
        "movne r0, #1\n"
        "ldr  r2,  =0xA7A7A7A7\n"
        "cmp  r7,  r2\n"
        "it   ne\n"
        "movne r0, #1\n"
        "cmp  r11, r2\n"
        "it   ne\n"
        "movne r0, #1\n"
        "pop  {r4-r11, lr}\n"
        : "+r"(bad), "+r"(fn_r1)
        :
        : "r2", "r3", "r12", "cc", "memory");
    return bad == 0u;
}
#endif

static void test_port_cache(void)
{
#if MINI_OS_ARCH == MINI_OS_ARCH_M7
    static uint8_t buf[96] __attribute__((aligned(32)));
    int            corrupt = 0;

    mini_os_icache_enable();
    mini_os_icache_invalidate_by_addr((void*)(uintptr_t)test_port_cache, 64u);
    mini_os_icache_invalidate_by_addr((void*)((uintptr_t)test_port_cache + 7u), 0u);
    mini_os_icache_disable();
    mini_os_icache_enable();

    CHECK("dcache_enable preserves AAPCS r4-r11", verify_aapcs_callee_saved(mini_os_dcache_enable));
    CHECK("dcache_disable preserves AAPCS r4-r11", verify_aapcs_callee_saved(mini_os_dcache_disable));
    mini_os_dcache_enable();

    CHECK("dcache_ops rejects empty op mask", mini_os_dcache_ops(buf, sizeof(buf), 0u) == MINI_OS_ERR_INVAL);
    CHECK("dcache_ops size 0 is no-op", mini_os_dcache_ops(buf + 5, 0u, MINI_OS_CACHE_FLUSH) == MINI_OS_OK);

    for (size_t i = 0; i < sizeof(buf); i++)
        buf[i] = (uint8_t)i;
    CHECK("dcache flush/inv/flush+inv succeed",
          mini_os_dcache_ops(buf + 5, 50u, MINI_OS_CACHE_FLUSH) == MINI_OS_OK &&
              mini_os_dcache_ops(buf, sizeof(buf), MINI_OS_CACHE_INVALIDATE) == MINI_OS_OK &&
              mini_os_dcache_ops(buf + 3, 60u, MINI_OS_CACHE_FLUSH | MINI_OS_CACHE_INVALIDATE) == MINI_OS_OK);
    for (size_t i = 0; i < sizeof(buf); i++)
        if (buf[i] != (uint8_t)i)
            corrupt++;
    CHECK("dcache maintenance keeps buffer intact", corrupt == 0);
#endif
}

/* --- Spinlock --- */
static void test_spinlock(void)
{
    mini_os_spinlock_t sp;
    mini_os_bool_t     locked = MINI_OS_FALSE;

    CHECK("spinlock rejects NULL", mini_os_spinlock_init(NULL) == MINI_OS_ERR_INVAL);
    CHECK("spinlock init", mini_os_spinlock_init(&sp) == MINI_OS_OK);
    CHECK("spinlock unheld unlock rejected", mini_os_spinlock_unlock(&sp) == MINI_OS_ERR_INVAL);
    CHECK("spinlock reentrant lock",
          mini_os_spinlock_lock(&sp) == MINI_OS_OK && mini_os_spinlock_lock(&sp) == MINI_OS_OK);
    CHECK("spinlock reports locked", mini_os_spinlock_is_locked(&sp, &locked) == MINI_OS_OK && locked == MINI_OS_TRUE);
    CHECK("spinlock nested unlock",
          mini_os_spinlock_unlock(&sp) == MINI_OS_OK && mini_os_spinlock_unlock(&sp) == MINI_OS_OK);
    CHECK("spinlock reports unlocked", mini_os_spinlock_is_locked(&sp, &locked) == MINI_OS_OK && locked == MINI_OS_FALSE);
}

/* --- Global heap & standalone memory pool --- */
static void test_global_heap(void)
{
    enum
    {
        MAX_BLK = 2048,
        SLOTS = 16,
        ROUNDS = 300
    };
    static void*    exhaust[MAX_BLK];
    static uint8_t* blk[SLOTS];
    static uint32_t sz[SLOTS];
    size_t          h0 = mini_os_heap_free_space();
    uint8_t*        z;
    int             zero_ok = 1, n = 0, reuse = 0, corrupt = 0;
    uint32_t        seed = 0x12345678u;

    CHECK("malloc(0), SIZE_MAX wrap, and calloc overflow return NULL",
          mini_os_malloc(0U) == NULL && mini_os_malloc((size_t)-1) == NULL &&
              mini_os_malloc_aligned(16U, (size_t)-1) == NULL &&
              mini_os_calloc(0U, 8U) == NULL && mini_os_calloc((size_t)-1, 2U) == NULL);
    CHECK("free(NULL) returns INVAL", mini_os_free(NULL) == MINI_OS_ERR_INVAL);

    z = (uint8_t*)mini_os_calloc(16U, 4U);
    CHECK("calloc 8-byte aligned", z != NULL && (((uintptr_t)z & 7u) == 0u));
    for (int i = 0; z && i < 64; i++)
        if (z[i] != 0u)
            zero_ok = 0;
    CHECK("calloc zero-initialized", z != NULL && zero_ok == 1);
    CHECK("free succeeds and double-free rejected",
          mini_os_free(z) == MINI_OS_OK && mini_os_free(z) == MINI_OS_ERR_INVAL);

    /* Exhaustion and full coalescing recovery */
    while (n < MAX_BLK && (exhaust[n] = mini_os_malloc(256U)) != NULL)
        n++;
    CHECK("heap exhaustion returns NULL cleanly", n > 100 && n < MAX_BLK);
    /* Free even slots to test non-coalesced hole reuse */
    for (int i = 0; i < n; i += 2)
    {
        (void)mini_os_free(exhaust[i]);
        exhaust[i] = NULL;
    }
    for (int i = 0; i < n; i += 2)
    {
        exhaust[i] = mini_os_malloc(256U);
        if (exhaust[i] != NULL)
            reuse++;
    }
    CHECK("fragmented holes reused", reuse == (n + 1) / 2);
    for (int i = 0; i < n; i++)
        if (exhaust[i])
            (void)mini_os_free(exhaust[i]);

    /* Randomized alloc/free pattern integrity */
    memset(blk, 0, sizeof(blk));
    for (int r = 0; r < ROUNDS; r++)
    {
        int i = (int)((seed = seed * 1103515245u + 12345u) >> 16) % SLOTS;
        if (blk[i] != NULL)
        {
            for (uint32_t k = 0; k < sz[i]; k++)
                if (blk[i][k] != (uint8_t)(k + i))
                {
                    corrupt++;
                    break;
                }
            (void)mini_os_free(blk[i]);
            blk[i] = NULL;
        }
        else
        {
            uint32_t len = 16u + ((seed >> 8) % 240u);
            blk[i] = (uint8_t*)mini_os_malloc(len);
            if (blk[i] != NULL)
            {
                sz[i] = len;
                for (uint32_t k = 0; k < len; k++)
                    blk[i][k] = (uint8_t)(k + i);
            }
        }
    }
    for (int i = 0; i < SLOTS; i++)
    {
        if (blk[i] != NULL)
        {
            for (uint32_t k = 0; k < sz[i]; k++)
                if (blk[i][k] != (uint8_t)(k + i))
                    corrupt++;
            (void)mini_os_free(blk[i]);
        }
    }
    CHECK("random heap stress data intact", corrupt == 0);
    CHECK("global heap fully coalesced after stress", mini_os_heap_free_space() == h0);
}

static void test_memory_pool(void)
{
    static uint8_t          s_buf[2048] __attribute__((aligned(8)));
    static uint8_t          s_ext[1024] __attribute__((aligned(8)));
    static mini_os_memory_t s_pool;
    mini_os_memory_config_t cfg = {"mp", s_buf, sizeof(s_buf)};
    void *                  p1, *p2, *p3;

    CHECK("pool init", mini_os_memory_init(&s_pool, &cfg) == MINI_OS_OK);
    p1 = mini_os_memory_alloc(&s_pool, 128U);
    p2 = mini_os_memory_alloc_isr(&s_pool, 256U);
    CHECK("pool alloc + peak tracking",
          p1 && p2 && mini_os_memory_used(&s_pool) == 2U && mini_os_memory_peak(&s_pool) == 2U);
    CHECK("pool free + reset_peak",
          mini_os_memory_free_isr(&s_pool, p2) == MINI_OS_OK &&
              mini_os_memory_reset_peak(&s_pool) == MINI_OS_OK &&
              mini_os_memory_peak(&s_pool) == 1U);
    CHECK("pool double-free and foreign pointer rejected",
          mini_os_memory_free(&s_pool, p2) == MINI_OS_ERR_INVAL &&
              mini_os_memory_free(&s_pool, &cfg) == MINI_OS_ERR_INVAL);
    CHECK("pool free p1", mini_os_memory_free(&s_pool, p1) == MINI_OS_OK);

    CHECK("pool expand", mini_os_memory_expand(&s_pool, s_ext, sizeof(s_ext)) == MINI_OS_OK &&
                             mini_os_memory_size(&s_pool) == sizeof(s_buf) + sizeof(s_ext));
    p3 = mini_os_memory_alloc(&s_pool, 900U);
    CHECK("pool expanded segment usable", p3 != NULL);
    (void)mini_os_memory_free(&s_pool, p3);
    CHECK("pool expand rejects overlap",
          mini_os_memory_expand(&s_pool, s_buf + 64U, 256U) == MINI_OS_ERR_INVAL);
    {
        void* p_lead = mini_os_memory_alloc(&s_pool, 24U);
        void* p_keep = mini_os_memory_alloc(&s_pool, 32U);
        void* p_al16;

        (void)mini_os_memory_free(&s_pool, p_lead);
        p_al16 = mini_os_memory_alloc_aligned(&s_pool, 16U, 32U);
        CHECK("pool alloc_aligned skips small prefix without underflow",
              p_al16 != NULL && (((uintptr_t)p_al16 & 15u) == 0u) &&
                  mini_os_memory_free(&s_pool, p_al16) == MINI_OS_OK &&
                  mini_os_memory_free(&s_pool, p_keep) == MINI_OS_OK);
    }
    CHECK("pool deinit", mini_os_memory_deinit(&s_pool) == MINI_OS_OK && mini_os_memory_used(&s_pool) == 0U);
}

static void test_memory_debug_and_trace(void)
{
#if MINI_OS_MEM_DEBUG
    static uint8_t           s_dbg_buf[4096] __attribute__((aligned(8)));
    static mini_os_memory_t  s_dbg_pool;
    mini_os_memory_config_t  cfg = {"dbg", s_dbg_buf, sizeof(s_dbg_buf)};
    mini_os_mem_check_info_t info;
    uint8_t*                 p;

    CHECK("debug pool init & check", mini_os_memory_init(&s_dbg_pool, &cfg) == MINI_OS_OK &&
                                         mini_os_memory_check_ex(&s_dbg_pool, &info) == MINI_OS_OK);
    p = (uint8_t*)mini_os_memory_alloc(&s_dbg_pool, 37U);
    CHECK("debug alloc", p != NULL && mini_os_memory_check(&s_dbg_pool) == MINI_OS_OK);
#if MINI_OS_MEM_DEBUG_TAIL
    p[37] = 0x5Au;
    CHECK("debug tail canary catches off-by-one",
          mini_os_memory_check_ex(&s_dbg_pool, &info) == MINI_OS_ERR_CORRUPT && info.corrupt_addr == p &&
              mini_os_memory_free(&s_dbg_pool, p) == MINI_OS_ERR_CORRUPT);
    p[37] = 0xA3u;
#endif
    CHECK("debug pool clean free & deinit",
          mini_os_memory_free(&s_dbg_pool, p) == MINI_OS_OK && mini_os_memory_check(&s_dbg_pool) == MINI_OS_OK &&
              mini_os_memory_deinit(&s_dbg_pool) == MINI_OS_OK && mini_os_heap_check() == MINI_OS_OK);
#else
    CHECK("debug check returns NOTSUPP when disabled",
          mini_os_heap_check() == MINI_OS_ERR_NOTSUPP && mini_os_memory_check(NULL) == MINI_OS_ERR_NOTSUPP &&
              mini_os_slab_check(NULL) == MINI_OS_ERR_NOTSUPP);
#endif

#if MINI_OS_MEM_TRACE
    {
        void*                      pt = mini_os_malloc(64U);
        mini_os_mem_trace_entry_t  en;
        mini_os_mem_trace_stats_t  st;

        CHECK("trace records malloc owner and callstack",
              pt != NULL && mini_os_mem_trace_find(pt, &en) == MINI_OS_OK && en.req_size == 64U &&
                  en.depth >= 1U && en.callers[0] != 0U && en.owner == (mini_os_size_t)mini_os_current_thread &&
                  mini_os_mem_trace_stats_get(&st) == MINI_OS_OK && st.live_count >= 1U);
        CHECK("trace dump counts live entry", mini_os_mem_trace_dump(NULL, NULL, NULL) >= 1U);
        CHECK("trace removes entry on free",
              mini_os_free(pt) == MINI_OS_OK && mini_os_mem_trace_find(pt, &en) == MINI_OS_ERR_NODEV);
    }
#else
    {
        mini_os_mem_trace_stats_t st;

        CHECK("trace APIs return NOTSUPP when disabled",
              mini_os_mem_trace_stats_get(&st) == MINI_OS_ERR_NOTSUPP && mini_os_mem_trace_dump(NULL, NULL, NULL) == 0U &&
                  mini_os_mem_trace_reset() == MINI_OS_ERR_NOTSUPP);
    }
#endif
}

void t00_port_and_memory(void)
{
    test_port_cpu_and_svc();
    test_port_fpu();
    test_port_cache();
    test_spinlock();
    test_global_heap();
    test_memory_pool();
    test_memory_debug_and_trace();
}
