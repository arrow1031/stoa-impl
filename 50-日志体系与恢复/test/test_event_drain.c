/*
 * test/test_event_drain.c — 包 50：L4 盘上事件日志排空器（J6 / J7）
 * ============================================================================
 *
 * 本文件**自足**（自带一份最小夹具，不依赖 test_checkpoint.c 的 ck_vol_t）：
 * 对外一个入口 stfs_run_event_drain_tests()，由 test_main.c 的 main 调用。
 *
 * 判据（人类 2026-11-11 派活）：
 *   J6  L4 扫描**只看到 L4**：交付的事件 seq 必须为 0（序号归 40 的事件环，本层不发明），
 *       kind/subject/offset/length 与盘上记录逐项相同。
 *   J7  掉电语义 = O1（至少一次）：
 *       a) **未 consume ⇒ 重启重放**：新建排空器（空去重环）仍能交付同一条；
 *       b) **已 consume 仍重放 ⇒ 不重复交付**（负对照：去重键若按槽号而非内容 ⇒ 必红）。
 *   幂等义务在本层：去重键是**记录内容**（kind+subject+offset+length），**不是槽号**
 *   —— 清槽后该槽会被 append 复用（safepath.h §3b 的边界一）。
 *
 * 纪律：本文件在 test/ 内，允许 <stdio.h>/<stdlib.h>/<string.h>；夹具镜像用 malloc。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../journal.h"
#include "safepath.h"
#include "stfs_fixture.h"

#define ED_CLUSTER   4096u
#define ED_PAYLOAD   (ED_CLUSTER - 8u)
#define ED_SCRATCH   STFS_JOURNAL_SCRATCH_BYTES(ED_PAYLOAD)
#define ED_BMP_SLOTS 8u
#define ED_BASE      16u

/* 事件区（20 的盘上布局）：本文件**不解析**它，只用 20 的公开常量定位以便"造盘上事实"。
 * 生产代码里没有任何一处这样算偏移 —— 那是 fixture 的特权。 */
