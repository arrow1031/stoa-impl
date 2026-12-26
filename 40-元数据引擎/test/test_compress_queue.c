/*
 * test_compress_queue.c — 40 · ★task-242（236d）：压缩待压作业队列表 + 与 csg_tick 的喂数/消费回路
 * （独立可执行，由 build.py 附加阶段跑；纯函数、不碰设备）
 *
 * 钉住：
 *   ① QUERY/PUSH/CONSUME/RESET 的返回 = 「当前待压页数」，FIFO 扣条目（可跨条目/部分扣/超量清空）；
 *   ② pages==0 的 PUSH 不进队；深度上限 16：第 17 条丢弃、返回不变；未知 op 不改状态；
 *   ③ RESET 返回清前值；
 *   ④ 回路：PUSH 100 → query 100 → csg_tick 喂 env.queue_pages → RUN 且 granted = min(budget 16, 100) = 16 →
 *      CONSUME 16 → 84；清空后 queue_pages=0 的下一 tick 落 SKIP_NO_WORK（=3）。
 *   ⑤ task-253 待压**作业**表（带批准载荷）：QUERY/PUSH/POP/RESET 语义、FIFO 顺序（先入先出）、
 *      深度 16（队满 ⇒ NO_SPACE 且状态不变）、批准载荷逐字段原样回读、坏参数/未知 op 不改状态、
 *      空队 POP ⇒ NOT_FOUND；与页数账各记各的（互不串账）；作业页数喂 csg → RUN → pop 后没活。
 *      变异负对照（-D 编本文件，必红）：STFS_META_CJ_MUT_SKIP_FIELDS / STFS_META_CJ_MUT_LIFO。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "meta.h"
#include "chunk_sched_internal.h"
#include <stdio.h>

static int g_n;
static int g_f;

static void cku(uint32_t got, uint32_t want, const char *msg)
{
    g_n++;
    if (got != want) {
        g_f++;
        printf("  FAIL %s (got=%u want=%u)\n", msg, (unsigned)got, (unsigned)want);
    }
}

static void cku64(uint64_t got, uint64_t want, const char *msg)
{
    g_n++;
    if (got != want) {
        g_f++;
        printf("  FAIL %s (got=%llu want=%llu)\n", msg, (unsigned long long)got,
               (unsigned long long)want);
    }
}

static void cks(stfs_status_t got, stfs_status_t want, const char *msg)
{
    g_n++;
    if (got != want) {
        g_f++;
        printf("  FAIL %s (got=%d want=%d)\n", msg, (int)got, (int)want);
    }
}

static void cj_prep(stfs_meta_compress_job_t *j, uint64_t file_id, uint32_t pages, uint64_t job_id)
{
    memset(j, 0, sizeof(*j));
    j->struct_size = (uint32_t)sizeof(*j);
    j->file_id = file_id;
    j->pages = pages;
    j->job_id = job_id;
    j->approved_at_ms = 1700000000000ull + job_id;
    j->chunk_pages = 4u;
    j->min_saving_permille = 250u;
    j->approved = 1u;
    j->approver_id = 7u;
    j->record_crc32c = 0xAABB0000u + (uint32_t)job_id;
}

static stfs_meta_compress_job_t cj_q(void)
{
    stfs_meta_compress_job_t j;

    memset(&j, 0, sizeof(j));
    j.struct_size = (uint32_t)sizeof(j);
    return j;
}

int main(void)
{
    uint32_t i;
    uint32_t r;
    stfs_csg_config_t cfg;
    stfs_csg_stats_t st;
    stfs_csg_env_t env;
    stfs_csg_decision_t dec;
    uint32_t code;

    /* ① 基本 FIFO 语义 */
    (void)stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_RESET, 0u);
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_QUERY, 0u), 0u, "fresh query = 0");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, 0u), 0u, "push 0 ignored");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, 10u), 10u, "push 10 -> 10");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, 5u), 15u, "push 5 -> 15");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_QUERY, 0u), 15u, "query 15");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_CONSUME, 4u), 11u, "consume 4 -> 11");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_CONSUME, 7u), 4u, "consume 7 -> 4 (cross entry)");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_CONSUME, 100u), 0u, "consume 100 -> 0 (clamp)");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_CONSUME, 1u), 0u, "consume empty -> 0");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_QUERY, 0u), 0u, "query empty = 0");

    /* ② 深度上限 16 条 */
    (void)stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_RESET, 0u);
    for (i = 0u; i < 16u; i++) {
        r = stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, 1u);
        if (r != i + 1u) { break; }
    }
    cku(r, 16u, "16 pushes -> 16");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, 1u), 16u, "17th push dropped (unchanged)");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_QUERY, 0u), 16u, "after dropped push still 16");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_CONSUME, 3u), 13u, "consume 3 of 16 -> 13");

    /* ③ 部分扣 + RESET + 未知 op */
    (void)stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_RESET, 0u);
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, 4u), 4u, "push 4");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, 6u), 10u, "push 6 -> 10");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_CONSUME, 5u), 5u, "consume 5 -> 5 (partial 2nd)");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_CONSUME, 5u), 0u, "consume 5 -> 0");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, 9u), 9u, "push 9");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_RESET, 0u), 9u, "reset returns old 9");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_QUERY, 0u), 0u, "after reset 0");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, 3u), 3u, "push 3");
    cku(stfs_meta_compress_queue(99u, 7u), 3u, "unknown op: value unchanged");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_QUERY, 0u), 3u, "unknown op changed nothing");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_CONSUME, 3u), 0u, "drain 3");

    /* ④ 与 csg_tick 的回路：喂 queue_pages → RUN 授权 16 → CONSUME → 下一 tick 没活落 SKIP_NO_WORK */
    (void)stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_RESET, 0u);
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, 100u), 100u, "push 100");
    stfs_csg_defaults(&cfg);
    cfg.enabled = 1u;
    cfg.media_rotational = 1u;
    cfg.idle_window_ms = 0u;   /* 本用例只看「喂 queue_pages → RUN → CONSUME → 没活」回路；空闲门由 test_chunk_sched 覆盖 */
    stfs_csg_init(&st);
    env.foreground_ops = 0u;
    env.queue_pages = stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_QUERY, 0u);
    cku(env.queue_pages, 100u, "env.queue_pages = query = 100");
    env.now_ms = 1000ull;
    dec.pages = 777u;
    code = stfs_csg_tick(&st, &cfg, &env, &dec);
    cku(code, (uint32_t)STFS_CSG_RUN, "tick -> RUN");
    cku(dec.pages, STFS_CSG_DEFAULT_BUDGET_PAGES, "granted = min(budget 16, 100) = 16");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_CONSUME, dec.pages), 84u, "consume 16 -> 84");
    cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_CONSUME, 84u), 0u, "drain -> 0");
    env.queue_pages = stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_QUERY, 0u);
    cku(env.queue_pages, 0u, "queue empty");
    env.now_ms = 2000ull;
    code = stfs_csg_tick(&st, &cfg, &env, &dec);
    cku(code, (uint32_t)STFS_CSG_SKIP_NO_WORK, "empty queue -> SKIP_NO_WORK");

    /* ⑤ task-253：待压作业表（带批准载荷） */
    {
        stfs_meta_compress_job_t j;
        stfs_meta_compress_job_t q;
        stfs_meta_compress_job_t e;

        (void)e;
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_RESET, NULL), STFS_ERR_INVALID_ARG,
            "job: NULL job -> INVALID_ARG");
        q = cj_q();
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_RESET, &q), STFS_OK, "job: reset ok");
        q = cj_q();
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_QUERY, &q), STFS_OK, "job: query ok");
        cku(q.pending_pages, 0u, "job: fresh pending = 0");
        cku(q.count, 0u, "job: fresh count = 0");
        q = cj_q();
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_POP, &q), STFS_ERR_NOT_FOUND,
            "job: pop empty -> NOT_FOUND");
        cku(q.pending_pages, 0u, "job: pop empty pending = 0");

        /* 坏条目：file_id=0 / pages=0 / reserved!=0 / struct_size 不符 ⇒ 不入队、状态不变 */
        cj_prep(&j, 0ull, 3u, 1ull);
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_PUSH, &j), STFS_ERR_INVALID_ARG,
            "job: file_id=0 -> INVALID_ARG");
        cj_prep(&j, 11ull, 0u, 1ull);
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_PUSH, &j), STFS_ERR_INVALID_ARG,
            "job: pages=0 -> INVALID_ARG");
        cj_prep(&j, 11ull, 3u, 1ull);
        j.reserved = 1u;
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_PUSH, &j), STFS_ERR_INVALID_ARG,
            "job: reserved!=0 -> INVALID_ARG");
        cj_prep(&j, 11ull, 3u, 1ull);
        j.struct_size = (uint32_t)sizeof(j) - 4u;
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_PUSH, &j), STFS_ERR_STRUCT_SIZE_INVALID,
            "job: struct_size 不符 -> STRUCT_SIZE_INVALID");
        q = cj_q();
        (void)stfs_meta_compress_job(STFS_META_COMPRESS_JOB_QUERY, &q);
        cku(q.pending_pages, 0u, "job: bad pushes left pending = 0");
        cku(q.count, 0u, "job: bad pushes left count = 0");

        /* PUSH 两条 → 出参 pending/count；QUERY 同值 */
        cj_prep(&j, 101ull, 10u, 0xA1ull);
        j.chunk_pages = 8u;
        j.min_saving_permille = 300u;
        j.approver_id = 42u;
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_PUSH, &j), STFS_OK, "job: push A ok");
        cku(j.pending_pages, 10u, "job: push A -> pending 10");
        cku(j.count, 1u, "job: push A -> count 1");
        cj_prep(&j, 202ull, 5u, 0xB2ull);
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_PUSH, &j), STFS_OK, "job: push B ok");
        cku(j.pending_pages, 15u, "job: push B -> pending 15");
        cku(j.count, 2u, "job: push B -> count 2");
        q = cj_q();
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_QUERY, &q), STFS_OK, "job: query ok 2");
        cku(q.pending_pages, 15u, "job: query pending 15");
        cku(q.count, 2u, "job: query count 2");

        /* POP：先入先出 + 批准载荷逐字段原样回读 */
        q = cj_q();
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_POP, &q), STFS_OK, "job: pop A ok");
        cku64(q.file_id, 101ull, "job: pop head file_id A");
        cku64(q.job_id, 0xA1ull, "job: pop head job_id A");
        cku(q.pages, 10u, "job: pop head pages A");
        cku(q.chunk_pages, 8u, "job: pop head K preserved (8)");
        cku(q.min_saving_permille, 300u, "job: pop head min_saving preserved (300)");
        cku(q.approved, 1u, "job: pop head approved preserved (1)");
        cku(q.approver_id, 42u, "job: pop head approver_id preserved (42)");
        cku(q.record_crc32c, 0xAABB0000u + 0xA1u, "job: pop head record_crc32c preserved");
        cku64(q.approved_at_ms, 1700000000000ull + 0xA1ull, "job: pop head approved_at_ms preserved");
        cku(q.pending_pages, 5u, "job: pop A -> pending 5");
        cku(q.count, 1u, "job: pop A -> count 1");
        q = cj_q();
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_POP, &q), STFS_OK, "job: pop B ok");
        cku64(q.file_id, 202ull, "job: FIFO second = B (file_id 202)");
        cku64(q.job_id, 0xB2ull, "job: FIFO second = B (job_id B2)");
        cku(q.pending_pages, 0u, "job: pop B -> pending 0");
        cku(q.count, 0u, "job: pop B -> count 0");
        q = cj_q();
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_POP, &q), STFS_ERR_NOT_FOUND,
            "job: drained pop -> NOT_FOUND");

        /* 深度 16：第 17 条 NO_SPACE（状态不变）；pop 出来的顺序 = 入队顺序 */
        for (i = 0u; i < STFS_META_COMPRESS_JOB_DEPTH; i++) {
            cj_prep(&j, 1000ull + (uint64_t)i, 1u, (uint64_t)(i + 1u));
            if (stfs_meta_compress_job(STFS_META_COMPRESS_JOB_PUSH, &j) != STFS_OK) { break; }
        }
        cku(j.pending_pages, 16u, "job: 16 pushes -> pending 16");
        cku(j.count, 16u, "job: 16 pushes -> count 16");
        cj_prep(&j, 9999ull, 1u, 99ull);
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_PUSH, &j), STFS_ERR_NO_SPACE,
            "job: 17th push -> NO_SPACE");
        cku(j.pending_pages, 16u, "job: full push leaves pending 16");
        cku(j.count, 16u, "job: full push leaves count 16");
        for (i = 0u; i < 3u; i++) {
            q = cj_q();
            cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_POP, &q), STFS_OK, "job: pop order ok");
            cku64(q.file_id, 1000ull + (uint64_t)i, "job: FIFO order (file_id 1000+i)");
            cku64(q.job_id, (uint64_t)(i + 1u), "job: FIFO order (job_id i+1)");
        }
        cku(q.pending_pages, 13u, "job: 3 pops -> pending 13");

        /* RESET 返回清前值；未知 op / 跨账独立 */
        q = cj_q();
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_RESET, &q), STFS_OK, "job: reset ok (dirty)");
        cku(q.pending_pages, 13u, "job: reset returns old pending 13");
        cku(q.count, 0u, "job: reset count 0");
        cj_prep(&j, 55ull, 4u, 5ull);
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_PUSH, &j), STFS_OK, "job: push after reset");
        q = cj_q();
        (void)stfs_meta_compress_job(STFS_META_COMPRESS_JOB_QUERY, &q);
        cku(q.pending_pages, 4u, "job: query after push = 4");
        cks(stfs_meta_compress_job(99u, &q), STFS_ERR_INVALID_ARG, "job: unknown op -> INVALID_ARG");
        cku(q.pending_pages, 4u, "job: unknown op did not change pending");
        /* 与页数账各记各的：页数账推 7 页，作业账 pending 仍是 4；清页数账不动作业账 */
        (void)stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_RESET, 0u);
        cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_PUSH, 7u), 7u, "ledger push 7");
        q = cj_q();
        (void)stfs_meta_compress_job(STFS_META_COMPRESS_JOB_QUERY, &q);
        cku(q.pending_pages, 4u, "job pending independent of ledger (still 4)");
        cku(stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_RESET, 0u), 7u, "ledger reset 7");
        cku(q.count, 1u, "job count still 1 after ledger reset");
        cj_prep(&j, 55ull, 4u, 5ull);
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_POP, &j), STFS_OK, "job: pop last ok");
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_RESET, &q), STFS_OK, "job: final reset");

        /* 回路：作业页数也喂 csg（与页数账合计）→ RUN → 弹掉队头后没活 ⇒ SKIP_NO_WORK */
        (void)stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_RESET, 0u);
        cj_prep(&j, 77ull, 100u, 0xC3ull);
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_PUSH, &j), STFS_OK, "job: push 100p for tick");
        stfs_csg_defaults(&cfg);
        cfg.enabled = 1u;
        cfg.media_rotational = 1u;
        cfg.idle_window_ms = 0u;
        stfs_csg_init(&st);
        env.foreground_ops = 0u;
        q = cj_q();
        (void)stfs_meta_compress_job(STFS_META_COMPRESS_JOB_QUERY, &q);
        env.queue_pages = stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_QUERY, 0u) + q.pending_pages;
        cku(env.queue_pages, 100u, "tick feed: queue(0) + job pending(100) = 100");
        env.now_ms = 5000ull;
        code = stfs_csg_tick(&st, &cfg, &env, &dec);
        cku(code, (uint32_t)STFS_CSG_RUN, "job tick -> RUN");
        cku(dec.pages, STFS_CSG_DEFAULT_BUDGET_PAGES, "job tick grants budget 16 pages");
        q = cj_q();
        cks(stfs_meta_compress_job(STFS_META_COMPRESS_JOB_POP, &q), STFS_OK, "worker pops head job");
        cku(q.pending_pages, 0u, "after pop, job pending 0");
        cku64(q.file_id, 77ull, "popped job is the submitted job (file_id 77)");
        env.queue_pages = stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_QUERY, 0u) + q.pending_pages;
        cku(env.queue_pages, 0u, "no work left after job popped");
        env.now_ms = 6000ull;
        code = stfs_csg_tick(&st, &cfg, &env, &dec);
        cku(code, (uint32_t)STFS_CSG_SKIP_NO_WORK, "after job popped -> SKIP_NO_WORK");
    }

    printf("compress-queue: %d 检查 / %d 失败\n", g_n, g_f);
    return g_f == 0 ? 0 : 1;
}
