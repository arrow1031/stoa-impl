/*
 * test_fp_owner.c — 包 05 · 恢复侧**归属校验**（2026-12-14）
 * ============================================================================
 * 要回答的问题是危害报告（docs/FOOTPRINT-REALLOC-HAZARD-2026-12-14.md §4.4）里
 * 那条失效序列：
 *
 *   T0 删 A（簇 100..109，file_id = 0x1234）→ 脚印登记 → 没冷透进 DELAYED
 *   T1 冷却到期 → 簇转 FREE（**设计允许**）
 *   T2 分配器把 100..109 发给 B（不查脚印）
 *   T3 掉电
 *   T4 重挂：状态表说 100..109 全 USED ⇒ 旧判据判「A 的归还还没落地」
 *   T5 恢复驱动照单重放 ⇒ **B 的数据被放走**
 *
 * 本文件**不模拟**它，而是在**真挂载卷**上把判据真正需要的那一步做实：
 *   ① 归属从**既有权威数据**推出来（40 的 alloc-walk owner = 主体行 subject.a），
 *      不是测试自己编一个数；
 *   ② 同一张状态表（全 USED）、只换「现在归谁」，判定必须从「要重放」翻成「绝不重放」；
 *   ③ 恢复清单里**每个簇**都必须确认归这条脚印的身份 —— 这就是「B 的数据没被动」
 *      的可执行形式（不是"看起来没动"，而是"清单里根本没有别人的簇"）。
 *
 * 为什么不能在这里跑完整的「删 A → 分配器发给 B」：今天 40 的删除面**没有**接脚印
 * 通道（release_cooled 的接线是下一批的事，且驱动默认 ReleaseCooled=0），
 * 所以「删 A 时自动登记脚印」这一步还不存在。测试改为**直接走 70 的 sink 契约**
 * 登记与接线后**逐字段相同**的脚印 —— 除了谁登记，其余全是真的：
 * 真卷、真主体、真对象簇、真 owner、真日志链、真恢复清单。
 *
 * 不带 main：由 test_assembly.c 调用（框架硬约定）。
 */
#include "stfs_api_assembly.h"
#include "footprint_internal.h"
#include "meta.h"
#include "journal.h"
#include "stfs_block_alloc.h"
#include "stfs_mountable.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fo_checks;
static int g_fo_fails;

#define OCHK(cond) do { \
    g_fo_checks++; \
    if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); g_fo_fails++; } \
} while (0)

#define FO_CLUSTER 4096u
#define FO_PAYLOAD (FO_CLUSTER - 8u)
#define FO_SCRATCH STFS_JOURNAL_SCRATCH_BYTES(FO_PAYLOAD)
#define FO_SLOTS 16u
#define FO_STATES 1024u          /* 判据只用卷首这一小段簇（对象/表根都在这里） */
#define FO_WALK_CAP 256u

typedef struct fo_env {
    stfs_mnt_t                    m;
    void                         *ctx_mem;
    stfs_meta_handle_slot_t       slots[FO_SLOTS];
    stfs_journal_context_t        jctx;
    uint8_t                       jscratch[FO_SCRATCH];
    uint8_t                       jst[FO_CLUSTER];
    uint64_t                      jcache[8u * 1024u / 8u];
    uint8_t                       headbuf[FO_PAYLOAD];
    uint64_t                      jbase;
} fo_env_t;

/* alloc-walk 采下来的归属样本（**唯一权威**：账本/主体表）。 */
typedef struct fo_walk_row {
    uint64_t first;
    uint64_t count;
    uint64_t owner;    /* = 主体行 subject.a；0 = 没有主体（保留区/表根/pack 容器/根目录） */
    uint32_t kind;     /* 40 的对象角色（STFS_META_USED_*） */
} fo_walk_row_t;

typedef struct fo_walk_buf {
    fo_walk_row_t rows[FO_WALK_CAP];
    uint32_t      n;
    uint32_t      overflow;   /* 采满了：样本不全，判据必须红（不是"大概够"） */
} fo_walk_buf_t;

