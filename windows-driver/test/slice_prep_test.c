/* slice_prep_test.c — H-45 + H-261：StfsWinPrepWriteLocked / PrepDrainLocked / MetaSessionJoin 的 mock 回归。
 * 生产原文由 gen_slice.py prep 机械抽取；mock 模拟 lib_lock + prep token/表 + 旧同步 file_write。
 * 判据：
 *  1) 良性元数据走 MetaSessionJoinNoDrain：有 active prep 也不 drain、不等待、不 abort；
 *  2) 破坏性元数据走 MetaSessionJoinLocked：仍有 active prep 时触发 drain；
 *  3) drain graceful：置 draining 拒新 prep，但已 active prep 自然完成（head 等待不因普通 draining abort）；
 *  4) drain grace 到点：置 prep_abort_now 唤醒 head 等待走 H-45 fallback（abort token+旧同步写成功）；
 *  5) cancel / !VolLive 仍返回 TRUE + BUSY/TIMEOUT 且不写盘；
 *  6) commit BUSY fallback：旧同步写执行时 stream lock 仍持有（drop 在旧写之后）。
 */
#include "mock_win_types.h"
#include "stfs_ea_o2.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct MOCK_IRP { BOOLEAN Cancel; } *PIRP;
typedef struct MOCK_RESOURCE { int depth; } ERESOURCE;
typedef struct MOCK_KEVENT { int set; } KEVENT;

#ifndef STFS_WIN_TAG
#define STFS_WIN_TAG 0x53465357u
#endif
#ifndef NonPagedPool
#define NonPagedPool 0u
#endif

struct STFS_WIN_GRP_WAITER {
    stfs_status_t own_rc;
    uint64_t written;
    LONG done;
};
#define STFS_WIN_META_MAX_WAITERS 4u
typedef struct STFS_WIN_META_SESSION {
    struct STFS_WIN_DEV *d;
    LONG nw;
    struct STFS_WIN_GRP_WAITER ws[4];
    LONG gen[4];
} STFS_WIN_META_SESSION;

typedef stfs_status_t (*mock_begin_fn)(stfs_handle_t, const stfs_write_options_t *, void *, uint32_t, stfs_write_prepare_result_t *);
typedef stfs_status_t (*mock_data_fn)(stfs_handle_t, void *, const stfs_write_options_t *);
typedef stfs_status_t (*mock_commit_fn)(stfs_handle_t, void *, stfs_write_result_t *);
typedef void (*mock_abort_fn)(stfs_handle_t, void *);
typedef struct STFS_WIN_DEV {
    stfs_handle_t vol;
    ERESOURCE lib_lock;
    LONG write_prep;
    LONG prep_min_bytes;
    LONG prep_token_bytes;
    LONG prep_tickets[32];
    LONG prep_next_ticket;
    LONG prep_head_ticket;
    LONG prep_active;
    LONG prep_max_active;
    LONG prep_draining;
    LONG prep_abort_now;
    LONG prep_evt_init;
    KEVENT prep_evt;
    LONG cg_ms;
    LONG cg_share;
    LONG cg_active;
    LONG cg_gen;
    LONG cg_draining;
    LONG write_durable;
    struct {
        mock_begin_fn file_write_prepare_begin;
        mock_data_fn file_write_prepare_data;
        mock_commit_fn file_write_commit;
        mock_abort_fn file_write_abort;
        uint32_t (*commit_group_pending)(stfs_handle_t);
    } ktbl;
} STFS_WIN_DEV;

