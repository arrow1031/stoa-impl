/*
 * test_window_public.c — 包 05 · task-63 / D4 公开面接线（契约 v1.29.0）
 * ============================================================================
 * 判据（两份，一份是公开面本身，一份是与 50 的同脚本对拍）：
 *   A. **三接口经公开面调用成功**：只用公开头（`stfs.h` + `stfs_api_assembly.h`）——
 *      取表走 `stfs_query_interface`（不是 `stfs_ea_table` 的测试速注册口）；
 *      「卷 → 日志上下文」绑定走公开内核子表 `kernel().journal_open_ex(meta_handle=卷)`
 *      （`stfs_journal_open_ex` 的原子绑定，见 journal.h:670）；随后只调
 *      `api->window_begin / window_commit / window_status`。
 *      负对照：未绑日志 ⇒ NOT_SUPPORTED；wait=1 ⇒ NOT_SUPPORTED；struct_size 过小 ⇒
 *      STRUCT_SIZE_INVALID。
 *   B. **与 50 单测逐条一致（同脚本跑两边对拍）**：同一段 `run_trace()` 场景跑两次，
 *      一次打到 50 的直接实现（`stfs_journal_window_*`，reference side），一次打到 05
 *      公开表；10 步返回码 + 三个观测点（open / idempotent status / commit）逐字段
 *      相同，并且显式断言期望值（两边同错也过不去）。
 *      `trace` 的步序对应 50 的 AC-50.12 + A1：没窗口 ⇒ NOT_FOUND；开空窗 ⇒ OK；
 *      status ⇒ OK+empty_window=1；重复查询幂等；在途时再 begin ⇒ BUSY（且不写
 *      out_window_id）；错窗口号 commit ⇒ INVALID_ARG；commit 空窗 ⇒ OK 且窗口关；
 *      关后 status ⇒ NOT_FOUND；再开窗窗口号单调递增。
 *   C. **加性闸门（v1.29.0）**：旧调用方（struct_size = 56，只到 mutated_subjects）
 *      照收且新字段不被写（预置 0xEE 不变）；新字段在完整 struct_size 下与 50 同源。
 *
 * ⚠ 未假装测过的：`mutated_count != 0` 的容量分支今天不可达（05 只开空窗口 ——
 *   主体集窗口要等 40 给「本窗口该含哪些主体」的入口）；该分支的处置在 a.c 的
 *   `ea_window_project_result`（BUFFER_TOO_SMALL，不截断）。
 *
 * 本文件不带 main；由 `test/test_assembly.c` 的 main 调用。
 */
#include "stfs_api_assembly.h"
#include "stfs_mountable.h"
#include "journal.h"   /* 对拍 reference side：50 的直接实现（不是 05 的实现面） */
#include "storage.h"   /* 缓存记录字节常量（30 公开头） */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>

static int w_checks = 0;
static int w_fails = 0;

#define W_CHECK(cond, what)                                               \
    do {                                                                  \
        w_checks++;                                                       \
        if (!(cond)) {                                                    \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));       \
            w_fails++;                                                    \
        }                                                                 \
    } while (0)

/* 两边共同的规范化观测（只装两套结果结构里**同名同义**的字段）。 */
typedef struct win_obs {
    uint32_t handed;
    uint32_t mutated;
    uint32_t empty_window;
    uint32_t crossed_half;
} win_obs_t;

typedef struct win_side {
    void *ctx;
    stfs_status_t (*begin)(void *ctx, uint32_t wait, uint64_t *wid);
    stfs_status_t (*status)(void *ctx, uint32_t cap, stfs_subject_t *buf,
                            uint64_t *wid_out, win_obs_t *obs);
    stfs_status_t (*commit)(void *ctx, uint64_t wid, uint32_t cap,
                            stfs_subject_t *buf, win_obs_t *obs);
} win_side_t;

/* ---------------- 50 直接（reference side） ---------------------------------- */

static stfs_status_t w50_begin(void *c, uint32_t wait, uint64_t *wid)
{
    stfs_journal_context_t *jc = (stfs_journal_context_t *)c;
    stfs_journal_window_request_t req;

    if (wait != 0u) {
        return STFS_ERR_NOT_SUPPORTED;   /* 50 没有等待点（同 05 的拒绝） */
    }
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    return stfs_journal_window_begin(jc, &req, wid);
}

