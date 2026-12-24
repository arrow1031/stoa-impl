/*
 * chunk_handoff.c — v4 压缩卷移交协议实现（freestanding；只经调用方 store 回调碰盘）
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_handoff_internal.h"

#include "chunk_read_internal.h"
#include "lz4_block_internal.h"

typedef struct {
    uint32_t phase;
    uint64_t job_id;
    uint32_t file_size;
    uint32_t chunk_pages;
    uint32_t data_bytes;
    uint32_t table_bytes;
    uint64_t data_first;
    uint32_t data_clusters;
    uint64_t table_first;
    uint32_t table_clusters;
    uint32_t source_crc32c;
    uint32_t source_fnv1a;
    uint32_t table_crc32c;
    uint64_t orig_first;
    uint32_t orig_clusters;
} ch_journal_t;

static void ch_memzero(uint8_t *p, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; i++) { p[i] = 0u; }
}

static uint32_t ch_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t ch_rd64(const uint8_t *p)
{
    return (uint64_t)ch_rd32(p) | ((uint64_t)ch_rd32(p + 4u) << 32);
}

static void ch_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void ch_wr64(uint8_t *p, uint64_t v)
{
    ch_wr32(p, (uint32_t)(v & 0xFFFFFFFFull));
    ch_wr32(p + 4u, (uint32_t)(v >> 32));
}

static uint32_t ch_crc32c_update(uint32_t crc, const uint8_t *p, uint32_t n)
{
    uint32_t i;
    uint32_t b;
    for (i = 0u; i < n; i++) {
        crc ^= (uint32_t)p[i];
        for (b = 0u; b < 8u; b++) {
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
        }
    }
    return crc;
}

static uint32_t ch_crc32c_full(const uint8_t *p, uint32_t n)
{
    return ch_crc32c_update(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}

static uint32_t ch_clusters_of(uint32_t bytes)
{
    if (bytes == 0u) {
        return 0u;
    }
    return (uint32_t)(((uint64_t)bytes + (uint64_t)STFS_CW_CLUSTER_PAYLOAD - 1u) /
                      (uint64_t)STFS_CW_CLUSTER_PAYLOAD);
}

/* ── 批准记录 ─────────────────────────────────────────────────────────── */
uint32_t stfs_ch_approval_crc(const stfs_ch_approval_t *a)
{
    uint8_t b[36];

    if (a == 0) {
        return 0u;
    }
    ch_memzero(b, (uint32_t)sizeof(b));
    ch_wr64(b + 0u, a->job_id);
    ch_wr32(b + 8u, a->src_size);
    ch_wr32(b + 12u, a->src_crc32c);
    ch_wr32(b + 16u, a->src_fnv1a);
    ch_wr32(b + 20u, a->approver_id);
    ch_wr64(b + 24u, a->approved_at_ms);
    ch_wr32(b + 32u, a->approved);
    return ch_crc32c_full(b, 36u);
}

void stfs_ch_approval_seal(stfs_ch_approval_t *a)
{
    if (a == 0) {
        return;
    }
    a->record_crc32c = stfs_ch_approval_crc(a);
}

int32_t stfs_ch_approval_gate(const stfs_ch_job_t *job, const stfs_ch_approval_t *a)
{
#if STFS_CH_MUT_SKIP_APPROVAL
    /* 变异负对照：跳过批准闸门 ⇒ 无批准的移交也能写盘。 */
    (void)job;
    (void)a;
    return STFS_CH_OK;
#else
    if (job == 0 || a == 0) {
        return STFS_CH_ERR_NOT_APPROVED;
    }
    if (a->approved != 1u) {
        return STFS_CH_ERR_NOT_APPROVED;
    }
    if (a->approver_id == 0u || a->approved_at_ms == 0ull) {
        return STFS_CH_ERR_NOT_APPROVED;   /* 没有批准人/时间 = 不算批准 */
    }
    if (a->record_crc32c != stfs_ch_approval_crc(a)) {
        return STFS_CH_ERR_APPROVAL_STALE; /* 记录被改过/没封口 */
    }
    if (a->job_id != job->job_id || a->src_size != job->file_size) {
        return STFS_CH_ERR_APPROVAL_STALE; /* 批准的是另一份作业/另一个大小 */
    }
    return STFS_CH_OK;
#endif
}


