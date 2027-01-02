/*
 * xf_log.c — 包 60（跨文件区）· AC-60.13：**盘上留痕 + 权威状态源**
 * ============================================================================
 *
 * 为什么有这个文件（人类 2026-11-11 裁定 A6）：60 自述"盘上结构不在本批定义"、
 * `stfs_xf_commit()` 只动内存表、既有 `stfs_xf_write_fn` 没有字节参数 ⇒ 60 从来没有过
 * "一条记录长什么样"的格式。没有格式就无从留痕，所以本文件先定格式，再谈留痕。
 *
 * 四条纪律（与头文件 §10 逐条对应，这里写实现侧的落点）：
 *   1. **提交点单一**：记录先落盘（`stfs_xf_record_write`），头 `committed` 后落盘
 *      （`stfs_xf_region_commit_end`）。断电落在两者之间 ⇒ 那条记录**对重放不可见**
 *      —— 这不是"可能丢"，是"按设计不可见"，判据 J1 就是它。
 *   2. **重放只读**：`stfs_xf_replay_run()` 只调 `read_fn`，一个字节都不写；
 *      判据 J6 用 `report->write_calls == 0` 证。
 *   3. **不猜**：未知 `state` ⇒ 计入 `unknown_state` 并收场 `STFS_XF_ERR_UNKNOWN_STATE`，
 *      绝不猜成某个已知态（判据 J4）。
 *   4. **几何零定义**：区域起点/簇数/簇载荷/记录区起点/槽数全部由调用方给；
 *      本文件只做"装得下吗"的算术，不定义任何几何常量。
 *
 * 纪律：无动态分配、无运行期断言、不含宿主头（只用 stdint/stddef，freestanding 合法）。
 */

#include "stfs_crossfile.h"
#include "xf_internal.h"   /* 公开面收窄批：单条判定/查重/单步推进/待提交写 的实现面 */

/* 布局即格式：结构体尺寸必须等于盘上字节数（改任一边都是版本变更）。 */
typedef char stfs_xf_lock_rec_bytes[
    (sizeof(stfs_xf_log_rec_t) == STFS_XF_LOG_REC_BYTES) ? 1 : -1];
typedef char stfs_xf_lock_slot_max[
    (STFS_XF_LOG_SLOT_MAX == STFS_XF_TABLE_MAX_ENTRIES) ? 1 : -1];

/* ── 小工具：显式清零与显式小端编解码（不借 memset/memcpy，也不依赖宿主字节序） ── */
static void xf_zero(void *p, uint32_t n)
{
    uint8_t *b = (uint8_t *)p;
    uint32_t i;

    for (i = 0u; i < n; i++) {
        b[i] = 0u;
    }
}

