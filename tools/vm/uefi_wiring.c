/*
 * uefi_wiring.c —— **60 / 70 的真机接线**：在真 OVMF + 真镜像里，把 60/70 接到包 30 的
 *                  真实读写上，验证"注入真存储"这条路真的通。
 *
 * 为什么要它（上级令 2026-09-26 晚）：60/70 各自 12/12、14/14 全过，但**从未与任何别的包
 * 在同一条链路上跑过** —— 它们的 I/O 全部是注入式回调（`stfs_xf_write_fn` /
 * `stfs_block_write_fn`），而"注入者"一直不存在。宿主合练里补用例只是"在内存里接"，
 * 这里直接在**固件 + 真卷**上接：写进去、再从**真卷**读回来比对。
 *
 * 本文件扮演的角色就是**编排器 / 适配器**（合成者），它拥有两件 60/70 自己没有的东西：
 *   ① 70 的 `write_fn` 收到的 `dst_cluster` 是**块内下标**（见 `block.c`：
 *      `req->start_cluster + offset`），不是绝对簇号 ⇒ 适配器必须自己加**块基址**；
 *   ② 60 的 `start_lba` 与回调用的是**分区绝对 LBA**，而包 30 的簇号是**分段映射**的
 *      （簇 0 起步于段 A 的 start_lba = 67393，不是 0）⇒ 适配器必须做 LBA↔簇号换算，
 *      换算规则**只取自 30 自己公开的 `geometry.segments[]` 与 `segment_cluster_base[]`**，
 *      绝不在本文件里另写一套布局（那正是"各包各说各话"的病根）。
 *
 * 两个场景（各自带负对照，负对照必须能红）：
 *   ① 70：`stfs_block_migrate_in()` 的写回调**真搬簇**（30 读源簇 → 30 写目标簇）；
 *          搬完从真卷读回目标簇逐字节比对。
 *          负对照：回调"假装成功但不写" ⇒ 目标簇读回应不等于花样 ⇒ 必须红。
 *   ② 60：`stfs_xf_distribute()` 的写回调**真写盘**（按文件夹聚合、一次批次）；
 *          写完从真卷读回该簇，验证标记确实落盘。
 *          负对照：回调"假装成功但不写" ⇒ 读回不应是标记 ⇒ 必须红。
 *
 * 输出纪律：**只打印 ASCII**（探针的 ConOut 包装是逐字节拓宽，非 ASCII 会乱码，
 * 宿主脚本就按标记判不了）。所以下面所有字符串都是英文标记。
 *
 * 内存纪律（与全项目一致）：**零动态分配**。所有缓冲为静态数组，尺寸按 cluster_size ≤ 8192 约束。
 */

#include "safepath.h"
#include "storage.h"
#include "stfs_crossfile.h"

/*
 * ⚠️ D-70 已按上级裁定**严格化处理**（2026-09-26 晚）：70 保持零依赖孤岛，
 *   但"不做依赖的完全对齐"——写模式改为**逐值等同**的同义词，主体状态则
 *   **交出取值所有权**（改由包 40 侧给 expect/mark）。原委见
 *   `verify/反面案例/D-70-重定义冻结API类型.md`。下面的闸门因此**默认置 1**：
 *   本文件正是把 30/60/70 放进同一编译单元的合成者，它编得过 = D-70 真的闭环。
 */
#ifndef STFS_WIRING_WITH_70
#define STFS_WIRING_WITH_70 1
#endif

#if STFS_WIRING_WITH_70
#include "stfs_block_alloc.h"

/* ── 跨包"词汇等同"的编译期证明（D-70 的严格化交付物）────────────────────────
 * 70 保持零依赖孤岛（不 include 本 TU 已在场的 `stfs.h`），但它的写模式词汇必须与
 * 冻结 API **逐值等同**；否则"跨包赋值"就是两套口径的静默错位。
 * 这里是**合成者**的位置 —— 两边的头都在场，正好把"等同"钉成编译期事实：
 *   ① 值对值相等（不是"看起来一样"）；② 类型转换是恒等（可安全显式转换）。
 * 若哪天有人单方面改了 70 的取值，这一处立刻编不过。
 */
STFS_STATIC_ASSERT((int)STFS_BLK_WRITE_DEFAULT == (int)STFS_WRITE_DEFAULT,
                   "70 的 DEFAULT 必须与 API 逐值等同");