/* ── 批准记录盘上 64 B 编码（task-241；布局见 chunk_handoff_internal.h 与本轮 docs）── */
int32_t stfs_ch_approval_encode(const stfs_ch_approval_t *a, uint8_t *out, uint32_t out_bytes)
{
    if (a == 0 || out == 0 || out_bytes < STFS_CH_APPROVAL_RECORD_BYTES) {
        return STFS_CH_ERR_BAD_ARG;
    }
    if (a->record_crc32c != stfs_ch_approval_crc(a)) {
        return STFS_CH_ERR_APPROVAL_STALE;   /* 没封口/被改过的记录不落盘 */
    }
    ch_memzero(out, STFS_CH_APPROVAL_RECORD_BYTES);
    out[0] = (uint8_t)'S'; out[1] = (uint8_t)'T'; out[2] = (uint8_t)'F'; out[3] = (uint8_t)'A';
    out[4] = 1u; out[5] = 0u;                                         /* version = 1 (u16 LE) */
    out[6] = (uint8_t)STFS_CH_APPROVAL_RECORD_BYTES; out[7] = 0u;     /* record_bytes = 64 (u16 LE) */
    ch_wr64(out + 16u, a->job_id);
    ch_wr32(out + 24u, a->src_size);
    ch_wr32(out + 28u, a->src_crc32c);
    ch_wr32(out + 32u, a->src_fnv1a);
    ch_wr32(out + 36u, a->approver_id);
    ch_wr64(out + 40u, a->approved_at_ms);
    ch_wr32(out + 48u, a->approved);
    ch_wr32(out + 52u, a->record_crc32c);
    return STFS_CH_OK;
}

int32_t stfs_ch_approval_decode(const uint8_t *in, uint32_t in_bytes, stfs_ch_approval_t *out)
{
    stfs_ch_approval_t a;

    if (in == 0 || out == 0) {
        return STFS_CH_ERR_BAD_ARG;
    }
    if (in_bytes != STFS_CH_APPROVAL_RECORD_BYTES) {
        return STFS_CH_ERR_RECORD_CORRUPT;
    }
    if (in[0] != (uint8_t)'S' || in[1] != (uint8_t)'T' || in[2] != (uint8_t)'F' || in[3] != (uint8_t)'A') {
        return STFS_CH_ERR_RECORD_CORRUPT;
    }
    if (in[4] != 1u || in[5] != 0u) {
        return STFS_CH_ERR_RECORD_CORRUPT;       /* version 不认识 */
    }
    if (in[6] != (uint8_t)STFS_CH_APPROVAL_RECORD_BYTES || in[7] != 0u) {
        return STFS_CH_ERR_RECORD_CORRUPT;       /* record_bytes 对不上本实现 */
    }
    if (ch_rd32(in + 8u) != 0u || ch_rd32(in + 12u) != 0u || ch_rd64(in + 56u) != 0ull) {
        return STFS_CH_ERR_RECORD_CORRUPT;       /* flags / reserved / reserved_tail 必须 0 */
    }
    ch_memzero((uint8_t *)&a, (uint32_t)sizeof(a));
    a.job_id = ch_rd64(in + 16u);
    a.src_size = ch_rd32(in + 24u);
    a.src_crc32c = ch_rd32(in + 28u);
    a.src_fnv1a = ch_rd32(in + 32u);
    a.approver_id = ch_rd32(in + 36u);
    a.approved_at_ms = ch_rd64(in + 40u);
    a.approved = ch_rd32(in + 48u);
    a.record_crc32c = ch_rd32(in + 52u);
    if (a.record_crc32c != stfs_ch_approval_crc(&a)) {
        return STFS_CH_ERR_APPROVAL_STALE;       /* 字段被改/记录与内容不配 */
    }
    *out = a;
    return STFS_CH_OK;
}