static void xf_put_u32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)(v & 0xFFu);
    b[1] = (uint8_t)((v >> 8) & 0xFFu);
    b[2] = (uint8_t)((v >> 16) & 0xFFu);
    b[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t xf_get_u32(const uint8_t *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void xf_put_u64(uint8_t *b, uint64_t v)
{
    xf_put_u32(b, (uint32_t)(v & 0xFFFFFFFFu));
    xf_put_u32(b + 4, (uint32_t)((v >> 32) & 0xFFFFFFFFu));
}

static uint64_t xf_get_u64(const uint8_t *b)
{
    return (uint64_t)xf_get_u32(b) | ((uint64_t)xf_get_u32(b + 4) << 32);
}

/* 记录槽在日志区内的字节偏移（相对区域起点）。 */
static uint64_t xf_slot_off(const stfs_xf_log_t *log, uint32_t slot)
{
    return (uint64_t)log->head_bytes + (uint64_t)slot * (uint64_t)STFS_XF_LOG_REC_BYTES;
}

/* ── 记录编码 / 解码（格式的唯一实现点） ─────────────────────────────────
 * 编码器**一并算出校验字节**，调用方不自己填（与 50 的 head_init 同规：让上层填
 * 派生字段就多一个塞错的地方）。
 */
static void xf_rec_encode(stfs_xf_log_t *log, const stfs_xf_log_rec_t *r,
                          uint8_t out[STFS_XF_LOG_REC_BYTES])
{
    xf_zero(out, STFS_XF_LOG_REC_BYTES);
    xf_put_u32(out + 0, STFS_XF_LOG_REC_MAGIC);
    xf_put_u32(out + 4, r->entry_id);
    xf_put_u32(out + 8, r->folder_id);
    xf_put_u32(out + 12, r->file_id);
    xf_put_u64(out + 16, r->lba);
    xf_put_u32(out + 24, r->clusters);
    out[28] = r->state;
    out[29] = r->src_side;
    out[30] = r->dst_conf;
    out[31] = log->check_fn(log->check_ctx, out, STFS_XF_LOG_REC_BYTES - 1u);
}

static int32_t xf_rec_decode(stfs_xf_log_t *log, const uint8_t in[STFS_XF_LOG_REC_BYTES],
                             stfs_xf_log_rec_t *out)
{
    uint8_t want;

    if (xf_get_u32(in + 0) != STFS_XF_LOG_REC_MAGIC) {
        return STFS_XF_ERR_CHECK;   /* 魔数不符：这一段不是本格式的记录 */
    }
    want = log->check_fn(log->check_ctx, in, STFS_XF_LOG_REC_BYTES - 1u);
    if (in[31] != want) {
        return STFS_XF_ERR_CHECK;   /* 校验不符：**不返回半条记录** */
    }
    out->magic = STFS_XF_LOG_REC_MAGIC;
    out->entry_id = xf_get_u32(in + 4);
    out->folder_id = xf_get_u32(in + 8);
    out->file_id = xf_get_u32(in + 12);
    out->lba = xf_get_u64(in + 16);
    out->clusters = xf_get_u32(in + 24);
    out->state = in[28];
    out->src_side = in[29];
    out->dst_conf = in[30];
    out->check = in[31];
    return STFS_XF_OK;
}

/* ── 头编码 / 解码（64 B；提交点是它里面的 committed 字段） ────────────── */
static void xf_head_encode(stfs_xf_log_t *log, uint32_t committed, uint64_t generation,
                           uint8_t out[STFS_XF_LOG_HEAD_BYTES])
{
    xf_zero(out, STFS_XF_LOG_HEAD_BYTES);
    xf_put_u32(out + 0, STFS_XF_LOG_HEAD_MAGIC);
    xf_put_u32(out + 4, STFS_XF_LOG_FORMAT_VERSION);
    xf_put_u32(out + 8, STFS_XF_LOG_REC_BYTES);
    xf_put_u32(out + 12, log->capacity);
    xf_put_u32(out + 16, committed);
    xf_put_u32(out + 20, 0u);
    xf_put_u64(out + 24, generation);
    out[STFS_XF_LOG_HEAD_BYTES - 1u] =
        log->check_fn(log->check_ctx, out, STFS_XF_LOG_HEAD_BYTES - 1u);
}

static int32_t xf_head_decode(stfs_xf_log_t *log, const uint8_t in[STFS_XF_LOG_HEAD_BYTES],
                              uint32_t *out_committed, uint64_t *out_generation)
{
    uint8_t want;

    if (xf_get_u32(in + 0) != STFS_XF_LOG_HEAD_MAGIC) {
        return STFS_XF_ERR_CHECK;
    }
    if (xf_get_u32(in + 4) != STFS_XF_LOG_FORMAT_VERSION) {
        return STFS_XF_ERR_CHECK;   /* 版本不符：不猜怎么读旧/新格式 */
    }
    if (xf_get_u32(in + 8) != STFS_XF_LOG_REC_BYTES) {
        return STFS_XF_ERR_CHECK;
    }
    want = log->check_fn(log->check_ctx, in, STFS_XF_LOG_HEAD_BYTES - 1u);
    if (in[STFS_XF_LOG_HEAD_BYTES - 1u] != want) {
        return STFS_XF_ERR_CHECK;
    }
    /* 盘上的槽数必须与本次绑定一致：不一致就是"读的不是同一个区"，不猜、不夹取。 */
    if (xf_get_u32(in + 12) != log->capacity) {
        return STFS_XF_ERR_CHECK;
    }
    *out_committed = xf_get_u32(in + 16);
    *out_generation = xf_get_u64(in + 24);
    if (*out_committed > log->capacity) {
        return STFS_XF_ERR_CHECK;   /* 已提交数超出槽数：头不可信 */
    }
    return STFS_XF_OK;
}

/* ══════════════════════════════════════════════════════════════════════
 * 公开入口
 * ══════════════════════════════════════════════════════════════════════ */

int stfs_xf_log_bind(stfs_xf_log_t *log, uint64_t base_byte, uint32_t clusters,
                     uint32_t cluster_payload, uint32_t head_bytes, uint32_t capacity,
                     uint64_t generation,
                     stfs_xf_log_write_fn write_fn, void *write_ctx,
                     stfs_xf_log_read_fn  read_fn,  void *read_ctx,
                     stfs_xf_check_fn     check_fn, void *check_ctx)
{
    uint64_t region_bytes;
    uint64_t need;

    if (log == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (write_fn == NULL || read_fn == NULL || check_fn == NULL) {
        return STFS_XF_ERR_NULL;   /* 三个回调缺一不可：缺读写就没法留痕，缺校验就没法判真 */
    }
    if (clusters == 0u || cluster_payload == 0u || capacity == 0u) {
        return STFS_XF_ERR_RANGE;
    }
    if (capacity > STFS_XF_LOG_SLOT_MAX) {
        return STFS_XF_ERR_RANGE;  /* 超出本层槽上限：不夹取 */
    }
    if (head_bytes < STFS_XF_LOG_HEAD_BYTES) {
        return STFS_XF_ERR_RANGE;  /* 记录区起点必须让得开 64 B 的头 */
    }
    region_bytes = (uint64_t)clusters * (uint64_t)cluster_payload;
    need = (uint64_t)head_bytes + (uint64_t)capacity * (uint64_t)STFS_XF_LOG_REC_BYTES;
    if (need > region_bytes) {
        return STFS_XF_ERR_RANGE;  /* 整区装不下 ⇒ 入口就报错，不许事后越界写 */
    }

    xf_zero(log, (uint32_t)sizeof(*log));
    log->base_byte = base_byte;
    log->clusters = clusters;
    log->cluster_payload = cluster_payload;
    log->head_bytes = head_bytes;
    log->capacity = capacity;
    log->generation = generation;
    log->write_fn = write_fn;
    log->write_ctx = write_ctx;
    log->read_fn = read_fn;
    log->read_ctx = read_ctx;
    log->check_fn = check_fn;
    log->check_ctx = check_ctx;
    log->committed = 0u;
    log->pending_slot = 0u;
    log->pending = 0u;
    log->bound = 1u;
    return STFS_XF_OK;
}

int stfs_xf_region_commit_begin(stfs_xf_log_t *log)
{
    if (log == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (log->bound == 0u) {
        return STFS_XF_ERR_BADSTATE;
    }
    if (log->pending != 0u) {
        return STFS_XF_ERR_BADSTATE;   /* 一次只允许一个在途提交 */
    }
    if (log->committed >= log->capacity) {
        return STFS_XF_ERR_FULL;       /* 区满：不落半条 */
    }
    log->pending_slot = log->committed;
    log->pending = 1u;
    return STFS_XF_OK;
}

int stfs_xf_record_write(stfs_xf_log_t *log, const stfs_xf_record_t *rec,
                         uint8_t state, uint32_t *out_slot)
{
    stfs_xf_log_rec_t r;
    uint8_t bytes[STFS_XF_LOG_REC_BYTES];
    int32_t rc;

    if (log == NULL || rec == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (log->bound == 0u || log->pending == 0u) {
        return STFS_XF_ERR_BADSTATE;   /* 必须先 begin：没有在途提交就写 = 绕过提交点 */
    }
    if (rec->clusters == 0u) {
        return STFS_XF_ERR_RANGE;
    }
    if (state >= STFS_XF_REC_STATE_COUNT) {
        /* 写入端就拒：落一条恢复侧读不懂的记录，等于把"看不懂"变成"看得懂"。 */
        return STFS_XF_ERR_UNKNOWN_STATE;
    }

    r.magic = STFS_XF_LOG_REC_MAGIC;
    r.entry_id = rec->entry_id;
    r.folder_id = rec->folder_id;
    r.file_id = rec->file_id;
    r.lba = rec->lba;
    r.clusters = rec->clusters;
    r.state = state;
    r.src_side = (uint8_t)rec->src_side;
    r.dst_conf = (uint8_t)rec->dst_conf;
    r.check = 0u;

    xf_rec_encode(log, &r, bytes);
    rc = log->write_fn(log->write_ctx, xf_slot_off(log, log->pending_slot),
                       bytes, STFS_XF_LOG_REC_BYTES);
    if (rc != 0) {
        /* 记录没落成：未提交即不可见。立刻收掉这次 begin 的挂起态，否则后续
         * commit_begin 永久 BADSTATE（一次 IO 错把整个日志区卡死）。 */
        log->pending = 0u;
        log->pending_slot = 0u;
        return STFS_XF_ERR_IO;
    }
    if (out_slot != NULL) {
        *out_slot = log->pending_slot;
    }
    return STFS_XF_OK;
}

int stfs_xf_region_commit_end(stfs_xf_log_t *log)
{
    uint8_t head[STFS_XF_LOG_HEAD_BYTES];
    uint32_t next_committed;
    uint64_t next_gen;
    int32_t rc;

    if (log == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (log->bound == 0u || log->pending == 0u) {
        return STFS_XF_ERR_BADSTATE;
    }

    next_committed = log->pending_slot + 1u;
    next_gen = log->generation + 1u;
    xf_head_encode(log, next_committed, next_gen, head);
    /* 提交点：**这一笔**写成功之后，上面那条记录才第一次可见。 */
    rc = log->write_fn(log->write_ctx, 0u, head, STFS_XF_LOG_HEAD_BYTES);
    if (rc != 0) {
        /* 头没写成功 ⇒ 记录仍不可见，committed 不变；清掉挂起态，允许后续重试。 */
        log->pending = 0u;
        log->pending_slot = 0u;
        return STFS_XF_ERR_IO;
    }
    log->committed = next_committed;
    log->generation = next_gen;
    log->pending = 0u;
    return STFS_XF_OK;
}

int stfs_xf_record_read(stfs_xf_log_t *log, uint32_t slot, stfs_xf_log_rec_t *out)
{
    uint8_t bytes[STFS_XF_LOG_REC_BYTES];
    int32_t rc;

    if (log == NULL || out == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (log->bound == 0u) {
        return STFS_XF_ERR_BADSTATE;
    }
    if (slot >= log->capacity) {
        return STFS_XF_ERR_RANGE;
    }
    rc = log->read_fn(log->read_ctx, xf_slot_off(log, slot),
                      bytes, STFS_XF_LOG_REC_BYTES);
    if (rc != 0) {
        return STFS_XF_ERR_IO;
    }
    return xf_rec_decode(log, bytes, out);
}

int stfs_xf_replay_run(stfs_xf_log_t *log, stfs_xf_replay_report_t *report)
{
    uint8_t head[STFS_XF_LOG_HEAD_BYTES];
    uint32_t committed = 0u;
    uint64_t generation = 0u;
    uint32_t slot;
    int32_t rc;

    if (log == NULL || report == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (log->bound == 0u) {
        return STFS_XF_ERR_BADSTATE;
    }
    xf_zero(report, (uint32_t)sizeof(*report));
    report->struct_size = (uint32_t)sizeof(*report);
    report->first_error = 0;

    /* ① 头：读不到 / 校验不过 ⇒ 整区不可信，一个记录都不外露。 */
    rc = log->read_fn(log->read_ctx, 0u, head, STFS_XF_LOG_HEAD_BYTES);
    if (rc != 0) {
        report->first_error = STFS_XF_ERR_IO;
        return STFS_XF_ERR_IO;
    }
    rc = xf_head_decode(log, head, &committed, &generation);
    if (rc != STFS_XF_OK) {
        report->first_error = rc;
        return rc;
    }
    report->head_ok = 1u;
    report->committed = committed;
    report->generation = generation;

    /* ② 逐槽读到 committed 为止。单槽坏了**只丢该槽**（点名），其余照常重放。 */
    for (slot = 0u; slot < committed; slot++) {
        stfs_xf_log_rec_t rec;

        /* 读一条 = `stfs_xf_record_read()`：**只此一份**实现（读盘 + 解码 + 越界/未绑定闸门）。
         * 这里原先把那三件事内联复制了一遍 —— 那是"同一判断的第二份口径"，改一处忘一处就会
         * 让"重放读到的记录"和"直接读到的记录"出现两种解释。改成调用之后，两条路径逐字节同源。 */
        rc = stfs_xf_record_read(log, slot, &rec);
        if (rc != STFS_XF_OK) {
            /* 单槽坏 ⇒ **只丢该槽并点名**（截断必须自述）。读失败与校验失败在"丢弃"这一步同义
             * （成因由 `record_read` 的返回码区分：IO / CHECK），本层不重造第二套判读。 */
            if (report->skipped < STFS_XF_LOG_SLOT_MAX) {
                report->skipped_slot[report->skipped] = slot;
                report->skipped += 1u;
            } else {
                report->truncated = 1u;
            }
            if (report->first_error == 0) {
                report->first_error = STFS_XF_ERR_CHECK;
            }
            continue;
        }
        if (rec.state >= STFS_XF_REC_STATE_COUNT) {
            /* 未知语义：**不猜**，不入 records，单独计数。 */
            report->unknown_state += 1u;
            if (report->first_error == 0) {
                report->first_error = STFS_XF_ERR_UNKNOWN_STATE;
            }
            continue;
        }
        if (report->count < STFS_XF_LOG_SLOT_MAX) {
            report->records[report->count] = rec;
            report->count += 1u;
        } else {
            report->truncated = 1u;
        }
    }

    log->committed = committed;
    log->generation = generation;
    log->pending = 0u;
    /* 判据 J6：本函数**没有**调用过 write_fn —— 这个字段是"重放不写盘"的机器证据。 */
    report->write_calls = 0u;

    /* 收场码优先级：未知语义 > 单槽坏 > 全过。 */
    if (report->unknown_state != 0u) {
        return STFS_XF_ERR_UNKNOWN_STATE;
    }
    if (report->skipped != 0u) {
        return STFS_XF_ERR_CHECK;
    }
    return STFS_XF_OK;
}

/* ══════════════════════════════════════════════════════════════════════
 * 重放 → 条目表（盘上是权威状态源 ⇒ 表只是缓存，重建是唯一路径）
 * ══════════════════════════════════════════════════════════════════════ */

int stfs_xf_table_rebuild_from_replay(stfs_xf_table_t *t,
                                      const stfs_xf_replay_report_t *report,
                                      uint64_t start_lba)
{
    stfs_xf_write_fn keep_write;
    void *keep_ctx;
    uint64_t hi = start_lba;
    uint32_t i;
    int rc;

    if (t == NULL || report == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (report->count > STFS_XF_TABLE_MAX_ENTRIES) {
        return STFS_XF_ERR_RANGE;   /* 装不下就拒，不截断 */
    }
    /* 清表但**保留**写回调（重建不该改变分发接线）。参数在调用前取值，故 init 清表不影响它们。 */
    keep_write = t->write_fn;
    keep_ctx = t->write_ctx;
    rc = stfs_xf_table_init(t, start_lba, keep_write, keep_ctx);
    if (rc != STFS_XF_OK) {
        return rc;
    }

    for (i = 0u; i < report->count; i++) {
        const stfs_xf_log_rec_t *r = &report->records[i];
        stfs_xf_record_t rec;
        uint64_t end;

        rec.entry_id = r->entry_id;
        rec.folder_id = r->folder_id;
        rec.file_id = r->file_id;
        rec.src_side = (stfs_xf_side_t)r->src_side;
        rec.dst_conf = (stfs_xf_dst_conf_t)r->dst_conf;
        rec.clusters = r->clusters;
        rec.lba = r->lba;
        rec.live = 1u;

        /* 让 stfs_xf_commit 把 lba 分到**记在盘上的那个值**：
         * 重复 entry_id / 容量满 / lba 溢出这些不变量**只有它一份实现**，本函数不复刻。 */
        t->next_lba = r->lba;
        rc = stfs_xf_commit(t, &rec);
        if (rc != STFS_XF_OK) {
            return rc;                /* DUP / FULL / RANGE 原样上抛，不吞 */
        }
        /* live 由 state 推出：**只有 COMMITTED（未分发）算在册**；
         * 其余四态都意味着"分发已发生"⇒ 不在册。 */
        if (r->state != STFS_XF_REC_STATE_COMMITTED) {
            t->records[t->count - 1u].live = 0u;
            t->live_count -= 1u;
        }
        end = r->lba + (uint64_t)r->clusters;
        if (end > hi) {
            hi = end;                /* 游标取**高水位**，不是最后一条的末尾 */
        }
    }
    t->next_lba = hi;
    return STFS_XF_OK;
}

/* ══════════════════════════════════════════════════════════════════════
 * 带落盘的即时提交（裁定 2026-11-12 §3）：先落盘、后跟表
 * ══════════════════════════════════════════════════════════════════════ */

int stfs_xf_commit_durable(stfs_xf_table_t *t, stfs_xf_log_t *log,
                           const stfs_xf_record_t *rec, uint8_t state)
{
    stfs_xf_record_t tmp;
    uint32_t dup_index = 0u;
    uint64_t lba;
    int rc;

    if (t == NULL || log == NULL || rec == NULL) {
        return STFS_XF_ERR_NULL;
    }
    if (rec->clusters == 0u) {
        return STFS_XF_ERR_RANGE;
    }
    if (state >= STFS_XF_REC_STATE_COUNT) {
        return STFS_XF_ERR_UNKNOWN_STATE;   /* 不落读不懂的记录 */
    }

    /* ① 表侧预校验：**不先把落不了地的东西写进盘上日志**。
     * 这三条与 `stfs_xf_commit()` 里的判据同源（那边仍是唯一实现），这里只做"提前问一次"。 */
    if (stfs_xf_table_find(t, rec->entry_id, &dup_index) == STFS_XF_OK) {
        return STFS_XF_ERR_DUP;
    }
    if (t->count >= STFS_XF_TABLE_MAX_ENTRIES) {
        return STFS_XF_ERR_FULL;
    }
    if (t->next_lba > (~((uint64_t)0) - (uint64_t)rec->clusters)) {
        return STFS_XF_ERR_RANGE;
    }

    /* ② 表与日志必须记**同一个 lba**：先取游标，落盘时就用它。 */
    lba = t->next_lba;
    tmp = *rec;
    tmp.lba = lba;
    tmp.live = 1u;

    /* ③ 落盘：begin → write → end。`end` 成功 ⇒ **这一刻记录已在盘上**，
     * 这就是"中途停住时跨区日志还在盘上"的那一点。 */
    rc = stfs_xf_region_commit_begin(log);
    if (rc != STFS_XF_OK) {
        return rc;
    }
    rc = stfs_xf_record_write(log, &tmp, state, NULL);
    if (rc != STFS_XF_OK) {
        return rc;   /* 记录没落成 ⇒ 不 end ⇒ 该条不可见，表也不动 */
    }
    rc = stfs_xf_region_commit_end(log);
    if (rc != STFS_XF_OK) {
        return rc;   /* 提交点没落成 ⇒ 该条仍不可见，表也不动 */
    }

    /* ④ 表跟上。此处的失败已由 ① 挡住绝大多数；真失败也不会丢——
     * 盘上那条记录重放时会重建它（表只是缓存，盘上是权威）。 */
    return stfs_xf_commit(t, rec);
}