static stfs_status_t fo_walk_cb(void *cookie, stfs_cluster_t first, uint32_t count,
                                const stfs_meta_used_extent_owner_t *owner)
{
    fo_walk_buf_t *b = (fo_walk_buf_t *)cookie;

    if ((b == NULL) || (owner == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (b->n >= (uint32_t)FO_WALK_CAP) {
        b->overflow = 1u;
        return STFS_OK;                /* 只读遍历：不中断，但把不全记下来 */
    }
    b->rows[b->n].first = (uint64_t)first;
    b->rows[b->n].count = (uint64_t)count;
    b->rows[b->n].owner = (uint64_t)owner->subject.a;
    b->rows[b->n].kind  = owner->kind;
    b->n += 1u;
    return STFS_OK;
}

static int fo_walk(fo_env_t *e, fo_walk_buf_t *b)
{
    stfs_meta_used_extent_stats_t st;
    uint64_t next = 0u;

    memset(b, 0, sizeof(*b));
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    if (stfs_meta_alloc_walk_ex(stfs_mnt_volume(&e->m), 0u, fo_walk_cb, b, 0u, &st, &next) !=
        STFS_OK) {
        return 0;
    }
    return (st.incomplete == 0u) ? 1 : 0;   /* 枚举不完整 ⇒ 样本不可当判据 */
}

/* 状态表 = **恢复驱动挂载时会拿到的那个**：账本说占着的一律 USED（保守）。
 * 为什么不用夹具的顺序分配器近似：那样"状态"与"归属"会来自同一份假设，两个输入
 * 就没法分别钉住了。这里状态表只由 walk 的**覆盖范围**决定，归属由 walk 的 **owner**
 * 决定 —— 两个判据各自独立。 */
static void fo_states_from_walk(const fo_walk_buf_t *b, uint8_t *states)
{
    uint32_t r;

    memset(states, 0, (size_t)FO_STATES);
    for (r = 0u; r < b->n; ++r) {
        uint64_t i;

        for (i = 0u; i < b->rows[r].count; ++i) {
            uint64_t c = b->rows[r].first + i;

            if (c < (uint64_t)FO_STATES) {
                states[c] = (uint8_t)STFS_EA_FP_STATE_USED;
            }
        }
    }
}

static stfs_handle_t fo_mkdir(stfs_handle_t vol, const char *name, uint64_t *out_id)
{
    stfs_handle_t     h = STFS_HANDLE_INVALID;
    stfs_file_attrs_t at;

    memset(&at, 0, sizeof(at));
    if (stfs_meta_dir_create(vol, vol, name, 0u, 0u, &h, &at) != STFS_OK) {
        return STFS_HANDLE_INVALID;
    }
    if (out_id != NULL) {
        *out_id = (uint64_t)at.folder_id;   /* 目录：folder_id = 自身 subject.a */
    }
    return h;
}

static void fo_mkfp(stfs_defrag_footprint_t *fp, uint64_t seq, uint64_t old_lba,
                    uint64_t file_id, uint32_t clusters)
{
    memset(fp, 0, sizeof(*fp));
    fp->seq = seq;
    fp->old_lba = old_lba;
    fp->new_lba = STFS_CLUSTER_NONE;      /* 回收面：没有新块 */
    fp->file_id = file_id;
    fp->kind = (uint32_t)STFS_FP_KIND_RELEASE;
    fp->clusters = clusters;
}

/* 搬动面的脚印（kind = MOVE_DATA）：old 段 + **新块**（70 的编码器要求搬动面必须有新块）。 */
static void fo_mkmove(stfs_defrag_footprint_t *fp, uint64_t seq, uint64_t old_lba,
                      uint64_t new_lba, uint64_t file_id, uint32_t clusters)
{
    memset(fp, 0, sizeof(*fp));
    fp->seq = seq;
    fp->old_lba = old_lba;
    fp->new_lba = new_lba;
    fp->file_id = file_id;
    fp->kind = (uint32_t)STFS_FP_KIND_MOVE_DATA;
    fp->clusters = clusters;
}

/* 假探针：**永远**回答同一个身份。用来证明判定真的逐簇问了探针
 * （只判第一条、或干脆不看探针，都会在下面的对调用例里红）。 */
static stfs_status_t fo_fixed_query(void *cookie, stfs_cluster_t cluster, uint64_t *out_file_id)
{
    (void)cluster;
    if (out_file_id == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_file_id = *(const uint64_t *)cookie;
    return STFS_OK;
}

/* 假探针：永远"不知道"（等价于真探针查不到任何归属）。 */
static stfs_status_t fo_unknown_query(void *cookie, stfs_cluster_t cluster, uint64_t *out_file_id)
{
    (void)cookie;
    (void)cluster;
    if (out_file_id == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_file_id = 0u;
    return STFS_OK;
}

int stfs_run_fp_owner_tests(int *out_checks, int *out_fails)
{
    fo_env_t                         e;
    fo_walk_buf_t                    walk;
    stfs_ea_footprint_ctx_t          fctx;
    stfs_defrag_footprint_wiring_t   fw;
    stfs_ea_fp_owner_walk_t          owner_probe;
    stfs_ea_fp_owner_probe_t         fixed;
    stfs_ea_fp_owner_probe_t         unknown;
    stfs_ea_footprint_pending_t      rec;
    stfs_ea_footprint_gap_t          gaps[8];
    stfs_ea_footprint_gap_stats_t    st;
    stfs_journal_open_options_t      jo;
    stfs_journal_head_init_options_t hi;
    stfs_defrag_footprint_t          fa;
    stfs_defrag_footprint_t          fb;
    stfs_defrag_footprint_t          fc;
    stfs_defrag_footprint_t          fd;
    stfs_defrag_footprint_t          fe;
    stfs_defrag_footprint_t          fm1;          /* 搬动面：已落地 / 没落地 / stale / 已重分配 */
    stfs_defrag_footprint_t          fm2;
    stfs_defrag_footprint_t          fm3;
    stfs_defrag_footprint_t          fm4;
    uint8_t                          states[FO_STATES];
    stfs_handle_t                    vol;
    stfs_handle_t                    d1;
    stfs_handle_t                    d2;
    uint64_t                         d1_id = 0u;
    uint64_t                         d2_id = 0u;
    uint64_t                         c1 = 0u;      /* d1 的对象簇（真归属 = d1_id） */
    uint64_t                         c_tbl = 0u;   /* 表根：真"USED 但没有任何主体" */
    uint64_t                         c2 = 0u;      /* d2 的对象簇（真归属 = d2_id） */
    uint64_t                         fixed_id = 0u;
    uint32_t                         cnt = 0u;
    uint32_t                         i;

    g_fo_checks = 0;
    g_fo_fails = 0;
    memset(&e, 0, sizeof(e));
    memset(&rec, 0, sizeof(rec));

    e.ctx_mem = calloc(1u, sizeof(stfs_meta_context_t));
    if (e.ctx_mem == NULL) {
        OCHK(0);
        *out_checks = g_fo_checks;
        *out_fails = g_fo_fails;
        return 1;
    }

    /* ---- 1) 真挂载卷 + 尾部留一块日志区（恢复侧要读的就是它）---------- */
    OCHK(stfs_mnt_init(&e.m, 262144u, FO_CLUSTER, e.ctx_mem,
                       (uint32_t)sizeof(stfs_meta_context_t)) == STFS_OK);
    OCHK(stfs_mnt_format(&e.m, "fpo", 40u, 41u) == STFS_OK);
    OCHK(stfs_mnt_mount(&e.m, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
    vol = stfs_mnt_volume(&e.m);
    OCHK(vol != STFS_HANDLE_INVALID);
    stfs_meta_slots_attach(stfs_mnt_ctx(&e.m), e.slots, FO_SLOTS);

    e.jbase = stfs_mnt_reserve_tail(&e.m, 4u);
    OCHK(e.jbase != 0u);
    /* 夹具的顺序分配器从簇 0 起，而格式的**保留区**是 [0, 42)（总账/表/引导表都在里面）
     * ⇒ 目录对象会落在保留区**里面**，同一个簇就同时被"无主 extent"和"有主 extent"
     * 覆盖（真实现不会：70 的分配器按 alloc_walk 播种，保留区永远发不出去）。
     * 本用例要判的是"归属"，所以把分配器推到保留区之后，让对象簇只有一个主人。
     * 这不是掩盖问题：真实卷上这种重叠本身就不允许，这里只是别把夹具的近似当判据。 */
    e.m.alloc_next = 64u;

    memset(&e.jctx, 0, sizeof(e.jctx));
    e.jctx.struct_size = (uint32_t)sizeof(e.jctx);
    e.jctx.meta = NULL;
    stfs_fx_mk_safe_ctx(&e.m.fx, &e.jctx.storage.safe);
    e.jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    e.jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    e.jctx.storage.geometry.cluster_size = FO_CLUSTER;
    e.jctx.storage.geometry.segment_count = 0u;
    e.jctx.storage.cache_memory = (uint8_t *)e.jcache;
    e.jctx.storage.cache_slots = 8u;
    e.jctx.storage.cache_bytes =
        (uint32_t)(8u * (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    e.jctx.storage.cluster_scratch = e.jst;
    e.jctx.storage.cluster_scratch_bytes = FO_CLUSTER;
    e.jctx.scratch = e.jscratch;
    e.jctx.scratch_bytes = FO_SCRATCH;
    memset(&jo, 0, sizeof(jo));
    jo.struct_size = (uint32_t)sizeof(jo);
    jo.cluster_size = FO_CLUSTER;
    jo.root_cluster = (stfs_cluster_t)e.jbase;
    OCHK(stfs_journal_open(&e.jctx, &jo) == STFS_OK);
    memset(&hi, 0, sizeof(hi));
    hi.struct_size = (uint32_t)sizeof(hi);
    hi.layer = STFS_JOURNAL_LAYER_TOP;
    hi.folder_id = 100u;
    hi.log_clusters = 4u;
    hi.entry_area_clusters = 3u;   /* 5 条链 × 5 链接 > 1 簇的条目区 ⇒ 必须够宽 */
    hi.data_cluster = 3u;
    hi.data_clusters = 1u;
    hi.generation = 1u;
    OCHK(stfs_journal_head_init(e.headbuf, FO_PAYLOAD, &hi) == STFS_OK);
    OCHK(stfs_journal_head_write(&e.jctx, (stfs_cluster_t)e.jbase, e.headbuf, FO_PAYLOAD) ==
         STFS_OK);
    OCHK(stfs_meta_journal_bind(vol, (void *)&e.jctx, (uint32_t)sizeof(e.jctx)) == STFS_OK);

    memset(&fctx, 0, sizeof(fctx));
    fctx.struct_size = (uint32_t)sizeof(fctx);
    OCHK(stfs_ea_footprint_attach(&fctx, (void *)&e.jctx, e.jbase) == STFS_OK);
    OCHK(stfs_ea_footprint_wiring_init(&fw, (uint32_t)sizeof(fw), &fctx) == STFS_OK);

    /* ---- 2) 「某段没有脚印」= **合法状态**，不是错误 --------------------
     * 人类 2026-12-14：脚印要保证完整性，但时间可以在紧急时牺牲（只留新脚印、
     * 只留一步、冷数据不留）⇒ 脚印会**整条消失**。恢复侧面对一个空日志区必须回
     * OK + 0 条：不报错、不重建（重建 = 编一份不存在的凭据）。 */
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    cnt = 4321u;
    OCHK(stfs_ea_footprint_gaps(&fctx, e.headbuf, FO_PAYLOAD, states, 0u, NULL,
                                gaps, 8u, &cnt, &st) == STFS_OK);
    OCHK(cnt == 0u);
    OCHK(st.records == 0u && st.emitted == 0u);

    /* ---- 3) 造两个真目录（真主体、真对象簇）⇒ 归属从 alloc-walk 取 ----- */
    d1 = fo_mkdir(vol, "o1", &d1_id);
    OCHK(d1 != STFS_HANDLE_INVALID && d1_id != 0u);
    d2 = fo_mkdir(vol, "o2", &d2_id);
    OCHK(d2 != STFS_HANDLE_INVALID && d2_id != 0u && d2_id != d1_id);
    OCHK(fo_walk(&e, &walk) != 0);
    OCHK(walk.overflow == 0u);
    OCHK(walk.n >= 2u);

    for (i = 0u; i < walk.n; ++i) {
        if ((walk.rows[i].owner == d1_id) && (c1 == 0u)) {
            c1 = walk.rows[i].first;
        }
        if ((walk.rows[i].owner == d2_id) && (c2 == 0u)) {
            c2 = walk.rows[i].first;
        }
        if ((c_tbl == 0u) && (walk.rows[i].owner == 0u) &&
            (walk.rows[i].kind == (uint32_t)STFS_META_USED_TABLE_ROOT)) {
            c_tbl = walk.rows[i].first;   /* 表根：**真**"USED 但没有任何主体" */
        }
    }
    OCHK(c1 != 0u && c1 < (uint64_t)FO_STATES);
    OCHK(c_tbl != 0u && c_tbl < (uint64_t)FO_STATES);
    OCHK(c2 != 0u && c2 < (uint64_t)FO_STATES && c2 != c1 && c2 != c_tbl);
    OCHK(c_tbl != c1);

    fo_states_from_walk(&walk, states);   /* 状态表：账本说占着的一律 USED */

    /* ---- 4) 归属探针（参考实现：从 40 的 alloc-walk 现查，零新增持久结构） */
    OCHK(stfs_ea_fp_owner_probe_init(&owner_probe, vol) == STFS_OK);
    OCHK(owner_probe.probe.struct_size == (uint32_t)sizeof(owner_probe.probe));
    OCHK(owner_probe.probe.query != NULL);
    OCHK(owner_probe.probe.cookie == (void *)&owner_probe);
    OCHK(stfs_ea_fp_owner_probe_init(NULL, vol) == STFS_ERR_INVALID_ARG);
    OCHK(stfs_ea_fp_owner_probe_init(&owner_probe, STFS_HANDLE_INVALID) ==
         STFS_ERR_INVALID_HANDLE);
    OCHK(stfs_ea_fp_owner_probe_init(&owner_probe, vol) == STFS_OK);
    {
        uint64_t got = 12345u;

        OCHK(owner_probe.probe.query(owner_probe.probe.cookie, (stfs_cluster_t)c1, &got) ==
             STFS_OK);
        OCHK(got == d1_id);            /* d1 的对象簇确实归 d1（真数据，不是编的） */
        got = 12345u;
        OCHK(owner_probe.probe.query(owner_probe.probe.cookie, (stfs_cluster_t)c_tbl,
                                     &got) == STFS_OK);
        OCHK(got == 0u);               /* 表根没人认领 ⇒ 0 = 未知（绝不猜成"还是我的"） */
        got = 12345u;
        OCHK(owner_probe.probe.query(owner_probe.probe.cookie,
                                     (stfs_cluster_t)(FO_STATES - 1u), &got) == STFS_OK);
        OCHK(got == 0u);               /* 压根没被认领的簇 ⇒ 0 */
    }

    /* ---- 5) 五条脚印：归我 / 归别人 / 不知道 / 跨边界 / 全 stale ------- */
    fo_mkfp(&fa, 1u, c1, d1_id, 1u);           /* 簇归 d1、身份也是 d1 ⇒ 要重放 */
    fo_mkfp(&fb, 2u, c1, d2_id, 1u);           /* 簇归 d1、脚印说 d2 ⇒ **stale** */
    fo_mkfp(&fc, 3u, c_tbl, d1_id, 1u);        /* 归属未知 ⇒ **保守** */
    fo_mkfp(&fd, 4u, c1, d1_id, 3u);           /* 66/67 归我、68 已离开占用 ⇒ 只发 [c1,2] */
    fo_mkfp(&fe, 5u, c1, d2_id, 2u);           /* 两簇都归 d1、脚印说 d2 ⇒ 全 stale */
    OCHK(fw.sink(fw.sink_cookie, &fa) == STFS_BLK_OK);
    OCHK(fw.sink(fw.sink_cookie, &fb) == STFS_BLK_OK);
    OCHK(fw.sink(fw.sink_cookie, &fc) == STFS_BLK_OK);
    OCHK(fw.sink(fw.sink_cookie, &fd) == STFS_BLK_OK);
    OCHK(fw.sink(fw.sink_cookie, &fe) == STFS_BLK_OK);

    /* ---- 6) 逐条判词（同一张状态表，只有归属/身份不同）---------------- */
    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 0u, states,
                                      (uint64_t)FO_STATES, &owner_probe.probe, &rec) == STFS_OK);
    OCHK(rec.complete == 1u && rec.seq == 1u && rec.file_id == d1_id);
    OCHK(rec.clusters_pending == 1u && rec.clusters_stale == 0u);
    OCHK(rec.ownership == (uint8_t)STFS_EA_FP_OWNERSHIP_OURS);
    OCHK(rec.landed == 0u);

    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 5u, states,
                                      (uint64_t)FO_STATES, &owner_probe.probe, &rec) == STFS_OK);
    OCHK(rec.seq == 2u && rec.file_id == d2_id);
    OCHK(rec.clusters_pending == 0u);          /* 一个簇都不许重放 */
    OCHK(rec.clusters_stale == 1u && rec.stale == 1u);
    OCHK(rec.ownership == (uint8_t)STFS_EA_FP_OWNERSHIP_FOREIGN);

    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 10u, states,
                                      (uint64_t)FO_STATES, &owner_probe.probe, &rec) == STFS_OK);
    OCHK(rec.seq == 3u);
    OCHK(rec.clusters_pending == 0u && rec.clusters_unverified == 1u);
    OCHK(rec.ownership == (uint8_t)STFS_EA_FP_OWNERSHIP_UNVERIFIED);

    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 15u, states,
                                      (uint64_t)FO_STATES, &owner_probe.probe, &rec) == STFS_OK);
    OCHK(rec.seq == 4u && rec.clusters == 3u);
    OCHK(rec.clusters_pending == 2u);          /* 66/67 归我 */
    OCHK(rec.clusters_stale == 0u && rec.clusters_unverified == 0u);
    OCHK(rec.ownership == (uint8_t)STFS_EA_FP_OWNERSHIP_OURS);
    OCHK(rec.landed == 0u);                    /* 第三簇已离开占用，但前两簇还没还 */

    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 20u, states,
                                      (uint64_t)FO_STATES, &owner_probe.probe, &rec) == STFS_OK);
    OCHK(rec.seq == 5u && rec.clusters == 2u);
    OCHK(rec.clusters_pending == 0u && rec.clusters_stale == 2u && rec.stale == 1u);

    /* ---- 7) 恢复清单：**只发可安全重放的段**（这条就是"B 的数据没被动"）--- */
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    cnt = 0u;
    OCHK(stfs_ea_footprint_gaps(&fctx, e.headbuf, FO_PAYLOAD, states, (uint64_t)FO_STATES,
                                &owner_probe.probe, gaps, 8u, &cnt, &st) == STFS_OK);
    OCHK(st.records == 5u);
    OCHK(st.emitted == cnt);
    OCHK(cnt == 2u);                    /* fa [c1,1] + fd [c1,2] */
    OCHK(st.stale_records == 2u);       /* fb + fe */
    OCHK(st.unverified_records == 1u);  /* fc */
    OCHK(st.stale_clusters == 3u);      /* 1 + 2 */
    OCHK(st.unverified_clusters == 1u);
    OCHK(st.landed_records == 0u);
    /* 危害的硬判据：清单里**每一个簇**都必须确认归这条脚印的身份。
     * 换句话说：别人的簇一个都不许出现（"B 的数据没被动"的可执行形式）。 */
    for (i = 0u; i < cnt; ++i) {
        uint64_t k;

        OCHK(gaps[i].judged == 1u);
        OCHK(gaps[i].pending == gaps[i].clusters);
        OCHK(gaps[i].kind == (uint32_t)STFS_FP_KIND_RELEASE);
        OCHK(gaps[i].new_cluster == STFS_CLUSTER_NONE);
        for (k = 0u; k < (uint64_t)gaps[i].clusters; ++k) {
            uint64_t got = 0u;

            OCHK(owner_probe.probe.query(owner_probe.probe.cookie,
                                         (stfs_cluster_t)(gaps[i].first_cluster + k),
                                         &got) == STFS_OK);
            OCHK(got != 0u);            /* 清单里不许出现"归属未知"的簇 */
        }
    }
    OCHK(gaps[0].record == 0u && gaps[0].first_cluster == c1 && gaps[0].clusters == 1u &&
         gaps[0].seq == 1u);
    OCHK(gaps[1].record == 3u && gaps[1].first_cluster == c1 && gaps[1].clusters == 2u &&
         gaps[1].seq == 4u);            /* 第三簇已离开占用 ⇒ 段在边界处断开 */
    /* 三条"不该出现"的记录确实一条都没出现（按 seq 查，而不是靠条数推） */
    for (i = 0u; i < cnt; ++i) {
        OCHK(gaps[i].seq != 2u && gaps[i].seq != 3u && gaps[i].seq != 5u);
    }

    /* ---- 7b) **搬动面**：判据是**新块**（见 footprint_internal.h 文件上方）--------
     * 为什么必须单独判：defrag_impl() 第 ② 步先要求「实测偏移已经指向 new_lba」，
     * 第 ⑤ 步才释放旧块 ⇒ 走到释放那一刻，旧块在归属面上**没有任何主体**。
     * 若照回收面的判据（判旧块归属），已落地的搬动永远判 unverified ⇒ 旧块永远泄漏。
     * 四条记录只换归属，三种判词必须各归各位（外加一条「已回收且已重新分配」的安全线）。 */
    fo_mkmove(&fm1, 201u, c_tbl, c1, d1_id, 1u);  /* ① new 归我、old 无主 ⇒ 已落地 ⇒ 可回收 */
    fo_mkmove(&fm2, 202u, c1, c_tbl, d1_id, 1u);  /* ② new 无主、old 归我 ⇒ 没落地 ⇒ 什么都不做 */
    fo_mkmove(&fm3, 203u, c2, c_tbl, d1_id, 1u);  /* ③ 两个都不归我（old 归 d2）⇒ stale */
    fo_mkmove(&fm4, 204u, c2, c1, d1_id, 1u);     /* ④ 已落地，但旧簇已归别人 ⇒ 绝不发 */
    OCHK(fw.sink(fw.sink_cookie, &fm1) == STFS_BLK_OK);
    OCHK(fw.sink(fw.sink_cookie, &fm2) == STFS_BLK_OK);
    OCHK(fw.sink(fw.sink_cookie, &fm3) == STFS_BLK_OK);
    OCHK(fw.sink(fw.sink_cookie, &fm4) == STFS_BLK_OK);

    /* ① 已落地：new_lba 归我 ⇒ 旧块可回收（pending = 可回收的旧簇数）。 */
    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 25u, states,
                                      (uint64_t)FO_STATES, &owner_probe.probe, &rec) == STFS_OK);
    OCHK(rec.complete == 1u && rec.kind == (uint32_t)STFS_FP_KIND_MOVE_DATA);
    OCHK(rec.old_lba == c_tbl && rec.new_lba == c1 && rec.file_id == d1_id);
    OCHK(rec.judged == 1u && rec.ownership == (uint8_t)STFS_EA_FP_OWNERSHIP_OURS);
    OCHK(rec.clusters_pending == 1u && rec.clusters_stale == 0u && rec.landed == 0u);

    /* ② 没落地：old_lba 仍归我 ⇒ 什么都不做（有独立取值，不混进 unverified）。 */
    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 30u, states,
                                      (uint64_t)FO_STATES, &owner_probe.probe, &rec) == STFS_OK);
    OCHK(rec.judged == 1u && rec.ownership == (uint8_t)STFS_EA_FP_OWNERSHIP_NOT_LANDED);
    OCHK(rec.clusters_pending == 0u && rec.clusters_stale == 0u && rec.landed == 0u);
    OCHK(rec.stale == 0u);

    /* ③ 两个都不归我 ⇒ stale（旧块归 d2，新块无主）。 */
    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 35u, states,
                                      (uint64_t)FO_STATES, &owner_probe.probe, &rec) == STFS_OK);
    OCHK(rec.judged == 1u && rec.ownership == (uint8_t)STFS_EA_FP_OWNERSHIP_FOREIGN);
    OCHK(rec.stale == 1u && rec.clusters_pending == 0u);

    /* ④ 已落地、但旧簇已归**别人** ⇒ 一个簇都不发（已回收 + 已重新分配 ≠ 可再回收）。 */
    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 40u, states,
                                      (uint64_t)FO_STATES, &owner_probe.probe, &rec) == STFS_OK);
    OCHK(rec.judged == 1u && rec.ownership == (uint8_t)STFS_EA_FP_OWNERSHIP_FOREIGN);
    OCHK(rec.clusters_pending == 0u && rec.clusters_stale == 1u && rec.stale == 1u);

    /* 清单：搬动面只有 ① 进表，且段是**旧块**、new_cluster 是目标新块。 */
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    cnt = 0u;
    OCHK(stfs_ea_footprint_gaps(&fctx, e.headbuf, FO_PAYLOAD, states, (uint64_t)FO_STATES,
                                &owner_probe.probe, gaps, 8u, &cnt, &st) == STFS_OK);
    OCHK(st.records == 9u);
    OCHK(cnt == 3u);                    /* fa + fd + fm1（搬动已落地、旧块可回收） */
    OCHK(st.stale_records == 4u);       /* fb + fe + fm3 + fm4 */
    OCHK(st.stale_clusters == 4u);      /* 1 + 2 + 0（fm3 是记录级 stale）+ 1（fm4 旧簇归别人） */
    OCHK(st.unverified_records == 1u);  /* fc */
    OCHK(st.unverified_clusters == 1u);
    OCHK(st.not_landed_records == 1u);  /* fm2：旧块仍归我 ⇒ 什么都不做 */
    OCHK(st.landed_records == 0u);
    {
        uint32_t hit = 0u;

        for (i = 0u; i < cnt; ++i) {
            OCHK(gaps[i].seq != 202u && gaps[i].seq != 203u && gaps[i].seq != 204u);
            if (gaps[i].seq == 201u) {
                hit += 1u;
                OCHK(gaps[i].kind == (uint32_t)STFS_FP_KIND_MOVE_DATA);
                OCHK(gaps[i].first_cluster == c_tbl && gaps[i].clusters == 1u &&
                     gaps[i].pending == 1u);
                OCHK(gaps[i].new_cluster == c1);   /* 消费侧据此知道：旧块可回收、新块是它 */
            }
        }
        OCHK(hit == 1u);                /* 已落地的搬动**必须**出现在清单里（旧块不泄漏） */
    }
    /* ---- 8) 负对照（有牙）：不给探针 / 永远「不知道」 ⇒ 清单必须为空 ----
     * 这两条钉住「保守默认」：宁可少恢复一段，也不照着不确定的信息放走别人的数据。 */
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    cnt = 0u;
    OCHK(stfs_ea_footprint_gaps(&fctx, e.headbuf, FO_PAYLOAD, states, (uint64_t)FO_STATES,
                                NULL, gaps, 8u, &cnt, &st) == STFS_OK);
    OCHK(cnt == 0u && st.emitted == 0u);
    OCHK(st.unverified_records == 9u);  /* 九条记录全部判不了（含 4 条搬动面：新块也问不出来） */

    memset(&unknown, 0, sizeof(unknown));
    unknown.struct_size = (uint32_t)sizeof(unknown);
    unknown.query = fo_unknown_query;
    unknown.cookie = NULL;
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    cnt = 0u;
    OCHK(stfs_ea_footprint_gaps(&fctx, e.headbuf, FO_PAYLOAD, states, (uint64_t)FO_STATES,
                                &unknown, gaps, 8u, &cnt, &st) == STFS_OK);
    OCHK(cnt == 0u && st.unverified_records == 9u);

    /* 负对照②：假探针**永远回答 d1_id** ⇒ fc 变"可重放"、fb 仍 stale。
     * 这条证明判定真的逐簇问了探针（只判第一条、或干脆不看探针，都会红）。 */
    fixed_id = d1_id;
    memset(&fixed, 0, sizeof(fixed));
    fixed.struct_size = (uint32_t)sizeof(fixed);
    fixed.query = fo_fixed_query;
    fixed.cookie = (void *)&fixed_id;
    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 10u, states,
                                      (uint64_t)FO_STATES, &fixed, &rec) == STFS_OK);
    OCHK(rec.clusters_pending == 1u && rec.clusters_unverified == 0u);
    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 5u, states,
                                      (uint64_t)FO_STATES, &fixed, &rec) == STFS_OK);
    OCHK(rec.clusters_pending == 0u && rec.clusters_stale == 1u);   /* 脚印身份是 d2 */
    /* 换一个假答案（永远 d2_id）⇒ 两条判词**对调**：判定真的跟着归属走 */
    fixed_id = d2_id;
    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 5u, states,
                                      (uint64_t)FO_STATES, &fixed, &rec) == STFS_OK);
    OCHK(rec.clusters_pending == 1u && rec.clusters_stale == 0u);
    rec.struct_size = (uint32_t)sizeof(rec);
    OCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, FO_PAYLOAD, 0u, states,
                                      (uint64_t)FO_STATES, &fixed, &rec) == STFS_OK);
    OCHK(rec.clusters_pending == 0u && rec.clusters_stale == 1u);

    /* ---- 9) 扫面参数/接线：错误码不被清单吞掉 -------------------------- */
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st) - 1u;
    cnt = 0u;
    OCHK(stfs_ea_footprint_gaps(&fctx, e.headbuf, FO_PAYLOAD, states, (uint64_t)FO_STATES,
                                &owner_probe.probe, gaps, 8u, &cnt, &st) ==
         STFS_ERR_STRUCT_SIZE_INVALID);
    {
        stfs_ea_footprint_ctx_t off;

        memset(&off, 0, sizeof(off));
        off.struct_size = (uint32_t)sizeof(off);
        off.log_cluster = e.jbase;
        memset(&st, 0, sizeof(st));
        st.struct_size = (uint32_t)sizeof(st);
        cnt = 4321u;
        OCHK(stfs_ea_footprint_gaps(&off, e.headbuf, FO_PAYLOAD, states, (uint64_t)FO_STATES,
                                    &owner_probe.probe, gaps, 8u, &cnt, &st) ==
             STFS_ERR_NOT_SUPPORTED);   /* 未接线 != "没有待重放的段" */
        OCHK(cnt == 0u);
    }

    /* ---- 收尾 --------------------------------------------------------- */
    (void)stfs_meta_journal_bind(vol, NULL, 0u);
    stfs_journal_close(&e.jctx);
    stfs_mnt_unmount(&e.m);
    stfs_mnt_release(&e.m);
    free(e.ctx_mem);

    *out_checks = g_fo_checks;
    *out_fails = g_fo_fails;
    return (g_fo_fails == 0) ? 0 : 1;
}