/* ── 写前日志（96 B 单条记录，固定编码、CRC32C 覆盖 [0..92)） ─────────── */
static void ch_jencode(uint8_t *b, const ch_journal_t *j)
{
    uint32_t crc;

    ch_memzero(b, STFS_CH_JOURNAL_BYTES);
    b[0] = (uint8_t)'C'; b[1] = (uint8_t)'H'; b[2] = (uint8_t)'J'; b[3] = (uint8_t)'1';
    ch_wr32(b + 4u, 1u);                        /* version */
    ch_wr32(b + 8u, j->phase);
    ch_wr64(b + 16u, j->job_id);
    ch_wr32(b + 24u, j->file_size);
    ch_wr32(b + 28u, j->chunk_pages);
    ch_wr32(b + 32u, j->data_bytes);
    ch_wr32(b + 36u, j->table_bytes);
    ch_wr64(b + 40u, j->data_first);
    ch_wr32(b + 48u, j->data_clusters);
    ch_wr64(b + 56u, j->table_first);
    ch_wr32(b + 64u, j->table_clusters);
    ch_wr32(b + 68u, j->source_crc32c);
    ch_wr32(b + 72u, j->source_fnv1a);
    ch_wr32(b + 76u, j->table_crc32c);
    ch_wr64(b + 80u, j->orig_first);
    ch_wr32(b + 88u, j->orig_clusters);
    crc = ch_crc32c_full(b, 92u);
    ch_wr32(b + 92u, crc);
}

static int32_t ch_jdecode(const uint8_t *b, ch_journal_t *j)
{
    if (b[0] != (uint8_t)'C' || b[1] != (uint8_t)'H' || b[2] != (uint8_t)'J' ||
        b[3] != (uint8_t)'1') {
        return STFS_CH_ERR_JOURNAL;
    }
    if (ch_rd32(b + 4u) != 1u) {
        return STFS_CH_ERR_JOURNAL;
    }
    if (ch_rd32(b + 92u) != ch_crc32c_full(b, 92u)) {
        return STFS_CH_ERR_JOURNAL;
    }
    j->phase = ch_rd32(b + 8u);
    j->job_id = ch_rd64(b + 16u);
    j->file_size = ch_rd32(b + 24u);
    j->chunk_pages = ch_rd32(b + 28u);
    j->data_bytes = ch_rd32(b + 32u);
    j->table_bytes = ch_rd32(b + 36u);
    j->data_first = ch_rd64(b + 40u);
    j->data_clusters = ch_rd32(b + 48u);
    j->table_first = ch_rd64(b + 56u);
    j->table_clusters = ch_rd32(b + 64u);
    j->source_crc32c = ch_rd32(b + 68u);
    j->source_fnv1a = ch_rd32(b + 72u);
    j->table_crc32c = ch_rd32(b + 76u);
    j->orig_first = ch_rd64(b + 80u);
    j->orig_clusters = ch_rd32(b + 88u);
    return STFS_CH_OK;
}

static int32_t ch_journal_write(const stfs_ch_store_t *st, const ch_journal_t *jr)
{
    uint8_t b[STFS_CH_JOURNAL_BYTES];
    ch_jencode(b, jr);
    return st->journal_write(st->ctx, b, STFS_CH_JOURNAL_BYTES);
}

static void ch_newmap_from_journal(const ch_journal_t *jr, stfs_ch_newmap_t *nm)
{
    ch_memzero((uint8_t *)nm, (uint32_t)sizeof(*nm));
    nm->job_id = jr->job_id;
    nm->file_size = jr->file_size;
    nm->chunk_pages = jr->chunk_pages;
    nm->data_bytes = jr->data_bytes;
    nm->table_bytes = jr->table_bytes;
    nm->data_first_cluster = jr->data_first;
    nm->data_clusters = jr->data_clusters;
    nm->table_first_cluster = jr->table_first;
    nm->table_clusters = jr->table_clusters;
    nm->source_crc32c = jr->source_crc32c;
    nm->source_fnv1a = jr->source_fnv1a;
    nm->table_crc32c = jr->table_crc32c;
}

static void ch_fill_result(stfs_ch_result_t *out, const ch_journal_t *jr)
{
    uint32_t total;
    out->data_clusters = jr->data_clusters;
    out->table_clusters = jr->table_clusters;
    out->orig_clusters = jr->orig_clusters;
    out->data_bytes = jr->data_bytes;
    out->table_bytes = jr->table_bytes;
    out->source_crc32c = jr->source_crc32c;
    out->source_fnv1a = jr->source_fnv1a;
    out->table_crc32c = jr->table_crc32c;
    total = jr->data_clusters + jr->table_clusters;
    if (jr->orig_clusters > total) {
        out->saved_permille = (uint32_t)(((uint64_t)(jr->orig_clusters - total) * 1000ull) /
                                          (uint64_t)jr->orig_clusters);
    } else {
        out->saved_permille = 0u;
    }
}