STFS_STATIC_ASSERT((int)STFS_BLK_WRITE_IN_PLACE_ONLY == (int)STFS_WRITE_IN_PLACE_ONLY,
                   "70 的 IN_PLACE_ONLY 必须与 API 逐值等同（历史上这里是 0 vs 1，D-70）");
STFS_STATIC_ASSERT((int)STFS_BLK_WRITE_ALLOW_MIGRATION == (int)STFS_WRITE_ALLOW_MIGRATION,
                   "70 的 ALLOW_MIGRATION 必须与 API 逐值等同（旧名 ALLOW_MIGRATE=1）");
STFS_STATIC_ASSERT((int)STFS_BLK_WRITE_ALLOW_SPLIT == (int)STFS_WRITE_ALLOW_SPLIT,
                   "70 的 ALLOW_SPLIT 必须与 API 逐值等同");
STFS_STATIC_ASSERT((int)STFS_BLK_WRITE_APPEND == (int)STFS_WRITE_APPEND,
                   "70 的 APPEND 必须与 API 逐值等同");
#endif

/* 打印由探针提供（复用它的 ConOut） */
extern void stfs_vm_wprint(const char *s);
extern void stfs_vm_wprint_dec(const char *tag, uint64_t v);

#define WIRE_N          4u        /* 每场景用 4 簇 */
#define WIRE_GAP        96u       /* 从簇空间尾部往前留出的临时区（避开坏道位图区） */
#define WIRE_MAX_CL     8192u     /* 本探针支持的簇大小上限 */
#define WIRE_70_BLOCK   16u       /* 70 场景：目标块在临时区内的偏移（块基址） */
#if STFS_WIRING_WITH_70
#define WIRE_70_NEGBLK  32u       /* 70 负对照目标块偏移（必须与正例块不同） */
#endif
#define WIRE_60_OFF     48u       /* 60 场景：跨文件区在临时区内的偏移 */
#define WIRE_MAX_SEG    STFS_STORAGE_MAX_SEGMENTS

static stfs_st_context_t    g_ctx;
static uint64_t             g_bmp[(STFS_ST_BITMAP_CACHE_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES) / 8u];
static uint8_t              g_scratch[WIRE_MAX_CL + 64u];
static uint8_t              g_buf[WIRE_MAX_CL + 64u];
static uint8_t              g_rd[WIRE_MAX_CL + 64u];
#if STFS_WIRING_WITH_70
static stfs_cluster_state_t g_states[WIRE_N];
/* ★ 2026-11-14（Lead）：类型名跟实现同步。
 *   2026-11-11 把「首簇+簇数」的回收/迁移条目从 `stfs_extent_t` 改名为 `stfs_reclaim_extent_t`
 *   （因为 API v1.8.0 的稀疏文件观察面占用了 `stfs_extent_t` 这个名字，两者布局不同、曾同名 ⇒
 *   同时 include 两边的 TU 会 redefinition）。本文件漏改 ⇒ **UEFI 探针编不过**。
 *   为什么现在才发现：这一步长期被门禁 `--skip-vm` 跳过 —— **跳过的步没有任何证据**，
 *   连“它还编得过吗”都没人知道。 */
static stfs_reclaim_extent_t g_src[WIRE_N];
#endif
/* 适配器上下文：把"包内相对量"翻译成"分区绝对位置"所需的全部事实，一次性抓在手里。 */
typedef struct wire_ctx {
    stfs_handle_t h;
    uint32_t      payload;
    uint32_t      cluster_sectors;
    uint64_t      block_base;       /* 70 的块基址：块内下标 + block_base = 绝对簇号 */
    uint64_t      calls;
    uint64_t      last_dst_cluster; /* 最近一次写到的绝对簇号 */
    uint64_t      last_write_cluster;
    uint8_t       noop;             /* 负对照：1 = 假装成功但不落盘 */
    /* 段映射（取自包 30 open 后的自述，绝不另写布局） */
    uint32_t      seg_count;
    uint64_t      seg_start_lba[WIRE_MAX_SEG];
    uint64_t      seg_cluster_base[WIRE_MAX_SEG];
    uint64_t      seg_cluster_count[WIRE_MAX_SEG];
} wire_ctx_t;

