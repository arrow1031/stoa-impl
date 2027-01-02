/*
 * compress_queue.c — 40 · ★task-242（236d）：压缩待压作业队列表（进程级）
 *
 * 为什么是进程级（无卷 handle）：tick 的消费者是驱动 D39 worker（StfsWinCompressTick），它与
 *   used_bitmap_set / write_window_* 同族 —— 进程级的开关/计数，不需要卷或文件句柄。
 * 队列语义与返回码见 meta.h 的 STFS_META_COMPRESS_QUEUE_* 注释。本文件零分配、零锁（调用方串行）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "meta.h"

/* 变异负对照（默认 0；仅测试变异自证用，禁止在交付构建里置 1）：
 *   STFS_META_CJ_MUT_SKIP_FIELDS  PUSH 只留下 {file_id,pages}，批准载荷/K/门槛写 0 ⇒
 *     test_compress_queue 的「POP 回读批准载荷逐字段相等」必红；
 *   STFS_META_CJ_MUT_LIFO         POP 出的是队尾 ⇒ 「FIFO 先进先出」顺序判据必红。 */
#ifndef STFS_META_CJ_MUT_SKIP_FIELDS
#define STFS_META_CJ_MUT_SKIP_FIELDS 0
#endif
#ifndef STFS_META_CJ_MUT_LIFO
#define STFS_META_CJ_MUT_LIFO 0
#endif

STFS_STATIC_ASSERT(sizeof(stfs_meta_compress_job_t) == 64,
                   "stfs_meta_compress_job_t 必须 64 B（内核镜像 stfs_kernel_compress_job_t 逐字段同形）");

static uint32_t g_cq_ring[STFS_META_COMPRESS_QUEUE_DEPTH];
static uint32_t g_cq_head;
static uint32_t g_cq_depth;
static uint64_t g_cq_pending;

static uint32_t cq_ret(void)
{
    return (g_cq_pending > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)g_cq_pending;
}

uint32_t stfs_meta_compress_queue(uint32_t op, uint32_t pages)
{
    uint32_t i;

    if (op == STFS_META_COMPRESS_QUEUE_QUERY) {
        return cq_ret();
    }
    if (op == STFS_META_COMPRESS_QUEUE_PUSH) {
        if (pages == 0u || g_cq_depth >= STFS_META_COMPRESS_QUEUE_DEPTH) {
            return cq_ret();   /* 空作业/队满 ⇒ 丢弃本条、状态不变 */
        }
        g_cq_ring[(g_cq_head + g_cq_depth) % STFS_META_COMPRESS_QUEUE_DEPTH] = pages;
        g_cq_depth++;
        g_cq_pending += (uint64_t)pages;
        return cq_ret();
    }
    if (op == STFS_META_COMPRESS_QUEUE_CONSUME) {
        uint64_t left = (uint64_t)pages;
        while (left > 0u && g_cq_depth > 0u) {
            uint32_t *front = &g_cq_ring[g_cq_head];
            if ((uint64_t)(*front) <= left) {
                left -= (uint64_t)(*front);
                g_cq_pending -= (uint64_t)(*front);
                *front = 0u;
                g_cq_head = (g_cq_head + 1u) % STFS_META_COMPRESS_QUEUE_DEPTH;
                g_cq_depth--;
            } else {
                *front -= (uint32_t)left;
                g_cq_pending -= left;
                left = 0u;
            }
        }
        return cq_ret();
    }
    if (op == STFS_META_COMPRESS_QUEUE_RESET) {
        uint32_t old = cq_ret();
        for (i = 0u; i < STFS_META_COMPRESS_QUEUE_DEPTH; i++) {
            g_cq_ring[i] = 0u;
        }
        g_cq_head = 0u;
        g_cq_depth = 0u;
        g_cq_pending = 0ull;
        return old;
    }
    return cq_ret();   /* 未知 op：不改状态 */
}

/* ── task-253：待压**作业**表（带批准载荷；FIFO 16 条）────────────────────────────────
 * 为什么与上面的页数账分开：页数账是「有多少页值得压」（写成功推、tick 喂数后消费），
 *   本表是「谁被批准了、按什么参数压」。两本账各记各的；调度把它们合计成 env.queue_pages。
 * 本文件零分配、零锁（调用方串行：驱动在 lib_lock 下 push/pop；测试串行调）。 */