/* 回滚（预提交）：释放本次 staging 分配、记 ROLLED_BACK。*/
static int32_t ch_rollback(const stfs_ch_store_t *st, uint64_t job_id, ch_journal_t *jr,
                           stfs_ch_result_t *out)
{
    int32_t rc;

    (void)job_id;

#if STFS_CH_MUT_SKIP_ROLLBACK
    /* 变异负对照：回滚不释放 staging 簇（空间泄漏，回滚判据必红）。 */
#else
    rc = st->free_job_run(st->ctx, job_id, STFS_CH_ROLE_DATA);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
    rc = st->free_job_run(st->ctx, job_id, STFS_CH_ROLE_TABLE);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
#endif
    out->freed_staged_clusters += jr->data_clusters + jr->table_clusters;
    out->rolled_back = 1u;
    jr->phase = STFS_CH_PHASE_ROLLED_BACK;
    rc = ch_journal_write(st, jr);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
    out->phase = STFS_CH_PHASE_ROLLED_BACK;
    return STFS_CH_OK;
}

/* 恢复核心：读日志 → 按阶段收场。*can_fresh=1 表示可以（重新）跑完整作业。*/
static int32_t ch_recover_core(const stfs_ch_store_t *st, const stfs_ch_job_t *job,
                               stfs_ch_result_t *out, int32_t *can_fresh,
                               ch_journal_t *jr_out, int32_t *have_jr)
{
    uint8_t jb[STFS_CH_JOURNAL_BYTES];
    uint32_t jlen = 0u;
    int32_t rc;
    ch_journal_t jr;
    ch_journal_t zero;

    ch_memzero((uint8_t *)&jr, (uint32_t)sizeof(jr));
    ch_memzero((uint8_t *)&zero, (uint32_t)sizeof(zero));
    *can_fresh = 1;
    if (have_jr != 0) { *have_jr = 0; }
    if (jr_out != 0) { *jr_out = zero; }

    rc = st->journal_read(st->ctx, jb, STFS_CH_JOURNAL_BYTES, &jlen);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
    if (jlen == 0u) {
        out->phase = STFS_CH_PHASE_NONE;
        return STFS_CH_OK;
    }
    if (jlen != STFS_CH_JOURNAL_BYTES) {
        out->last_error = (int32_t)jlen;
        return STFS_CH_ERR_JOURNAL;
    }
    rc = ch_jdecode(jb, &jr);
    if (rc != STFS_CH_OK) {
        out->last_error = rc;
        return STFS_CH_ERR_JOURNAL;
    }
    if (jr.job_id != job->job_id) {
        /* 上一条记录是别的作业：只有已收场（DONE/ROLLED_BACK）才允许覆盖；未收场 ⇒ 状态矛盾。*/
        if (jr.phase == STFS_CH_PHASE_DONE || jr.phase == STFS_CH_PHASE_ROLLED_BACK) {
            out->phase = STFS_CH_PHASE_NONE;
            return STFS_CH_OK;
        }
        out->last_error = STFS_CH_ERR_STATE;
        return STFS_CH_ERR_STATE;
    }
    if (have_jr != 0) { *have_jr = 1; }
    if (jr_out != 0) { *jr_out = jr; }
    ch_fill_result(out, &jr);
    out->phase = jr.phase;

    switch (jr.phase) {
    case STFS_CH_PHASE_DONE:
        out->recovered = 1u;
        out->idempotent = 1u;
        *can_fresh = 0;
        return STFS_CH_OK;
    case STFS_CH_PHASE_ROLLED_BACK:
        *can_fresh = 1;
        return STFS_CH_OK;
    case STFS_CH_PHASE_PREPARE:
    case STFS_CH_PHASE_STAGED: {
        int32_t is_new = 0;
        if (jr.phase == STFS_CH_PHASE_STAGED) {
            stfs_ch_newmap_t nm;
            ch_newmap_from_journal(&jr, &nm);
            rc = st->map_is_new(st->ctx, &nm, &is_new);
            if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
            if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
        }
        if (is_new != 0) {
            /* 提交点已落（掉电在 commit_map 之后、journal COMMITTED 之前）⇒ 续完。 */
            out->recovered = 1u;
            rc = st->free_run(st->ctx, jr.orig_first, jr.orig_clusters);
            if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
            if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
            out->freed_source_clusters += jr.orig_clusters;
            jr.phase = STFS_CH_PHASE_DONE;
            rc = ch_journal_write(st, &jr);
            if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
            if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
            out->phase = STFS_CH_PHASE_DONE;
            *can_fresh = 0;
            if (jr_out != 0) { *jr_out = jr; }
            return STFS_CH_OK;
        }
        /* 提交点未落 ⇒ 回滚，然后允许重做。 */
        out->recovered = 1u;
        rc = ch_rollback(st, job->job_id, &jr, out);
        if (rc != STFS_CH_OK) { return rc; }
        if (jr_out != 0) { *jr_out = jr; }
        *can_fresh = 1;
        return STFS_CH_OK;
    }
    case STFS_CH_PHASE_COMMITTED:
        out->recovered = 1u;
        rc = st->free_run(st->ctx, jr.orig_first, jr.orig_clusters);
        if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
        if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
        out->freed_source_clusters += jr.orig_clusters;
        jr.phase = STFS_CH_PHASE_DONE;
        rc = ch_journal_write(st, &jr);
        if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
        if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
        out->phase = STFS_CH_PHASE_DONE;
        *can_fresh = 0;
        if (jr_out != 0) { *jr_out = jr; }
        return STFS_CH_OK;
    default:
        out->last_error = STFS_CH_ERR_STATE;
        return STFS_CH_ERR_STATE;
    }
}

