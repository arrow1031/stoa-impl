/*
 * test_chunk_handoff.c — 移交协议独立测试（含变异自证）
 * ============================================================================
 * 判据：
 *   test_ch_requires_approval     用户批准闸门：无批准/无批准人/无时间/记录坏/作业不符 ⇒ 拒；且
 *                                 未批准时 store 0 次调用（一个字节都不写）
 *   test_ch_handoff_readback_clusters 移交后：原文簇不再占用（释放对齐）、内容仍可读且逐字节/哈希相同
 *                                 （读回哈希 == 移交前哈希）、新块更省簇、批准记录抄回、同作业重放零写幂等
 *   test_ch_rollback_before_commit 预提交失败/掉电 ⇒ 回滚（staging 簇释放、原文完好、map 不变、
 *                                 journal ROLLED_BACK）；恢复后可重跑成功
 *   test_ch_crash_every_op_rerun_consistent 在**每一个** store 回调处注入掉电 → 重跑后最终持久状态
 *                                 （位图+条目+journal+已用簇内容）与干净跑逐位相同（哈希比对）
 *   test_ch_skip_incompressible  不可压缩：SKIP、不占新簇、不写 journal、原文不动
 *   test_ch_bad_args              空参数/缓冲不够 ⇒ 分类拒，0 次 store 调用
 * 变异（必须红）：
 *   STFS_CH_MUT_SKIP_APPROVAL ⇒ test_ch_requires_approval
 *   STFS_CH_MUT_SKIP_ROLLBACK ⇒ test_ch_rollback_before_commit
 * SPDX-License-Identifier: Apache-2.0
 */
#include "handoff_harness.h"

#include <stdio.h>

#define TF_FILE_SIZE (16u * 4096u)
#define TF_MIN_SAVING 250u
#define TF_K 4u
#define TF_JOB_ID 0x2010001ull
#define TF_APPROVER 0x5A17u
#define TF_APPROVED_AT 1234567890ull

static int g_checks = 0;
static int g_fail_total = 0;
static int g_fail_cur = 0;
static const char *g_test_name = "";

static void test_begin(const char *name)
{
    g_test_name = name;
    g_fail_cur = 0;
}

static void check(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        g_fail_cur++;
        g_fail_total++;
        printf("FAIL %s: %s\n", g_test_name, what);
    }
}

static void checku(uint32_t got, uint32_t want, const char *what)
{
    g_checks++;
    if (got != want) {
        g_fail_cur++;
        g_fail_total++;
        printf("FAIL %s: %s (got %u want %u)\n", g_test_name, what,
               (unsigned)got, (unsigned)want);
    }
}

static uint32_t t_fnv1a(const uint8_t *p, uint32_t n)
{
    uint32_t fnv = 2166136261u;
    uint32_t i;
    for (i = 0u; i < n; i++) {
        fnv ^= (uint32_t)p[i];
        fnv *= 16777619u;
    }
    return fnv;
}

static void tf_fill_text(uint8_t *p, uint32_t n)
{
    static const char pat[] =
        "stfs chunk handoff test payload 0123456789 abcdefghijklmnopqrstuvwxyz\n";
    uint32_t len = (uint32_t)(sizeof(pat) - 1u);
    uint32_t i;
    for (i = 0u; i < n; i++) {
        p[i] = (uint8_t)pat[i % len];
    }
}

static uint32_t g_rand_state = 0x12345678u;

static void tf_fill_random(uint8_t *p, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; i++) {
        g_rand_state ^= g_rand_state << 13;
        g_rand_state ^= g_rand_state >> 17;
        g_rand_state ^= g_rand_state << 5;
        p[i] = (uint8_t)(g_rand_state >> 24);
    }
}

typedef struct {
    hv_t hv;
    stfs_ch_store_t st;
    stfs_ch_job_t job;
    stfs_ch_approval_t appr;
    stfs_ch_io_t io;
    stfs_ch_result_t res;
    uint8_t *src;
    uint8_t *data;
    uint8_t *table;
    uint8_t *scratch;
    uint8_t *page_buf;
    uint8_t *readback;
    uint8_t *checkbuf;
    uint8_t *ws_raw;
    uint32_t size;
    uint32_t src_crc;
    uint32_t src_fnv;
    uint32_t nclusters;
    uint32_t data_cap;
    uint32_t table_cap;
} tf_t;

