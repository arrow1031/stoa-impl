/*
 * usn.c — 包 40 · I7（2026-12-15）：USN 风格变更流的**内存态环形日志**
 * ============================================================================
 *
 * 归属：本包（变更发生在 40 的写操作里，记录点必须与提交点同一层）。
 *
 * 范围（诚实边界）：
 *   ✅ 每条成功变更一条记录：USN 单调（1 起，不复用）、file_id（subject.a）、
 *      parent_id（父目录 subject.a；根 = 0）、reason 位（与 Windows USN_REASON_* 同值）、
 *      timestamp_ns（宿主时钟）、名字（UTF-8；数据类变更按 Windows 形状可为空）。
 *   ✅ 环满淘汰最旧一条，`dropped` 可见（截断不是静默的）。
 *   ✅ 读面支持起始 USN、原因掩码过滤、按 out_cap 分页、缓冲不足如实 BUFFER_TOO_SMALL。
 *   ⛔ 不持久：每次挂载从空环起步，journal_id 随挂载变化（持久 USN 要新盘上格式，
 *      不在本切片；见 docs/USN-FEASIBILITY-2026-12-15.md）。
 *   ⛔ 不解释 Windows 编码：读面输出中性头 + UTF-8 名；USN_RECORD_V2 由驱动转换。
 *
 * 并发：与包内其余面一致——单线程、无锁（10-公共约定 §10）。
 * 零动态分配：环内嵌在调用方提供的卷上下文里（尾部加性字段）。
 */

#include "meta_internal.h"

/** 本挂载的日志身份：非 0；同一挂载内稳定，重挂载即换（内存态的自然结果）。 */
static uint64_t usn_journal_id(stfs_meta_context_t *ctx)
{
    uint64_t x;

    if (ctx == NULL) {
        return 0u;
    }
    if (stfs_meta_ctx_i(ctx)->usn_journal_id != 0u) {
        return stfs_meta_ctx_i(ctx)->usn_journal_id;
    }
    /* 常数乘 mount_seq + 固定前缀：同一挂载内确定、跨挂载不同；0 被排除。 */
    x = (UINT64_C(0x55534E4A) << 32) ^
        (ctx->mount_seq * UINT64_C(0x9E3779B97F4A7C15));
    if (x == 0u) {
        x = 1u;
    }
    stfs_meta_ctx_i(ctx)->usn_journal_id = x;
    return x;
}

void stfs_meta_usn_reset(stfs_meta_context_t *ctx)
{
    uint32_t i;

    if (ctx == NULL) {
        return;
    }
    stfs_meta_ctx_i(ctx)->usn_next = 1u;
    stfs_meta_ctx_i(ctx)->usn_head = 0u;
    stfs_meta_ctx_i(ctx)->usn_count = 0u;
    stfs_meta_ctx_i(ctx)->usn_dropped = 0u;
    stfs_meta_ctx_i(ctx)->usn_journal_id = 0u;
    for (i = 0u; i < (uint32_t)STFS_META_USN_RING; i++) {
        stfs_meta_usn_slot_t *s = &stfs_meta_ctx_i(ctx)->usn_ring[i];
        s->usn = 0u;
        s->file_id = 0u;
        s->parent_id = 0u;
        s->timestamp_ns = 0u;
        s->reason = 0u;
        s->name_len = 0u;
        s->name[0] = '\0';
    }
    (void)usn_journal_id(ctx);
}

void stfs_meta_usn_note(stfs_meta_context_t *ctx, uint32_t reason, uint64_t file_id,
                        uint64_t parent_id, const char *name, uint32_t name_len)
{
#ifdef STFS_USN_MUT_NO_EMIT
    /* 变异负对照（-DSTFS_USN_MUT_NO_EMIT）：变更点一条都不记 ⇒ USN 用例必须红。 */
    (void)ctx; (void)reason; (void)file_id; (void)parent_id; (void)name; (void)name_len;
    return;
#else
    stfs_meta_usn_slot_t *s;
    int64_t now;
    uint32_t i;
    uint32_t idx;

    if (ctx == NULL || reason == 0u) {
        return;
    }
    if (stfs_meta_ctx_i(ctx)->usn_next == 0u) {
        stfs_meta_ctx_i(ctx)->usn_next = 1u;
    }
    if (name == NULL) {
        name_len = 0u;
    }
    if (name_len > (uint32_t)STFS_META_USN_NAME_BYTES) {
        name_len = (uint32_t)STFS_META_USN_NAME_BYTES;
    }
    if (stfs_meta_ctx_i(ctx)->usn_count >= (uint32_t)STFS_META_USN_RING) {
        stfs_meta_ctx_i(ctx)->usn_head = (stfs_meta_ctx_i(ctx)->usn_head + 1u) % (uint32_t)STFS_META_USN_RING;
        stfs_meta_ctx_i(ctx)->usn_count = (uint32_t)STFS_META_USN_RING - 1u;
        stfs_meta_ctx_i(ctx)->usn_dropped += 1u;
    }
    idx = (stfs_meta_ctx_i(ctx)->usn_head + stfs_meta_ctx_i(ctx)->usn_count) % (uint32_t)STFS_META_USN_RING;
    s = &stfs_meta_ctx_i(ctx)->usn_ring[idx];
    now = stfs_meta_now_ns(ctx);
    s->usn = stfs_meta_ctx_i(ctx)->usn_next;
    s->file_id = file_id;
    s->parent_id = parent_id;
    s->timestamp_ns = (now > 0) ? (uint64_t)now : 0u;
    s->reason = reason;
    s->name_len = name_len;
    for (i = 0u; i < name_len; i++) {
        s->name[i] = name[i];
    }
    s->name[name_len] = '\0';
    stfs_meta_ctx_i(ctx)->usn_count += 1u;
    stfs_meta_ctx_i(ctx)->usn_next += 1u;
#endif
}

