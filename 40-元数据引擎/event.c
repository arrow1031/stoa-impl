/*
 * event.c — 包 40 · E2（§5.15）卷内事件队列：入队（包内挂点）+ `event_drain` + `event_ack`
 * ============================================================================
 * 契约见审计 §5.15：drain **拷贝不删除**（删除归 ack）；ack 按 seq **全有或全无**；
 * 高优先明确定义为 `STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING`（可观察性要求）；环满丢最旧并计数。
 */

#include "meta_internal.h"
#include "safepath.h"
#include "stfs_disk_layout.h"

/** 高优先事件类（**明确定义**，供 `high_priority_only` 与可观察性上报使用）。 */
static uint32_t ev_is_high_priority(uint32_t kind)
{
    return (kind == (uint32_t)STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING) ? 1u : 0u;
}

stfs_status_t stfs_meta_event_push(stfs_handle_t volume, const stfs_deferred_event_t *ev,
                                  stfs_seq_t *out_seq)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_deferred_event_t e;

    if (ctx == NULL || ev == NULL) {
        return (ctx == NULL) ? STFS_ERR_INVALID_HANDLE : STFS_ERR_INVALID_ARG;
    }
    if (ev->kind == (uint32_t)STFS_EVENT_NONE) {
        return STFS_ERR_INVALID_ARG;      /* 不记"空事件" */
    }
    e = *ev;
    e.struct_size = (uint32_t)sizeof(e);
    e.seq = ++stfs_meta_ctx_i(ctx)->ev_next_seq;           /* 序号单调，即使随后被丢弃也**不复用** */
    if (stfs_meta_ctx_i(ctx)->ev_count >= (uint32_t)STFS_META_EVENT_RING) {
        /* 环满：丢**最旧**（下标 0），整体左移一位 */
        uint32_t i;
        for (i = 1u; i < (uint32_t)STFS_META_EVENT_RING; i++) {
            stfs_meta_ctx_i(ctx)->events[i - 1u] = stfs_meta_ctx_i(ctx)->events[i];
        }
        stfs_meta_ctx_i(ctx)->ev_count = (uint32_t)STFS_META_EVENT_RING - 1u;
        stfs_meta_ctx_i(ctx)->stats.events_dropped += 1ull;
    }
    stfs_meta_ctx_i(ctx)->events[stfs_meta_ctx_i(ctx)->ev_count] = e;
    stfs_meta_ctx_i(ctx)->ev_count++;
    if (out_seq != NULL) {
        *out_seq = e.seq;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_event_drain(stfs_handle_t volume,
                                   const stfs_event_drain_options_t *opts,
                                   stfs_event_drain_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t max_events;
    uint32_t copied = 0u;
    uint32_t i;
    uint64_t hp_total = 0u;

    if (ctx == NULL || opts == NULL || out == NULL) {
        return (ctx == NULL) ? STFS_ERR_INVALID_HANDLE : STFS_ERR_INVALID_ARG;
    }
    if (opts->high_priority_only > 1u) {
        return STFS_ERR_INVALID_ARG;      /* 不猜语义 */
    }
    max_events = opts->max_events;
    if (max_events == 0u) {
        max_events = (uint32_t)STFS_META_EVENT_RING;
    }
    if (out->events == NULL) {
        return STFS_ERR_INVALID_ARG;      /* 数组由调用方提供 */
    }
    for (i = 0u; i < stfs_meta_ctx_i(ctx)->ev_count; i++) {
        if (ev_is_high_priority(stfs_meta_ctx_i(ctx)->events[i].kind) != 0u) {
            hp_total++;
        }
    }
    for (i = 0u; i < stfs_meta_ctx_i(ctx)->ev_count && copied < max_events; i++) {
        if (opts->high_priority_only != 0u && ev_is_high_priority(stfs_meta_ctx_i(ctx)->events[i].kind) == 0u) {
            continue;
        }
        out->events[copied] = stfs_meta_ctx_i(ctx)->events[i];   /* 拷贝；**不删除**（删除归 ack） */
        copied++;
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->event_count = copied;
    out->reserved0 = 0u;
    out->reserved1 = 0u;
    out->high_priority_backlog = hp_total;                  /* 明确定义的高优先积压量 */
    out->total_backlog = (uint64_t)(stfs_meta_ctx_i(ctx)->ev_count - copied); /* 本次未返回的条数 */
    return STFS_OK;
}

stfs_status_t stfs_meta_event_ack(stfs_handle_t volume, const stfs_seq_t *seqs, uint32_t count)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t i;
    uint32_t k;

    if (ctx == NULL || seqs == NULL) {
        return (ctx == NULL) ? STFS_ERR_INVALID_HANDLE : STFS_ERR_INVALID_ARG;
    }
    if (count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 先**全部校验存在**（全有或全无；不回绕、不部分删除） */
    for (i = 0u; i < count; i++) {
        uint32_t found = 0u;
        for (k = 0u; k < stfs_meta_ctx_i(ctx)->ev_count; k++) {
            if (stfs_meta_ctx_i(ctx)->events[k].seq == seqs[i]) {
                found = 1u;
                break;
            }
        }
        if (found == 0u) {
            return STFS_ERR_NOT_FOUND;
        }
    }
    /* 再统一移除（压缩队列，保持顺序） */
    for (i = 0u; i < count; i++) {
        k = 0u;
        while (k < stfs_meta_ctx_i(ctx)->ev_count) {
            if (stfs_meta_ctx_i(ctx)->events[k].seq == seqs[i]) {
                uint32_t j;
                for (j = k + 1u; j < stfs_meta_ctx_i(ctx)->ev_count; j++) {
                    stfs_meta_ctx_i(ctx)->events[j - 1u] = stfs_meta_ctx_i(ctx)->events[j];
                }
                stfs_meta_ctx_i(ctx)->ev_count--;
                break;
            }
            k++;
        }
    }
    return STFS_OK;
}


/* ==========================================================================
 * E4（§5.15.1）：卷作用域的日志上下文绑定（`checkpoint` 面的接线点）
 * ========================================================================== */

stfs_status_t stfs_meta_journal_bind(stfs_handle_t volume, void *journal, uint32_t journal_bytes)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (journal != NULL && journal_bytes == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx->journal       = journal;
    ctx->journal_bytes = (journal != NULL) ? journal_bytes : 0u;
    ctx->journal_ready = (journal != NULL) ? 1u : 0u;
    return STFS_OK;
}

void *stfs_meta_journal_of(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL || ctx->journal == NULL || ctx->journal_ready == 0u) {
        return NULL;
    }
    return ctx->journal;
}

/*
 * R-b：注册提交点日志桥。`hook == NULL` 即**注销**（回到零行为变化）。
 * 只写上下文两个字段，不动任何既有状态 ⇒ 未注册的调用方（含全部既有用例）逐字不受影响。
 */
stfs_status_t stfs_meta_journal_set_commit_hook(stfs_handle_t volume,
                                                stfs_meta_journal_hook_t hook, void *user)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    stfs_meta_ctx_i(ctx)->journal_hook      = hook;
    stfs_meta_ctx_i(ctx)->journal_hook_user = (hook != NULL) ? user : NULL;
    return STFS_OK;
}