static tf_t g_tf;
static uint8_t g_text_src[TF_FILE_SIZE];
static uint8_t g_rand_src[TF_FILE_SIZE];

static int tf_alloc_fixture(void)
{
    tf_t *t = &g_tf;
    uint32_t orig;
    uint32_t dc;
    uint32_t tc;
    void *ws;

    memset(t, 0, sizeof(*t));
    t->size = TF_FILE_SIZE;
    orig = (uint32_t)(((uint64_t)t->size + HV_PAYLOAD - 1u) / HV_PAYLOAD);
    t->data_cap = stfs_cw_data_bytes_max(t->size);
    t->table_cap = stfs_cw_table_bytes_needed(t->size, TF_K);
    dc = (uint32_t)(((uint64_t)t->data_cap + HV_PAYLOAD - 1u) / HV_PAYLOAD);
    tc = (uint32_t)(((uint64_t)t->table_cap + HV_PAYLOAD - 1u) / HV_PAYLOAD);
    t->nclusters = orig + dc + tc + 16u;
    t->src = (uint8_t *)calloc(1u, t->size);
    t->data = (uint8_t *)calloc(1u, t->data_cap);
    t->table = (uint8_t *)calloc(1u, t->table_cap);
    t->scratch = (uint8_t *)calloc(1u, STFS_CW_SCRATCH_BYTES);
    t->page_buf = (uint8_t *)calloc(1u, STFS_CW_PAGE_BYTES);
    t->readback = (uint8_t *)calloc(1u, t->size);
    t->checkbuf = (uint8_t *)calloc(1u, t->size);
    t->ws_raw = (uint8_t *)calloc(1u, STFS_LZ4_WORKSPACE_BYTES + 8u);
    if (t->src == NULL || t->data == NULL || t->table == NULL || t->scratch == NULL ||
        t->page_buf == NULL || t->readback == NULL || t->checkbuf == NULL ||
        t->ws_raw == NULL || hv_init(&t->hv, t->nclusters) != 0) {
        return -1;
    }
    ws = (void *)(((uintptr_t)t->ws_raw + 3u) & ~(uintptr_t)3u);
    memset(&t->io, 0, sizeof(t->io));
    t->io.src = t->src;            t->io.src_cap = t->size;
    t->io.data = t->data;          t->io.data_cap = t->data_cap;
    t->io.table = t->table;        t->io.table_cap = t->table_cap;
    t->io.scratch = t->scratch;    t->io.scratch_cap = STFS_CW_SCRATCH_BYTES;
    t->io.page_buf = t->page_buf;  t->io.page_buf_cap = STFS_CW_PAGE_BYTES;
    t->io.lz4_workspace = ws;      t->io.lz4_workspace_bytes = STFS_LZ4_WORKSPACE_BYTES;
    t->io.readback = t->readback;  t->io.readback_cap = t->size;
    return 0;
}

/* 装载一份原文（会清掉 harness 的全部持久状态与计数）。 */
static void tf_reset(const uint8_t *src)
{
    tf_t *t = &g_tf;
    uint32_t orig;

    memcpy(t->src, src, t->size);
    t->src_crc = hv_crc32c(t->src, t->size);
    t->src_fnv = t_fnv1a(t->src, t->size);
    hv_load(&t->hv, t->src, t->size, TF_K);
    hv_store(&t->hv, &t->st);
    orig = (uint32_t)(((uint64_t)t->size + HV_PAYLOAD - 1u) / HV_PAYLOAD);
    memset(&t->job, 0, sizeof(t->job));
    t->job.job_id = TF_JOB_ID;
    t->job.file_size = t->size;
    t->job.chunk_pages = TF_K;
    t->job.min_saving_permille = TF_MIN_SAVING;
    t->job.orig_first_cluster = 0ull;
    t->job.orig_clusters = orig;
    memset(&t->appr, 0, sizeof(t->appr));
    t->appr.job_id = TF_JOB_ID;
    t->appr.src_size = t->size;
    t->appr.src_crc32c = t->src_crc;
    t->appr.src_fnv1a = t->src_fnv;
    t->appr.approver_id = TF_APPROVER;
    t->appr.approved_at_ms = TF_APPROVED_AT;
    t->appr.approved = 1u;
    stfs_ch_approval_seal(&t->appr);
    memset(&t->res, 0, sizeof(t->res));
}