/* 槽号空间含主事件区与紧急借用区（末槽在借用区）——按 20 的布局常量定位。 */
static uint64_t ed_event_byte(uint32_t slot)
{
    if (slot < (uint32_t)STFS_LAYOUT_EVENT_LOG_SECTORS) {
        return ((uint64_t)STFS_LAYOUT_EVENT_LOG_LBA + (uint64_t)slot) * 512u;
    }
    return ((uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA +
            (uint64_t)(slot - (uint32_t)STFS_LAYOUT_EVENT_LOG_SECTORS)) * 512u;
}

typedef struct ed_vol {
    stfs_fx_volume_t fx;
    uint8_t *image;
    uint64_t bmp_words[ED_BMP_SLOTS * 1024u / 8u];
    uint8_t st_scratch[ED_CLUSTER];
    uint8_t jscratch[ED_SCRATCH];
    stfs_journal_context_t jctx;
    int opened;
} ed_vol_t;

static uint32_t g_ed_checks = 0u;
static uint32_t g_ed_fails = 0u;

static void ed_chk(int cond, const char *what)
{
    g_ed_checks += 1u;
    if (!cond) {
        g_ed_fails += 1u;
        printf("  [fail] %s\n", what);
    }
}

static int ed_vol_init(ed_vol_t *v)
{
    memset(v, 0, sizeof(*v));
    v->image = (uint8_t *)malloc((size_t)STFS_FX_VOLUME_SECTORS * 512u);
    if (v->image == NULL) {
        return 0;
    }
    if (stfs_fx_init(&v->fx, v->image, (uint64_t)STFS_FX_VOLUME_SECTORS * 512u, ED_CLUSTER) !=
        STFS_OK) {
        return 0;
    }
    return stfs_fx_build_minimal(&v->fx) == STFS_OK;
}

static void ed_vol_release(ed_vol_t *v)
{
    if (v->opened != 0) {
        stfs_journal_close(&v->jctx);
        v->opened = 0;
    }
    free(v->image);
    v->image = NULL;
}

static stfs_status_t ed_vol_open(ed_vol_t *v, stfs_cluster_t root_cluster)
{
    stfs_journal_open_options_t o;
    stfs_status_t rc;

    memset(&v->jctx, 0, sizeof(v->jctx));
    v->jctx.struct_size = (uint32_t)sizeof(v->jctx);
    v->jctx.meta = NULL;
    stfs_fx_mk_safe_ctx(&v->fx, &v->jctx.storage.safe);
    v->jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->jctx.storage.geometry.cluster_size = ED_CLUSTER;
    v->jctx.storage.geometry.segment_count = 0u;
    v->jctx.storage.cache_memory = (uint8_t *)v->bmp_words;
    v->jctx.storage.cache_slots = ED_BMP_SLOTS;
    v->jctx.storage.cache_bytes = (uint32_t)(ED_BMP_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->jctx.storage.cluster_scratch = v->st_scratch;
    v->jctx.storage.cluster_scratch_bytes = ED_CLUSTER;
    v->jctx.scratch = v->jscratch;
    v->jctx.scratch_bytes = ED_SCRATCH;

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = ED_CLUSTER;
    o.root_cluster = root_cluster;
    rc = stfs_journal_open(&v->jctx, &o);
    if (rc == STFS_OK) {
        v->opened = 1;
    }
    return rc;
}

/* 造一条盘上 L4 记录（fixture 特权：直接写镜像）。 */
static void ed_put_record(ed_vol_t *v, uint32_t slot, uint32_t kind,
                          uint32_t skind, uint32_t sa, uint64_t off, uint32_t len)
{
    uint8_t rec[STFS_SAFEPATH_EVENT_SIZE];
    uint64_t at = ed_event_byte(slot);
    uint32_t crc;

    memset(rec, 0, sizeof(rec));
    memcpy(rec + 0, &kind, 4);
    memcpy(rec + 8, &skind, 4);
    memcpy(rec + 12, &sa, 4);
    memcpy(rec + 48, &off, 8);
    memcpy(rec + 56, &len, 4);
    crc = stfs_sp_crc32c(rec, (size_t)60u);
    memcpy(rec + 60, &crc, 4);
    memcpy(v->image + at, rec, sizeof(rec));
}

typedef struct ed_sink {
    uint32_t calls;
    uint32_t last_kind;
    uint32_t last_seq;
    uint64_t last_offset;
    uint32_t last_length;
    int64_t  last_ns;
    int32_t  fail_next;
} ed_sink_t;

static stfs_status_t ed_sink_fn(void *cookie, stfs_deferred_event_t *ev)
{
    ed_sink_t *s = (ed_sink_t *)cookie;

    s->calls += 1u;
    s->last_kind = ev->kind;
    s->last_seq = (uint32_t)ev->seq;
    s->last_offset = ev->offset;
    s->last_length = (uint32_t)ev->length;
    s->last_ns = ev->occurred_ns;
    if (s->fail_next != 0) {
        s->fail_next = 0;
        return STFS_ERR_NOT_READY;
    }
    return STFS_OK;
}

static int64_t ed_now_fn(void *cookie)
{
    (void)cookie;
    return (int64_t)777000000;   /* 固定"现在"：断言 occurred_ns 来自注入的时钟 */
}

int stfs_run_event_drain_tests(void)
{
    ed_vol_t v;
    stfs_journal_event_drain_t d;
    stfs_journal_event_drain_t fresh;
    ed_sink_t sink;
    ed_sink_t s2;
    uint32_t used = 0u;
    uint32_t corrupted = 0u;
    uint32_t delivered = 0u;
    stfs_status_t rc;
    uint32_t before = g_ed_fails;

    printf("== 包 50 J6/J7：L4 盘上事件日志排空器 ==\n");

    if (!ed_vol_init(&v)) {
        ed_chk(0, "测试卷初始化失败");
        return (int)(g_ed_fails - before);
    }
    if (ed_vol_open(&v, ED_BASE) != STFS_OK) {
        ed_chk(0, "日志层打开失败");
        ed_vol_release(&v);
        return (int)(g_ed_fails - before);
    }

    memset(&sink, 0, sizeof(sink));

    ed_chk(stfs_journal_event_drain_init(NULL, 0u, ed_sink_fn, &sink, ed_now_fn, NULL) ==
               STFS_ERR_INVALID_ARG,
           "J7 空排空器 ⇒ INVALID_ARG");
    ed_chk(stfs_journal_event_drain_init(&d, 0u, NULL, &sink, ed_now_fn, NULL) ==
               STFS_ERR_INVALID_ARG,
           "J7 无 sink ⇒ INVALID_ARG（没有下游就没有排空这件事）");
    ed_chk(stfs_journal_event_drain_init(&d, 0u, ed_sink_fn, &sink, NULL, NULL) ==
               STFS_ERR_INVALID_ARG,
           "J7 无时钟 ⇒ INVALID_ARG（库内无时钟，不猜现在几点）");
    ed_chk(stfs_journal_event_drain_init(&d, STFS_JOURNAL_EVENT_DEDUP_SLOTS + 1u,
                                         ed_sink_fn, &sink, ed_now_fn, NULL) ==
               STFS_ERR_INVALID_ARG,
           "J7 去重环超上限 ⇒ INVALID_ARG（不夹取）");
    ed_chk(stfs_journal_event_drain_init(&d, 0u, ed_sink_fn, &sink, ed_now_fn, NULL) == STFS_OK,
           "J7 正常 init");

    /* ── J6：L4 扫描只看到 L4 ── */
    ed_put_record(&v, 0u, (uint32_t)STFS_EVENT_QUICK_RETRY_SUPPLEMENT_PENDING, 1u, 42u, 4096u, 512u);
    ed_put_record(&v, 1u, (uint32_t)STFS_EVENT_APPEND_UNCERTAIN_PENDING,       1u, 43u, 8192u, 512u);
    ed_chk(stfs_journal_event_backlog(&v.jctx, &used, &corrupted) == STFS_OK && used == 2u,
           "J6 积压面：盘上恰好 2 条 L4 记录");

    delivered = 0u;
    rc = stfs_journal_event_drain_pass(&v.jctx, &d, &delivered);
    ed_chk(rc == STFS_OK && delivered == 2u, "J6 一遍排空交付 2 条");
    ed_chk(sink.calls == 2u, "J6 下游被调用 2 次");
    ed_chk(sink.last_seq == 0u, "J6 交付事件的 seq 为 0（序号归 40 的事件环，本层不发明）");
    ed_chk(sink.last_ns == (int64_t)777000000,
           "J6 occurred_ns 来自注入的宿主时钟（盘上记录没有时间戳）");
    ed_chk(sink.last_kind == (uint32_t)STFS_EVENT_APPEND_UNCERTAIN_PENDING &&
               sink.last_offset == 8192u && sink.last_length == 512u,
           "J6 kind/offset/length 与盘上记录逐项相同");
    ed_chk(d.delivered == 2u && d.consumed == 2u && d.suppressed_dup == 0u,
           "J6 计数：交付 2 / 清槽 2 / 无抑制");
    ed_chk(stfs_journal_event_backlog(&v.jctx, &used, &corrupted) == STFS_OK && used == 0u,
           "J6 排空后盘上积压归零（consume 真的清了槽）");

    delivered = 0u;
    ed_chk(stfs_journal_event_drain_pass(&v.jctx, &d, &delivered) == STFS_OK && delivered == 0u,
           "J7 空盘再跑一遍 ⇒ 交付 0（不报错）");

    /* ── J7-b：已 consume 仍重放 ⇒ 不重复交付（核心负对照） ── */
    ed_put_record(&v, 0u, (uint32_t)STFS_EVENT_QUICK_RETRY_SUPPLEMENT_PENDING, 1u, 42u, 4096u, 512u);
    sink.calls = 0u;
    delivered = 0u;
    rc = stfs_journal_event_drain_pass(&v.jctx, &d, &delivered);
    ed_chk(rc == STFS_OK && delivered == 0u && sink.calls == 0u,
           "J7-b 同内容重放 ⇒ 不重复交付（下游 0 次调用）");
    ed_chk(d.suppressed_dup == 1u, "J7-b 抑制计数 +1（去重键 = 记录内容，不是槽号）");
    ed_chk(stfs_journal_event_backlog(&v.jctx, &used, &corrupted) == STFS_OK && used == 0u,
           "J7-b 被抑制的那条仍会被清槽（至少一次不变成永远重放）");

    /* ── J7-a：未 consume ⇒ 重启重放（至少一次） ── */
    ed_put_record(&v, 0u, (uint32_t)STFS_EVENT_DEFRAG_PENDING, 2u, 7u, 100u, 64u);
    memset(&s2, 0, sizeof(s2));
    ed_chk(stfs_journal_event_drain_init(&fresh, 0u, ed_sink_fn, &s2, ed_now_fn, NULL) == STFS_OK,
           "J7-a 重启后的新排空器 init");
    delivered = 0u;
    ed_chk(stfs_journal_event_drain_pass(&v.jctx, &fresh, &delivered) == STFS_OK &&
               delivered == 1u && s2.calls == 1u,
           "J7-a 未 consume 的记录 ⇒ 重启后仍交付（至少一次）");

    /* ── 下游失败 ⇒ 不 consume、不记键 ⇒ 下次还能交付 ── */
    ed_put_record(&v, 2u, (uint32_t)STFS_EVENT_RESERVE_RECLAIM_PENDING, 3u, 9u, 200u, 32u);
    sink.calls = 0u;
    sink.fail_next = 1;
    delivered = 0u;
    rc = stfs_journal_event_drain_pass(&v.jctx, &d, &delivered);
    ed_chk(rc == STFS_ERR_NOT_READY && delivered == 0u,
           "J7 下游失败 ⇒ 原样上抛、本次交付计 0");
    ed_chk(stfs_journal_event_backlog(&v.jctx, &used, &corrupted) == STFS_OK && used == 1u,
           "J7 下游失败 ⇒ 不 consume（记录仍在盘上 ⇒ 至少一次）");
    sink.calls = 0u;
    delivered = 0u;
    ed_chk(stfs_journal_event_drain_pass(&v.jctx, &d, &delivered) == STFS_OK && delivered == 1u,
           "J7 下游恢复后 ⇒ 同一记录被交付（失败没有把它吞掉）");

    /* ── forget：清空去重环后同内容会重新交付 ── */
    ed_put_record(&v, 3u, (uint32_t)STFS_EVENT_RESERVE_RECLAIM_PENDING, 3u, 9u, 200u, 32u);
    stfs_journal_event_drain_forget(&d);
    sink.calls = 0u;
    delivered = 0u;
    ed_chk(stfs_journal_event_drain_pass(&v.jctx, &d, &delivered) == STFS_OK && delivered == 1u,
           "J7 forget 之后同内容重新交付（去重环不是已处置的权威账）");

    /* ── 只读卷 ⇒ 入口就拒（consume 是写操作） ── */
    v.jctx.read_only = 1u;
    ed_chk(stfs_journal_event_drain_pass(&v.jctx, &d, NULL) == STFS_ERR_READ_ONLY,
           "J7 只读卷 ⇒ READ_ONLY（不半路炸在 consume 上）");
    v.jctx.read_only = 0u;

    /* ── 末槽：最后一条落在 SLOT_TOTAL-1；排空后 from==SLOT_TOTAL 不得在下一轮
     *    变成 stfs_sp_event_scan 的 INVALID_ARG（且丢 out_delivered）。 ── */
    {
        stfs_journal_event_drain_t tail;
        ed_sink_t s3;
        uint32_t last = (uint32_t)STFS_SP_EVENT_SLOT_TOTAL - 1u;

        ed_put_record(&v, last, (uint32_t)STFS_EVENT_RESERVE_RECLAIM_PENDING, 4u, 44u,
                      1000u, 64u);
        memset(&s3, 0, sizeof(s3));
        ed_chk(stfs_journal_event_drain_init(&tail, 0u, ed_sink_fn, &s3, ed_now_fn, NULL) ==
                   STFS_OK,
               "J7 末槽：新排空器 init");
        delivered = 0u;
        rc = stfs_journal_event_drain_pass(&v.jctx, &tail, &delivered);
        ed_chk(rc == STFS_OK && delivered == 1u && s3.calls == 1u,
               "J7 末槽：排空末槽记录后正常返回 OK 且写回 out_delivered");
        ed_chk(stfs_journal_event_backlog(&v.jctx, &used, &corrupted) == STFS_OK && used == 0u,
               "J7 末槽：末槽记录已清槽（积压归零）");
    }

    ed_vol_release(&v);

    if (g_ed_fails == before) {
        printf("J6/J7 PASS (L4 drain: seq from downstream, occurred_ns from injected clock, "
               "at-least-once kept, duplicate suppressed by CONTENT key; %u checks)\n",
               g_ed_checks);
    } else {
        printf("J6/J7 FAIL\n");
    }
    return (int)(g_ed_fails - before);
}