static stfs_meta_compress_job_t g_cj_ring[STFS_META_COMPRESS_JOB_DEPTH];
static uint32_t g_cj_head;
static uint32_t g_cj_depth;
static uint64_t g_cj_pending;

static uint32_t cj_ret(void)
{
    return (g_cj_pending > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)g_cj_pending;
}

static void cj_out(stfs_meta_compress_job_t *job)
{
    job->pending_pages = cj_ret();
    job->count = g_cj_depth;
}

stfs_status_t stfs_meta_compress_job(uint32_t op, stfs_meta_compress_job_t *job)
{
    uint32_t i;
    uint32_t idx;

    if (job == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (job->struct_size != (uint32_t)sizeof(*job)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (op == STFS_META_COMPRESS_JOB_QUERY) {
        cj_out(job);
        return STFS_OK;
    }
    if (op == STFS_META_COMPRESS_JOB_PUSH) {
        if (job->reserved != 0u || job->file_id == 0ull || job->pages == 0u) {
            cj_out(job);
            return STFS_ERR_INVALID_ARG;
        }
        if (g_cj_depth >= STFS_META_COMPRESS_JOB_DEPTH) {
            cj_out(job);
            return STFS_ERR_NO_SPACE;   /* 队满：本条丢弃、状态不变（如实回错，不假装入队） */
        }
        idx = (g_cj_head + g_cj_depth) % STFS_META_COMPRESS_JOB_DEPTH;
        g_cj_ring[idx] = *job;
#if STFS_META_CJ_MUT_SKIP_FIELDS
        g_cj_ring[idx].job_id = 0ull;
        g_cj_ring[idx].approved_at_ms = 0ull;
        g_cj_ring[idx].chunk_pages = 0u;
        g_cj_ring[idx].min_saving_permille = 0u;
        g_cj_ring[idx].approved = 0u;
        g_cj_ring[idx].approver_id = 0u;
        g_cj_ring[idx].record_crc32c = 0u;
#endif
        g_cj_ring[idx].struct_size = (uint32_t)sizeof(*job);
        g_cj_ring[idx].pending_pages = 0u;
        g_cj_ring[idx].count = 0u;
        g_cj_ring[idx].reserved = 0u;
        g_cj_depth++;
        g_cj_pending += (uint64_t)job->pages;
        cj_out(job);
        return STFS_OK;
    }
    if (op == STFS_META_COMPRESS_JOB_POP) {
        uint32_t pages;

        if (g_cj_depth == 0u) {
            job->pending_pages = 0u;
            job->count = 0u;
            return STFS_ERR_NOT_FOUND;   /* 空队：如实说没有作业（不假装 pop 到一个） */
        }
#if STFS_META_CJ_MUT_LIFO
        {   /* 变异：把队尾换到队头再出队（LIFO）⇒ 判据必须看见「先出的不是先入的」 */
            uint32_t tail = (g_cj_head + g_cj_depth - 1u) % STFS_META_COMPRESS_JOB_DEPTH;
            stfs_meta_compress_job_t tmp = g_cj_ring[tail];

            g_cj_ring[tail] = g_cj_ring[g_cj_head];
            g_cj_ring[g_cj_head] = tmp;
        }
#endif
        pages = g_cj_ring[g_cj_head].pages;
        *job = g_cj_ring[g_cj_head];
        memset(&g_cj_ring[g_cj_head], 0, sizeof(stfs_meta_compress_job_t));
        if ((uint64_t)pages > g_cj_pending) { pages = (uint32_t)g_cj_pending; }
        g_cj_pending -= (uint64_t)pages;
        g_cj_head = (g_cj_head + 1u) % STFS_META_COMPRESS_JOB_DEPTH;
        g_cj_depth--;
        cj_out(job);
        return STFS_OK;
    }
    if (op == STFS_META_COMPRESS_JOB_RESET) {
        uint32_t old = cj_ret();

        for (i = 0u; i < STFS_META_COMPRESS_JOB_DEPTH; i++) {
            memset(&g_cj_ring[i], 0, sizeof(stfs_meta_compress_job_t));
        }
        g_cj_head = 0u;
        g_cj_depth = 0u;
        g_cj_pending = 0ull;
        job->pending_pages = old;
        job->count = 0u;
        return STFS_OK;
    }
    return STFS_ERR_INVALID_ARG;   /* 未知 op：不改状态 */
}