/* ── L4 盘上事件日志 → 40 事件环 的排空（隐式写普查 A3，2026-12-20）──────────────────
 * 目的考古：20 的盘上事件区是"掉电后仍在的高优先事实"（主 256 + 借 64，一条记录独占一扇区；
 *   README R-1/R-3、Lead 裁定 O1 清槽 = 至少一次），20 只写不读、明言"轮转/排空调度属 50/60"；
 *   50 写了 drainer（event_drain.c J6/J7）但要求先有 50 journal 上下文、生产里没有宿主建它 ⇒
 *   盘上事件写进去没人读/没人清，320 槽只增不减（满了后每次首写重试的登记都失败，而 40 的
 *   gap 又被丢 = 静默）。这里把「L4 盘上事件 → 40 事件环」这一步接上：挂载（RW、非视图）时
 *   扫一遍事件区、逐条投进 40 的延迟事件环（`event_drain` API 取走、`event_ack` 确认），
 *   随后清槽（`stfs_sp_event_consume`：直接 device 写零、不经 L4 ⇒ 不会再登记新事件）。
 *   读盘/清槽失败**一律不计入挂载失败**，只如实记 stats（没清成的槽下次挂载重放 = 至少一次）。
 *   满的判据落在 stats.l4_event_log_full（used == total；撕裂槽可被 append 复用，不计入满）。 */