static int tf_file_matches_original(void)
{
    tf_t *t = &g_tf;
    if (hv_read_file(&t->hv, t->checkbuf, t->size) != 0) {
        return 0;
    }
    return (memcmp(t->checkbuf, t->src, t->size) == 0) ? 1 : 0;
}

static uint32_t tf_journal_phase(void)
{
    return (g_tf.hv.journal_len >= 12u)
               ? ((uint32_t)g_tf.hv.journal[8] | ((uint32_t)g_tf.hv.journal[9] << 8) |
                  ((uint32_t)g_tf.hv.journal[10] << 16) | ((uint32_t)g_tf.hv.journal[11] << 24))
               : 0u;
}

/* ── ① 批准闸门 ─────────────────────────────────────────────────────── */
static void test_ch_requires_approval(void)
{
    tf_t *t = &g_tf;
    stfs_ch_approval_t a;
    uint32_t state0;
    int32_t rc;

    test_begin("test_ch_requires_approval");
    tf_reset(g_text_src);
    state0 = hv_state_hash(&t->hv);

    /* (a) approved=0（用户没点头）⇒ 拒；0 次 store 调用、状态一字未动。 */
    a = t->appr; a.approved = 0u; stfs_ch_approval_seal(&a);
    rc = stfs_ch_run(&t->st, &t->job, &a, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_NOT_APPROVED ? 0u : 1u), 0u, "approved=0 must be refused (NOT_APPROVED)");
    checku(t->hv.ops, 0u, "refused before any store call (ops=0)");
    checku(t->hv.used_count, t->hv.orig_clusters, "no cluster touched when not approved");
    checku(hv_state_hash(&t->hv), state0, "state unchanged when not approved");
    checku(t->res.approval_ok, 0u, "approval_ok=0 on refusal");

    /* (b) approver_id=0（没有批准人）⇒ 拒。 */
    a = t->appr; a.approver_id = 0u; stfs_ch_approval_seal(&a);
    rc = stfs_ch_run(&t->st, &t->job, &a, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_NOT_APPROVED ? 0u : 1u), 0u, "approver_id=0 must be refused");
    checku(t->hv.ops, 0u, "still zero store calls");

    /* (c) approved_at_ms=0（没有时间）⇒ 拒。 */
    a = t->appr; a.approved_at_ms = 0ull; stfs_ch_approval_seal(&a);
    rc = stfs_ch_run(&t->st, &t->job, &a, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_NOT_APPROVED ? 0u : 1u), 0u, "approved_at_ms=0 must be refused");
    checku(t->hv.ops, 0u, "still zero store calls");

    /* (d) 记录未封口/被改（CRC 不符）⇒ STALE，0 次 store 调用。 */
    a = t->appr; a.record_crc32c ^= 1u;
    rc = stfs_ch_run(&t->st, &t->job, &a, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_APPROVAL_STALE ? 0u : 1u), 0u, "bad approval record CRC => APPROVAL_STALE");
    checku(t->hv.ops, 0u, "bad record: zero store calls");

    /* (e) 批准的是另一份作业（job_id 不符）⇒ STALE。 */
    a = t->appr; a.job_id += 1ull; stfs_ch_approval_seal(&a);
    rc = stfs_ch_run(&t->st, &t->job, &a, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_APPROVAL_STALE ? 0u : 1u), 0u, "approval for another job => APPROVAL_STALE");
    checku(t->hv.ops, 0u, "job mismatch: zero store calls");

    /* (f) 批准记录的原文哈希与真实原文不符（换了内容）⇒ 压完对照哈希即拒，无任何写。 */
    a = t->appr; a.src_crc32c ^= 1u; stfs_ch_approval_seal(&a);
    rc = stfs_ch_run(&t->st, &t->job, &a, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_APPROVAL_STALE ? 0u : 1u), 0u, "approval hash mismatch with actual source => APPROVAL_STALE");
    checku(t->hv.journal_writes, 0u, "hash mismatch: no journal write");
    checku(t->hv.used_count, t->hv.orig_clusters, "hash mismatch: no cluster allocated");
    checku(t->hv.map_version, 0u, "hash mismatch: map untouched");
    checku(hv_state_hash(&t->hv), state0, "hash mismatch: state unchanged");

    /* (g) 正对照：有效批准 ⇒ 成功。 */
    rc = stfs_ch_run(&t->st, &t->job, &t->appr, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_OK ? 0u : 1u), 0u, "valid approval must succeed");
    checku(t->res.approval_ok, 1u, "approval_ok=1");
    checku(t->res.readback_ok, 1u, "readback ok");
    checku(t->hv.map_version, 3u, "map switched after handoff");
}

