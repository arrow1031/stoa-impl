/*
 * event.c — 包 40 · E2（§5.15）卷内事件队列：入队（包内挂点）+ `event_drain` + `event_ack`
 * ============================================================================
 * 契约见审计 §5.15：drain **拷贝不删除**（删除归 ack）；ack 按 seq **全有或全无**；
 * 高优先明确定义为 `STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING`（可观察性要求）；环满丢最旧并计数。
 */

#include "meta_internal.h"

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
    e.seq = ++ctx->ev_next_seq;           /* 序号单调，即使随后被丢弃也**不复用** */
    if (ctx->ev_count >= (uint32_t)STFS_META_EVENT_RING) {
        /* 环满：丢**最旧**（下标 0），整体左移一位 */
        uint32_t i;
        for (i = 1u; i < (uint32_t)STFS_META_EVENT_RING; i++) {
            ctx->events[i - 1u] = ctx->events[i];
        }
        ctx->ev_count = (uint32_t)STFS_META_EVENT_RING - 1u;
        ctx->ev_dropped++;
    }
    ctx->events[ctx->ev_count] = e;
    ctx->ev_count++;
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
    for (i = 0u; i < ctx->ev_count; i++) {
        if (ev_is_high_priority(ctx->events[i].kind) != 0u) {
            hp_total++;
        }
    }
    for (i = 0u; i < ctx->ev_count && copied < max_events; i++) {
        if (opts->high_priority_only != 0u && ev_is_high_priority(ctx->events[i].kind) == 0u) {
            continue;
        }
        out->events[copied] = ctx->events[i];   /* 拷贝；**不删除**（删除归 ack） */
        copied++;
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->event_count = copied;
    out->reserved0 = 0u;
    out->reserved1 = 0u;
    out->high_priority_backlog = hp_total;                  /* 明确定义的高优先积压量 */
    out->total_backlog = (uint64_t)(ctx->ev_count - copied); /* 本次未返回的条数 */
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
        for (k = 0u; k < ctx->ev_count; k++) {
            if (ctx->events[k].seq == seqs[i]) {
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
        while (k < ctx->ev_count) {
            if (ctx->events[k].seq == seqs[i]) {
                uint32_t j;
                for (j = k + 1u; j < ctx->ev_count; j++) {
                    ctx->events[j - 1u] = ctx->events[j];
                }
                ctx->ev_count--;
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
    ctx->journal_hook      = hook;
    ctx->journal_hook_user = (hook != NULL) ? user : NULL;
    return STFS_OK;
}