#define STFS_META_L4_EV_CHUNK 8u
stfs_status_t stfs_meta_event_l4_drain(stfs_meta_context_t *ctx)
{
    stfs_sp_event_view_t views[STFS_META_L4_EV_CHUNK];
    stfs_sp_event_capacity_t cap;
    stfs_meta_ctx_internal_t *ci;
    const uint32_t total_slots = (uint32_t)STFS_LAYOUT_EVENT_LOG_SECTORS +
                                 (uint32_t)STFS_LAYOUT_EVENT_BORROW_SECTORS;
    uint32_t from = 0u;
    uint64_t delivered = 0ull;
    uint32_t i;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    ci = stfs_meta_ctx_i(ctx);
    if (ctx->storage.partition_sectors <
        (uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA + (uint64_t)STFS_LAYOUT_EVENT_BORROW_SECTORS) {
        ci->stats.l4_drain_state = 2u; /* 分区装不下事件区（小夹具）：不碰 */
        return STFS_OK;
    }
    while (from < total_slots) {
        uint32_t got = 0u;
        stfs_status_t rc;

        memset(views, 0, sizeof(views));
        rc = stfs_sp_event_scan(&ctx->storage.safe, from, STFS_META_L4_EV_CHUNK, views, &got);
        if (rc != STFS_OK) {
            ci->stats.l4_event_scan_fail += 1ull;
            break; /* 扫描失败：已入环/清槽照算，剩余下次挂载再来 */
        }
        if (got == 0u) {
            break; /* 没有更多记录 */
        }
        for (i = 0u; i < got; i++) {
            stfs_deferred_event_t ev;
            const stfs_disk_event_record_t *r = &views[i].record;

            memset(&ev, 0, sizeof(ev));
            ev.struct_size = (uint32_t)sizeof(ev);
            ev.kind = r->kind;
            ev.seq = 0u;                    /* 序号归本环发 */
            ev.subject = r->subject;
            ev.offset = r->offset;
            ev.length = (uint64_t)r->length;
            ev.occurred_ns = (uint64_t)stfs_meta_now_ns(ctx); /* 盘上不落时间（R-2）：排空时刻 */
            ev.crc32c = r->crc32c;
            if (stfs_meta_event_push((stfs_handle_t)(uintptr_t)ctx, &ev, NULL) != STFS_OK) {
                continue;               /* 入环失败不消费槽：下次挂载重放（至少一次） */
            }
            delivered += 1ull;
            if (stfs_sp_event_consume(&ctx->storage.safe, views[i].slot) != STFS_OK) {
                ci->stats.l4_event_consume_fail += 1ull;
            }
        }
        from = views[got - 1u].slot + 1u;
    }
    ci->stats.l4_events_drained += delivered;
    memset(&cap, 0, sizeof(cap));
    cap.struct_size = (uint32_t)sizeof(cap);
    if (stfs_sp_event_capacity(&ctx->storage.safe, &cap) == STFS_OK) {
        ci->stats.l4_event_slots_used = (uint64_t)cap.used;
        ci->stats.l4_event_slots_torn = (uint64_t)cap.corrupted;
        /* 满 = **有效占用** used 达到 total：append 选第一个 `!occupied` 槽，而撕裂槽（kind!=0 但 CRC 错）
         * 按 20 R-3 是"可被 append 覆盖"的槽 ⇒ 只有 used（CRC 有效）才算占死；corrupted 单列可观测。 */
        ci->stats.l4_event_log_full = ((uint64_t)cap.used >= (uint64_t)cap.total) ? 1u : 0u;
    } else {
        ci->stats.l4_event_scan_fail += 1ull;
    }
    ci->stats.l4_drain_state = 1u;
    return STFS_OK;
}