/* ── ② 移交后的簇与内容 ────────────────────────────────────────────── */
static void test_ch_handoff_readback_clusters(void)
{
    tf_t *t = &g_tf;
    int32_t rc;
    uint32_t jw;
    uint32_t used_after;
    uint32_t new_total;

    test_begin("test_ch_handoff_readback_clusters");
    tf_reset(g_text_src);
    rc = stfs_ch_run(&t->st, &t->job, &t->appr, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_OK ? 0u : 1u), 0u, "handoff run must succeed");
    checku(t->res.phase, STFS_CH_PHASE_DONE, "result phase DONE");
    checku(t->res.approval_ok, 1u, "approval gate passed");
    checku(t->res.approval.job_id, TF_JOB_ID, "approval record echoed (job)");
    checku(t->res.approval.approver_id, TF_APPROVER, "approval record echoed (approver)");
    check(t->res.approval.approved_at_ms == TF_APPROVED_AT, "approval record echoed (time)");
    checku(t->res.readback_ok, 1u, "post-handoff readback ok");
    checku(t->res.readback_crc32c, t->src_crc, "readback crc32c == pre-handoff source crc32c");
    checku(t->res.readback_fnv1a, t->src_fnv, "readback fnv1a == pre-handoff source fnv1a");
    checku(t->res.freed_source_clusters, t->hv.orig_clusters, "source clusters freed count");
    new_total = t->res.data_clusters + t->res.table_clusters;
    check(new_total < t->hv.orig_clusters, "new block uses fewer clusters than source");
    check(t->res.saved_permille >= TF_MIN_SAVING, "saved >= 250 permille (threshold honored)");
    checku(t->hv.used_count, new_total, "only new-block clusters used after handoff");
    checku(hv_used_in_range(&t->hv, t->hv.orig_first, t->hv.orig_clusters), 0u, "source cluster range is free");
    checku(t->hv.map_version, 3u, "file map switched to chunk map");
    checku(tf_journal_phase(), STFS_CH_PHASE_DONE, "journal records DONE");
    check(tf_file_matches_original(), "content readable and byte-identical after handoff");

    /* 同作业重放：零写、幂等、读回仍一致。 */
    jw = t->hv.journal_writes;
    used_after = t->hv.used_count;
    memset(&t->res, 0, sizeof(t->res));
    rc = stfs_ch_run(&t->st, &t->job, &t->appr, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_OK ? 0u : 1u), 0u, "replay of DONE job returns OK");
    checku(t->res.idempotent, 1u, "replay flagged idempotent");
    checku(t->res.readback_ok, 1u, "replay readback ok");
    checku(t->hv.journal_writes, jw, "replay performs zero journal writes");
    checku(t->hv.used_count, used_after, "replay allocates/frees nothing");
    checku(t->hv.map_version, 3u, "replay leaves map at chunk map");
    check(tf_file_matches_original(), "replay still reads identical content");
}