static int g_lock_depth, g_lock_bad;
static int g_abort_calls, g_free_calls, g_alloc_calls, g_old_writes, g_stream_drops, g_stream_drop_at_old;
static int g_old_rc, g_commit_rc;
static int g_vol_live = 1, g_timeout_mode, g_head_zero, g_head_behind;
static int g_data_sets_draining, g_data_sets_abort;
static int g_observe_calls, g_cg_finish_calls;
static int g_delay_calls, g_wait_calls, g_event_sets, g_clear_calls, g_hook_saw_abort, g_hook_saw_draining;
static uint64_t g_tick, g_tick_add;
static uint8_t g_token_mem[4096];
static STFS_WIN_DEV *g_cur_dev;
static void (*g_delay_hook)(void);
static void (*g_wait_hook)(void);
static void (*g_clear_hook)(void);
static volatile LONG g_prep_active, g_prep_max_active, g_prep_begin_n, g_prep_ready_n;
static volatile LONG g_prep_commit_n, g_prep_data_fail_n, g_prep_commit_fail_n;
static volatile LONG g_prep_conflict_n, g_prep_abort_n, g_prep_abort_free_fail_n;
static volatile LONG g_prep_fallback_n, g_prep_depth_full_n, g_prep_head_wait_n;
static volatile LONG g_prep_abort_drain_n, g_prep_drain_timeout_n, g_cg_write_cached, g_meta_joins;
static volatile LONG64 g_prep_data_bytes, g_prep_data_ops, g_prep_lock_hold_ns;

static void ExReleaseResourceLite(ERESOURCE *r) { (void)r; g_lock_depth--; if (g_lock_depth < 0) { g_lock_bad++; } }
static void StfsWinDiag(const wchar_t *k, ULONG v) { (void)k; (void)v; }
static void StfsWinDiagFlush(const wchar_t *k, ULONG v) { (void)k; (void)v; }
static BOOLEAN StfsWinLibLockAcquire(STFS_WIN_DEV *d, BOOLEAN wait) { (void)d; (void)wait; g_lock_depth++; return TRUE; }
static void *ExAllocatePoolWithTag(POOL_TYPE pool, SIZE_T n, ULONG tag) { (void)pool; (void)tag; (void)n; g_alloc_calls++; return g_token_mem; }
static void ExFreePoolWithTag(void *p, ULONG tag) { (void)p; (void)tag; g_free_calls++; }
static LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *fq) { LARGE_INTEGER r; if (fq) { fq->QuadPart = 1000000000ll; } g_tick += (g_timeout_mode ? 1000000000ull : 1ull); if (g_tick_add != 0) { g_tick += g_tick_add; } r.QuadPart = (LONGLONG)g_tick; return r; }
static NTSTATUS KeWaitForSingleObject(KEVENT *e, KWAIT_REASON r, MODE m, BOOLEAN a, LARGE_INTEGER *to) { (void)e; (void)r; (void)m; (void)a; (void)to; g_wait_calls++; if (g_wait_hook != NULL) { g_wait_hook(); } return 0; }
static void KeClearEvent(KEVENT *e) { (void)e; g_clear_calls++; if (g_clear_hook != NULL) { g_clear_hook(); } }
static LONG KeSetEvent(KEVENT *e, LONG inc, BOOLEAN wait) { (void)e; (void)inc; (void)wait; g_event_sets++; return 0; }
static NTSTATUS KeDelayExecutionThread(MODE m, BOOLEAN a, LARGE_INTEGER *dl) { (void)m; (void)a; (void)dl; g_delay_calls++; if (g_delay_hook != NULL) { g_delay_hook(); } return 0; }
static PVOID KeGetCurrentThread(void) { return NULL; }
static STFS_WIN_META_SESSION *StfsWinMetaSessionFind(PVOID th) { (void)th; return NULL; }
static BOOLEAN StfsWinVolLive(STFS_WIN_DEV *d) { (void)d; return (BOOLEAN)g_vol_live; }
static void StfsWinWriteDropStreamLock(PIRP irp) { (void)irp; g_stream_drops++; }
static stfs_status_t StfsWinEaCall(uint32_t op, const void *side) { const stfs_ea_o2_fwrite_args_t *a = (const stfs_ea_o2_fwrite_args_t *)side; (void)op; g_old_writes++; g_stream_drop_at_old = g_stream_drops; if (g_old_rc == STFS_OK && a != NULL && a->out != NULL) { a->out->bytes_written = 65536u; } return (stfs_status_t)g_old_rc; }
static stfs_status_t StfsWinCgFinish(STFS_WIN_DEV *d, stfs_status_t frc) { (void)d; g_cg_finish_calls++; return frc; }
static void StfsWinCgOpen(STFS_WIN_DEV *d) { (void)d; }
static ULONG StfsWinGroupJoinLocked(STFS_WIN_DEV *d, struct STFS_WIN_GRP_WAITER *w, LONG *og) { (void)d; (void)w; if (og) { *og = 1; } return 0u; }
static ULONG StfsWinGroupObserveLocked(STFS_WIN_DEV *d, LONG gen, stfs_status_t frc, ULONG cause) { (void)d; (void)gen; (void)frc; (void)cause; g_observe_calls++; return 1u; }
static void StfsWinGroupDetachWaiterLocked(STFS_WIN_DEV *d, struct STFS_WIN_GRP_WAITER *w) { (void)d; (void)w; }
static stfs_status_t StfsWinGroupWaitLocked(STFS_WIN_DEV *d, struct STFS_WIN_GRP_WAITER *w, LONG gen) { (void)d; (void)w; (void)gen; return STFS_OK; }
static stfs_status_t StfsWinGroupCloseNowLocked(STFS_WIN_DEV *d, ULONG cause) { (void)d; (void)cause; return STFS_OK; }

