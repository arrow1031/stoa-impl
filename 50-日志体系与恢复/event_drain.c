/*
 * event_drain.c — 包 50：L4 盘上事件日志的**排空器**（J6 / J7）
 * ============================================================================
 *
 * 归属（`safepath.h` §3b 的裁定，本文件不发明）：事件区的**盘上布局归 20**，
 * 20 只提供「读 / 消费 / 容量」三个原语；**排空归本层**。本文件一个扇区偏移都不自己算，
 * 全部经 `stfs_sp_event_scan()` / `stfs_sp_event_consume()` / `stfs_sp_event_capacity()`。
 *
 * 四步：scan → 转 `stfs_deferred_event_t`（`occurred_ns` 由**注入的宿主时钟**给）→ sink
 * → 成功后 consume。
 *
 * 幂等（J7，**义务在本层**）：O1 是"至少一次"——处置完成但没来得及清槽，下次还会重放。
 * 本层是唯一重放者，故按**记录内容**做去重键；槽号**不能**当身份（清槽后会被 append 复用）。
 *
 * 纪律：无动态分配、无运行期断言、不含宿主头（只用 stdint/stddef 与 20/50 的公开头）。
 */

#include "journal.h"
#include "journal_internal.h"   /* 公共入参选项的加性尺寸下限（STFS_JOURNAL_OPT_MIN_BYTES） */
#include "safepath.h"   /* 包 20 的事件区三原语（§3b）；本层不解析盘上布局 */

static void ev_zero(void *p, uint32_t n)
{
    uint8_t *b = (uint8_t *)p;
    uint32_t i;

    for (i = 0u; i < n; i++) {
        b[i] = 0u;
    }
}

/** 上下文是否可用于 IO（与 layer.c 同一判据）。 */
static stfs_status_t ev_ctx_usable(const stfs_journal_context_t *ctx)
{
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->magic != STFS_JOURNAL_CONTEXT_MAGIC ||
        ctx->state != STFS_JOURNAL_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return STFS_OK;
}

/** 两条记录的内容键是否相同（**不含** crc 与槽号：槽号不是身份）。 */
static uint32_t ev_key_eq(const stfs_journal_event_key_t *a, const stfs_journal_event_key_t *b)
{
    return (a->kind == b->kind && a->subject_kind == b->subject_kind &&
            a->subject_a == b->subject_a && a->subject_b == b->subject_b &&
            a->offset == b->offset && a->length == b->length) ? 1u : 0u;
}

/** 键是否已在环里（线性查；容量 <= 32，够用且无动态分配）。 */
static uint32_t ev_key_seen(const stfs_journal_event_drain_t *d,
                            const stfs_journal_event_key_t *k)
{
    uint32_t i;

    for (i = 0u; i < d->dedup_count; i++) {
        if (ev_key_eq(&d->keys[i], k) != 0u) {
            return 1u;
        }
    }
    return 0u;
}

/** 记一个键（环满则覆盖最老的；覆盖会**降低**去重能力，但不改变"至少一次"的语义）。 */
static void ev_key_push(stfs_journal_event_drain_t *d, const stfs_journal_event_key_t *k)
{
    uint32_t cap = d->dedup_cap;

    d->keys[d->dedup_next] = *k;
    d->dedup_next = (d->dedup_next + 1u) % cap;
    if (d->dedup_count < cap) {
        d->dedup_count += 1u;
    }
}

stfs_status_t stfs_journal_event_drain_init(stfs_journal_event_drain_t *d, uint32_t dedup_cap,
                                            stfs_journal_event_sink_fn sink, void *sink_cookie,
                                            stfs_journal_now_ns_fn now_ns, void *now_cookie)
{
    if (d == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (sink == NULL) {
        return STFS_ERR_INVALID_ARG;   /* 没有下游就没有排空这件事 */
    }
    if (now_ns == NULL) {
        /* 本层 freestanding、没有时钟；不注入就只能是"猜现在几点"，而那是假凭据。 */
        return STFS_ERR_INVALID_ARG;
    }
    if (dedup_cap == 0u) {
        dedup_cap = STFS_JOURNAL_EVENT_DEDUP_SLOTS;
    }
    if (dedup_cap > STFS_JOURNAL_EVENT_DEDUP_SLOTS) {
        return STFS_ERR_INVALID_ARG;   /* 超上限不夹取 */
    }
    ev_zero(d, (uint32_t)sizeof(*d));
    d->struct_size = (uint32_t)sizeof(*d);
    d->dedup_cap = dedup_cap;
    d->sink = sink;
    d->sink_cookie = sink_cookie;
    d->now_ns = now_ns;
    d->now_cookie = now_cookie;
    return STFS_OK;
}

void stfs_journal_event_drain_forget(stfs_journal_event_drain_t *d)
{
    uint32_t i;

    if (d == NULL) {
        return;
    }
    for (i = 0u; i < STFS_JOURNAL_EVENT_DEDUP_SLOTS; i++) {
        ev_zero(&d->keys[i], (uint32_t)sizeof(d->keys[i]));
    }
    d->dedup_count = 0u;
    d->dedup_next = 0u;
}

stfs_status_t stfs_journal_event_backlog(stfs_journal_context_t *ctx,
                                         uint32_t *out_used, uint32_t *out_corrupted)
{
    stfs_sp_event_capacity_t cap;
    stfs_status_t rc;

    rc = ev_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    ev_zero(&cap, (uint32_t)sizeof(cap));
    cap.struct_size = (uint32_t)sizeof(cap);
    /* 只读、零分配；"事件区的真相只在盘上"——本层不维护第二份计数。 */
    rc = stfs_sp_event_capacity(&ctx->storage.safe, &cap);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out_used != NULL) {
        *out_used = cap.used;
    }
    if (out_corrupted != NULL) {
        *out_corrupted = cap.corrupted;
    }
    return STFS_OK;
}