static void wzero(void *p, uint32_t n)
{
    uint8_t *b = (uint8_t *)p;
    uint32_t i;
    for (i = 0u; i < n; i++) {
        b[i] = 0u;
    }
}

#if STFS_WIRING_WITH_70
static uint8_t pattern_byte(uint64_t cluster, uint32_t i)
{
    return (uint8_t)(((cluster * 31u) + (uint64_t)i * 7u + 5u) & 0xFFu);
}
#endif

/* LBA（分区绝对）→ 簇号：规则完全照抄 30 的映射，不发明第二套。 */
static int wire_lba_to_cluster(const wire_ctx_t *c, uint64_t lba, uint64_t *out_cluster)
{
    uint32_t s;
    for (s = 0u; s < c->seg_count; s++) {
        uint64_t base = c->seg_start_lba[s];
        uint64_t span = c->seg_cluster_count[s] * (uint64_t)c->cluster_sectors;
        if (lba >= base && (lba - base) < span) {
            *out_cluster = c->seg_cluster_base[s] + ((lba - base) / (uint64_t)c->cluster_sectors);
            return 1;
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- 70 的写回调 */
#if STFS_WIRING_WITH_70
static stfs_blk_status_t wire70_write(void *v, uint64_t src_index,
                                      uint64_t dst_cluster, uint64_t cluster_count)
{
    wire_ctx_t *c = (wire_ctx_t *)v;
    uint64_t i;

    if (c == 0 || src_index >= (uint64_t)WIRE_N || cluster_count == 0u) {
        return STFS_BLK_ERR_BADARG;
    }
    c->calls++;
    c->last_dst_cluster = c->block_base + dst_cluster;
    if (c->noop != 0u) {
        return STFS_BLK_OK;                        /* 负对照：不落盘 */
    }
    for (i = 0u; i < cluster_count; i++) {
        stfs_st_io_result_t io;
        uint32_t bytes = c->payload;
        stfs_cluster_t s = (stfs_cluster_t)(g_src[src_index].first_cluster + i);
        stfs_cluster_t d = (stfs_cluster_t)(c->block_base + dst_cluster + i);

        io.struct_size = (uint32_t)sizeof(io);
        if (stfs_st_cluster_read(c->h, s, g_buf, bytes, 0u, &io) != STFS_OK) {
            return STFS_BLK_ERR_SINK;
        }
        if (stfs_st_cluster_write(c->h, d, g_buf, bytes, STFS_ST_PURPOSE_NORMAL, &io) != STFS_OK) {
            return STFS_BLK_ERR_SINK;
        }
    }
    return STFS_BLK_OK;
}
#endif /* STFS_WIRING_WITH_70 (70 写回调) */

/* ---------------------------------------------------------------- 60 的写回调 */
static int32_t wire60_write(void *v, uint32_t folder_id, uint32_t batch_id,
                            uint64_t lba, uint32_t clusters)
{
    wire_ctx_t *c = (wire_ctx_t *)v;
    uint64_t cl = 0u;
    uint32_t i;
    stfs_st_io_result_t io;

    if (c == 0 || clusters == 0u) {
        return STFS_XF_ERR_RANGE;
    }
    c->calls++;
    if (wire_lba_to_cluster(c, lba, &cl) == 0) {
        return STFS_XF_ERR_RANGE;
    }
    c->last_write_cluster = cl;
    if (c->noop != 0u) {
        return STFS_XF_OK;                          /* 负对照：不落盘 */
    }
    for (i = 0u; i < c->payload; i++) {
        g_buf[i] = (uint8_t)(0xA0u + (folder_id & 0x0Fu));
    }
    g_buf[0] = (uint8_t)(folder_id & 0xFFu);        /* 落盘标记：文件夹号 */
    g_buf[1] = (uint8_t)(batch_id & 0xFFu);         /* 落盘标记：批次号 */
    io.struct_size = (uint32_t)sizeof(io);
    if (stfs_st_cluster_write(c->h, (stfs_cluster_t)cl, g_buf, c->payload,
                              STFS_ST_PURPOSE_NORMAL, &io) != STFS_OK) {
        return STFS_XF_ERR_IO;
    }
    return STFS_XF_OK;
}

/* ---------------------------------------------------------------- 场景 70 */
#if STFS_WIRING_WITH_70
static int wire_case_70(stfs_handle_t h, uint64_t base, wire_ctx_t *wc)
{
    stfs_block_migrate_request_t req;
    stfs_block_migrate_result_t res;
    stfs_blk_status_t rc;
    uint64_t i;
    uint32_t j;
    uint64_t dst = base + WIRE_70_BLOCK;
    int ok = 1;

    /* 源簇写入已知花样（经包 30 的真写） */
    for (i = 0u; i < (uint64_t)WIRE_N; i++) {
        stfs_st_io_result_t io;
        g_src[i].first_cluster = base + i;
        g_src[i].cluster_count = 1u;
        for (j = 0u; j < wc->payload; j++) {
            g_buf[j] = pattern_byte(base + i, j);
        }
        io.struct_size = (uint32_t)sizeof(io);
        if (stfs_st_cluster_write(h, (stfs_cluster_t)(base + i), g_buf,
                                  wc->payload, STFS_ST_PURPOSE_NORMAL, &io) != STFS_OK) {
            stfs_vm_wprint("WIRE 70 FAIL seed_write");
            return 0;
        }
    }
    for (i = 0u; i < (uint64_t)WIRE_N; i++) {
        g_states[i] = STFS_CLUSTER_FREE;
    }
    wzero(&req, (uint32_t)sizeof(req));
    req.states         = g_states;
    req.block_clusters = (uint64_t)WIRE_N;
    req.start_cluster  = 0u;
    req.entries        = g_src;
    req.entry_count    = (uint32_t)WIRE_N;
    req.write_fn       = wire70_write;
    req.write_ctx      = wc;

    rc = stfs_block_migrate_in(&req, &res);
    stfs_vm_wprint_dec("WIRE 70 migrate rc=", (uint64_t)(uint32_t)rc);
    stfs_vm_wprint_dec("WIRE 70 entries_written=", res.entries_written);
    stfs_vm_wprint_dec("WIRE 70 gap_clusters=", res.gap_clusters);
    if (rc != STFS_BLK_OK || res.entries_written != (uint64_t)WIRE_N) {
        stfs_vm_wprint("WIRE 70 FAIL migrate");
        return 0;
    }
    if (res.gap_clusters != 0u || res.used_clusters != (uint64_t)WIRE_N) {
        stfs_vm_wprint("WIRE 70 FAIL not_compact");
        return 0;
    }
    /* 写回调必须被逐条调用、且目标簇号连续 —— 这是"注入被真的用上了"的证据 */
    stfs_vm_wprint_dec("WIRE 70 write_calls=", wc->calls);
    if (wc->calls != (uint64_t)WIRE_N || wc->last_dst_cluster != dst + (uint64_t)WIRE_N - 1u) {
        stfs_vm_wprint("WIRE 70 FAIL adapter_not_used");
        return 0;
    }

    /* **从真卷读回**目标簇，逐字节与源花样比对 */
    for (i = 0u; i < (uint64_t)WIRE_N; i++) {
        stfs_st_io_result_t io;
        io.struct_size = (uint32_t)sizeof(io);
        wzero(g_rd, wc->payload);
        if (stfs_st_cluster_read(h, (stfs_cluster_t)(dst + i), g_rd,
                                 wc->payload, 0u, &io) != STFS_OK) {
            stfs_vm_wprint("WIRE 70 FAIL readback");
            return 0;
        }
        for (j = 0u; j < wc->payload; j++) {
            if (g_rd[j] != pattern_byte(base + i, j)) {
                stfs_vm_wprint_dec("WIRE 70 FAIL readback_diff at_cluster_offset=", i);
                stfs_vm_wprint_dec("WIRE 70 diff byte_index=", (uint64_t)j);
                ok = 0;
                break;
            }
        }
        if (ok == 0) {
            break;
        }
    }
    if (ok == 0) {
        return 0;
    }
    stfs_vm_wprint("WIRE 70 readback OK (byte-exact from real volume)");

    /* 负对照（**更强的一种**）：先把负对照目标块种上一个**与源花样不同、但可读**的已知填充
     * （0x5A），再用"假装成功但不写"的回调跑一次迁入；
     * 判据不是"读回不等于源花样"（那可能只是没写过 / 读不了），而是
     *   **目标块必须逐字节仍是 0x5A（一字未动）**，同时回调确实被调用过 4 次。
     * 这样"静默不写"与"根本没接线"就区分开了。 */
    {
        uint64_t dst2 = base + WIRE_70_NEGBLK;
        stfs_cluster_state_t st2[WIRE_N];
        stfs_block_migrate_request_t req2;
        stfs_block_migrate_result_t res2;
        wire_ctx_t wc2 = *wc;
        uint32_t moved = 0u;

        for (i = 0u; i < (uint64_t)WIRE_N; i++) {
            stfs_st_io_result_t io;
            st2[i] = STFS_CLUSTER_FREE;
            for (j = 0u; j < wc->payload; j++) {
                g_buf[j] = 0x5Au;
            }
            io.struct_size = (uint32_t)sizeof(io);
            if (stfs_st_cluster_write(h, (stfs_cluster_t)(dst2 + i), g_buf,
                                      wc->payload, STFS_ST_PURPOSE_NORMAL, &io) != STFS_OK) {
                stfs_vm_wprint("WIRE 70 FAIL negctrl_seed");
                return 0;
            }
        }
        wc2.noop = 1u;
        wc2.calls = 0u;
        wc2.block_base = dst2;
        req2.states         = st2;
        req2.block_clusters = (uint64_t)WIRE_N;
        req2.start_cluster  = 0u;
        req2.entries        = g_src;
        req2.entry_count    = (uint32_t)WIRE_N;
        req2.write_fn       = wire70_write;
        req2.write_ctx      = &wc2;
        req2.compact_fn     = 0;
        req2.compact_ctx    = 0;
        req2.pad            = 0u;
        (void)stfs_block_migrate_in(&req2, &res2);
        stfs_vm_wprint_dec("WIRE 70 negctrl write_calls=", wc2.calls);
        if (wc2.calls != (uint64_t)WIRE_N) {
            stfs_vm_wprint("WIRE 70 FAIL negctrl_not_called");
            return 0;
        }
        for (i = 0u; i < (uint64_t)WIRE_N; i++) {
            stfs_st_io_result_t io;
            io.struct_size = (uint32_t)sizeof(io);
            wzero(g_rd, wc->payload);
            if (stfs_st_cluster_read(h, (stfs_cluster_t)(dst2 + i), g_rd,
                                     wc->payload, 0u, &io) != STFS_OK) {
                stfs_vm_wprint("WIRE 70 FAIL negctrl_readback");
                return 0;
            }
            for (j = 0u; j < wc->payload; j++) {
                if (g_rd[j] != 0x5Au) {
                    moved = 1u;
                    break;
                }
            }
            if (moved != 0u) {
                stfs_vm_wprint_dec("WIRE 70 FAIL negctrl_silent_write_still_moved_block_at=", i);
                return 0;
            }
        }
        stfs_vm_wprint("WIRE 70 negctrl OK (silent adapter left the block byte-identical 0x5A)");
    }
    stfs_vm_wprint("WIRE 70 PASS");
    return 1;
}
#endif /* STFS_WIRING_WITH_70 (场景 70) */

/* ---------------------------------------------------------------- 场景 60 */
static int wire_case_60(stfs_handle_t h, uint64_t base, wire_ctx_t *wc)
{
    stfs_xf_table_t   t;
    stfs_xf_trace_t   trace;
    stfs_xf_record_t  rec;
    uint64_t          start_lba;
    uint32_t          i;
    uint32_t          monotonic = 1u;
    uint64_t          prev_end = 0u;
    int               rc;
    uint32_t          f;
    uint64_t          cl;

    /* 跨文件区起始位置：**由簇号算出绝对 LBA**（换算走 30 的段映射，反向做一次），
     * 保证"60 说的 LBA"与"30 认的簇"指的是同一块介质。 */
    {
        uint64_t want = base + WIRE_60_OFF;
        uint32_t s;
        int found = 0;
        start_lba = 0u;
        for (s = 0u; s < wc->seg_count; s++) {
            uint64_t cb = wc->seg_cluster_base[s];
            uint64_t cc = wc->seg_cluster_count[s];
            if (want >= cb && want < cb + cc) {
                start_lba = wc->seg_start_lba[s] + (want - cb) * (uint64_t)wc->cluster_sectors;
                found = 1;
                break;
            }
        }
        if (found == 0) {
            stfs_vm_wprint("WIRE 60 FAIL scratch_out_of_segments");
            return 0;
        }
    }
    stfs_vm_wprint_dec("WIRE 60 start_lba=", start_lba);

    for (f = 0u; f < wc->payload; f++) {
        g_buf[f] = 0u;
    }
    rc = stfs_xf_table_init(&t, start_lba, wire60_write, wc);
    if (rc != STFS_XF_OK) {
        stfs_vm_wprint_dec("WIRE 60 FAIL table_init rc=", (uint64_t)(uint32_t)(-rc));
        return 0;
    }
    /* 两个文件夹各 2 条；一次只分发一个文件夹（验证"按文件夹聚合"） */
    for (i = 0u; i < 4u; i++) {
        wzero(&rec, (uint32_t)sizeof(rec));
        rec.entry_id  = 100u + i;
        rec.folder_id = (i < 2u) ? 7u : 9u;
        rec.file_id   = 200u + i;
        rec.src_side  = STFS_XF_SIDE_ABSENT;
        rec.dst_conf  = STFS_XF_DST_CONFIRMED;
        rec.clusters  = 1u;
        rc = stfs_xf_commit(&t, &rec);
        if (rc != STFS_XF_OK) {
            stfs_vm_wprint_dec("WIRE 60 FAIL commit rc=", (uint64_t)(uint32_t)(-rc));
            return 0;
        }
    }
    stfs_vm_wprint_dec("WIRE 60 live_count=", t.live_count);
    stfs_vm_wprint_dec("WIRE 60 next_lba=", t.next_lba);
    if (t.live_count != 4u) {
        stfs_vm_wprint("WIRE 60 FAIL commit_count");
        return 0;
    }

    (void)stfs_xf_trace_init(&trace);
    rc = stfs_xf_distribute(&t, 7u, &trace);
    stfs_vm_wprint_dec("WIRE 60 distribute rc=", (uint64_t)(uint32_t)rc);
    stfs_vm_wprint_dec("WIRE 60 trace writes=", (uint64_t)trace.write_count);
    stfs_vm_wprint_dec("WIRE 60 trace batches=", (uint64_t)trace.batch_count);
    stfs_vm_wprint_dec("WIRE 60 trace total_clusters=", (uint64_t)trace.total_clusters);
    if (rc != STFS_XF_OK || trace.write_count != 2u || trace.batch_count != 1u ||
        trace.total_clusters != 2u) {
        stfs_vm_wprint("WIRE 60 FAIL aggregate");
        return 0;
    }
    /* 逐条抹除：只有本文件夹的 2 条被抹，其它文件夹原样 */
    stfs_vm_wprint_dec("WIRE 60 live_after=", t.live_count);
    if (t.live_count != 2u) {
        stfs_vm_wprint("WIRE 60 FAIL erase_scope");
        return 0;
    }
    for (i = 0u; i < trace.write_count; i++) {
        if (i > 0u && trace.writes[i].lba != prev_end) {
            monotonic = 0u;
        }
        prev_end = trace.writes[i].lba + (uint64_t)trace.writes[i].clusters;
    }
    stfs_vm_wprint_dec("WIRE 60 lba_monotonic=", (uint64_t)monotonic);
    if (monotonic == 0u) {
        stfs_vm_wprint("WIRE 60 FAIL lba_not_contiguous");
        return 0;
    }

    /* **从真卷读回**最后被写的簇，验证标记真的落盘 */
    cl = wc->last_write_cluster;
    {
        stfs_st_io_result_t io;
        io.struct_size = (uint32_t)sizeof(io);
        wzero(g_rd, wc->payload);
        if (stfs_st_cluster_read(h, (stfs_cluster_t)cl, g_rd, wc->payload, 0u, &io) != STFS_OK) {
            stfs_vm_wprint("WIRE 60 FAIL readback");
            return 0;
        }
        stfs_vm_wprint_dec("WIRE 60 readback folder_mark=", (uint64_t)g_rd[0]);
        stfs_vm_wprint_dec("WIRE 60 readback batch_mark=", (uint64_t)g_rd[1]);
        if (g_rd[0] != 7u) {
            stfs_vm_wprint("WIRE 60 FAIL readback_mark");
            return 0;
        }
    }
    stfs_vm_wprint("WIRE 60 readback OK (mark is on the real volume)");

    /* 负对照：回调不写 ⇒ 分发另一文件夹后，读回不应出现该文件夹的标记 */
    {
        wire_ctx_t wc2 = *wc;
        stfs_st_io_result_t io;
        wc2.noop = 1u;
        wc2.calls = 0u;
        (void)stfs_xf_trace_init(&trace);
        t.write_fn = wire60_write;
        t.write_ctx = &wc2;
        rc = stfs_xf_distribute(&t, 9u, &trace);
        stfs_vm_wprint_dec("WIRE 60 negctrl distribute rc=", (uint64_t)(uint32_t)rc);
        stfs_vm_wprint_dec("WIRE 60 negctrl write_calls=", wc2.calls);
        if (rc != STFS_XF_OK || wc2.calls == 0u) {
            stfs_vm_wprint("WIRE 60 FAIL negctrl_distribute");
            return 0;
        }
        io.struct_size = (uint32_t)sizeof(io);
        wzero(g_rd, wc2.payload);
        if (stfs_st_cluster_read(h, (stfs_cluster_t)wc2.last_write_cluster, g_rd,
                                 wc2.payload, 0u, &io) != STFS_OK) {
            stfs_vm_wprint("WIRE 60 FAIL negctrl_readback");
            return 0;
        }
        if (g_rd[0] == 9u) {
            stfs_vm_wprint("WIRE 60 FAIL negctrl (silent adapter left a mark)");
            return 0;
        }
        stfs_vm_wprint("WIRE 60 negctrl OK (no write -> no mark on volume)");
    }
    stfs_vm_wprint("WIRE 60 PASS");
    return 1;
}

/* ---------------------------------------------------------------- 入口 */
int stfs_vm_wiring(stfs_safe_context_t *safe, uint64_t partition_sectors, uint32_t cluster_size)
{
    wire_ctx_t wc;
    stfs_st_geometry_t geo;
    stfs_status_t rc;
    stfs_handle_t h = 0;
    uint64_t base;
    uint32_t s;
    int ok70;
    int ok60;

    if (safe == 0 || cluster_size == 0u || cluster_size > WIRE_MAX_CL) {
        stfs_vm_wprint("WIRE FAIL cluster_size_unsupported");
        return 0;
    }
    wzero(&g_ctx, (uint32_t)sizeof(g_ctx));
    g_ctx.struct_size           = (uint32_t)sizeof(g_ctx);
    g_ctx.flags                 = 0u;
    g_ctx.safe                  = *safe;
    g_ctx.cache_slots           = STFS_ST_BITMAP_CACHE_SLOTS;
    g_ctx.cache_memory          = (uint8_t *)g_bmp;
    /* 库自证（30，2026-11-20）：cache_memory 非 NULL ⇒ cache_bytes 必须 >= slots × 分片记录字节，
     * 否则 stfs_st_open 直接 BUFFER_TOO_SMALL。与 cache_slots 同源，不写 0、不另写数字。 */
    g_ctx.cache_bytes           = (uint32_t)((uint64_t)STFS_ST_BITMAP_CACHE_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    g_ctx.cluster_scratch       = g_scratch;
    g_ctx.cluster_scratch_bytes = (uint32_t)sizeof(g_scratch);
    g_ctx.partition_sectors     = partition_sectors;
    wzero(&geo, (uint32_t)sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    rc = stfs_st_geometry_default(partition_sectors, cluster_size, &geo);
    stfs_vm_wprint_dec("WIRE 30 geometry_default rc=", (uint64_t)(uint32_t)(-rc));
    if (rc != STFS_OK) {
        stfs_vm_wprint("WIRE FAIL geometry");
        return 0;
    }
    g_ctx.geometry = geo;

    rc = stfs_st_open(&g_ctx, &h);
    stfs_vm_wprint_dec("WIRE 30 open rc=", (uint64_t)(uint32_t)(-rc));
    if (rc != STFS_OK) {
        stfs_vm_wprint("WIRE FAIL st_open");
        return 0;
    }
    stfs_vm_wprint_dec("WIRE 30 cluster_count=", g_ctx.cluster_count);
    stfs_vm_wprint_dec("WIRE 30 cluster_sectors=", g_ctx.cluster_sectors);
    stfs_vm_wprint_dec("WIRE 30 payload_bytes=", g_ctx.payload_bytes);
    stfs_vm_wprint_dec("WIRE 30 segments=", (uint64_t)g_ctx.segment_count);
    stfs_vm_wprint_dec("WIRE 30 read_only=", (uint64_t)g_ctx.read_only);
    stfs_vm_wprint_dec("WIRE 30 write_protected=", (uint64_t)g_ctx.write_protected);
    stfs_vm_wprint_dec("WIRE 30 bitmap_enabled=", (uint64_t)g_ctx.bitmap_enabled);
    stfs_vm_wprint_dec("WIRE 30 bitmap_rebuilt=", (uint64_t)g_ctx.bitmap_rebuilt);
    if (g_ctx.cluster_count < (uint64_t)(WIRE_GAP + 64u)) {
        stfs_vm_wprint("WIRE FAIL volume_too_small");
        (void)stfs_st_close(h);
        return 0;
    }
    if (g_ctx.read_only != 0u || g_ctx.write_protected != 0u) {
        stfs_vm_wprint("WIRE FAIL volume_not_writable");
        (void)stfs_st_close(h);
        return 0;
    }
    if (g_ctx.cluster_sectors != (uint64_t)(cluster_size / 512u)) {
        stfs_vm_wprint("WIRE FAIL cluster_sectors_mismatch");
        (void)stfs_st_close(h);
        return 0;
    }
    base = g_ctx.cluster_count - (uint64_t)WIRE_GAP;
    stfs_vm_wprint_dec("WIRE scratch base cluster=", base);

    wzero(&wc, (uint32_t)sizeof(wc));
    wc.h               = h;
    /* ⚠️ 这里是**载荷**字节数（= `payload_bytes`），不是 cluster_size：
     *   `stfs_st_cluster_read/write` 的 `buf_len` 是"载荷缓冲容量（≥ payload_bytes）"，
     *   读写都只搬运 payload_bytes 个字节 —— 簇头那 8 字节不在这条路径上。
     *   第一次真机跑正是栽在这里：用 cluster_size(4096) 去比对，差异点恰好落在
     *   byte 4088（= payload_bytes），前 4088 字节逐字节一致。
     *   教训：**载荷长度要用 owner（包 30）自述的 `payload_bytes`，不许自己拿 cluster_size 推。** */
    wc.payload   = (uint32_t)g_ctx.payload_bytes;
    wc.cluster_sectors = cluster_size / 512u;
    wc.block_base      = base + WIRE_70_BLOCK;
    wc.seg_count       = g_ctx.segment_count;
    if (wc.seg_count > WIRE_MAX_SEG) {
        wc.seg_count = WIRE_MAX_SEG;
    }
    for (s = 0u; s < wc.seg_count; s++) {
        wc.seg_start_lba[s]     = g_ctx.geometry.segments[s].start_lba;
        wc.seg_cluster_base[s]  = g_ctx.segment_cluster_base[s];
        wc.seg_cluster_count[s] = g_ctx.segment_cluster_count[s];
        stfs_vm_wprint_dec("WIRE 30 seg start_lba=", wc.seg_start_lba[s]);
        stfs_vm_wprint_dec("WIRE 30 seg cluster_base=", wc.seg_cluster_base[s]);
        stfs_vm_wprint_dec("WIRE 30 seg cluster_count=", wc.seg_cluster_count[s]);
    }

    ok70 = 1;
#if STFS_WIRING_WITH_70
    ok70 = wire_case_70(h, base, &wc);
#else
    stfs_vm_wprint("WIRE 70 SKIP vocabulary_conflict "
                   "(stfs_write_mode_t/stfs_subject_state_t duplicated by 70's public header)");
#endif
    ok60 = wire_case_60(h, base, &wc);

    rc = stfs_st_close(h);
    stfs_vm_wprint_dec("WIRE 30 close rc=", (uint64_t)(uint32_t)(-rc));
    if (ok70 != 0 && ok60 != 0) {
        stfs_vm_wprint("StFS-VM-WIRE OK");
        return 1;
    }
    stfs_vm_wprint("StFS-VM-WIRE FAIL");
    return 0;
}