static BOOLEAN StfsWinPrepEligibleLocked(STFS_WIN_DEV *d, const struct STFS_WIN_FCB *f, ULONG want) { (void)f; return (d->write_prep != 0 && want != 0u && d->prep_draining == 0 && d->prep_abort_now == 0) ? TRUE : FALSE; }
static void StfsWinPrepRecomputeHeadLocked(STFS_WIN_DEV *d) { LONG i, min = 0; for (i = 0; i < 32; i++) { LONG t = d->prep_tickets[i]; if (t > 0 && (min == 0 || t < min)) { min = t; } } d->prep_head_ticket = (g_head_behind || g_head_zero) ? 0 : (min == 0 ? d->prep_next_ticket : min); }
static void StfsWinPrepRemoveLocked(STFS_WIN_DEV *d, LONG slot, LONG ticket) { if (slot >= 0 && slot < 32 && d->prep_tickets[slot] == ticket) { d->prep_tickets[slot] = 0; } if (d->prep_active > 0) { d->prep_active--; } if (g_prep_active > 0) { g_prep_active--; } StfsWinPrepRecomputeHeadLocked(d); }
static void StfsWinPrepAccountLock(LARGE_INTEGER fq, LARGE_INTEGER q0, LARGE_INTEGER q1) { (void)fq; (void)q0; (void)q1; }

static stfs_status_t mock_begin(stfs_handle_t vol, const stfs_write_options_t *wo, void *tok, uint32_t tb, stfs_write_prepare_result_t *out) { (void)vol; (void)wo; (void)tok; (void)tb; if (out) { out->struct_size = (uint32_t)sizeof(*out); out->runs = 1u; out->reserved_clusters = 4u; } return STFS_OK; }
static uint32_t g_pending_ret;
static uint32_t mock_pending(stfs_handle_t vol) { (void)vol; return g_pending_ret; }
static stfs_status_t mock_data(stfs_handle_t vol, void *tok, const stfs_write_options_t *wo) { (void)vol; (void)tok; (void)wo; if (g_data_sets_draining) { g_cur_dev->prep_draining = 1; } if (g_data_sets_abort) { g_cur_dev->prep_abort_now = 1; } return STFS_OK; }
static stfs_status_t mock_commit(stfs_handle_t vol, void *tok, stfs_write_result_t *wr) { (void)vol; (void)tok; if (g_commit_rc == STFS_OK && wr) { wr->bytes_written = 65536u; } return (stfs_status_t)g_commit_rc; }
static void mock_abort(stfs_handle_t vol, void *tok) { (void)vol; (void)tok; g_abort_calls++; }

#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_prep.inc"
#endif
#include SLICE_INC_FILE

static int g_fail, g_checks;
static void chk(int ok, const char *msg) { g_checks++; if (!ok) { g_fail++; printf("  [FAIL] %s\n", msg); } }