stfs_status_t stfs_meta_usn_state(stfs_handle_t volume, stfs_meta_usn_state_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    out->struct_size = (uint32_t)sizeof(*out);
    out->active = (ctx->state == (uint32_t)STFS_META_STATE_OPEN) ? 1u : 0u;
    out->journal_id = usn_journal_id(ctx);
    out->next_usn = (stfs_meta_ctx_i(ctx)->usn_next == 0u) ? 1u : stfs_meta_ctx_i(ctx)->usn_next;
    out->count = stfs_meta_ctx_i(ctx)->usn_count;
    out->capacity = (uint32_t)STFS_META_USN_RING;
    out->dropped = stfs_meta_ctx_i(ctx)->usn_dropped;
    out->reserved0 = 0u;
    out->reserved1 = 0u;
    out->first_usn = 0u;
    if (stfs_meta_ctx_i(ctx)->usn_count != 0u && stfs_meta_ctx_i(ctx)->usn_head < (uint32_t)STFS_META_USN_RING) {
        out->first_usn = stfs_meta_ctx_i(ctx)->usn_ring[stfs_meta_ctx_i(ctx)->usn_head].usn;
    }
    return STFS_OK;
}

static void usn_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void usn_put64(uint8_t *p, uint64_t v)
{
    uint32_t i;

    for (i = 0u; i < 8u; i++) {
        p[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
    }
}

stfs_status_t stfs_meta_usn_read(stfs_handle_t volume, uint64_t start_usn, uint32_t reason_mask,
                                 uint8_t *out, uint32_t out_cap, uint32_t *out_len,
                                 uint32_t *out_count, uint64_t *out_next_usn)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint64_t next;
    uint32_t used = 0u;
    uint32_t n = 0u;
    uint32_t i;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out_len == NULL || out_count == NULL || out_next_usn == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out == NULL && out_cap != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    *out_len = 0u;
    *out_count = 0u;
    if (stfs_meta_ctx_i(ctx)->usn_next == 0u) {
        stfs_meta_ctx_i(ctx)->usn_next = 1u;
    }
    if (stfs_meta_ctx_i(ctx)->usn_count == 0u) {
        *out_next_usn = stfs_meta_ctx_i(ctx)->usn_next;
        return STFS_OK;
    }
    next = start_usn;
    if (next < stfs_meta_ctx_i(ctx)->usn_ring[stfs_meta_ctx_i(ctx)->usn_head].usn) {
        next = stfs_meta_ctx_i(ctx)->usn_ring[stfs_meta_ctx_i(ctx)->usn_head].usn;
    }
    for (i = 0u; i < stfs_meta_ctx_i(ctx)->usn_count; i++) {
        const stfs_meta_usn_slot_t *s = &stfs_meta_ctx_i(ctx)->usn_ring[(stfs_meta_ctx_i(ctx)->usn_head + i) %
                                                       (uint32_t)STFS_META_USN_RING];
        uint32_t rec_len;
        uint32_t pad;
        uint8_t *dst;

        if (s->usn < next) {
            continue;
        }
        if (reason_mask != 0u && (s->reason & reason_mask) == 0u) {
            next = s->usn + 1u;
            continue;
        }
        rec_len = ((uint32_t)sizeof(stfs_meta_usn_record_hdr_t) + s->name_len + 7u) & ~7u;
        if (rec_len > out_cap - used) {
            if (n == 0u) {
                *out_next_usn = s->usn;
                return STFS_ERR_BUFFER_TOO_SMALL;
            }
            *out_next_usn = s->usn;
            *out_len = used;
            *out_count = n;
            return STFS_OK;
        }
        dst = out + used;
        usn_put32(dst + 0u, (uint32_t)sizeof(stfs_meta_usn_record_hdr_t));
        usn_put32(dst + 4u, s->reason);
        usn_put64(dst + 8u, s->usn);
        usn_put64(dst + 16u, s->file_id);
        usn_put64(dst + 24u, s->parent_id);
        usn_put64(dst + 32u, s->timestamp_ns);
        usn_put32(dst + 40u, s->name_len);
        usn_put32(dst + 44u, 0u);
        for (pad = 0u; pad < s->name_len; pad++) {
            dst[(uint32_t)sizeof(stfs_meta_usn_record_hdr_t) + pad] = (uint8_t)s->name[pad];
        }
        for (pad = (uint32_t)sizeof(stfs_meta_usn_record_hdr_t) + s->name_len; pad < rec_len; pad++) {
            dst[pad] = 0u;
        }
        used += rec_len;
        n += 1u;
        next = s->usn + 1u;
    }
    *out_len = used;
    *out_count = n;
    *out_next_usn = stfs_meta_ctx_i(ctx)->usn_next;
    return STFS_OK;
}
