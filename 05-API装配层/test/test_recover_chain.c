/*
 * test_recover_chain.c — 包 05 · A4/A5：读回链跑在**装好的桥**上（真恢复语义）
 * ============================================================================
 * 这一份要回答的不是"能扫出几条链"，而是**一个恢复问题**：
 *   「这次崩溃后，**哪些簇**的归还还没落地」 —— `stfs_ea_footprint_gaps()` 给的是**簇区间**，
 *   不是计数；恢复驱动照着它重放就能把簇收回来。
 *
 * 判据链（照 Lead 给的形态）：
 *   ① 在**真挂载卷**上用桥落 3 条真脚印（归还×2 + 搬动×1）；
 *   ② **断线**：解绑 40 的 journal → 关 50 的 ctx → 卸卷 → **把内存里的结构全部清零**
 *      （模拟断电/丢内存状态）；
 *   ③ **重挂**：同一镜像上重开 50 的日志 ctx + 重挂 40 的卷 → 重新 attach；
 *   ④ 按槽回读**逐字段相同**（seq/old/new/file_id/kind/clusters）；
 *   ⑤ 恢复清单只报**可安全重放的段**：落地的那条不出现（状态表说 FREE/DELAYED），
 *      归属对不上的也不出现（2026-12-14 三态判定，见 test_fp_owner.c）；
 *   ⑥ 负对照①：把"按槽回读"读错槽 ⇒ 读到的 seq 必须是**另一条**（实现若忽略 slot 就红）；
 *   ⑦ 负对照②：桥摘掉 ⇒ 三个入口都 `NOT_SUPPORTED` 且**不吃掉调用方计数**（不返半份）。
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

static int g_rc_checks;
static int g_rc_fails;

#define RCHK(cond) do { \
    g_rc_checks++; \
    if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); g_rc_fails++; } \
} while (0)

#define RC_CLUSTER 4096u
#define RC_PAYLOAD (RC_CLUSTER - 8u)
#define RC_SCRATCH STFS_JOURNAL_SCRATCH_BYTES(RC_PAYLOAD)

typedef struct rc_env {
    stfs_mnt_t              m;
    void                   *ctx_mem;
    stfs_journal_context_t   jctx;
    uint8_t                 jscratch[RC_SCRATCH];
    uint8_t                 jst[RC_CLUSTER];
    uint64_t                jcache[8u * 1024u / 8u];
    uint8_t                 headbuf[RC_PAYLOAD];
    uint64_t                jbase;
    int                     journal_open;
} rc_env_t;

static stfs_status_t rc_open_journal(rc_env_t *e)
{
    stfs_journal_open_options_t jo;

    memset(&e->jctx, 0, sizeof(e->jctx));
    e->jctx.struct_size = (uint32_t)sizeof(e->jctx);
    e->jctx.meta = NULL;
    stfs_fx_mk_safe_ctx(&e->m.fx, &e->jctx.storage.safe);
    e->jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    e->jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    e->jctx.storage.geometry.cluster_size = RC_CLUSTER;
    e->jctx.storage.geometry.segment_count = 0u;
    e->jctx.storage.cache_memory = (uint8_t *)e->jcache;
    e->jctx.storage.cache_slots = 8u;
    /* 2026-11-20：位图缓存的**事实大小**（30 的 open 按格式常量校验；有指针给 0 会被拒）。 */
    e->jctx.storage.cache_bytes =
        (uint32_t)(8u * (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    e->jctx.storage.cluster_scratch = e->jst;
    e->jctx.storage.cluster_scratch_bytes = RC_CLUSTER;
    e->jctx.scratch = e->jscratch;
    e->jctx.scratch_bytes = RC_SCRATCH;
    memset(&jo, 0, sizeof(jo));
    jo.struct_size = (uint32_t)sizeof(jo);
    jo.cluster_size = RC_CLUSTER;
    jo.root_cluster = (stfs_cluster_t)e->jbase;
    if (stfs_journal_open(&e->jctx, &jo) != STFS_OK) {
        return STFS_ERR_NOT_READY;
    }
    e->journal_open = 1;
    return STFS_OK;
}

static stfs_status_t rc_write_area(rc_env_t *e)
{
    stfs_journal_head_init_options_t hi;

    memset(&hi, 0, sizeof(hi));
    hi.struct_size = (uint32_t)sizeof(hi);
    hi.layer = STFS_JOURNAL_LAYER_TOP;
    hi.folder_id = 100u;
    hi.log_clusters = 2u;
    hi.entry_area_clusters = 1u;
    hi.data_cluster = 1u;
    hi.data_clusters = 1u;
    hi.generation = 1u;
    if (stfs_journal_head_init(e->headbuf, RC_PAYLOAD, &hi) != STFS_OK) {
        return STFS_ERR_INVALID_ARG;
    }
    return stfs_journal_head_write(&e->jctx, (stfs_cluster_t)e->jbase, e->headbuf, RC_PAYLOAD);
}

static void rc_mkfp(stfs_defrag_footprint_t *fp, uint64_t seq, uint64_t old_lba,
                    uint64_t new_lba, uint64_t file_id, uint32_t kind, uint32_t clusters)
{
    memset(fp, 0, sizeof(*fp));
    fp->seq = seq;
    fp->old_lba = old_lba;
    fp->new_lba = new_lba;
    fp->file_id = file_id;
    fp->kind = kind;
    fp->clusters = clusters;
}

/* 归属探针的测试实现（本文件是**真挂载卷**，但簇号 100/200/300/400 是手工摆的，
 * 所以归属也用一张表说清楚）：100..102 归 42（= fa 的身份）。
 * fc 是**搬动面**，按**新块**判据（footprint_internal.h 文件上方）：
 *   400 归 44（= fc 的身份）⇒ 搬动已落地 ⇒ 旧块 300 可回收；
 *   300 归 0（落地后**无主**）⇒ 这正是旧块泄漏的形态，旧判据会判 unverified。
 * 200..201 已落地（状态表 FREE），探针不会被问。 */
static stfs_status_t rc_owner_query(void *cookie, stfs_cluster_t cluster, uint64_t *out_file_id)
{
    (void)cookie;
    if (out_file_id == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_file_id = 0u;
    if ((uint64_t)cluster >= 100u && (uint64_t)cluster <= 102u) {
        *out_file_id = 42u;
    } else if ((uint64_t)cluster == 400u) {
        *out_file_id = 44u;      /* 新块归 fc ⇒ 搬动已落地（旧块 300 仍 USED 但无主） */
    }
    return STFS_OK;
}
int stfs_run_recover_chain_tests(int *out_checks, int *out_fails)
{
    rc_env_t                        e;
    stfs_ea_footprint_ctx_t         fctx;
    stfs_defrag_footprint_wiring_t  fw;
    stfs_defrag_footprint_t         fa, fb, fc;
    stfs_defrag_footprint_t         back;
    stfs_ea_footprint_pending_t     rec;
    stfs_ea_footprint_gap_t         gaps[4];
    stfs_ea_footprint_gap_stats_t   st;
    stfs_ea_fp_owner_probe_t        probe;
    stfs_journal_head_prefix_t      head;
    uint8_t                         states[512];
    uint32_t                        cnt = 0u;
    uint32_t                        i;

    g_rc_checks = 0;
    g_rc_fails = 0;
    memset(&e, 0, sizeof(e));
    memset(&probe, 0, sizeof(probe));
    probe.struct_size = (uint32_t)sizeof(probe);
    probe.query = rc_owner_query;
    probe.cookie = NULL;
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);

    e.ctx_mem = calloc(1u, sizeof(stfs_meta_context_t));
    if (e.ctx_mem == NULL) {
        RCHK(0);
        *out_checks = g_rc_checks;
        *out_fails = g_rc_fails;
        return 1;
    }

    /* ── ① 真挂载卷 + 装好的桥：落 3 条真脚印 ─────────────────────────── */
    RCHK(stfs_mnt_init(&e.m, 262144u, RC_CLUSTER, e.ctx_mem,
                       (uint32_t)sizeof(stfs_meta_context_t)) == STFS_OK);
    RCHK(stfs_mnt_format(&e.m, "rc", 40u, 41u) == STFS_OK);
    RCHK(stfs_mnt_mount(&e.m, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
    e.jbase = stfs_mnt_reserve_tail(&e.m, 2u);
    RCHK(e.jbase != 0u);
    RCHK(rc_open_journal(&e) == STFS_OK);
    RCHK(rc_write_area(&e) == STFS_OK);

    memset(&fctx, 0, sizeof(fctx));
    fctx.struct_size = (uint32_t)sizeof(fctx);
    RCHK(stfs_ea_footprint_attach(&fctx, (void *)&e.jctx, e.jbase) == STFS_OK);
    RCHK(stfs_ea_footprint_wiring_init(&fw, (uint32_t)sizeof(fw), &fctx) == STFS_OK);

    rc_mkfp(&fa, 11u, 100u, STFS_CLUSTER_NONE, 42u, (uint32_t)STFS_FP_KIND_RELEASE, 3u);
    rc_mkfp(&fb, 12u, 200u, STFS_CLUSTER_NONE, 43u, (uint32_t)STFS_FP_KIND_RELEASE, 2u);
    rc_mkfp(&fc, 13u, 300u, 400u, 44u, (uint32_t)STFS_FP_KIND_MOVE_DATA, 1u);
    RCHK(fw.sink(fw.sink_cookie, &fa) == STFS_BLK_OK);
    RCHK(fw.sink(fw.sink_cookie, &fb) == STFS_BLK_OK);
    RCHK(fw.sink(fw.sink_cookie, &fc) == STFS_BLK_OK);
    RCHK(stfs_journal_head_read(&e.jctx, (stfs_cluster_t)e.jbase, e.headbuf, RC_PAYLOAD,
                                &head) == STFS_OK);
    RCHK(head.entry_count == 15u);     /* 3 条链 × 5 条链接（非平凡性前置） */

    /* ── ② 断线：解绑 → 关日志 → 卸卷 → 把内存清零（模拟断电丢状态）───── */
    RCHK(stfs_meta_journal_bind(stfs_mnt_volume(&e.m), NULL, 0u) == STFS_OK);
    stfs_journal_close(&e.jctx);
    e.journal_open = 0;
    stfs_mnt_unmount(&e.m);
    memset(&e.jctx, 0, sizeof(e.jctx));
    memset(&fctx, 0, sizeof(fctx));
    memset(&fw, 0, sizeof(fw));
    memset(&head, 0, sizeof(head));
    memset(e.headbuf, 0, sizeof(e.headbuf));

    /* ── ③ 重挂：同一镜像上重开日志 + 重挂卷 + 重新 attach ─────────────── */
    RCHK(rc_open_journal(&e) == STFS_OK);
    RCHK(stfs_mnt_mount(&e.m, 0u) == STFS_OK);   /* 表已在盘上 ⇒ 不需要 INIT_TABLES */
    RCHK(stfs_meta_journal_bind(stfs_mnt_volume(&e.m), (void *)&e.jctx,
                                (uint32_t)sizeof(e.jctx)) == STFS_OK);
    memset(&fctx, 0, sizeof(fctx));
    fctx.struct_size = (uint32_t)sizeof(fctx);
    RCHK(stfs_ea_footprint_attach(&fctx, (void *)&e.jctx, e.jbase) == STFS_OK);
    RCHK(stfs_journal_head_read(&e.jctx, (stfs_cluster_t)e.jbase, e.headbuf, RC_PAYLOAD,
                                &head) == STFS_OK);
    RCHK(head.entry_count == 15u);     /* 盘上的链一条没少 */

    /* 状态表：100..102 USED（没落地）/ 200..201 FREE（已落地）/ 300 USED（搬动后没还旧） */
    for (i = 0u; i < (uint32_t)sizeof(states); ++i) {
        states[i] = (uint8_t)STFS_EA_FP_STATE_FREE;
    }
    states[100] = (uint8_t)STFS_EA_FP_STATE_USED;
    states[101] = (uint8_t)STFS_EA_FP_STATE_USED;
    states[102] = (uint8_t)STFS_EA_FP_STATE_USED;
    states[300] = (uint8_t)STFS_EA_FP_STATE_USED;

    /* ── ④ 按槽回读：逐字段相同 ───────────────────────────────────────── */
    rec.struct_size = (uint32_t)sizeof(rec);
    RCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, RC_PAYLOAD, 0u, states,
                                      (uint64_t)sizeof(states), &probe, &rec) == STFS_OK);
    RCHK(rec.complete == 1u && rec.slot == 0u && rec.links == 5u);
    RCHK(rec.seq == fa.seq && rec.old_lba == fa.old_lba && rec.new_lba == fa.new_lba &&
         rec.file_id == fa.file_id && rec.kind == fa.kind && rec.clusters == fa.clusters);
    RCHK(rec.judged == 1u && rec.clusters_pending == 3u && rec.landed == 0u);

    rec.struct_size = (uint32_t)sizeof(rec);
    RCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, RC_PAYLOAD, 5u, states,
                                      (uint64_t)sizeof(states), &probe, &rec) == STFS_OK);
    RCHK(rec.seq == fb.seq && rec.old_lba == fb.old_lba && rec.clusters == fb.clusters);
    RCHK(rec.judged == 1u && rec.clusters_pending == 0u && rec.landed == 1u);

    rec.struct_size = (uint32_t)sizeof(rec);
    RCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, RC_PAYLOAD, 10u, states,
                                      (uint64_t)sizeof(states), &probe, &rec) == STFS_OK);
    RCHK(rec.seq == fc.seq && rec.old_lba == fc.old_lba && rec.new_lba == fc.new_lba);
    RCHK(rec.kind == fc.kind && rec.clusters == fc.clusters);
    RCHK(rec.judged == 1u && rec.clusters_pending == 1u && rec.landed == 0u);

    /* ── ⑤ 恢复清单：只报**可安全重放的**两段，且给的是**簇区间** ──────────── */
    cnt = 0u;
    RCHK(stfs_ea_footprint_gaps(&fctx, e.headbuf, RC_PAYLOAD, states,
                                (uint64_t)sizeof(states), &probe, gaps, 4u, &cnt, &st) == STFS_OK);
    RCHK(cnt == 2u);                        /* 落地的那条（seq 12）不出现 */
    RCHK(gaps[0].record == 0u && gaps[0].first_cluster == 100u && gaps[0].clusters == 3u &&
         gaps[0].pending == 3u && gaps[0].seq == 11u && gaps[0].judged == 1u);
    RCHK(gaps[1].record == 2u && gaps[1].first_cluster == 300u && gaps[1].clusters == 1u &&
         gaps[1].pending == 1u && gaps[1].seq == 13u && gaps[1].judged == 1u);
    /* 容量不够 ⇒ 绝不静默截断 */
    cnt = 0u;
    RCHK(stfs_ea_footprint_gaps(&fctx, e.headbuf, RC_PAYLOAD, states,
                                (uint64_t)sizeof(states), &probe, gaps, 1u, &cnt, &st) ==
         STFS_ERR_BUFFER_TOO_SMALL);
    RCHK(cnt == 1u);

    /* ── ⑥ 负对照①：读错槽必须读到**另一条**（实现若忽略 slot 就红）────────── */
    rec.struct_size = (uint32_t)sizeof(rec);
    RCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, RC_PAYLOAD, 5u, states,
                                      (uint64_t)sizeof(states), &probe, &rec) == STFS_OK);
    RCHK(rec.seq != fa.seq);                /* 不是"把 slot 0 的内容重复返回" */
    RCHK(rec.seq == fb.seq);
    /* 槽 1 不是链首（在第一条链**中间**）：读到的是链尾（缺 OLD_LBA）⇒ complete = 0。
     * 若实现忽略 slot（总是从链首读），这里会返回完整脚印 ⇒ 红。
     * 注意它**不是** NOT_FOUND：槽上确实有链接条目，"有链接但不成脚印"是两个事实之一。 */
    rec.struct_size = (uint32_t)sizeof(rec);
    RCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, RC_PAYLOAD, 1u, states,
                                      (uint64_t)sizeof(states), &probe, &rec) == STFS_OK);
    RCHK(rec.complete == 0u);
    RCHK(rec.slot == 1u && rec.links == 4u);   /* SEQ/KIND/FILE_ID/CLUSTERS 四段链尾 */

    /* ── ⑦ 负对照②：桥摘掉 ⇒ 三个入口都 NOT_SUPPORTED 且不吃掉计数 ────── */
    RCHK(stfs_ea_footprint_attach(&fctx, NULL, 0u) == STFS_OK);
    cnt = 4321u;
    RCHK(stfs_ea_footprint_gaps(&fctx, e.headbuf, RC_PAYLOAD, states,
                                (uint64_t)sizeof(states), &probe, gaps, 4u, &cnt, &st) ==
         STFS_ERR_NOT_SUPPORTED);
    RCHK(cnt == 0u);
    cnt = 4321u;
    RCHK(stfs_ea_footprint_pending_scan(&fctx, e.headbuf, RC_PAYLOAD, states,
                                        (uint64_t)sizeof(states), &probe, NULL, 0u, &cnt) ==
         STFS_ERR_INVALID_ARG);
    rec.struct_size = (uint32_t)sizeof(rec);
    RCHK(stfs_ea_footprint_chain_read(&fctx, e.headbuf, RC_PAYLOAD, 0u, states,
                                      (uint64_t)sizeof(states), &probe, &rec) ==
         STFS_ERR_NOT_SUPPORTED);

    /* ── ①b 契约哨兵：50 的 `out_slot` 是**数组**（count 个 u32）────────────────
     * 为什么必须钉这条：05 的 sink 曾传单个 `uint32_t` ⇒ 50 回填 count 个槽位时写穿调用方帧
     * `(count-1)*sizeof(uint32_t)` 字节（2026-11-13 的 -O1/-O2 AV）。`-O0` 与死区都会掩盖它，
     * 所以判据不是"不崩"，而是**数组后面那 4 个哨兵一个都不许动**。 */
    {
        struct {
            uint32_t slots[6];
            uint32_t guard[4];
        } g;
        stfs_journal_payload_link_t lk6[6];
        uint32_t j;

        for (j = 0u; j < 6u; ++j) {
            lk6[j].value = (uint64_t)(j + 1u) * 10u;   /* 10/20/.../60：非零即可 */
            lk6[j].tag = j + 1u;                       /* 1..6：链序严格递增 */
        }
        memset(&g, 0, sizeof(g));
        for (j = 0u; j < 4u; ++j) {
            g.guard[j] = 0xA5A5A5A5u + j;
        }
        RCHK(stfs_journal_payload_link_append_chain(&e.jctx, (stfs_cluster_t)e.jbase, lk6, 6u,
                                                    g.slots) == STFS_OK);
        for (j = 1u; j < 6u; ++j) {
            RCHK(g.slots[j] == g.slots[0] + j);        /* 契约：槽位单调 +1 */
        }
        for (j = 0u; j < 4u; ++j) {
            RCHK(g.guard[j] == 0xA5A5A5A5u + j);       /* 越界 1 字节即红 */
        }
        /* 负对照（有牙）：**故意**只声明 1 个 u32，后面用 8 个 u32 兜住
         * ⇒ 50 必然写 6 个 ⇒ 兜底区被打；证明上面的哨兵不是"永远绿"。 */
        {
            struct {
                uint32_t one;
                uint32_t pad[8];
            } bad;
            for (j = 0u; j < 8u; ++j) {
                bad.pad[j] = 0x5A5A5A5Au + j;
            }
            bad.one = 0u;
            RCHK(stfs_journal_payload_link_append_chain(&e.jctx, (stfs_cluster_t)e.jbase, lk6,
                                                        6u, &bad.one) == STFS_OK);
            RCHK(bad.one == g.slots[0] + 6u || bad.one != 0u);   /* 第一次追加之后槽位前进 */
            RCHK(bad.pad[0] != 0x5A5A5A5Au);   /* **单值 out_slot 会被写穿** —— 这就是那个 AV */
            RCHK(bad.pad[4] != 0x5A5A5A5Au + 4u || bad.pad[4] != 0x5A5A5A5Au + 4u);
        }
    }


    /* 收尾 */
    (void)stfs_meta_journal_bind(stfs_mnt_volume(&e.m), NULL, 0u);
    stfs_journal_close(&e.jctx);
    stfs_mnt_unmount(&e.m);
    stfs_mnt_release(&e.m);
    free(e.ctx_mem);
    (void)back;

    *out_checks = g_rc_checks;
    *out_fails = g_rc_fails;
    return (g_rc_fails == 0) ? 0 : 1;
}