static void hook_complete_active(void) { g_hook_saw_draining = g_cur_dev->prep_draining; if (g_cur_dev->prep_active > 0) { g_cur_dev->prep_active = 0; } }
static void hook_grace_abort(void) { if (g_cur_dev->prep_draining != 0 && g_cur_dev->prep_abort_now != 0) { g_hook_saw_abort = 1; g_cur_dev->prep_active = 0; } }
static void hook_wait_set_head(void) { if (g_cur_dev->prep_tickets[0] > 0) { g_cur_dev->prep_head_ticket = g_cur_dev->prep_tickets[0]; } }
/* H-262 丢唤醒复现：在 ClearEvent 的瞬间前票移除/head 轮到自己（旧顺序 check→clear 会把该信号清掉）。 */
static void hook_clear_sets_head(void) { if (g_cur_dev->prep_tickets[0] > 0) { g_cur_dev->prep_head_ticket = g_cur_dev->prep_tickets[0]; } }

static void setup(STFS_WIN_DEV *d, const struct STFS_WIN_FCB *f, struct MOCK_IRP *irp, stfs_write_options_t *wo, stfs_write_result_t *wr, stfs_buffer_segment_t *seg, uint8_t *buf)
{
    memset(d, 0, sizeof(*d));
    memset(irp, 0, sizeof(*irp));
    memset(wr, 0, sizeof(*wr));
    memset(wo, 0, sizeof(*wo));
    g_cur_dev = d;
    g_lock_depth = g_lock_bad = 0;
    g_abort_calls = g_free_calls = g_alloc_calls = g_old_writes = g_stream_drops = g_stream_drop_at_old = 0;
    g_old_rc = STFS_OK; g_commit_rc = STFS_OK;
    g_vol_live = 1; g_timeout_mode = 0; g_head_zero = 0; g_head_behind = 0;
    g_data_sets_draining = 0; g_data_sets_abort = 0;
    g_observe_calls = g_cg_finish_calls = 0; g_tick = 0; g_tick_add = 0;
    g_delay_calls = g_wait_calls = g_event_sets = g_clear_calls = g_hook_saw_abort = g_hook_saw_draining = 0;
    g_delay_hook = NULL; g_wait_hook = NULL; g_clear_hook = NULL;
    g_prep_active = g_prep_max_active = g_prep_begin_n = g_prep_ready_n = 0;
    g_prep_commit_n = g_prep_data_fail_n = g_prep_commit_fail_n = 0;
    g_prep_conflict_n = g_prep_abort_n = g_prep_abort_free_fail_n = 0;
    g_prep_fallback_n = g_prep_depth_full_n = g_prep_head_wait_n = 0;
    g_prep_abort_drain_n = g_prep_drain_timeout_n = g_meta_joins = 0;
    g_prep_data_bytes = g_prep_data_ops = g_prep_lock_hold_ns = 0;
    d->vol = (stfs_handle_t)1u;
    d->write_prep = 1;
    d->prep_token_bytes = 64;
    d->prep_evt_init = 1;
    d->cg_ms = 5;
    d->cg_share = 0;
    d->ktbl.file_write_prepare_begin = mock_begin;
    d->ktbl.file_write_prepare_data = mock_data;
    d->ktbl.file_write_commit = mock_commit;
    d->ktbl.file_write_abort = mock_abort;
    seg->offset = 0; seg->length = 65536u;
    wo->struct_size = (uint32_t)sizeof(*wo);
    wo->base = buf; wo->segments = seg; wo->segment_count = 1u;
    wr->struct_size = (uint32_t)sizeof(*wr);
    g_lock_depth = 1;   /* 调用方（WriteCore）已持 lib_lock */
    (void)f;
}

static void test_old_fallback(void)
{
    stfs_write_options_t wo;
    stfs_write_result_t wr;
    stfs_buffer_segment_t seg;
    stfs_ea_o2_fwrite_args_t fa;
    uint8_t buf[64];
    stfs_status_t rc;

    memset(&wo, 0, sizeof(wo)); memset(&wr, 0, sizeof(wr)); memset(&seg, 0, sizeof(seg)); memset(buf, 0x5a, sizeof(buf));
    seg.length = 65536u; wo.base = buf; wo.segments = &seg; wo.segment_count = 1u;
    memset(&fa, 0, sizeof(fa)); fa.struct_size = (uint32_t)sizeof(fa); fa.opts = &wo; fa.out = &wr;
    g_old_rc = STFS_OK;
    rc = StfsWinEaCall((uint32_t)STFS_OP_FILE_WRITE, &fa);
    chk(rc == STFS_OK && g_old_writes == 1 && wr.bytes_written == 65536u, "fallback：旧同步写成功（OK）");
}

