/*
 * test_penetrate.c — 包 05 · 渗透桥的**端到端**判据（真挂载卷）
 * ============================================================================
 * 这一份要证明的是"装上之后真的会干活、没装就如实拒绝"，不是"函数能调通"：
 *   ① 夹具能建一个**可挂载卷**（建卷 → 格式化 → 挂载建表），并造出待渗透子树；
 *   ② **没接线**（bridge.journal == NULL）⇒ 40 回 NOT_SUPPORTED，本层原样上浮，
 *      且**一个节点都不动**（pending 仍是 1）—— 这是"不假装空闲时做过了"的入口；
 *   ③ **接线后**（50 的日志 ctx 真的绑上）⇒ 一轮跑完：pending 1 → 0、batch_id = 1、
 *      盘上多一条留痕（head 的 entry_count +1），且第二批走快速路径（pending==0 ⇒ 不读盘）；
 *   ④ A6：同一座桥上 `stfs_ea_footprint_pending_scan` 能**读出**这条链；
 *      把 ctx->journal 置空 ⇒ 如实 NOT_SUPPORTED（**不是**"扫到 0 条"）。
 * 不带 main：由 test_assembly.c 调用（框架硬约定）。
 */
#include "stfs_api_assembly.h"
#include "footprint_internal.h"
#include "meta.h"
#include "journal.h"
#include "stfs_block_alloc.h"   /* 70 的脚印契约（落地面写链要用） */
#include "stfs_mountable.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pn_checks;
static int g_pn_fails;

#define PCHK(cond) do { \
    g_pn_checks++; \
    if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); g_pn_fails++; } \
} while (0)

#define PN_CLUSTER 4096u
#define PN_PAYLOAD (PN_CLUSTER - 8u)
#define PN_SCRATCH STFS_JOURNAL_SCRATCH_BYTES(PN_PAYLOAD)
#define PN_SLOTS 16u

static stfs_handle_t pn_mkdir(stfs_handle_t vol, stfs_handle_t parent, const char *name)
{
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;

    memset(&at, 0, sizeof(at));
    if (stfs_meta_dir_create(vol, parent, name, 0u, 0u, &h, &at) != STFS_OK) {
        return STFS_HANDLE_INVALID;
    }
    return h;
}

static int pn_mkfile(stfs_handle_t vol, stfs_handle_t dir, const char *name)
{
    stfs_file_open_options_t o;
    stfs_handle_t h = STFS_HANDLE_INVALID;

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.dir = dir;
    o.component = name;
    o.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
    o.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    if (stfs_meta_file_open(vol, &o, &h, NULL, NULL) != STFS_OK) {
        return 0;
    }
    return 1;
}

/* 归属探针的测试实现：100..102 现在归主体 55（= 上面那条脚印的 file_id）。
 * 不给探针 ⇒ 一切 USED 都是"归属未知" ⇒ 待扫簇恒 0（保守默认，见 footprint_internal.h）。 */