static stfs_status_t w50_status(void *c, uint32_t cap, stfs_subject_t *buf,
                                uint64_t *wid_out, win_obs_t *obs)
{
    stfs_journal_context_t *jc = (stfs_journal_context_t *)c;
    stfs_journal_window_result_t r;
    stfs_status_t rc;

    (void)cap; (void)buf;
    memset(&r, 0, sizeof(r));
    r.struct_size = (uint32_t)sizeof(r);
    rc = stfs_journal_window_status(jc, &r);
    obs->handed       = r.handed_over_count;
    obs->mutated      = r.mutated_count;
    obs->empty_window = r.empty_window;
    obs->crossed_half = r.crossed_half_count;
    if (wid_out != NULL) {
        *wid_out = (rc == STFS_OK) ? jc->window_id : 0u;
    }
    return rc;
}

static stfs_status_t w50_commit(void *c, uint64_t wid, uint32_t cap,
                                stfs_subject_t *buf, win_obs_t *obs)
{
    stfs_journal_context_t *jc = (stfs_journal_context_t *)c;
    stfs_journal_window_result_t r;
    stfs_status_t rc;

    (void)cap; (void)buf;
    memset(&r, 0, sizeof(r));
    r.struct_size = (uint32_t)sizeof(r);
    rc = stfs_journal_window_commit(jc, wid, &r);
    obs->handed       = r.handed_over_count;
    obs->mutated      = r.mutated_count;
    obs->empty_window = r.empty_window;
    obs->crossed_half = r.crossed_half_count;
    return rc;
}

/* ---------------- 05 公开表 ------------------------------------------------ */

typedef struct w05_ctx {
    const stfs_api_v1_t *api;
    stfs_handle_t        vol;
} w05_ctx_t;

static stfs_status_t w05_begin(void *c, uint32_t wait, uint64_t *wid)
{
    w05_ctx_t *x = (w05_ctx_t *)c;
    stfs_window_options_t o;

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.wait = wait;
    return x->api->window_begin(x->vol, &o, wid);
}

static stfs_status_t w05_status(void *c, uint32_t cap, stfs_subject_t *buf,
                                uint64_t *wid_out, win_obs_t *obs)
{
    w05_ctx_t *x = (w05_ctx_t *)c;
    stfs_window_result_t r;
    stfs_status_t rc;

    memset(&r, 0, sizeof(r));
    r.struct_size = (uint32_t)sizeof(r);
    r.mutated_subjects = buf;
    r.mutated_capacity = cap;
    rc = x->api->window_status(x->vol, &r);
    obs->handed       = r.handed_over_count;
    obs->mutated      = r.mutated_count;
    obs->empty_window = r.empty_window;
    obs->crossed_half = r.crossed_half_count;
    if (wid_out != NULL) {
        *wid_out = (rc == STFS_OK) ? r.window_id : 0u;
    }
    return rc;
}

static stfs_status_t w05_commit(void *c, uint64_t wid, uint32_t cap,
                                stfs_subject_t *buf, win_obs_t *obs)
{
    w05_ctx_t *x = (w05_ctx_t *)c;
    stfs_window_result_t r;
    stfs_status_t rc;

    memset(&r, 0, sizeof(r));
    r.struct_size = (uint32_t)sizeof(r);
    r.mutated_subjects = buf;
    r.mutated_capacity = cap;
    rc = x->api->window_commit(x->vol, wid, &r);
    obs->handed       = r.handed_over_count;
    obs->mutated      = r.mutated_count;
    obs->empty_window = r.empty_window;
    obs->crossed_half = r.crossed_half_count;
    return rc;
}

/* ---------------- 同脚本：10 步场景 ---------------------------------------- */

typedef struct win_trace {
    int       rc[10];
    uint64_t  wid1;
    uint64_t  wid2;
    uint64_t  wid_busy;
    uint32_t  status_wid_ok;
    win_obs_t obs_open1;
    win_obs_t obs_open2;
    win_obs_t obs_commit;
} win_trace_t;