int32_t stfs_ch_recover(const stfs_ch_store_t *st, const stfs_ch_job_t *job, stfs_ch_result_t *out)
{
    stfs_ch_result_t local;
    int32_t can_fresh = 0;
    int32_t rc;

    if (out == 0) { out = &local; }
    ch_memzero((uint8_t *)out, (uint32_t)sizeof(*out));
    if (st == 0 || job == 0) {
        return STFS_CH_ERR_BAD_ARG;
    }
    rc = ch_recover_core(st, job, out, &can_fresh, 0, 0);
    (void)can_fresh;
    return rc;
}

/* 提交后读回：经读侧把新块解回来，整文件哈希必须等于原文哈希。*/
static int32_t ch_readback(const stfs_ch_store_t *st, const ch_journal_t *jr,
                           const stfs_ch_io_t *io, stfs_ch_result_t *out)
{
    stfs_ch_newmap_t nm;
    stfs_cr_t cr;
    uint32_t got = 0u;
    uint32_t crc;
    uint32_t fnv = 2166136261u;
    uint32_t i;
    int32_t rc;

    if (io == 0 || io->readback == 0 || io->readback_cap < jr->file_size ||
        io->data == 0 || io->table == 0 || io->page_buf == 0) {
        return STFS_CH_OK;   /* 没给读回缓冲：不留读回读数（recover 路径） */
    }
    ch_newmap_from_journal(jr, &nm);
    rc = st->read_run(st->ctx, nm.data_first_cluster, nm.data_clusters, io->data, nm.data_bytes);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
    rc = st->read_run(st->ctx, nm.table_first_cluster, nm.table_clusters, io->table, nm.table_bytes);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
    rc = stfs_cr_open(io->table, nm.table_bytes, (uint64_t)nm.file_size,
                      (uint64_t)nm.data_bytes, &cr);
    if (rc != STFS_CR_OK) {
        out->readback_ok = 0u;
        out->last_error = rc;
        return STFS_CH_OK;
    }
    rc = stfs_cr_read(&cr, io->data, nm.data_bytes, 0u, nm.file_size,
                      io->readback, io->readback_cap, io->page_buf, &got);
    if (rc != STFS_CR_OK) {
        out->readback_ok = 0u;
        out->last_error = rc;
        return STFS_CH_OK;
    }
    crc = ch_crc32c_update(0xFFFFFFFFu, io->readback, got);
    for (i = 0u; i < got; i++) {
        fnv ^= (uint32_t)io->readback[i];
        fnv *= 16777619u;
    }
    out->readback_crc32c = crc ^ 0xFFFFFFFFu;
    out->readback_fnv1a = fnv;
    out->readback_ok = (got == jr->file_size && out->readback_crc32c == jr->source_crc32c &&
                        out->readback_fnv1a == jr->source_fnv1a) ? 1u : 0u;
    return STFS_CH_OK;
}