/* 排空器状态的**加性尺寸下限** = 本层真的读的最后一个字段末端。
 *
 * 本层读 `sink` / `now_ns` / `dedup_cap`（NULL 与 0 是拒绝依据），逐字段累加
 * `scanned` / `delivered` / `suppressed_dup` / `consumed` / `consume_failed`
 * 的**原位计数器**，并在去重环 `keys[0 .. dedup_cap-1]` 里读内容键
 * （`dedup_cap ≤ STFS_JOURNAL_EVENT_DEDUP_SLOTS`）⇒ 最远读到 `keys[SLOTS-1]` 末字节。
 * 数组是末字段 ⇒ 今天下限 **等于** sizeof；加性只体现"更长照收"这一半
 * （`init` 按本版 sizeof 整份清零并自述尺寸，更长的对象只可能是更新的一侧）。
 * **不许**改回 `!= sizeof`。 */
#define STFS_EV_DRAIN_MIN_BYTES                                                 \
    ((uint32_t)(offsetof(stfs_journal_event_drain_t, keys) +                    \
                sizeof(((stfs_journal_event_drain_t *)0)->keys)))

stfs_status_t stfs_journal_event_drain_pass(stfs_journal_context_t *ctx,
                                            stfs_journal_event_drain_t *d,
                                            uint32_t *out_delivered)
{
    stfs_sp_event_view_t views[STFS_JOURNAL_EVENT_SCAN_CHUNK];
    stfs_deferred_event_t ev;
    stfs_journal_event_key_t key;
    stfs_status_t rc;
    uint32_t from = 0u;
    uint32_t delivered_now = 0u;

    rc = ev_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (d == NULL || d->struct_size < STFS_EV_DRAIN_MIN_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    if (d->sink == NULL || d->now_ns == NULL || d->dedup_cap == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->read_only != 0u) {
        /* consume 是写操作：只读卷上排空必然失败，入口就如实拒，不半路炸。 */
        return STFS_ERR_READ_ONLY;
    }

    for (;;) {
        uint32_t got = 0u;
        uint32_t i;

        ev_zero(views, (uint32_t)sizeof(views));
        rc = stfs_sp_event_scan(&ctx->storage.safe, from, STFS_JOURNAL_EVENT_SCAN_CHUNK,
                                views, &got);
        if (rc != STFS_OK) {
            return rc;   /* 后端错误原样上抛（不吞） */
        }
        if (got == 0u) {
            break;       /* 没有更多记录 */
        }

        for (i = 0u; i < got; i++) {
            const stfs_disk_event_record_t *r = &views[i].record;

            d->scanned += 1u;

            /* —— 内容键：**不含**槽号（槽号会被 append 复用，不是身份）—— */
            ev_zero(&key, (uint32_t)sizeof(key));
            key.kind = r->kind;
            key.subject_kind = r->subject.kind;
            key.subject_a = r->subject.a;
            key.subject_b = r->subject.b;
            key.offset = r->offset;
            key.length = r->length;

            if (ev_key_seen(d, &key) != 0u) {
                /* 已交付过、只是清槽没生效（O1 的代价）⇒ **不重复交付**，只再试一次清槽。 */
                d->suppressed_dup += 1u;
                if (stfs_sp_event_consume(&ctx->storage.safe, views[i].slot) == STFS_OK) {
                    d->consumed += 1u;
                } else {
                    d->consume_failed += 1u;
                }
                continue;
            }

            /* —— 转 `stfs_deferred_event_t`：occurred_ns 是**排空时刻**（盘上没有时间戳）—— */
            ev_zero(&ev, (uint32_t)sizeof(ev));
            ev.struct_size = (uint32_t)sizeof(ev);
            ev.kind = r->kind;
            ev.seq = 0u;                 /* 序号归下游（40 的事件环发号），本层不发明 */
            ev.subject = r->subject;
            ev.offset = r->offset;
            ev.length = (uint64_t)r->length;
            ev.occurred_ns = d->now_ns(d->now_cookie);
            ev.crc32c = r->crc32c;       /* 原样带出：下游可据此识别撕裂记录 */

            rc = d->sink(d->sink_cookie, &ev);
            if (rc != STFS_OK) {
                /* 下游失败 ⇒ **不 consume**、键也不记 ⇒ 下次重放还会交付（至少一次）。 */
                if (out_delivered != NULL) {
                    *out_delivered = delivered_now;
                }
                return rc;
            }
            ev_key_push(d, &key);
            d->delivered += 1u;
            delivered_now += 1u;

            if (stfs_sp_event_consume(&ctx->storage.safe, views[i].slot) == STFS_OK) {
                d->consumed += 1u;
            } else {
                /* 不清除就不算 ack：如实计数；键已留 ⇒ 下次只重试清槽，不重复交付。 */
                d->consume_failed += 1u;
            }
        }

        from = views[got - 1u].slot + 1u;
        if (from >= (uint32_t)STFS_SP_EVENT_SLOT_TOTAL) {
            break;      /* 最后一条刚被处理（含清槽）：没有下一槽可扫，
                         * from==SLOT_TOTAL 再问 scan 会被判 INVALID_ARG 并吞掉 out_delivered */
        }
    }

    if (out_delivered != NULL) {
        *out_delivered = delivered_now;
    }
    return STFS_OK;
}