static void run_trace(const win_side_t *s, win_trace_t *t)
{
    uint64_t wid = 0u, wid2 = 0u, wid_busy = UINT64_C(0x5555), tmp_wid = 0u;
    win_obs_t ob;
    stfs_subject_t buf[8];

    memset(t, 0, sizeof(*t));
    memset(buf, 0, sizeof(buf));
    memset(&ob, 0, sizeof(ob));

    /* 0 */ t->rc[0] = (int)s->status(s->ctx, 8u, buf, &tmp_wid, &ob);
    /* 1 */ t->rc[1] = (int)s->begin(s->ctx, 0u, &wid);
    t->wid1 = wid;
    /* 2 */ t->rc[2] = (int)s->status(s->ctx, 8u, buf, &tmp_wid, &ob);
    t->obs_open1 = ob;
    t->status_wid_ok = (tmp_wid == wid && wid != 0u) ? 1u : 0u;
    /* 3 */ t->rc[3] = (int)s->status(s->ctx, 8u, buf, NULL, &ob);
    t->obs_open2 = ob;
    /* 4 */ t->rc[4] = (int)s->begin(s->ctx, 0u, &wid_busy);
    t->wid_busy = wid_busy;
    /* 5 */ t->rc[5] = (int)s->commit(s->ctx, wid + 1u, 8u, buf, &ob);
    /* 6 */ t->rc[6] = (int)s->commit(s->ctx, wid, 8u, buf, &ob);
    t->obs_commit = ob;
    /* 7 */ t->rc[7] = (int)s->status(s->ctx, 8u, buf, &tmp_wid, &ob);
    /* 8 */ t->rc[8] = (int)s->begin(s->ctx, 0u, &wid2);
    t->wid2 = wid2;
    /* 9 */ t->rc[9] = (int)s->commit(s->ctx, wid2, 8u, buf, &ob);
}

static int obs_same(const win_obs_t *a, const win_obs_t *b)
{
    return a->handed == b->handed && a->mutated == b->mutated &&
           a->empty_window == b->empty_window && a->crossed_half == b->crossed_half;
}

/* ---------------- 公开面正例 + 对拍 ----------------------------------------- */

static union {
    stfs_meta_context_t align8;
    uint8_t             raw[4u << 20];
} wp_ctx;