static int32_t ch_io_ok(const stfs_ch_job_t *job, const stfs_ch_io_t *io)
{
    uint32_t table_need;

    if (job == 0 || io == 0) { return STFS_CH_ERR_BAD_ARG; }
    if (job->file_size == 0u || job->orig_clusters == 0u) { return STFS_CH_ERR_BAD_ARG; }
    if (job->chunk_pages != 1u && job->chunk_pages != 2u && job->chunk_pages != 4u &&
        job->chunk_pages != 8u) {
        return STFS_CH_ERR_BAD_ARG;
    }
    table_need = stfs_cw_table_bytes_needed(job->file_size, job->chunk_pages);
    if (table_need == 0u) { return STFS_CH_ERR_BAD_ARG; }
    if (io->src == 0 || io->src_cap < job->file_size) { return STFS_CH_ERR_BAD_ARG; }
    if (io->data == 0 || io->data_cap < stfs_cw_data_bytes_max(job->file_size)) {
        return STFS_CH_ERR_BAD_ARG;
    }
    if (io->table == 0 || io->table_cap < table_need) { return STFS_CH_ERR_BAD_ARG; }
    if (io->scratch == 0 || io->scratch_cap < STFS_CW_SCRATCH_BYTES) { return STFS_CH_ERR_BAD_ARG; }
    if (io->page_buf == 0 || io->page_buf_cap < STFS_CW_PAGE_BYTES) { return STFS_CH_ERR_BAD_ARG; }
    if (io->lz4_workspace == 0 || io->lz4_workspace_bytes < STFS_LZ4_WORKSPACE_BYTES) {
        return STFS_CH_ERR_BAD_ARG;
    }
    if ((((uintptr_t)io->lz4_workspace) & (uintptr_t)3u) != 0u) { return STFS_CH_ERR_BAD_ARG; }
    if (io->readback == 0 || io->readback_cap < job->file_size) { return STFS_CH_ERR_BAD_ARG; }
    return STFS_CH_OK;
}

