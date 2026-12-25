#include "smp-cases.hh"
#include "harness.hh"
#include "s32k388-board.hh"

#include <cstring>

namespace smp_test::cases
{
    namespace
    {
        constexpr std::uint32_t kCores = static_cast<std::uint32_t>(MINI_OS_CPU_NUM);

        /* --- Sub-case 1: Semaphore + Queue + Event 24-thread concurrent storm --- */
        constexpr std::uint32_t kQueueProducers = 8u;
        constexpr std::uint32_t kQueueConsumers = 8u;
        constexpr std::uint32_t kQueueItemsPerProducer = 60u;
        constexpr std::uint8_t  kQueueDepth = 16u;
        constexpr std::uint32_t kSemWorkers = 4u;
        constexpr std::uint16_t kSemMaxCount = 3u;
        constexpr std::uint32_t kSemIters = 200u;
        constexpr std::uint32_t kEventLanes = 4u;
        constexpr std::uint32_t kEventRings = 160u;
        constexpr std::uint32_t kTotalSqThreads = kQueueProducers + kQueueConsumers + kSemWorkers + kEventLanes;

        alignas(8) mini_os_uint32_t s_sq_stacks[kTotalSqThreads][768];
        mini_os_thread_t            s_sq_tcbs[kTotalSqThreads];

        struct QueuePacket
        {
            std::uint32_t producer_id;
            std::uint32_t seq;
            std::uint32_t tag;
        };

        struct SqStormCtx
        {
            mini_os_queue_t         queue{};
            alignas(8) QueuePacket  queue_buf[kQueueDepth]{};
            mini_os_semaphore_t     count_sem{};
            mini_os_event_t         ring_ev{};
            mini_os_event_t         start_ev{};
            harness::DoneBarrier    done{};
            mini_os_atomic_uint32_t active_cores{0u};
            mini_os_atomic_uint32_t errors{0u};
            mini_os_atomic_uint32_t rx_per_prod[kQueueProducers]{};
            mini_os_atomic_uint32_t rx_checksum{0u};
            mini_os_atomic_uint32_t tx_checksum{0u};
            mini_os_atomic_uint32_t sem_holders{0u};
            mini_os_atomic_uint32_t sem_max_holders{0u};
            mini_os_atomic_uint32_t sem_ops{0u};
            mini_os_atomic_uint32_t ev_hops{0u};
        };

        struct SqWorkerArg
        {
            SqStormCtx*   ctx;
            std::uint32_t lane;
        };

        void atomic_record_max(mini_os_atomic_uint32_t* target, std::uint32_t candidate) noexcept
        {
            std::uint32_t cur = MINI_OS_ATOMIC_LOAD(target, MINI_OS_RELAXED);
            while (candidate > cur)
            {
                if (MINI_OS_ATOMIC_CAS(target, &cur, candidate, MINI_OS_ACQ_REL, MINI_OS_RELAXED) != MINI_OS_FALSE)
                    break;
            }
        }

        void queue_producer_worker(void* raw)
        {
            auto* arg = static_cast<SqWorkerArg*>(raw);
            SqStormCtx* ctx = arg->ctx;
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            for (std::uint32_t s = 0u; s < kQueueItemsPerProducer; s++)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->active_cores, (1u << cid), MINI_OS_ACQ_REL);

                QueuePacket pkt{};
                pkt.producer_id = arg->lane;
                pkt.seq = s;
                pkt.tag = (arg->lane * 0x9E3779B9u) ^ (s * 0x85EBCA6Bu);