/* ── ③ 预提交回滚（普通失败 + 掉电恢复） ───────────────────────────── */
static void test_ch_rollback_before_commit(void)
{
    tf_t *t = &g_tf;
    int32_t rc;
    uint32_t staged_total;

    test_begin("test_ch_rollback_before_commit");

    /* Part A：普通 I/O 失败在预提交（第 6 个回调 = write_run(data)）⇒ 引擎当场回滚。 */
    tf_reset(g_text_src);
    t->hv.fail_at = 6u;
    rc = stfs_ch_run(&t->st, &t->job, &t->appr, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_ROLLED_BACK ? 0u : 1u), 0u,
           "pre-commit store failure must roll back (ROLLED_BACK)");
    checku(t->res.rolled_back, 1u, "rolled_back evidence set");
    checku(t->res.phase, STFS_CH_PHASE_ROLLED_BACK, "result phase ROLLED_BACK");
    staged_total = t->res.data_clusters + t->res.table_clusters;
    checku(t->res.freed_staged_clusters, staged_total, "freed staged clusters count");
    checku(t->hv.used_count, t->hv.orig_clusters, "cluster bitmap back to source-only after rollback");
    checku(t->hv.map_version, 0u, "map not switched on rollback");
    checku(tf_journal_phase(), STFS_CH_PHASE_ROLLED_BACK, "journal records ROLLED_BACK");
    check(tf_file_matches_original(), "source intact after rollback");
    /* 回滚后可重跑并成功。 */
    t->hv.fail_at = 0u;
    memset(&t->res, 0, sizeof(t->res));
    rc = stfs_ch_run(&t->st, &t->job, &t->appr, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_OK ? 0u : 1u), 0u, "rerun after rollback succeeds");
    checku(t->res.readback_ok, 1u, "rerun readback ok");
    checku(t->hv.map_version, 3u, "rerun commits the map");
    checku(t->hv.used_count, t->res.data_clusters + t->res.table_clusters,
           "rerun leaves only new-block clusters used");
    check(tf_file_matches_original(), "content identical after rollback + rerun");

    /* Part B：掉电（crash）在预提交 ⇒ 独立 recover 回滚，再重跑成功。 */
    tf_reset(g_text_src);
    t->hv.crash_at = 9u;   /* verify 前读回 table：预提交、staging 已分配 */
    rc = stfs_ch_run(&t->st, &t->job, &t->appr, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_INTERRUPTED ? 0u : 1u), 0u, "crash injection surfaces INTERRUPTED");
    check(t->hv.used_count > t->hv.orig_clusters, "staging clusters allocated before crash");
    checku(t->hv.map_version, 0u, "map not switched before crash");
    t->hv.crash_at = 0u;
    rc = stfs_ch_recover(&t->st, &t->job, &t->res);
    checku((uint32_t)(rc == STFS_CH_OK ? 0u : 1u), 0u, "recover succeeds");
    checku(t->res.recovered, 1u, "recover flags recovered");
    checku(t->res.rolled_back, 1u, "recover flags rolled_back");
    checku(t->res.phase, STFS_CH_PHASE_ROLLED_BACK, "recover phase ROLLED_BACK");
    staged_total = t->res.data_clusters + t->res.table_clusters;
    checku(t->res.freed_staged_clusters, staged_total, "recover freed staged clusters");
    checku(t->hv.used_count, t->hv.orig_clusters, "recover returns bitmap to source-only");
    checku(t->hv.map_version, 0u, "recover keeps source map");
    checku(tf_journal_phase(), STFS_CH_PHASE_ROLLED_BACK, "journal ROLLED_BACK after recover");
    check(tf_file_matches_original(), "source intact after crash + recover");
    memset(&t->res, 0, sizeof(t->res));
    rc = stfs_ch_run(&t->st, &t->job, &t->appr, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_OK ? 0u : 1u), 0u, "run after recover succeeds");
    checku(t->res.readback_ok, 1u, "readback ok after recover + rerun");
    checku(t->hv.map_version, 3u, "map committed on rerun");
    check(tf_file_matches_original(), "content identical after crash + recover + rerun");
}

/* ── ④ 每个回调点注入掉电 → 重跑结果一致（哈希比对） ─────────────── */
static void test_ch_crash_every_op_rerun_consistent(void)
{
    tf_t *t = &g_tf;
    int32_t rc;
    uint32_t clean_ops;
    uint32_t clean_hash;
    uint32_t clean_used;
    uint32_t k;

    test_begin("test_ch_crash_every_op_rerun_consistent");
    tf_reset(g_text_src);
    rc = stfs_ch_run(&t->st, &t->job, &t->appr, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_OK ? 0u : 1u), 0u, "clean reference run succeeds");
    clean_ops = t->hv.ops;
    clean_hash = hv_state_hash(&t->hv);
    clean_used = t->hv.used_count;
    printf("  crash-loop: clean_ops=%u clean_used_clusters=%u data=%u table=%u saved=%u%%o\n",
           (unsigned)clean_ops, (unsigned)clean_used, (unsigned)t->res.data_clusters,
           (unsigned)t->res.table_clusters, (unsigned)t->res.saved_permille);
    check(clean_ops >= 12u, "clean run exercises >= 12 store callbacks");

    for (k = 1u; k <= clean_ops; k++) {
        tf_reset(g_text_src);
        t->hv.crash_at = k;
        rc = stfs_ch_run(&t->st, &t->job, &t->appr, &t->io, &t->res);
        if (rc != STFS_CH_ERR_INTERRUPTED) {
            printf("FAIL %s: crash at op %u not reported as INTERRUPTED (rc=%d)\n",
                   g_test_name, (unsigned)k, (int)rc);
            g_fail_cur++; g_fail_total++;
            continue;
        }
        t->hv.crash_at = 0u;
        memset(&t->res, 0, sizeof(t->res));
        rc = stfs_ch_run(&t->st, &t->job, &t->appr, &t->io, &t->res);
        if (rc != STFS_CH_OK) {
            printf("FAIL %s: rerun after crash at op %u returned %d\n",
                   g_test_name, (unsigned)k, (int)rc);
            g_fail_cur++; g_fail_total++;
            continue;
        }
        checku(t->res.readback_ok, 1u, "rerun readback ok");
        checku(t->res.readback_crc32c, t->src_crc, "rerun readback crc == source crc");
        if (hv_state_hash(&t->hv) != clean_hash) {
            printf("FAIL %s: state hash differs after crash at op %u (got %08x want %08x)\n",
                   g_test_name, (unsigned)k, (unsigned)hv_state_hash(&t->hv),
                   (unsigned)clean_hash);
            g_fail_cur++; g_fail_total++;
        }
        checku(t->hv.used_count, clean_used, "no cluster leak after crash + rerun");
        check(tf_file_matches_original(), "content identical after crash + rerun");
        checku(t->hv.map_version, 3u, "map committed after crash + rerun");
    }
}