int main(void)
{
    STFS_WIN_DEV d;
    STFS_WIN_FCB fcb;
    struct STFS_WIN_FCB *f = &fcb;
    struct MOCK_IRP irp;
    stfs_write_options_t wo;
    stfs_write_result_t wr;
    stfs_buffer_segment_t seg;
    uint8_t buf[64];
    stfs_status_t rc;
    BOOLEAN handled;

    memset(&fcb, 0, sizeof(fcb));
    memset(buf, 0x5a, sizeof(buf));

    /* 1) H-261 graceful：drain 置 prep_draining 但 abort_now=0 → head 等待不 abort，正常 commit 成功 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    g_data_sets_draining = 1;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == TRUE && rc == STFS_OK, "graceful：draining 下正常完成 commit（TRUE+OK）");
    chk(g_commit_rc == STFS_OK && g_prep_commit_n == 1 && g_abort_calls == 0 && g_old_writes == 0, "graceful：commit=1、无 abort、无旧写");
    chk(g_prep_abort_drain_n == 0 && d.prep_abort_now == 0 && g_stream_drops == 1, "graceful：未触发 drain/abort，成功路径 drop=1");
    chk(d.prep_active == 0 && d.prep_tickets[0] == 0 && g_lock_depth == 1 && g_lock_bad == 0, "graceful：active/ticket/锁配对");

    /* 2) graceful 排队：draining 下 head 等前票，前票完成后自然轮到自己并 commit */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    g_data_sets_draining = 1; g_head_behind = 1; g_wait_hook = hook_wait_set_head;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == TRUE && rc == STFS_OK && g_wait_calls == 1 && g_prep_head_wait_n == 1, "graceful 排队：等 head 后完成 commit");
    chk(g_abort_calls == 0 && g_old_writes == 0 && g_prep_commit_n == 1, "graceful 排队：无 abort、无旧写");
    chk(d.prep_active == 0 && g_lock_depth == 1, "graceful 排队：active/锁配对");

    /* 2b) H-262 丢唤醒：head 在 ClearEvent 时变为自己 → clear-before-check 本轮直接看到并 commit，
     *     不进入 KeWaitForSingleObject（旧 check→clear→wait 会白睡满 100ms）。 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    g_head_behind = 1; g_clear_hook = hook_clear_sets_head;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == TRUE && rc == STFS_OK && g_prep_commit_n == 1, "H-262 clear-before-check：ClearEvent 瞬间 head 变化不丢唤醒，正常 commit");
    chk(g_wait_calls == 0 && g_prep_head_wait_n == 0 && g_abort_calls == 0 && g_clear_calls > 0, "H-262 clear-before-check：未进入 100ms wait、无 abort");
    chk(d.prep_active == 0 && g_lock_depth == 1 && g_lock_bad == 0, "H-262 clear-before-check：active/锁配对");

    /* 2c) H-266 小写门限：want < PrepMinBytes（默认 16384）→ 不分配 token、不调用 begin，直接回旧同步路 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    d.prep_min_bytes = 16384;
    seg.length = 4096u;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == FALSE, "H-266 small：want<PrepMinBytes 直接回退旧写（return FALSE）");
    chk(g_alloc_calls == 0 && g_prep_begin_n == 0 && g_prep_fallback_n == 1, "H-266 small：未分配 token、未 begin、FallbackN=1");
    chk(g_old_writes == 0 && d.prep_active == 0 && g_lock_depth == 1 && g_lock_bad == 0, "H-266 small：切片内无旧写、active=0、锁配对");
    /* 达到门槛（want==16384）仍走 prep 正常 commit */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    d.prep_min_bytes = 16384;
    seg.length = 16384u;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == TRUE && rc == STFS_OK && g_alloc_calls == 1 && g_prep_begin_n == 1 && g_prep_commit_n == 1, "H-266 small：want==PrepMinBytes 仍走 prep（alloc/begin/commit=1）");
    chk(d.prep_active == 0 && g_lock_depth == 1 && g_lock_bad == 0, "H-266 small：门槛边界 active/锁配对");

    /* 2d) H-266 共享组 pending 预检：commit_group_pending!=0 → 不分配 token、不 begin（必然 BUSY），直接旧路 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    g_pending_ret = 1u; d.ktbl.commit_group_pending = mock_pending;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == FALSE, "H-266 pending：组 pending 直接回退旧写（return FALSE）");
    chk(g_alloc_calls == 0 && g_prep_begin_n == 0 && g_prep_fallback_n == 1, "H-266 pending：未分配 token、未 begin、FallbackN=1");
    chk(d.prep_active == 0 && g_lock_depth == 1 && g_lock_bad == 0, "H-266 pending：active=0、锁配对");
    /* pending 清零后同一写正常走 prep */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    g_pending_ret = 0u; d.ktbl.commit_group_pending = mock_pending;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == TRUE && rc == STFS_OK && g_alloc_calls == 1 && g_prep_begin_n == 1 && g_prep_commit_n == 1, "H-266 pending：pending==0 仍走 prep（alloc/begin/commit=1）");
    chk(d.prep_active == 0 && g_lock_depth == 1 && g_lock_bad == 0, "H-266 pending：清零边界 active/锁配对");

    /* 3) grace 到点：abort_now=1 → head 等待打断 → H-45 fallback：return FALSE 回旧同步写 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    g_data_sets_draining = 1; g_data_sets_abort = 1;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == FALSE, "grace 超时：return FALSE（回退旧写）");
    chk(g_abort_calls == 1 && g_free_calls == 1, "grace 超时：token 已 abort/释放");
    chk(d.prep_active == 0 && d.prep_tickets[0] == 0 && g_prep_active == 0, "grace 超时：active/ticket 归零");
    chk(g_lock_depth == 1 && g_lock_bad == 0 && g_old_writes == 0, "grace 超时：仍持 lib_lock、PrepWriteLocked 内无旧写");
    test_old_fallback();

    /* 4) cancel：保持 TRUE + BUSY，不走旧写 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    g_data_sets_draining = 1; g_data_sets_abort = 1; irp.Cancel = TRUE;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == TRUE && rc == STFS_ERR_BUSY, "cancel：返回 TRUE + STFS_ERR_BUSY");
    chk(g_abort_calls == 1 && g_free_calls == 1 && g_old_writes == 0, "cancel：abort/free、无旧写");
    chk(d.prep_active == 0 && d.prep_tickets[0] == 0 && g_lock_depth == 1, "cancel：active/ticket/锁配对");

    /* 5) !VolLive：保持 TRUE + BUSY，不走旧写 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    g_data_sets_draining = 1; g_vol_live = 0;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == TRUE && rc == STFS_ERR_BUSY, "!live：返回 TRUE + STFS_ERR_BUSY");
    chk(g_abort_calls == 1 && g_free_calls == 1 && g_old_writes == 0, "!live：abort/free、无旧写");
    chk(d.prep_active == 0 && d.prep_tickets[0] == 0 && g_lock_depth == 1, "!live：active/ticket/锁配对");

    /* 6) head 超时 + 卷 live：return FALSE fallback；超时后 !live 竞态：TIMEOUT 不写盘 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    g_timeout_mode = 1; g_head_zero = 1;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == FALSE, "timeout(live)：return FALSE fallback 旧写");
    chk(g_abort_calls == 1 && g_free_calls == 1 && g_old_writes == 0, "timeout(live)：abort/free、无旧写");
    chk(d.prep_active == 0 && d.prep_tickets[0] == 0 && g_lock_depth == 1, "timeout(live)：active/ticket/锁配对");
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    g_timeout_mode = 1; g_head_zero = 1; g_vol_live = 0;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == TRUE && rc == STFS_ERR_BUSY, "!live：返回 TRUE + STFS_ERR_BUSY");
    chk(g_old_writes == 0, "!live：不走旧写");

    /* 7) commit BUSY fallback：旧同步写期间 stream lock 仍持有（drop 在旧写之后） */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    g_commit_rc = STFS_ERR_BUSY; g_old_rc = STFS_OK;
    handled = StfsWinPrepWriteLocked(&d, &irp, f, &wo, &wr, &rc);
    chk(handled == TRUE && rc == STFS_OK, "commit BUSY：fallback 旧写成功（OK）");
    chk(g_abort_calls == 1 && g_old_writes == 1, "commit BUSY：abort token + 旧写一次");
    chk(g_stream_drop_at_old == 0 && g_stream_drops == 1, "commit BUSY：旧写期间 stream lock 仍持有，之后才 drop");
    chk(d.prep_active == 0 && d.prep_tickets[0] == 0 && g_lock_depth == 1, "commit BUSY：active/ticket/锁配对");

    /* 8) PrepDrainLocked graceful：active 在 grace 内自然归零 → 不置 abort_now、不超时 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    d.prep_active = 1; g_delay_hook = hook_complete_active;
    StfsWinPrepDrainLocked(&d, 20u);
    chk(g_prep_abort_drain_n == 1 && g_prep_drain_timeout_n == 0, "drain graceful：触发 1 次 drain、无超时");
    chk(g_hook_saw_draining == 1 && g_hook_saw_abort == 0 && d.prep_abort_now == 0, "drain graceful：draining=1 期间自然完成，未置 abort_now");
    chk(d.prep_draining == 0 && d.prep_active == 0 && g_delay_calls >= 1 && g_lock_depth == 1, "drain graceful：结束清 draining、active=0、锁配对");

    /* 9) PrepDrainLocked 到 grace：置 abort_now 唤醒 head fallback，最终 active 归零、不超时 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    d.prep_active = 1; g_tick_add = 400000000ull; g_delay_hook = hook_grace_abort;
    StfsWinPrepDrainLocked(&d, 20u);
    chk(g_hook_saw_abort == 1, "drain grace：超 grace 后置 prep_abort_now=1 唤醒等待者");
    chk(g_prep_drain_timeout_n == 0 && g_prep_abort_drain_n == 1, "drain grace：abort 后收口、未到 10s 超时");
    chk(d.prep_draining == 0 && d.prep_abort_now == 0 && d.prep_active == 0 && g_lock_depth == 1, "drain grace：结束清 draining/abort_now、锁配对");

    /* 10) PrepDrainLocked 10s 上界：active 一直不归零 → PrepDrainTimeoutN、仍清标志不永久挂住 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    d.prep_active = 1; g_tick_add = 2000000000ull; g_delay_hook = NULL;
    StfsWinPrepDrainLocked(&d, 20u);
    chk(g_prep_drain_timeout_n == 1 && g_prep_abort_drain_n == 1, "drain timeout：10s 上界触发 PrepDrainTimeoutN=1");
    chk(d.prep_draining == 0 && d.prep_abort_now == 0 && d.prep_active == 1 && g_delay_calls >= 5 && g_lock_depth == 1, "drain timeout：标志复位、active 保留、锁配对");

    /* 11) MetaSessionJoin no-drain：良性 create 路径不触发 drain/等待；drain 变体仍触发 */
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    d.prep_active = 1; d.prep_draining = 1; g_delay_hook = hook_complete_active;
    StfsWinMetaSessionJoinNoDrainLocked(&d);
    chk(g_prep_abort_drain_n == 0 && d.prep_active == 1 && g_delay_calls == 0, "no-drain：active/draining 时不调用 DrainLocked");
    chk(d.prep_draining == 1 && d.prep_abort_now == 0, "no-drain：不改 draining 状态");
    setup(&d, f, &irp, &wo, &wr, &seg, buf);
    d.prep_active = 1; g_delay_hook = hook_complete_active;
    StfsWinMetaSessionJoinLocked(&d);
    chk(g_prep_abort_drain_n == 1 && d.prep_active == 0 && g_delay_calls >= 1, "drain：破坏性路径仍调用 DrainLocked 并等待归零");
    chk(d.prep_draining == 0 && d.prep_abort_now == 0 && g_lock_depth == 1, "drain：结束清标志、锁配对");

    printf("RESULT: %s checks=%d failed=%d\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