int32_t stfs_ch_run(const stfs_ch_store_t *st, const stfs_ch_job_t *job,
                    const stfs_ch_approval_t *approval,
                    const stfs_ch_io_t *io, stfs_ch_result_t *out)
{
    stfs_ch_result_t local;
    ch_journal_t jr;
    int32_t can_fresh = 0;
    int32_t have_jr = 0;
    int32_t rc;
    uint32_t data_clusters;
    uint32_t table_clusters;
    uint64_t data_first = 0ull;
    uint64_t table_first = 0ull;
    stfs_cw_options_t opts;
    stfs_cw_io_t cwio;
    stfs_cw_result_t cw;
    uint32_t vpages = 0u;
    uint32_t bad = STFS_CW_NO_BAD_OFFSET;
    uint32_t maxcl = 0u;
    uint32_t persisted_phase;

    if (out == 0) { out = &local; }
    ch_memzero((uint8_t *)out, (uint32_t)sizeof(*out));
    if (st == 0 || job == 0 || io == 0) {
        return STFS_CH_ERR_BAD_ARG;
    }

    /* ① 批准闸门：在**任何** store 调用之前（没批准连 journal 都不读）。 */
    rc = stfs_ch_approval_gate(job, approval);
    if (rc != STFS_CH_OK) {
        out->last_error = rc;
        return rc;
    }
    if (approval == 0) {
        /* 变异构建下闸门会放人，但没有批准记录可抄 ⇒ 仍拒（不许空指针/假装有记录）。 */
        out->last_error = STFS_CH_ERR_NOT_APPROVED;
        return STFS_CH_ERR_NOT_APPROVED;
    }
    out->approval = *approval;
    out->approval_ok = 1u;

    rc = ch_io_ok(job, io);
    if (rc != STFS_CH_OK) {
        out->last_error = rc;
        return rc;
    }

    /* ② 恢复：读日志、按阶段收场（回滚 / 续完 / 幂等）。 */
    rc = ch_recover_core(st, job, out, &can_fresh, &jr, &have_jr);
    if (rc != STFS_CH_OK) {
        return rc;   /* 注意：INTERRUPTED 走这里（模拟掉电，不做清理） */
    }
    persisted_phase = out->phase;
    if (can_fresh == 0) {
        /* 已 DONE（本次幂等重放，或刚从提交点后恢复续完）：只做读回证据。 */
        rc = ch_readback(st, &jr, io, out);
        if (rc != STFS_CH_OK) { return rc; }
        return STFS_CH_OK;
    }

    /* ③ 读原文 + 写侧产块 + 哈希绑定批准记录。 */
    rc = st->src_read(st->ctx, job->job_id, 0u, io->src, job->file_size);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
    ch_memzero((uint8_t *)&opts, (uint32_t)sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.chunk_pages = job->chunk_pages;
    opts.data_first_cluster = 0ull;
    opts.min_saving_permille = job->min_saving_permille;
    opts.flags = 0u;
    ch_memzero((uint8_t *)&cwio, (uint32_t)sizeof(cwio));
    cwio.data_out = io->data;       cwio.data_cap = io->data_cap;
    cwio.table_out = io->table;     cwio.table_cap = io->table_cap;
    cwio.scratch = io->scratch;     cwio.scratch_cap = io->scratch_cap;
    cwio.page_buf = io->page_buf;   cwio.page_buf_cap = io->page_buf_cap;
    cwio.lz4_workspace = io->lz4_workspace;
    cwio.lz4_workspace_bytes = io->lz4_workspace_bytes;
    ch_memzero((uint8_t *)&cw, (uint32_t)sizeof(cw));
    rc = stfs_cw_compress(io->src, job->file_size, &opts, &cwio, &cw);
    if (rc == STFS_CW_SKIP) {
        out->last_error = STFS_CW_SKIP;
        return STFS_CH_SKIPPED;   /* 不产块、不占新簇、原文不动 */
    }
    if (rc != STFS_CW_OK || cw.handoff_ready != 1u) {
        out->last_error = rc;
        return STFS_CH_ERR_VERIFY;
    }
    if (cw.source_crc32c != approval->src_crc32c || cw.source_fnv1a != approval->src_fnv1a) {
        out->last_error = STFS_CH_ERR_APPROVAL_STALE;
        return STFS_CH_ERR_APPROVAL_STALE;   /* 批准的不是这份原文 */
    }
    if (cw.orig_clusters != job->orig_clusters) {
        out->last_error = STFS_CH_ERR_BAD_ARG;
        return STFS_CH_ERR_BAD_ARG;
    }
    data_clusters = cw.data_clusters;
    table_clusters = ch_clusters_of(cw.table_bytes);
    if (data_clusters == 0u || table_clusters == 0u) {
        out->last_error = STFS_CH_ERR_VERIFY;
        return STFS_CH_ERR_VERIFY;
    }

    /* ④ journal PREPARE：先记意图（含簇数/哈希），再分配。 */
    ch_memzero((uint8_t *)&jr, (uint32_t)sizeof(jr));
    jr.phase = STFS_CH_PHASE_PREPARE;
    jr.job_id = job->job_id;
    jr.file_size = job->file_size;
    jr.chunk_pages = job->chunk_pages;
    jr.data_bytes = cw.data_bytes;
    jr.table_bytes = cw.table_bytes;
    jr.data_first = 0ull;
    jr.data_clusters = data_clusters;
    jr.table_first = 0ull;
    jr.table_clusters = table_clusters;
    jr.source_crc32c = cw.source_crc32c;
    jr.source_fnv1a = cw.source_fnv1a;
    jr.table_crc32c = cw.table_crc32c;
    jr.orig_first = job->orig_first_cluster;
    jr.orig_clusters = job->orig_clusters;
    rc = ch_journal_write(st, &jr);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
    out->phase = STFS_CH_PHASE_PREPARE;
    persisted_phase = STFS_CH_PHASE_PREPARE;
    ch_fill_result(out, &jr);

    /* ⑤ 分配 + 绑定首簇 + 写新簇。 */
    rc = st->alloc_run(st->ctx, job->job_id, STFS_CH_ROLE_DATA, data_clusters, &data_first);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; rc = ch_rollback(st, job->job_id, &jr, out);
                  return (rc == STFS_CH_OK) ? STFS_CH_ROLLED_BACK : rc; }
    rc = st->alloc_run(st->ctx, job->job_id, STFS_CH_ROLE_TABLE, table_clusters, &table_first);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; rc = ch_rollback(st, job->job_id, &jr, out);
                  return (rc == STFS_CH_OK) ? STFS_CH_ROLLED_BACK : rc; }
    out->staged_clusters = data_clusters + table_clusters;
    rc = stfs_cw_bind_data_first(io->table, cw.table_bytes, data_first);
    if (rc != STFS_CW_OK) { out->last_error = rc; rc = ch_rollback(st, job->job_id, &jr, out);
                            return (rc == STFS_CH_OK) ? STFS_CH_ROLLED_BACK : rc; }
    rc = st->write_run(st->ctx, data_first, data_clusters, io->data, cw.data_bytes);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; rc = ch_rollback(st, job->job_id, &jr, out);
                  return (rc == STFS_CH_OK) ? STFS_CH_ROLLED_BACK : rc; }
    rc = st->write_run(st->ctx, table_first, table_clusters, io->table, cw.table_bytes);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; rc = ch_rollback(st, job->job_id, &jr, out);
                  return (rc == STFS_CH_OK) ? STFS_CH_ROLLED_BACK : rc; }

    /* ⑥ 从 store 读回落盘字节再校验（提交前必须逐页等于原文）。 */
    rc = st->read_run(st->ctx, data_first, data_clusters, io->data, cw.data_bytes);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; rc = ch_rollback(st, job->job_id, &jr, out);
                  return (rc == STFS_CH_OK) ? STFS_CH_ROLLED_BACK : rc; }
    rc = st->read_run(st->ctx, table_first, table_clusters, io->table, cw.table_bytes);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; rc = ch_rollback(st, job->job_id, &jr, out);
                  return (rc == STFS_CH_OK) ? STFS_CH_ROLLED_BACK : rc; }
    rc = stfs_cw_verify(io->table, cw.table_bytes, io->data, cw.data_bytes,
                        io->src, job->file_size, io->page_buf, io->page_buf_cap,
                        &vpages, &bad, &maxcl);
    out->verify_pages = vpages;
    if (rc != STFS_CW_OK || bad != STFS_CW_NO_BAD_OFFSET || vpages != cw.page_count) {
        out->last_error = STFS_CH_ERR_VERIFY;
        rc = ch_rollback(st, job->job_id, &jr, out);
        return (rc == STFS_CH_OK) ? STFS_CH_ROLLED_BACK : rc;
    }

    /* ⑦ journal STAGED（记下新簇地址）→ commit_map（提交点）→ journal COMMITTED。 */
    jr.data_first = data_first;
    jr.table_first = table_first;
    jr.phase = STFS_CH_PHASE_STAGED;
    rc = ch_journal_write(st, &jr);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; rc = ch_rollback(st, job->job_id, &jr, out);
                  return (rc == STFS_CH_OK) ? STFS_CH_ROLLED_BACK : rc; }
    out->phase = STFS_CH_PHASE_STAGED;
    persisted_phase = STFS_CH_PHASE_STAGED;
    {
        stfs_ch_newmap_t nm;
        ch_newmap_from_journal(&jr, &nm);
        rc = st->commit_map(st->ctx, &nm, job);
    }
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; rc = ch_rollback(st, job->job_id, &jr, out);
                  return (rc == STFS_CH_OK) ? STFS_CH_ROLLED_BACK : rc; }
    jr.phase = STFS_CH_PHASE_COMMITTED;
    rc = ch_journal_write(st, &jr);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }  /* 提交点已落：留给恢复续完 */
    out->phase = STFS_CH_PHASE_COMMITTED;
    persisted_phase = STFS_CH_PHASE_COMMITTED;

    /* ⑧ 释放原文簇（幂等）→ journal DONE → 读回哈希。 */
    rc = st->free_run(st->ctx, jr.orig_first, jr.orig_clusters);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
    out->freed_source_clusters += jr.orig_clusters;
    jr.phase = STFS_CH_PHASE_DONE;
    rc = ch_journal_write(st, &jr);
    if (rc == STFS_CH_STORE_CRASH) { return STFS_CH_ERR_INTERRUPTED; }
    if (rc < 0) { out->last_error = rc; return STFS_CH_ERR_STORE; }
    out->phase = STFS_CH_PHASE_DONE;
    (void)persisted_phase;

    rc = ch_readback(st, &jr, io, out);
    if (rc != STFS_CH_OK) { return rc; }
    if (out->readback_ok != 1u) {
        out->last_error = STFS_CH_ERR_VERIFY;
        return STFS_CH_ERR_VERIFY;
    }
    return STFS_CH_OK;
}