/* ── ⑤ 不可压缩：如实 SKIP，不留痕迹 ──────────────────────────────── */
static void test_ch_skip_incompressible(void)
{
    tf_t *t = &g_tf;
    uint32_t state0;
    int32_t rc;

    test_begin("test_ch_skip_incompressible");
    tf_reset(g_rand_src);
    state0 = hv_state_hash(&t->hv);
    rc = stfs_ch_run(&t->st, &t->job, &t->appr, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_SKIPPED ? 0u : 1u), 0u, "incompressible source => SKIPPED");
    checku(t->hv.journal_writes, 0u, "skip writes no journal");
    checku(hv_state_hash(&t->hv), state0, "skip leaves persistent state unchanged");
    checku(t->hv.used_count, t->hv.orig_clusters, "skip allocates no clusters");
    checku(t->hv.map_version, 0u, "skip keeps source map");
    check(tf_file_matches_original(), "source intact after skip");
}

/* ── ⑥ 参数检查 ────────────────────────────────────────────────────── */
static void test_ch_bad_args(void)
{
    tf_t *t = &g_tf;
    stfs_ch_io_t bad;
    int32_t rc;

    test_begin("test_ch_bad_args");
    tf_reset(g_text_src);
    rc = stfs_ch_run(0, &t->job, &t->appr, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_BAD_ARG ? 0u : 1u), 0u, "null store => BAD_ARG");
    rc = stfs_ch_run(&t->st, 0, &t->appr, &t->io, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_BAD_ARG ? 0u : 1u), 0u, "null job => BAD_ARG");
    rc = stfs_ch_recover(&t->st, 0, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_BAD_ARG ? 0u : 1u), 0u, "recover null job => BAD_ARG");
    bad = t->io; bad.data_cap = 16u;
    rc = stfs_ch_run(&t->st, &t->job, &t->appr, &bad, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_BAD_ARG ? 0u : 1u), 0u, "undersized data buffer => BAD_ARG");
    bad = t->io; bad.readback_cap = 16u;
    rc = stfs_ch_run(&t->st, &t->job, &t->appr, &bad, &t->res);
    checku((uint32_t)(rc == STFS_CH_ERR_BAD_ARG ? 0u : 1u), 0u, "undersized readback buffer => BAD_ARG");
    checku(t->hv.ops, 0u, "bad args: zero store calls");
    checku(t->hv.map_version, 0u, "bad args: map untouched");
}

int main(void)
{
    tf_fill_text(g_text_src, TF_FILE_SIZE);
    tf_fill_random(g_rand_src, TF_FILE_SIZE);
    if (tf_alloc_fixture() != 0) {
        printf("FAIL alloc: out of memory\n");
        return 1;
    }
    test_ch_requires_approval();
    test_ch_handoff_readback_clusters();
    test_ch_rollback_before_commit();
    test_ch_crash_every_op_rerun_consistent();
    test_ch_skip_incompressible();
    test_ch_bad_args();
    printf("SUMMARY checks=%d failed=%d\n", g_checks, g_fail_total);
    return (g_fail_total == 0) ? 0 : 1;
}