static void test_window_public(void)
{
    W_CHECK(stfs_ea_main_bytes() <= (uint32_t)sizeof(wp_ctx.raw), "H-16: wp_ctx.raw >= stfs_ea_main_bytes()");
    const stfs_api_v1_t *api = NULL;
    stfs_mnt_t m;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_kernel_v1_t kt;
    stfs_kernel_st_config_t cfg;
    stfs_kernel_journal_open_options_t ko;
    stfs_status_t rc;
    uint8_t *jmem = NULL;
    uint8_t *cache = NULL;
    uint8_t *scratch = NULL;
    uint32_t jbytes = 0u;
    uint32_t cache_bytes = 0u;
    stfs_cluster_t root_cluster = 0u;
    uint32_t payload_bytes = 0u;
    stfs_window_options_t wopts;
    stfs_window_result_t wres;
    uint64_t wid = 0u;
    int jopened = 0;

    /* 50 直接侧（reference）的夹具 */
    stfs_journal_context_t jc50;
    stfs_journal_open_options_t jo50;
    stfs_fx_volume_t fx;
    uint8_t *img50 = NULL, *st50 = NULL, *scr50 = NULL, *words50 = NULL;
    int j50opened = 0;

    printf("-- task-63 / D4：window_* 经公开面调用 + 与 50 同脚本对拍 --\n");
    memset(&m, 0, sizeof(m));
    memset(&kt, 0, sizeof(kt));
    /* v1.31.1：**声明容量**再取表（`struct_size == 0` 是"老调用方未声明容量"，走兼容路径只回报 392）。
     *   这条用例要的是"完整形状可用"，所以走协商路径 —— 它也是 400 B 之后新成员被写进来的唯一路径。 */
    kt.struct_size = (uint32_t)sizeof(kt);
    memset(&cfg, 0, sizeof(cfg));
    memset(&ko, 0, sizeof(ko));
    memset(&jc50, 0, sizeof(jc50));
    memset(&fx, 0, sizeof(fx));

    /* ---- A. 取表：唯一生产入口 `stfs_query_interface` ---- */
    rc = stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &api);
    W_CHECK(rc == STFS_OK && api != NULL, "公开面取表（stfs_query_interface）成功");
    if (api == NULL) {
        return;
    }
    W_CHECK(api->window_begin != NULL && api->window_commit != NULL &&
            api->window_status != NULL, "三个窗口成员经公开表可达且非 NULL");
    W_CHECK(api->kernel != NULL, "公开表的 kernel 成员可达（卷→日志上下文绑定走它）");

    /* ---- 真挂载卷（共享夹具；装置，不是被测面） ---- */
    rc = stfs_mnt_init(&m, 262144u, 4096u, (void *)wp_ctx.raw, (uint32_t)sizeof(wp_ctx.raw));
    W_CHECK(rc == STFS_OK, "夹具建卷");
    if (rc == STFS_OK) {
        W_CHECK(stfs_mnt_format(&m, "winpub", 40u, 41u) == STFS_OK, "夹具写总账");
        W_CHECK(stfs_mnt_mount(&m, STFS_META_OPEN_INIT_TABLES) == STFS_OK, "夹具挂载");
        vol = stfs_mnt_volume(&m);
        W_CHECK(vol != STFS_HANDLE_INVALID, "挂载后拿到卷句柄");
    }

    /* 负对照：未绑日志 ⇒ 窗口面如实 NOT_SUPPORTED（不是 OK、不是崩） ---- */
    memset(&wopts, 0, sizeof(wopts));
    wopts.struct_size = (uint32_t)sizeof(wopts);
    W_CHECK(api->window_begin(vol, &wopts, &wid) == STFS_ERR_NOT_SUPPORTED,
            "公开面：未绑日志 ⇒ window_begin 回 NOT_SUPPORTED");
    memset(&wres, 0, sizeof(wres));
    wres.struct_size = (uint32_t)sizeof(wres);
    W_CHECK(api->window_status(vol, &wres) == STFS_ERR_NOT_SUPPORTED,
            "公开面：未绑日志 ⇒ window_status 回 NOT_SUPPORTED");
    W_CHECK(api->window_commit(vol, 1u, &wres) == STFS_ERR_NOT_SUPPORTED,
            "公开面：未绑日志 ⇒ window_commit 回 NOT_SUPPORTED");

    /* ---- 卷 → 日志上下文绑定：只经公开 kernel 子表 ---- */
    /* 这个 `kt` 是整块清零后传进去的（`struct_size == 0` = 老调用方未声明容量）
     * ⇒ 库回的是**兼容前缀** 392，不是本版形状（400，含 2026-12-16 尾追加的 vbr_class）。
     * 断言「>= 必需前缀且 <= 本版形状」才既守「拿到了表」又不随尾追加变红。 */
    W_CHECK(api->kernel(&kt) == STFS_OK && kt.struct_size >= 384u &&
            kt.struct_size <= (uint32_t)sizeof(kt),
            "kernel 子表取值成功");
    if (vol != STFS_HANDLE_INVALID && kt.journal_open_ex != NULL) {
        jbytes = kt.journal_ctx_bytes(4096u);
        W_CHECK(jbytes != 0u, "journal_ctx_bytes(4096) 非 0");
        cache_bytes = 8u * (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
        jmem = (uint8_t *)malloc((size_t)jbytes);
        cache = (uint8_t *)malloc((size_t)cache_bytes);
        scratch = (uint8_t *)malloc(4096u);
        W_CHECK(jmem != NULL && cache != NULL && scratch != NULL, "公开面日志内存分配");
    }
    if (jmem != NULL && cache != NULL && scratch != NULL) {
        cfg.struct_size = (uint32_t)sizeof(cfg);
        cfg.device = (stfs_handle_t)(uintptr_t)&m.fx;
        cfg.cluster_size = 4096u;
        cfg.io_timeout_ms = (uint32_t)STFS_SAFEPATH_IO_TIMEOUT_MS;
        cfg.max_depth = (uint32_t)STFS_SAFEPATH_MAX_DEPTH;
        cfg.geometry.struct_size = (uint32_t)sizeof(cfg.geometry);
        cfg.geometry.cluster_size = 4096u;
        cfg.geometry.segment_count = 0u;
        cfg.cache_slots = 8u;
        cfg.cache_bytes = cache_bytes;
        cfg.cache_memory = cache;
        cfg.cluster_scratch = scratch;
        cfg.cluster_scratch_bytes = 4096u;
        rc = kt.journal_attach_storage_ex(jmem, jbytes, &cfg);
        if (rc != STFS_OK) {
            printf("   journal_attach_storage_ex rc=%d\n", (int)rc);
        }
        W_CHECK(rc == STFS_OK, "公开面：journal_attach_storage_ex 成功");
        if (rc == STFS_OK) {
            ko.struct_size = (uint32_t)sizeof(ko);
            ko.flags = 0u;
            ko.cluster_size = 4096u;
            ko.consent_degrade = 1u;
            ko.root_cluster = 0u;   /* 0 = 从总账取（40 的挂载上下文可探测） */
            ko.meta_handle = vol;   /* 绑定目标：卷句柄 */
            rc = kt.journal_open_ex(jmem, jbytes, &ko, &root_cluster, &payload_bytes);
            if (rc != STFS_OK) {
                printf("   journal_open_ex rc=%d\n", (int)rc);
            }
            W_CHECK(rc == STFS_OK, "公开面：journal_open_ex(meta_handle=卷) 成功（已绑定）");
            jopened = (rc == STFS_OK) ? 1 : 0;
        }
    }

    /* ---- 公开面参数/拒绝闸门（绑定后） ---- */
    if (jopened != 0) {
        wopts.wait = 1u;
        W_CHECK(api->window_begin(vol, &wopts, &wid) == STFS_ERR_NOT_SUPPORTED,
                "公开面：wait=1 ⇒ NOT_SUPPORTED（50 没有等待点）");
        wopts.wait = 0u;
        wopts.struct_size = (uint32_t)(offsetof(stfs_window_options_t, wait) +
                                       sizeof(((stfs_window_options_t *)0)->wait) - 1u);
        W_CHECK(api->window_begin(vol, &wopts, &wid) == STFS_ERR_STRUCT_SIZE_INVALID,
                "公开面：options 的 struct_size 过小 ⇒ STRUCT_SIZE_INVALID");
        wopts.struct_size = (uint32_t)sizeof(wopts);
        memset(&wres, 0, sizeof(wres));
        wres.struct_size = (uint32_t)(offsetof(stfs_window_result_t, mutated_subjects) +
                                      sizeof(((stfs_window_result_t *)0)->mutated_subjects) - 1u);
        W_CHECK(api->window_status(vol, &wres) == STFS_ERR_STRUCT_SIZE_INVALID,
                "公开面：result 的 struct_size 低于旧下限（55）⇒ STRUCT_SIZE_INVALID");
        W_CHECK(api->window_commit(vol, 1u, &wres) == STFS_ERR_STRUCT_SIZE_INVALID,
                "公开面：commit 同样按加性下限闸门拒");
    }

    /* ---- B. 同脚本对拍：50 直接 vs 05 公开面 ---- */
    {
        win_trace_t t50, t05;
        win_side_t s50, s05;
        w05_ctx_t x05;

        memset(&t50, 0, sizeof(t50));
        memset(&t05, 0, sizeof(t05));

        /* 50 直接侧：真打开一份 50 上下文（与 50 自己的 ck_vol_open 同手法） */
        img50 = (uint8_t *)malloc((size_t)STFS_FX_VOLUME_SECTORS * 512u);
        words50 = (uint8_t *)malloc((size_t)8u * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
        st50 = (uint8_t *)malloc(4096u);
        scr50 = (uint8_t *)malloc((size_t)(2u * (4096u - 8u)));
        W_CHECK(img50 != NULL && words50 != NULL && st50 != NULL && scr50 != NULL,
                "50 侧夹具内存");
        if (img50 != NULL && words50 != NULL && st50 != NULL && scr50 != NULL) {
            W_CHECK(stfs_fx_init(&fx, img50, (uint64_t)STFS_FX_VOLUME_SECTORS * 512u, 4096u) == STFS_OK,
                    "50 侧镜像初始化");
            W_CHECK(stfs_fx_build_minimal(&fx) == STFS_OK, "50 侧最小镜像");
            jc50.struct_size = (uint32_t)sizeof(jc50);
            jc50.meta = NULL;
            stfs_fx_mk_safe_ctx(&fx, &jc50.storage.safe);
            jc50.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
            jc50.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
            jc50.storage.geometry.cluster_size = 4096u;
            jc50.storage.geometry.segment_count = 0u;
            jc50.storage.cache_memory = words50;
            jc50.storage.cache_slots = 8u;
            jc50.storage.cache_bytes = cache_bytes;
            jc50.storage.cluster_scratch = st50;
            jc50.storage.cluster_scratch_bytes = 4096u;
            jc50.scratch = scr50;
            jc50.scratch_bytes = (uint32_t)(2u * (4096u - 8u));
            memset(&jo50, 0, sizeof(jo50));
            jo50.struct_size = (uint32_t)sizeof(jo50);
            jo50.cluster_size = 4096u;
            jo50.root_cluster = fx.facts.root_log_cluster;
            rc = stfs_journal_open(&jc50, &jo50);
            W_CHECK(rc == STFS_OK, "50 reference 侧：stfs_journal_open 成功");
            j50opened = (rc == STFS_OK) ? 1 : 0;
        }

        s50.ctx = &jc50;
        s50.begin = w50_begin; s50.status = w50_status; s50.commit = w50_commit;
        x05.api = api; x05.vol = vol;
        s05.ctx = &x05;
        s05.begin = w05_begin; s05.status = w05_status; s05.commit = w05_commit;

        if (j50opened != 0 && jopened != 0) {
            run_trace(&s50, &t50);
            run_trace(&s05, &t05);
            printf("   trace(50): rc=[%d,%d,%d,%d,%d,%d,%d,%d,%d,%d] wid=%llu,%llu empty=%u\n",
                   t50.rc[0], t50.rc[1], t50.rc[2], t50.rc[3], t50.rc[4],
                   t50.rc[5], t50.rc[6], t50.rc[7], t50.rc[8], t50.rc[9],
                   (unsigned long long)t50.wid1, (unsigned long long)t50.wid2,
                   (unsigned)t50.obs_commit.empty_window);
            printf("   trace(05): rc=[%d,%d,%d,%d,%d,%d,%d,%d,%d,%d] wid=%llu,%llu empty=%u\n",
                   t05.rc[0], t05.rc[1], t05.rc[2], t05.rc[3], t05.rc[4],
                   t05.rc[5], t05.rc[6], t05.rc[7], t05.rc[8], t05.rc[9],
                   (unsigned long long)t05.wid1, (unsigned long long)t05.wid2,
                   (unsigned)t05.obs_commit.empty_window);

            /* ① 两边逐条相同（同脚本对拍） */
            W_CHECK(memcmp(t50.rc, t05.rc, sizeof(t50.rc)) == 0,
                    "对拍：10 步返回码逐项一致（50 直接 vs 05 公开面）");
            W_CHECK(obs_same(&t50.obs_open1, &t05.obs_open1) &&
                    obs_same(&t50.obs_open2, &t05.obs_open2) &&
                    obs_same(&t50.obs_commit, &t05.obs_commit),
                    "对拍：status×2 与 commit 的观测字段逐项一致");
            W_CHECK(t50.wid1 == t05.wid1 && t50.wid2 == t05.wid2,
                    "对拍：窗口号序列一致（同起点：各自上下文首个窗口=1）");
            W_CHECK(t50.status_wid_ok == 1u && t05.status_wid_ok == 1u,
                    "对拍：status 报出的窗口号 == begin 给的窗口号");
            W_CHECK(t50.wid_busy == UINT64_C(0x5555) && t05.wid_busy == UINT64_C(0x5555),
                    "对拍：BUSY 时 out_window_id 不被写（两边都不写）");

            /* ② 显式期望值（防两边同错） */
            W_CHECK(t05.rc[0] == (int)STFS_ERR_NOT_FOUND,
                    "公开面：没窗口 ⇒ NOT_FOUND（不是 OK+0）");
            W_CHECK(t05.rc[1] == (int)STFS_OK && t05.wid1 != 0u, "公开面：开空窗口 OK 且 wid!=0");
            W_CHECK(t05.rc[2] == (int)STFS_OK && t05.obs_open1.empty_window == 1u &&
                    t05.obs_open1.handed == 0u && t05.obs_open1.mutated == 0u &&
                    t05.obs_open1.crossed_half == 0u,
                    "公开面：status=OK + empty_window=1 + 三计数 0（v1.29.0 外传）");
            W_CHECK(t05.rc[3] == (int)STFS_OK && obs_same(&t05.obs_open2, &t05.obs_open1),
                    "公开面：status 幂等（重复查询逐字段相同）");
            W_CHECK(t05.rc[4] == (int)STFS_ERR_BUSY, "公开面：在途再 begin ⇒ BUSY");
            W_CHECK(t05.rc[5] == (int)STFS_ERR_INVALID_ARG, "公开面：错窗口号 commit ⇒ INVALID_ARG");
            W_CHECK(t05.rc[6] == (int)STFS_OK && t05.obs_commit.empty_window == 1u &&
                    t05.obs_commit.handed == 0u && t05.obs_commit.mutated == 0u &&
                    t05.obs_commit.crossed_half == 0u,
                    "公开面：commit 空窗 OK + empty_window=1 + 三计数 0");
            W_CHECK(t05.rc[7] == (int)STFS_ERR_NOT_FOUND, "公开面：commit 后 status ⇒ NOT_FOUND");
            W_CHECK(t05.rc[8] == (int)STFS_OK && t05.wid2 > t05.wid1,
                    "公开面：再开窗 OK 且窗口号单调递增");
            W_CHECK(t05.rc[9] == (int)STFS_OK, "公开面：第二个窗口 commit OK");

            /* ③ v1.29.0 加性闸门：旧调用方（struct_size=56）照收，新字段不写 */
            {
                stfs_window_result_t old;
                uint64_t owid = 0u;

                memset(&wopts, 0, sizeof(wopts));
                wopts.struct_size = (uint32_t)sizeof(wopts);
                W_CHECK(api->window_begin(vol, &wopts, &owid) == STFS_OK && owid != 0u,
                        "加性闸门：开窗准备");
                memset(&old, 0, sizeof(old));
                old.struct_size = 56u;   /* v1.28 及以前：只到 mutated_subjects 末端 */
                old.empty_window = 0xEEu;
                old.crossed_half_count = 0xEEu;
                old.mutated_capacity = 0xEEu;
                rc = api->window_status(vol, &old);
                W_CHECK(rc == STFS_OK && old.window_id == owid &&
                        old.handed_over_count == 0u && old.mutated_count == 0u,
                        "加性闸门：旧 56 B struct_size 的 status 照收且旧字段正确");
                W_CHECK(old.empty_window == 0xEEu && old.crossed_half_count == 0xEEu &&
                        old.mutated_capacity == 0xEEu,
                        "加性闸门：旧调用方的新字段一个都不被写（不越界写）");
                memset(&old, 0, sizeof(old));
                old.struct_size = 56u;
                old.empty_window = 0xEEu;
                rc = api->window_commit(vol, owid, &old);
                W_CHECK(rc == STFS_OK && old.window_id == owid && old.empty_window == 0xEEu,
                        "加性闸门：旧 56 B struct_size 的 commit 照收且不写新字段");
            }
        } else {
            printf("FAIL 公开面/对拍：日志上下文没就绪（50=%d 05=%d）\n", j50opened, jopened);
            w_fails++;
        }

        if (j50opened != 0) { stfs_journal_close(&jc50); }
        free(scr50); scr50 = NULL;
        free(st50);  st50 = NULL;
        free(words50); words50 = NULL;
        free(img50); img50 = NULL;
    }

    if (jopened != 0) { kt.journal_close_ex(jmem); }   /* 解绑 + 关（对称契约） */
    free(scratch); scratch = NULL;
    free(cache);   cache = NULL;
    free(jmem);    jmem = NULL;
    stfs_mnt_release(&m);
}

int stfs_run_window_public_tests(int *out_checks, int *out_fails)
{
    w_checks = 0;
    w_fails = 0;
    test_window_public();
    printf("[05-WIN63] %s 窗口公开面（公开表调用 + 与 50 同脚本对拍），检查 %d 项，失败 %d 项\n",
           w_fails == 0 ? "PASS" : "FAIL", w_checks, w_fails);
    if (out_checks != NULL) { *out_checks = w_checks; }
    if (out_fails != NULL) { *out_fails = w_fails; }
    return w_fails == 0 ? 0 : 1;
}