                if (mini_os_queue_send(&ctx->queue, &pkt, MINI_OS_WAIT_FOREVER) != MINI_OS_OK)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                }
                else
                {
                    (void)__atomic_fetch_xor(&ctx->tx_checksum, pkt.tag, __ATOMIC_RELAXED);
                }
            }
            ctx->done.signal();
        }

        void queue_consumer_worker(void* raw)
        {
            auto* arg = static_cast<SqWorkerArg*>(raw);
            SqStormCtx* ctx = arg->ctx;
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            for (std::uint32_t i = 0u; i < kQueueItemsPerProducer; i++)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->active_cores, (1u << cid), MINI_OS_ACQ_REL);

                QueuePacket pkt{};
                if (mini_os_queue_receive(&ctx->queue, &pkt, 15000) != MINI_OS_OK)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                    continue;
                }
                const std::uint32_t expected_tag =
                    (pkt.producer_id * 0x9E3779B9u) ^ (pkt.seq * 0x85EBCA6Bu);
                if (pkt.producer_id >= kQueueProducers || pkt.seq >= kQueueItemsPerProducer || pkt.tag != expected_tag)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                    continue;
                }
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->rx_per_prod[pkt.producer_id], 1u, MINI_OS_RELAXED);
                (void)__atomic_fetch_xor(&ctx->rx_checksum, pkt.tag, __ATOMIC_RELAXED);
            }
            ctx->done.signal();
        }

        void sem_capacity_worker(void* raw)
        {
            auto* arg = static_cast<SqWorkerArg*>(raw);
            (void)arg;
            SqStormCtx* ctx = arg->ctx;
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            for (std::uint32_t i = 0u; i < kSemIters; i++)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->active_cores, (1u << cid), MINI_OS_ACQ_REL);

                if (mini_os_semaphore_take(&ctx->count_sem, MINI_OS_WAIT_FOREVER) != MINI_OS_OK)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                    continue;
                }
                const std::uint32_t now_held = MINI_OS_ATOMIC_ADD_FETCH(&ctx->sem_holders, 1u, MINI_OS_ACQ_REL);
                atomic_record_max(&ctx->sem_max_holders, now_held);
                if (now_held > kSemMaxCount)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);

                (void)mini_os_thread_yield();
                (void)MINI_OS_ATOMIC_SUB_FETCH(&ctx->sem_holders, 1u, MINI_OS_RELEASE);
                if (mini_os_semaphore_give(&ctx->count_sem) != MINI_OS_OK)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->sem_ops, 1u, MINI_OS_RELAXED);
            }
            ctx->done.signal();
        }

        void event_ring_worker(void* raw)
        {
            auto* arg = static_cast<SqWorkerArg*>(raw);
            SqStormCtx* ctx = arg->ctx;
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            const std::uint32_t my_bit = (1u << arg->lane);
            const std::uint32_t next_bit = (1u << ((arg->lane + 1u) % kEventLanes));
            for (std::uint32_t r = 0u; r < kEventRings; r++)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->active_cores, (1u << cid), MINI_OS_ACQ_REL);

                mini_os_uint32_t out_bits = 0u;
                if (mini_os_event_wait(&ctx->ring_ev, my_bit, 10000, &out_bits) != MINI_OS_OK ||
                    (out_bits & my_bit) == 0u)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                    break;
                }
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->ev_hops, 1u, MINI_OS_RELAXED);
                const bool is_last_hop = (arg->lane == (kEventLanes - 1u)) && ((r + 1u) == kEventRings);
                if (!is_last_hop)
                    (void)mini_os_event_set(&ctx->ring_ev, next_bit);
            }
            ctx->done.signal();
        }

        /* --- Sub-case 2: Topic + Mbox + Permission + Verify Hook 16-thread storm --- */
        constexpr std::uint32_t kTopicSubs = 8u;
        constexpr std::uint32_t kTopicSeqCount = 60u;
        constexpr std::uint32_t kMboxPairs = 3u;
        constexpr std::uint32_t kMboxParcelsPerSender = 80u;
        constexpr std::uint32_t kPermThreads = 1u + kTopicSubs + 1u + (2u * kMboxPairs); /* 16 threads */

        alignas(8) mini_os_uint32_t s_perm_stacks[kPermThreads][768];
        mini_os_thread_t            s_perm_tcbs[kPermThreads];

        struct alignas(32) TopicState
        {
            std::uint32_t seq;
            std::uint32_t payload[6];
            std::uint32_t csum;
        };

        struct alignas(64) MboxParcel
        {
            std::uint32_t sender_id;
            std::uint32_t seq;
            std::uint32_t words[6];
            std::uint32_t xor_seal;
        };

        alignas(32) TopicState s_topic_static_buf{};
        alignas(64) std::uint8_t s_mbox_static_buf[64]{};

        struct PermStormCtx
        {
            mini_os_topic_t             topic{};
            mini_os_permission_t        topic_perm{};
            mini_os_permission_entry_t  topic_entries[12]{};

            mini_os_mbox_t              mbox{};
            mini_os_permission_t        mbox_perm{};
            mini_os_permission_entry_t  mbox_entries[8]{};

            mini_os_event_t             start_ev{};
            mini_os_semaphore_t         spy_granted_ack{};
            mini_os_semaphore_t         spy_revoke_ack{};
            mini_os_semaphore_t         spy_done_perm{};
            harness::DoneBarrier        done{};

            mini_os_atomic_uint32_t     active_cores{0u};
            mini_os_atomic_uint32_t     errors{0u};
            mini_os_atomic_uint32_t     hook_calls{0u};
            mini_os_atomic_uint32_t     sub_seen_seqs[kTopicSubs]{};
            mini_os_atomic_uint32_t     mbox_rx_count{0u};
            mini_os_atomic_uint32_t     mbox_tx_xor{0u};
            mini_os_atomic_uint32_t     mbox_rx_xor{0u};
            std::uint32_t               hook_salt{0x4D494E49u};
        };

        struct PermWorkerArg
        {
            PermStormCtx* ctx;
            std::uint32_t lane;
        };

        mini_os_err_t fnv1a_verify_hook(
            const void* base,
            mini_os_size_t size,
            void* out_digest,
            mini_os_size_t digest_cap,
            void* context)
        {
            auto* ctx = static_cast<PermStormCtx*>(context);
            if (base == nullptr || out_digest == nullptr || digest_cap < sizeof(std::uint64_t) || ctx == nullptr)
                return MINI_OS_ERR_INVAL;

            (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->hook_calls, 1u, MINI_OS_RELAXED);
            std::uint64_t hash = 14695981039346656037ULL ^ static_cast<std::uint64_t>(ctx->hook_salt);
            const auto* bytes = static_cast<const std::uint8_t*>(base);
            for (mini_os_size_t i = 0u; i < size; i++)
            {
                hash ^= static_cast<std::uint64_t>(bytes[i]);
                hash *= 1099511628211ULL;
            }
            std::memcpy(out_digest, &hash, sizeof(hash));
            return MINI_OS_OK;
        }

        void topic_pub_worker(void* raw)
        {
            auto* arg = static_cast<PermWorkerArg*>(raw);
            PermStormCtx* ctx = arg->ctx;
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            for (std::uint32_t s = 1u; s <= kTopicSeqCount; s++)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->active_cores, (1u << cid), MINI_OS_ACQ_REL);

                TopicState st{};
                st.seq = s;
                std::uint32_t csum = s;
                for (std::uint32_t k = 0u; k < 6u; k++)
                {
                    st.payload[k] = (s * 131u) ^ (k * 0x10101u);
                    csum ^= st.payload[k];
                }
                st.csum = csum;
                if (mini_os_topic_publish(&ctx->topic, &st) != MINI_OS_OK)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);

                if (s == 1u)
                    (void)mini_os_semaphore_give(&ctx->spy_granted_ack);
                (void)mini_os_thread_yield();
            }
            ctx->done.signal();
        }

        void topic_sub_worker(void* raw)
        {
            auto* arg = static_cast<PermWorkerArg*>(raw);
            PermStormCtx* ctx = arg->ctx;
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            std::uint32_t last_seq = 0u;
            std::uint32_t reads = 0u;
            while (last_seq < kTopicSeqCount)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->active_cores, (1u << cid), MINI_OS_ACQ_REL);

                TopicState st{};
                const mini_os_err_t err = mini_os_topic_read(&ctx->topic, &st, 15000);
                if (err != MINI_OS_OK)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                    break;
                }
                std::uint32_t csum = st.seq;
                for (std::uint32_t k = 0u; k < 6u; k++)
                    csum ^= st.payload[k];
                if (csum != st.csum || st.seq <= last_seq)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                last_seq = st.seq;
                reads++;
            }
            if (reads == 0u || last_seq != kTopicSeqCount)
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
            MINI_OS_ATOMIC_STORE(&ctx->sub_seen_seqs[arg->lane], last_seq, MINI_OS_RELEASE);
            ctx->done.signal();
        }

        void topic_spy_worker(void* raw)
        {
            auto* arg = static_cast<PermWorkerArg*>(raw);
            PermStormCtx* ctx = arg->ctx;
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            /* Wait until seq 1 is published while temporarily authorized, confirm read succeeds. */
            if (mini_os_semaphore_take(&ctx->spy_granted_ack, 10000) == MINI_OS_OK)
            {
                TopicState st{};
                if (mini_os_topic_read(&ctx->topic, &st, 10000) != MINI_OS_OK)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                if (mini_os_topic_publish(&ctx->topic, &st) != MINI_OS_ERR_PERM)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
            }

            (void)mini_os_semaphore_give(&ctx->spy_revoke_ack);
            /* After coordinator revokes READ permission, spy read/peek must fail with MINI_OS_ERR_PERM. */
            if (mini_os_semaphore_take(&ctx->spy_done_perm, 10000) == MINI_OS_OK)
            {
                TopicState st{};
                if (mini_os_topic_read(&ctx->topic, &st, 0) != MINI_OS_ERR_PERM)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                if (mini_os_topic_peek(&ctx->topic, &st) != MINI_OS_ERR_PERM)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
            }
            ctx->done.signal();
        }

        void mbox_sender_worker(void* raw)
        {
            auto* arg = static_cast<PermWorkerArg*>(raw);
            PermStormCtx* ctx = arg->ctx;
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            for (std::uint32_t s = 0u; s < kMboxParcelsPerSender; s++)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->active_cores, (1u << cid), MINI_OS_ACQ_REL);

                void* raw_buf = nullptr;
                if (mini_os_mbox_acquire_send(&ctx->mbox, &raw_buf, MINI_OS_WAIT_FOREVER) != MINI_OS_OK ||
                    raw_buf == nullptr)
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                    continue;
                }
                auto* parcel = static_cast<MboxParcel*>(raw_buf);
                parcel->sender_id = arg->lane;
                parcel->seq = s;
                std::uint32_t x = (arg->lane + 1u) * 0x1111u ^ s;
                for (std::uint32_t k = 0u; k < 6u; k++)
                {
                    parcel->words[k] = x + k * 7u;
                    x ^= parcel->words[k];
                }
                parcel->xor_seal = x;
                (void)__atomic_fetch_xor(&ctx->mbox_tx_xor, parcel->xor_seal, __ATOMIC_RELAXED);

                if (mini_os_mbox_post(&ctx->mbox, sizeof(MboxParcel), nullptr) != MINI_OS_OK)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
            }
            ctx->done.signal();
        }

        void mbox_receiver_worker(void* raw)
        {
            auto* arg = static_cast<PermWorkerArg*>(raw);
            (void)arg;
            PermStormCtx* ctx = arg->ctx;
            mini_os_uint32_t bits = 0u;
            (void)mini_os_event_wait(&ctx->start_ev, 1u, MINI_OS_WAIT_FOREVER, &bits);

            for (std::uint32_t s = 0u; s < kMboxParcelsPerSender; s++)
            {
                const std::uint32_t cid = mini_os_port_core_id();
                (void)MINI_OS_ATOMIC_FETCH_OR(&ctx->active_cores, (1u << cid), MINI_OS_ACQ_REL);

                const void* raw_buf = nullptr;
                mini_os_size_t len = 0u;
                if (mini_os_mbox_claim(&ctx->mbox, &raw_buf, &len, 15000) != MINI_OS_OK ||
                    raw_buf == nullptr || len != sizeof(MboxParcel))
                {
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
                    continue;
                }
                const auto* parcel = static_cast<const MboxParcel*>(raw_buf);
                std::uint32_t x = (parcel->sender_id + 1u) * 0x1111u ^ parcel->seq;
                for (std::uint32_t k = 0u; k < 6u; k++)
                    x ^= parcel->words[k];
                if (parcel->sender_id >= kMboxPairs || parcel->seq >= kMboxParcelsPerSender || x != parcel->xor_seal)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);

                (void)__atomic_fetch_xor(&ctx->mbox_rx_xor, parcel->xor_seal, __ATOMIC_RELAXED);
                (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->mbox_rx_count, 1u, MINI_OS_RELAXED);

                if (mini_os_mbox_release(&ctx->mbox) != MINI_OS_OK)
                    (void)MINI_OS_ATOMIC_ADD_FETCH(&ctx->errors, 1u, MINI_OS_RELAXED);
            }
            ctx->done.signal();
        }
    }

    void case_sem_queue_event_storm()
    {
        auto* ctx = static_cast<SqStormCtx*>(mini_os_calloc(1u, sizeof(SqStormCtx)));
        SMP_CHECK("sem/queue/event storm alloc ctx", ctx != nullptr);
        if (ctx == nullptr)
            return;

        const bool init_ok =
            ctx->done.init(static_cast<std::uint16_t>(kTotalSqThreads)) &&
            (mini_os_queue_create_static("sq_q", sizeof(QueuePacket), kQueueDepth,
                                         &ctx->queue, ctx->queue_buf, sizeof(ctx->queue_buf)) != nullptr) &&
            (mini_os_semaphore_create_static("sq_sem", kSemMaxCount, kSemMaxCount, &ctx->count_sem) != nullptr) &&
            (mini_os_event_create_static(&ctx->ring_ev, 0u, MINI_OS_EVENT_OR_TYPE) != nullptr) &&
            (mini_os_event_create_static(&ctx->start_ev, 0u, MINI_OS_EVENT_OR_TYPE) != nullptr) &&
            (mini_os_event_set_auto_clear(&ctx->start_ev, MINI_OS_FALSE) == MINI_OS_OK);
        SMP_CHECK("sem/queue/event storm init", init_ok);

        SqWorkerArg args[kTotalSqThreads]{};
        mini_os_thread_t* threads[kTotalSqThreads]{};
        std::uint32_t idx = 0u;

        for (std::uint32_t i = 0u; i < kQueueProducers; i++, idx++)
        {
            args[idx].ctx = ctx;
            args[idx].lane = i;
            const std::uint32_t mask = (i < kCores) ? (1u << i) : MINI_OS_CPU_AFFINITY_ALL;
            threads[idx] = mini_os_thread_create_affinity_static(
                "q_tx", sizeof(s_sq_stacks[idx]), 6u, queue_producer_worker, &args[idx],
                s_sq_stacks[idx], &s_sq_tcbs[idx], mask);
        }
        for (std::uint32_t i = 0u; i < kQueueConsumers; i++, idx++)
        {
            args[idx].ctx = ctx;
            args[idx].lane = i;
            const std::uint32_t mask = (i < kCores) ? (1u << ((i + 1u) % kCores)) : MINI_OS_CPU_AFFINITY_ALL;
            threads[idx] = mini_os_thread_create_affinity_static(
                "q_rx", sizeof(s_sq_stacks[idx]), 6u, queue_consumer_worker, &args[idx],
                s_sq_stacks[idx], &s_sq_tcbs[idx], mask);
        }
        for (std::uint32_t i = 0u; i < kSemWorkers; i++, idx++)
        {
            args[idx].ctx = ctx;
            args[idx].lane = i;
            threads[idx] = mini_os_thread_create_affinity_static(
                "sem_c", sizeof(s_sq_stacks[idx]), 7u, sem_capacity_worker, &args[idx],
                s_sq_stacks[idx], &s_sq_tcbs[idx], (1u << (i % kCores)));
        }
        for (std::uint32_t i = 0u; i < kEventLanes; i++, idx++)
        {
            args[idx].ctx = ctx;
            args[idx].lane = i;
            threads[idx] = mini_os_thread_create_affinity_static(
                "ev_r", sizeof(s_sq_stacks[idx]), 5u, event_ring_worker, &args[idx],
                s_sq_stacks[idx], &s_sq_tcbs[idx], (1u << (i % kCores)));
        }

        for (std::uint32_t i = 0u; i < kTotalSqThreads; i++)
        {
            if (threads[i] != nullptr)
                (void)mini_os_thread_set_joinable(threads[i]);
        }

        (void)mini_os_event_set(&ctx->ring_ev, 1u);
        (void)mini_os_event_set(&ctx->start_ev, 1u);

        const bool done_ok = ctx->done.wait_count(kTotalSqThreads, 30000);
        for (std::uint32_t i = 0u; i < kTotalSqThreads; i++)
        {
            if (threads[i] != nullptr)
                (void)mini_os_thread_join(threads[i], nullptr, 5000);
        }

        bool prod_exact = true;
        for (std::uint32_t p = 0u; p < kQueueProducers; p++)
        {
            if (MINI_OS_ATOMIC_LOAD(&ctx->rx_per_prod[p], MINI_OS_ACQUIRE) != kQueueItemsPerProducer)
                prod_exact = false;
        }
        mini_os_uint16_t sem_final_count = 0u;
        (void)mini_os_semaphore_get_count(&ctx->count_sem, &sem_final_count);

        const std::uint32_t tx_xor = MINI_OS_ATOMIC_LOAD(&ctx->tx_checksum, MINI_OS_ACQUIRE);
        const std::uint32_t rx_xor = MINI_OS_ATOMIC_LOAD(&ctx->rx_checksum, MINI_OS_ACQUIRE);
        const std::uint32_t max_held = MINI_OS_ATOMIC_LOAD(&ctx->sem_max_holders, MINI_OS_ACQUIRE);
        const std::uint32_t sem_ops = MINI_OS_ATOMIC_LOAD(&ctx->sem_ops, MINI_OS_ACQUIRE);
        const std::uint32_t ev_hops = MINI_OS_ATOMIC_LOAD(&ctx->ev_hops, MINI_OS_ACQUIRE);
        const std::uint32_t errs = MINI_OS_ATOMIC_LOAD(&ctx->errors, MINI_OS_ACQUIRE);
        const std::uint32_t cores_hit = MINI_OS_ATOMIC_LOAD(&ctx->active_cores, MINI_OS_ACQUIRE);

        SMP_CHECK("24-thread MPMC queue + counting sem + OR-event ring storm passes across 4 cores",
                  done_ok && prod_exact && tx_xor == rx_xor &&
                      mini_os_queue_get_depth(&ctx->queue) == 0u &&
                      max_held >= 1u && max_held <= kSemMaxCount && sem_final_count == kSemMaxCount &&
                      sem_ops == (kSemWorkers * kSemIters) &&
                      ev_hops == (kEventLanes * kEventRings) &&
                      errs == 0u && cores_hit == ((1u << kCores) - 1u));

        /* Check WHOLE event mode snapshot semantics. */
        mini_os_event_t whole_ev{};
        mini_os_uint32_t out_whole = 0u;
        const bool whole_ok =
            (mini_os_event_create_static(&whole_ev, 0u, MINI_OS_EVENT_WHOLE_TYPE) != nullptr) &&
            (mini_os_event_set(&whole_ev, 0x15u) == MINI_OS_OK) &&
            (mini_os_event_wait(&whole_ev, 0x15u, 0, &out_whole) == MINI_OS_OK) &&
            (out_whole == 0x15u);
        SMP_CHECK("WHOLE event mode matches exact bitmask", whole_ok);
        (void)mini_os_event_delete_static(&whole_ev);

        (void)mini_os_event_delete_static(&ctx->start_ev);
        (void)mini_os_event_delete_static(&ctx->ring_ev);
        (void)mini_os_semaphore_delete_static(&ctx->count_sem);
        (void)mini_os_queue_delete_static(&ctx->queue);
        ctx->done.~DoneBarrier();
        (void)mini_os_free(ctx);
    }

    void case_mbox_topic_perm_storm()
    {
        auto* ctx = static_cast<PermStormCtx*>(mini_os_calloc(1u, sizeof(PermStormCtx)));
        SMP_CHECK("topic/mbox/perm storm alloc ctx", ctx != nullptr);
        if (ctx == nullptr)
            return;

        ctx->hook_salt = 0x4D494E49u;
        SMP_CHECK("permission global FNV-1a verify hook register",
                  mini_os_permission_set_verify_hook(fnv1a_verify_hook, ctx) == MINI_OS_OK);

        std::memset(&s_topic_static_buf, 0, sizeof(s_topic_static_buf));
        std::memset(s_mbox_static_buf, 0, sizeof(s_mbox_static_buf));

        const bool init_ok =
            ctx->done.init(static_cast<std::uint16_t>(kPermThreads)) &&
            (mini_os_event_create_static(&ctx->start_ev, 0u, MINI_OS_EVENT_OR_TYPE) != nullptr) &&
            (mini_os_event_set_auto_clear(&ctx->start_ev, MINI_OS_FALSE) == MINI_OS_OK) &&
            (mini_os_semaphore_create_static("spy_ack", 1u, 0u, &ctx->spy_granted_ack) != nullptr) &&
            (mini_os_semaphore_create_static("spy_rev", 1u, 0u, &ctx->spy_revoke_ack) != nullptr) &&
            (mini_os_semaphore_create_static("spy_done", 1u, 0u, &ctx->spy_done_perm) != nullptr) &&
            (mini_os_topic_create_static("t_smp", sizeof(TopicState), MINI_OS_VERIFY_ENABLE,
                                         &ctx->topic, &s_topic_static_buf, sizeof(s_topic_static_buf)) != nullptr) &&
            (mini_os_permission_enable_static(&ctx->topic.obj, &ctx->topic_perm, ctx->topic_entries, 12u) == MINI_OS_OK) &&
            (mini_os_mbox_create_static("mb_smp", sizeof(MboxParcel), MINI_OS_VERIFY_ENABLE,
                                        &ctx->mbox, s_mbox_static_buf, sizeof(s_mbox_static_buf)) != nullptr) &&
            (mini_os_permission_enable_static(&ctx->mbox.obj, &ctx->mbox_perm, ctx->mbox_entries, 8u) == MINI_OS_OK);
        SMP_CHECK("topic/mbox/perm static descriptors & ACL setup", init_ok);
        if (!init_ok)
        {
            (void)mini_os_permission_set_verify_hook(nullptr, nullptr);
            (void)mini_os_permission_disable(&ctx->mbox.obj);
            (void)mini_os_permission_disable(&ctx->topic.obj);
            (void)mini_os_mbox_delete_static(&ctx->mbox);
            (void)mini_os_topic_delete_static(&ctx->topic);
            (void)mini_os_semaphore_delete_static(&ctx->spy_done_perm);
            (void)mini_os_semaphore_delete_static(&ctx->spy_revoke_ack);
            (void)mini_os_semaphore_delete_static(&ctx->spy_granted_ack);
            (void)mini_os_event_delete_static(&ctx->start_ev);
            ctx->done.~DoneBarrier();
            (void)mini_os_free(ctx);
            return;
        }

        PermWorkerArg args[kPermThreads]{};
        mini_os_thread_t* threads[kPermThreads]{};
        std::uint32_t idx = 0u;

        /* 0: Topic publisher (core 0) */
        args[idx] = {ctx, 0u};
        threads[idx] = mini_os_thread_create_affinity_static(
            "t_pub", sizeof(s_perm_stacks[idx]), 5u, topic_pub_worker, &args[idx],
            s_perm_stacks[idx], &s_perm_tcbs[idx], (1u << 0));
        mini_os_thread_t* pub_th = threads[idx++];

        /* 1..8: Topic 8 subscribers across 4 cores */
        mini_os_thread_t* sub_ths[kTopicSubs]{};
        for (std::uint32_t s = 0u; s < kTopicSubs; s++, idx++)
        {
            args[idx] = {ctx, s};
            const std::uint32_t mask = (s < kCores) ? (1u << s) : MINI_OS_CPU_AFFINITY_ALL;
            threads[idx] = mini_os_thread_create_affinity_static(
                "t_sub", sizeof(s_perm_stacks[idx]), 6u, topic_sub_worker, &args[idx],
                s_perm_stacks[idx], &s_perm_tcbs[idx], mask);
            sub_ths[s] = threads[idx];
        }

        /* 9: Spy subscriber (granted READ first, then dynamically revoked mid-run) */
        args[idx] = {ctx, 0u};
        threads[idx] = mini_os_thread_create_affinity_static(
            "t_spy", sizeof(s_perm_stacks[idx]), 6u, topic_spy_worker, &args[idx],
            s_perm_stacks[idx], &s_perm_tcbs[idx], (1u << 3));
        mini_os_thread_t* spy_th = threads[idx++];

        /* 10..15: Mbox 3 senders + 3 receivers across cores 1..3 + ALL */
        mini_os_thread_t* mbox_tx[kMboxPairs]{};
        mini_os_thread_t* mbox_rx[kMboxPairs]{};
        for (std::uint32_t m = 0u; m < kMboxPairs; m++, idx++)
        {
            args[idx] = {ctx, m};
            threads[idx] = mini_os_thread_create_affinity_static(
                "mb_tx", sizeof(s_perm_stacks[idx]), 6u, mbox_sender_worker, &args[idx],
                s_perm_stacks[idx], &s_perm_tcbs[idx], (1u << ((m + 1u) % kCores)));
            mbox_tx[m] = threads[idx];
        }
        for (std::uint32_t m = 0u; m < kMboxPairs; m++, idx++)
        {
            args[idx] = {ctx, m};
            threads[idx] = mini_os_thread_create_affinity_static(
                "mb_rx", sizeof(s_perm_stacks[idx]), 6u, mbox_receiver_worker, &args[idx],
                s_perm_stacks[idx], &s_perm_tcbs[idx], (1u << ((m + 2u) % kCores)));
            mbox_rx[m] = threads[idx];
        }

        bool acl_ok = (mini_os_permission_add(&ctx->topic.obj, pub_th, MINI_OS_PERM_WRITE) == MINI_OS_OK) &&
                      (mini_os_permission_add(&ctx->topic.obj, spy_th, MINI_OS_PERM_READ) == MINI_OS_OK);
        for (std::uint32_t s = 0u; s < kTopicSubs; s++)
            acl_ok = acl_ok && (mini_os_permission_add(&ctx->topic.obj, sub_ths[s], MINI_OS_PERM_READ) == MINI_OS_OK);
        for (std::uint32_t m = 0u; m < kMboxPairs; m++)
        {
            acl_ok = acl_ok &&
                     (mini_os_permission_add(&ctx->mbox.obj, mbox_tx[m], MINI_OS_PERM_WRITE) == MINI_OS_OK) &&
                     (mini_os_permission_add(&ctx->mbox.obj, mbox_rx[m], MINI_OS_PERM_READ) == MINI_OS_OK);
        }
        SMP_CHECK("topic & mbox ACL grants succeed", acl_ok);

        for (std::uint32_t i = 0u; i < kPermThreads; i++)
        {
            if (threads[i] != nullptr)
                (void)mini_os_thread_set_joinable(threads[i]);
        }

        (void)mini_os_event_set(&ctx->start_ev, 1u);

        /* Synchronize dynamic spy revocation on live permission-guarded topic. */
        const bool revoke_sync = (mini_os_semaphore_take(&ctx->spy_revoke_ack, 10000) == MINI_OS_OK);
        const mini_os_err_t rem_err = mini_os_permission_remove(&ctx->topic.obj, spy_th);
        (void)mini_os_semaphore_give(&ctx->spy_done_perm);

        const bool done_ok = ctx->done.wait_count(kPermThreads, 30000);
        for (std::uint32_t i = 0u; i < kPermThreads; i++)
        {
            if (threads[i] != nullptr)
                (void)mini_os_thread_join(threads[i], nullptr, 5000);
        }

        bool subs_ok = true;
        for (std::uint32_t s = 0u; s < kTopicSubs; s++)
        {
            if (MINI_OS_ATOMIC_LOAD(&ctx->sub_seen_seqs[s], MINI_OS_ACQUIRE) != kTopicSeqCount)
                subs_ok = false;
        }

        const std::uint32_t hook_calls = MINI_OS_ATOMIC_LOAD(&ctx->hook_calls, MINI_OS_ACQUIRE);
        const std::uint32_t mbox_cnt = MINI_OS_ATOMIC_LOAD(&ctx->mbox_rx_count, MINI_OS_ACQUIRE);
        const std::uint32_t mbox_tx_x = MINI_OS_ATOMIC_LOAD(&ctx->mbox_tx_xor, MINI_OS_ACQUIRE);
        const std::uint32_t mbox_rx_x = MINI_OS_ATOMIC_LOAD(&ctx->mbox_rx_xor, MINI_OS_ACQUIRE);
        const std::uint32_t errs = MINI_OS_ATOMIC_LOAD(&ctx->errors, MINI_OS_ACQUIRE);
        const std::uint32_t cores_hit = MINI_OS_ATOMIC_LOAD(&ctx->active_cores, MINI_OS_ACQUIRE);

        SMP_CHECK("16-thread topic/mbox storm + FNV-1a verify + dynamic ACL revocation across 4 cores",
                  done_ok && revoke_sync && rem_err == MINI_OS_OK && subs_ok &&
                      mbox_cnt == (kMboxPairs * kMboxParcelsPerSender) &&
                      mbox_tx_x == mbox_rx_x && hook_calls > 100u &&
                      errs == 0u && cores_hit == ((1u << kCores) - 1u));

        /* Sequential tamper + recover + read-only receiver tamper detection check (current thread is owner). */
        mini_os_thread_t* self = mini_os_thread_get_current();
        (void)mini_os_permission_add(&ctx->topic.obj, self, MINI_OS_PERM_RW);
        (void)mini_os_permission_add(&ctx->mbox.obj, self, MINI_OS_PERM_RW);

        s_topic_static_buf.payload[0] ^= 0xDEADBEEFu;
        TopicState probe_st{};
        const mini_os_err_t corrupt_topic = mini_os_topic_peek(&ctx->topic, &probe_st);
        TopicState clean_st{};
        clean_st.seq = 999u;
        const mini_os_err_t rec_topic = mini_os_topic_recover(&ctx->topic, &clean_st);
        const mini_os_err_t clean_peek = mini_os_topic_peek(&ctx->topic, &probe_st);

        void* send_ptr = nullptr;
        const void* claim_ptr = nullptr;
        const mini_os_err_t m1 = mini_os_mbox_acquire_send(&ctx->mbox, &send_ptr, 0);
        if (m1 == MINI_OS_OK && send_ptr != nullptr)
            std::memset(send_ptr, 0x5Au, sizeof(MboxParcel));
        const mini_os_err_t m2 = mini_os_mbox_post(&ctx->mbox, sizeof(MboxParcel), self);
        const mini_os_err_t m3 = mini_os_mbox_claim(&ctx->mbox, &claim_ptr, nullptr, 0);
        if (m3 == MINI_OS_OK && claim_ptr != nullptr)
            const_cast<std::uint8_t*>(static_cast<const std::uint8_t*>(claim_ptr))[0] ^= 0xFFu;
        const mini_os_err_t m4 = mini_os_mbox_release(&ctx->mbox);
        mini_os_mbox_state_t st_after = MINI_OS_MBOX_STATE_FREE;
        (void)mini_os_mbox_get_state(&ctx->mbox, &st_after);
        const mini_os_err_t m5 = mini_os_mbox_recover(&ctx->mbox);
        mini_os_mbox_state_t st_rec = MINI_OS_MBOX_STATE_CORRUPT;
        (void)mini_os_mbox_get_state(&ctx->mbox, &st_rec);

        SMP_CHECK("topic & mbox detect byte tampering with ERR_CORRUPT and recover cleanly",
                  corrupt_topic == MINI_OS_ERR_CORRUPT && rec_topic == MINI_OS_OK &&
                      clean_peek == MINI_OS_OK && probe_st.seq == 999u &&
                      m1 == MINI_OS_OK && m2 == MINI_OS_OK && m3 == MINI_OS_OK &&
                      m4 == MINI_OS_ERR_CORRUPT && st_after == MINI_OS_MBOX_STATE_CORRUPT &&
                      m5 == MINI_OS_OK && st_rec == MINI_OS_MBOX_STATE_FREE);

        (void)mini_os_permission_set_verify_hook(nullptr, nullptr);
        (void)mini_os_permission_disable(&ctx->mbox.obj);
        (void)mini_os_permission_disable(&ctx->topic.obj);
        (void)mini_os_mbox_delete_static(&ctx->mbox);
        (void)mini_os_topic_delete_static(&ctx->topic);
        (void)mini_os_semaphore_delete_static(&ctx->spy_done_perm);
        (void)mini_os_semaphore_delete_static(&ctx->spy_revoke_ack);
        (void)mini_os_semaphore_delete_static(&ctx->spy_granted_ack);
        (void)mini_os_event_delete_static(&ctx->start_ev);
        ctx->done.~DoneBarrier();
        (void)mini_os_free(ctx);
    }
}