static stfs_status_t pn_owner_query(void *cookie, stfs_cluster_t cluster, uint64_t *out_file_id)
{
    (void)cookie;
    if (out_file_id == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_file_id = ((uint64_t)cluster >= 100u && (uint64_t)cluster <= 102u) ? 55u : 0u;
    return STFS_OK;
}
int stfs_run_penetrate_tests(int *out_checks, int *out_fails)
{
    stfs_mnt_t                      m;
    void                           *ctx_mem;
    stfs_meta_context_t            *mctx;
    stfs_meta_handle_slot_t         slots[PN_SLOTS];
    stfs_meta_tree_delete_result_t  td;
    stfs_meta_tree_schedule_result_t sr;
    stfs_ea_penetrate_bridge_t      bridge;
    stfs_ea_footprint_ctx_t         fctx;
    stfs_ea_footprint_pending_t     list[4];
    stfs_journal_context_t          jctx;
    stfs_journal_open_options_t     jo;
    stfs_journal_head_init_options_t hi;
    stfs_journal_head_prefix_t      head;
    uint8_t                         jscratch[PN_SCRATCH];
    uint8_t                         jst[PN_CLUSTER];
    uint64_t                        jcache[8u * 1024u / 8u];
    uint8_t                         headbuf[PN_PAYLOAD];
    uint8_t                         states[1024];
    stfs_ea_fp_owner_probe_t        probe;
    stfs_handle_t                   vol;
    stfs_handle_t                   d;
    uint64_t                        jbase;
    uint32_t                        pending = 0u;
    uint32_t                        cnt = 0u;
    uint32_t                        i;

    g_pn_checks = 0;
    g_pn_fails = 0;
    memset(&probe, 0, sizeof(probe));
    probe.struct_size = (uint32_t)sizeof(probe);
    probe.query = pn_owner_query;
    probe.cookie = NULL;

    ctx_mem = calloc(1u, sizeof(stfs_meta_context_t));
    if (ctx_mem == NULL) {
        PCHK(0);
        *out_checks = g_pn_checks;
        *out_fails = g_pn_fails;
        return 1;
    }

    /* ── ① 可挂载卷：建 → 格式化 → 挂载（空卷建表）────────────────────── */
    PCHK(stfs_mnt_init(&m, 262144u, PN_CLUSTER, ctx_mem,
                       (uint32_t)sizeof(stfs_meta_context_t)) == STFS_OK);
    PCHK(stfs_mnt_format(&m, "pen", 40u, 41u) == STFS_OK);
    PCHK(stfs_mnt_mount(&m, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
    vol = stfs_mnt_volume(&m);
    PCHK(vol != STFS_HANDLE_INVALID);
    mctx = stfs_mnt_ctx(&m);
    PCHK(mctx != NULL);
    stfs_meta_slots_attach(mctx, slots, PN_SLOTS);

    /* ── 造一棵待渗透子树：目录 + 两个文件，然后**整树标记删除** ────────── */
    d = pn_mkdir(vol, vol, "pz");
    PCHK(d != STFS_HANDLE_INVALID);
    PCHK(pn_mkfile(vol, d, "a") == 1);
    PCHK(pn_mkfile(vol, d, "b") == 1);
    memset(&td, 0, sizeof(td));
    td.struct_size = (uint32_t)sizeof(td);
    PCHK(stfs_meta_tree_delete(vol, vol, "pz", &td) == STFS_OK);
    PCHK(stfs_meta_tree_pending(vol, &pending) == STFS_OK);
    PCHK(pending == 1u);           /* 非平凡性前置：真有活要干，后面的 OK 才有意义 */

    /* ── ② 没接线：NOT_SUPPORTED 原样上浮，且一个节点都不动 ──────────────── */
    memset(&bridge, 0, sizeof(bridge));
    bridge.struct_size = (uint32_t)sizeof(bridge);
    memset(&sr, 0, sizeof(sr));
    sr.struct_size = (uint32_t)sizeof(sr);
    PCHK(stfs_ea_penetrate_step(vol, 256u, &bridge, &sr) == STFS_ERR_NOT_SUPPORTED);
    PCHK(stfs_meta_tree_pending(vol, &pending) == STFS_OK);
    PCHK(pending == 1u);           /* 被拒之后一个节点都没蒸发 */

    /* ── ③ 接上 50 的日志 ctx：从卷尾保留 2 簇做日志区 ─────────────────── */
    jbase = stfs_mnt_reserve_tail(&m, 2u);
    PCHK(jbase != 0u);
    memset(&jctx, 0, sizeof(jctx));
    jctx.struct_size = (uint32_t)sizeof(jctx);
    jctx.meta = NULL;
    stfs_fx_mk_safe_ctx(&m.fx, &jctx.storage.safe);
    jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    jctx.storage.geometry.cluster_size = PN_CLUSTER;
    jctx.storage.geometry.segment_count = 0u;
    jctx.storage.cache_memory = (uint8_t *)jcache;
    jctx.storage.cache_slots = 8u;
    jctx.storage.cache_bytes =
        (uint32_t)(8u * (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);   /* 事实大小 */
    jctx.storage.cluster_scratch = jst;
    jctx.storage.cluster_scratch_bytes = PN_CLUSTER;
    jctx.scratch = jscratch;
    jctx.scratch_bytes = PN_SCRATCH;
    memset(&jo, 0, sizeof(jo));
    jo.struct_size = (uint32_t)sizeof(jo);
    jo.cluster_size = PN_CLUSTER;
    jo.root_cluster = (stfs_cluster_t)jbase;
    PCHK(stfs_journal_open(&jctx, &jo) == STFS_OK);
    memset(&hi, 0, sizeof(hi));
    hi.struct_size = (uint32_t)sizeof(hi);
    hi.layer = STFS_JOURNAL_LAYER_TOP;
    hi.folder_id = 100u;
    hi.log_clusters = 2u;
    hi.entry_area_clusters = 1u;
    hi.data_cluster = 1u;
    hi.data_clusters = 1u;
    hi.generation = 1u;
    PCHK(stfs_journal_head_init(headbuf, PN_PAYLOAD, &hi) == STFS_OK);
    PCHK(stfs_journal_head_write(&jctx, (stfs_cluster_t)jbase, headbuf, PN_PAYLOAD) == STFS_OK);
    PCHK(stfs_journal_head_read(&jctx, (stfs_cluster_t)jbase, headbuf, PN_PAYLOAD, &head) ==
         STFS_OK);
    PCHK(head.entry_count == 0u);
    PCHK(stfs_meta_journal_bind(vol, (void *)&jctx, (uint32_t)sizeof(jctx)) == STFS_OK);

    /* ── ③ 接线后：一轮跑完，pending 1 → 0，批次号前进，盘上留一条痕 ─────── */
    bridge.journal = (void *)&jctx;
    bridge.log_cluster = jbase;
    bridge.head_scratch = headbuf;
    bridge.head_bytes = (uint32_t)sizeof(headbuf);
    memset(&sr, 0, sizeof(sr));
    sr.struct_size = (uint32_t)sizeof(sr);
    PCHK(stfs_ea_penetrate_step(vol, 256u, &bridge, &sr) == STFS_OK);
    PCHK(sr.pending_before == 1u);
    PCHK(sr.pending_after == 0u);
    PCHK(sr.batch_id == 1u);
    PCHK(sr.batch_recorded == 1u);
    PCHK(sr.resumed_from_disk == 0u);      /* 盘上一条留痕都没有 ⇒ 从 1 开始 */
    PCHK(stfs_meta_tree_pending(vol, &pending) == STFS_OK);
    PCHK(pending == 0u);
    PCHK(stfs_journal_head_read(&jctx, (stfs_cluster_t)jbase, headbuf, PN_PAYLOAD, &head) ==
         STFS_OK);
    PCHK(head.entry_count == 1u);          /* 留痕真的落在盘上（一条） */

    /* 第二轮：没有活 ⇒ 快速路径（连盘都不读），批次号不前进 */
    memset(&sr, 0, sizeof(sr));
    sr.struct_size = (uint32_t)sizeof(sr);
    PCHK(stfs_ea_penetrate_step(vol, 256u, &bridge, &sr) == STFS_OK);
    PCHK(sr.pending_before == 0u && sr.batch_id == 0u);
    PCHK(stfs_journal_head_read(&jctx, (stfs_cluster_t)jbase, headbuf, PN_PAYLOAD, &head) ==
         STFS_OK);
    PCHK(head.entry_count == 1u);          /* 没做渗透 ⇒ 不留痕 */

    /* ── ④ A6：同一座桥上，回读端能读出这条链 ──────────────────────────── */
    for (i = 0u; i < (uint32_t)sizeof(states); ++i) {
        states[i] = (uint8_t)STFS_EA_FP_STATE_FREE;
    }
    memset(&fctx, 0, sizeof(fctx));
    fctx.struct_size = (uint32_t)sizeof(fctx);
    /* A6：**用生产入口**把 50 的日志 ctx 装进桥（不是在用例里手写 ctx.journal） */
    PCHK(stfs_ea_footprint_attach(&fctx, (void *)&jctx, jbase) == STFS_OK);
    PCHK(fctx.journal == (void *)&jctx && fctx.log_cluster == jbase);
    PCHK(stfs_ea_footprint_attach(&fctx, (void *)&jctx, 0u) == STFS_ERR_INVALID_ARG);  /* 簇 0 哨兵 */
    /* 装上之后**落地面**也能写：走 70 的 sink 契约落一条**真脚印**，
     * 让回读端能报出"真实待扫簇"（不是只有那条渗透留痕）。 */
    {
        stfs_defrag_footprint_wiring_t fw;
        stfs_defrag_footprint_t        fp;

        PCHK(stfs_ea_footprint_wiring_init(&fw, (uint32_t)sizeof(fw), &fctx) == STFS_OK);
        memset(&fp, 0, sizeof(fp));
        fp.seq = 7u;
        fp.old_lba = 100u;
        fp.new_lba = STFS_CLUSTER_NONE;
        fp.file_id = 55u;
        fp.kind = (uint32_t)STFS_FP_KIND_RELEASE;
        fp.clusters = 3u;
        PCHK(fw.sink(fw.sink_cookie, &fp) == STFS_BLK_OK);
    }
    states[100] = (uint8_t)STFS_EA_FP_STATE_USED;
    states[101] = (uint8_t)STFS_EA_FP_STATE_USED;
    states[102] = (uint8_t)STFS_EA_FP_STATE_USED;
    cnt = 0u;
    PCHK(stfs_ea_footprint_pending_scan(&fctx, headbuf, PN_PAYLOAD, states,
                                        (uint64_t)sizeof(states), &probe, list, 4u, &cnt) == STFS_OK);
    PCHK(cnt == 2u);                        /* 渗透留痕（1 条）+ 脚印链（5 条）*/
    /* 第 0 条是渗透留痕：tag 词汇不是脚印 ⇒ complete = 0（读到了但读不懂，两个事实分开报） */
    PCHK(list[0].complete == 0u);
    PCHK(list[0].slot == 0u);
    /* 第 1 条是真脚印 ⇒ **装上之后回读端报出真实待扫簇**（A6 的 ① ） */
    PCHK(list[1].complete == 1u);
    PCHK(list[1].slot == 1u);
    PCHK(list[1].seq == 7u && list[1].old_lba == 100u && list[1].clusters == 3u);
    PCHK(list[1].judged == 1u && list[1].clusters_pending == 3u && list[1].landed == 0u);

    /* 负对照：用**生产入口**摘掉（journal = NULL）⇒ 如实 NOT_SUPPORTED（**不是**"扫到 0 条"） */
    PCHK(stfs_ea_footprint_attach(&fctx, NULL, 0u) == STFS_OK);
    PCHK(fctx.journal == NULL);
    cnt = 12345u;
    PCHK(stfs_ea_footprint_pending_scan(&fctx, headbuf, PN_PAYLOAD, states,
                                        (uint64_t)sizeof(states), &probe, list, 4u, &cnt) ==
         STFS_ERR_NOT_SUPPORTED);
    PCHK(cnt == 0u);                        /* 失败时不吃掉调用方的计数 */

    /* 收尾 */
    (void)stfs_meta_journal_bind(vol, NULL, 0u);
    stfs_journal_close(&jctx);
    stfs_mnt_unmount(&m);
    stfs_mnt_release(&m);
    free(ctx_mem);

    *out_checks = g_pn_checks;
    *out_fails = g_pn_fails;
    return (g_pn_fails == 0) ? 0 : 1;
}