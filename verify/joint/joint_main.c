/*
 * joint_main.c — 环节1 首次合练（20 + 30 + 40）
 * ============================================================================
 * 归属：实现仓 `verify/joint/`（共享工程设施）。
 *
 * 这份测试把三个包**链进同一个二进制**（源集合由 verify/stfs_pkg.py 的
 * DependencyGraph 去重给出），在**同一份夹具镜像**上验证三件事：
 *
 *   J1  夹具 ↔ 包 20：L4 的 ledger_parse / boot_table_parse 读到的 == 夹具写下的
 *   J2  跨包不变量：40 只读挂载的 ledger 视图 == 20 解析结果 == 夹具事实；
 *      30 的默认几何与 30 在挂载中实际使用的几何一致；只读挂载**零写**
 *   J3  异常路径 · 主总账损坏：20 自愈式降级（OK + from_secondary），
 *      40 需显式允许降级（纪律三：不静默降级），降级后读到的是**副**份的值
 *   J4  异常路径 · 半写窗口：两份 txn_id 不一致必须可见（copies_differ）
 *   J5  异常路径 · 设备级注入：注入的超时经 30/40 栈传播为 STFS_ERR_TIMEOUT
 *   J6  30 位图路径（重建 / 登记 / 重扫 / 跨挂载采信）
 *   J6-a 数据簇 CRC 失败经 40 读栈**上浮失败位置**（协同文件 U2；分层校验）
 *   J7  副本地址三方一致：夹具事实 == 20 上报（v1.1.0 追加字段）== 容量推导（§14.5(b)）
 *   J8  环节2 入口包 `50` 接入：日志树直寻（读次数 = 层数+1，设备层与 50 计数两处都要对）
 *       + 总账降级如实上报 + 半写窗口两个观察面同时置位（20/30/40/50 四包链路）
 */

#include "safepath.h"
#include "stfs_disk_layout.h"
#include "storage.h"
#include "stfs_storage_layout.h"
#include "meta.h"
/* ★ 2026-11-13：40 的「表面收窄」把 stfs_meta_object_load / _reported 移进了 meta_internal.h
 *   （判定依据是"零**生产**消费者"）。本文件是**跨包合练夹具**，直接断言这两个函数的行为 ——
 *   它是"测试消费者"，不是生产消费者 ⇒ 按包内测试同一口径 include 内部头（先例：30 收窄后
 *   test_discard_s2.c 补 include storage_internal.h）。
 *   ⚠️ 若哪天这两个函数真要在生产路径上用，那是"接回公开头"的决定，不是在这里绕过。 */
#include "meta_internal.h"
#include "stfs_meta_layout.h"
#include "journal.h"
#include "stfs_fixture.h"

#include <stdio.h>

#if defined(__STDC_HOSTED__) && __STDC_HOSTED__
#  include <string.h>
#else
#  include <stddef.h>
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
#endif

/* ---------------------------------------------------------------- 测试框架 */

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (cond) {                                                            \
            g_pass++;                                                          \
        } else {                                                               \
            g_fail++;                                                          \
            printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                      \
    } while (0)

typedef void (*joint_fn)(void);

static void run_case(const char *name, joint_fn fn)
{
    int f0 = g_fail;
    printf("[ RUN  ] %s\n", name);
    fn();
    printf("[ %s ] %s\n", g_fail == f0 ? " OK " : "FAIL", name);
}

/* ---------------------------------------------------------------- 共享内存 */

/* 128 MiB 夹具镜像（静态，不占栈） */
static uint8_t g_image[STFS_FX_VOLUME_SECTORS * 512u];
static stfs_fx_volume_t g_vol;
static uint8_t g_cluster_scratch[65536];
/* 暂存区/读缓冲**必须按宏推导**，不得硬编码：
 * 40 的 `stfs_meta_volume_open` 会校验
 *   stage_bytes      >= STFS_META_STAGE_BYTES(payload)
 *   obj_scratch_bytes>= STFS_META_OBJ_SCRATCH_BYTES(payload)
 * 而两者都随 `STFS_META_OBJECT_MAX_CLUSTERS` 放大（该上限由 2 提到 128 以容纳
 * 满容量主体表这个跨簇连续对象）⇒ 写死 128 KiB 会让只读挂载直接
 * 返回 STFS_ERR_BUFFER_TOO_SMALL(-24)。此处与夹具簇大小 4096 配套。 */
static uint8_t g_stage[STFS_META_STAGE_BYTES(4096u)];
static uint8_t g_obj_scratch[STFS_META_OBJ_SCRATCH_BYTES(4096u)];
static stfs_safepath_v1_t g_sp;
static int g_built;
/* J6 用：30 的位图缓存必须 8 字节对齐（槽内存就是盘上记录）；uint64 数组天然对齐 */
static uint64_t g_bitmap_cache_words
    [(STFS_ST_BITMAP_CACHE_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES) / 8u];

/* ---------------------------------------------------------------- 助手 */

static void fx_build_once(void)
{
    if (g_built) {
        return;
    }
    if (stfs_fx_init(&g_vol, g_image, sizeof(g_image), 4096u) != STFS_OK) {
        printf("    夹具初始化失败\n");
        g_built = 1;
        return;
    }
    if (stfs_fx_build_minimal(&g_vol) != STFS_OK) {
        printf("    夹具构建失败\n");
    }
    stfs_fx_reset_counters(&g_vol);
    g_built = 1;
}

/** 复位到"健康的最小卷"状态（各用例互不影响）。 */
static void fixture_reset(void)
{
    fx_build_once();
    (void)stfs_fx_build_minimal(&g_vol);
    stfs_fx_reset_counters(&g_vol);
}

/** 用 30（storage）+ 40（meta）把夹具挂起来；返回 40 的返回码。 */
static stfs_status_t joint_mount(uint64_t mount_flags, stfs_meta_context_t *mctx,
                                 stfs_handle_t *out_vol, stfs_volume_info_t *info,
                                 stfs_meta_volume_status_t *st_out,
                                 uint32_t *writes_during_mount)
{
    stfs_volume_open_options_t opts;
    uint32_t w0;
    stfs_status_t rc;

    memset(mctx, 0, sizeof(*mctx));
    mctx->struct_size = (uint32_t)sizeof(*mctx);
    mctx->flags = 0u;

    /* —— 包 30 上下文（调用方提供内存，零分配纪律）—— */
    mctx->storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    mctx->storage.flags = STFS_ST_OPEN_NO_BITMAP;   /* 最小夹具无持久位图 */
    stfs_fx_mk_safe_ctx(&g_vol, &mctx->storage.safe);
    mctx->storage.cluster_scratch = g_cluster_scratch;
    mctx->storage.cluster_scratch_bytes = (uint32_t)sizeof(g_cluster_scratch);
    mctx->storage.cache_memory = NULL;
    mctx->storage.cache_slots = 0u;
    mctx->storage.partition_sectors = g_vol.sectors;
    mctx->storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    /* geometry.segment_count == 0 → 由 30 用默认几何推导（唯一推导点） */

    /* —— 包 40 上下文（暂存区与对象缓冲也由调用方给）—— */
    mctx->stage_memory = g_stage;
    mctx->stage_bytes = (uint32_t)sizeof(g_stage);
    mctx->obj_scratch = g_obj_scratch;
    mctx->obj_scratch_bytes = (uint32_t)sizeof(g_obj_scratch);

    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "fixture";           /* 设备已由 safe.device 绑定，此处仅作标识 */
    opts.flags = mount_flags;
    opts.features = 0u;
    opts.cluster_size = 0u;            /* 按总账记载 */

    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);

    w0 = g_vol.write_calls;
    rc = stfs_meta_volume_open(mctx, &opts, out_vol, info);
    if (writes_during_mount != NULL) {
        *writes_during_mount = g_vol.write_calls - w0;
    }
    if (st_out != NULL) {
        *st_out = mctx->status;
    }
    return rc;
}

/** 比对"40 的总账视图 v1 前缀" vs "夹具事实"。 */
static void check_view_vs_facts(const stfs_meta_ledger_view_t *lv,
                                const stfs_fx_facts_t *f, uint64_t txn_expect)
{
    CHECK(lv->version == f->version);
    CHECK(lv->cluster_size == f->cluster_size);
    CHECK(lv->boot_entry_count == f->boot_entry_count);
    CHECK(lv->txn_id == txn_expect);
    CHECK(lv->checkpoint_cluster == f->checkpoint_cluster);
    CHECK(lv->root_log_cluster == f->root_log_cluster);
    CHECK(lv->crossfile_start_cluster == f->crossfile_start_cluster);
    CHECK(lv->crossfile_clusters == f->crossfile_clusters);
    CHECK(lv->journal_total_bytes == f->journal_total_bytes);
    CHECK(lv->secondary_lba == f->secondary_lba);
    CHECK(lv->boot_table_lba == f->boot_table_lba);
    CHECK(lv->boot_table_backup_lba == f->boot_table_backup_lba);
}

/* ---------------------------------------------------------------- J1 */

static void case_j1_fixture_vs_l4(void)
{
    stfs_safe_context_t safe;
    stfs_safe_ledger_result_t lr;
    stfs_safe_boot_table_result_t bt;

    fixture_reset();
    stfs_fx_mk_safe_ctx(&g_vol, &safe);

    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&safe, &lr) == STFS_OK);
    CHECK(lr.from_secondary == 0u);
    CHECK(lr.version == g_vol.facts.version);
    CHECK(lr.cluster_size == g_vol.facts.cluster_size);
    CHECK(lr.boot_entry_count == g_vol.facts.boot_entry_count);
    CHECK(lr.txn_id == g_vol.facts.txn_primary);
    CHECK(lr.checkpoint_cluster == g_vol.facts.checkpoint_cluster);
    CHECK(lr.root_log_cluster == g_vol.facts.root_log_cluster);
    CHECK(lr.crossfile_start_cluster == g_vol.facts.crossfile_start_cluster);
    CHECK(lr.crossfile_clusters == g_vol.facts.crossfile_clusters);
    CHECK(lr.journal_total_bytes == g_vol.facts.journal_total_bytes);

    memset(&bt, 0, sizeof(bt));
    bt.struct_size = (uint32_t)sizeof(bt);
    CHECK(g_sp.boot_table_parse(&safe, &bt) == STFS_OK);
    CHECK(bt.from_secondary == 0u);
    CHECK(bt.entry_count == 1u);
    CHECK(bt.entries[0].lba == g_vol.facts.kernel_lba);
    CHECK(bt.entries[0].size_bytes == g_vol.facts.kernel_bytes);
    CHECK(bt.entries[0].crc32c == g_vol.facts.kernel_crc32c);
    CHECK(bt.entries[0].role == g_vol.facts.kernel_role);
    CHECK(bt.entries[1].role == STFS_BOOT_ROLE_UNUSED);
}

/* ---------------------------------------------------------------- J2 */

static void case_j2_cross_package_invariant(void)
{
    stfs_meta_context_t mctx;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_volume_info_t info;
    stfs_meta_volume_status_t st;
    stfs_st_geometry_t geo;
    stfs_safe_context_t safe;
    stfs_safe_ledger_result_t lr;
    stfs_status_t rc;
    uint32_t writes = 0u;
    uint64_t clusters_from_geo = 0u;

    fixture_reset();

    /* 30 的默认几何（引导默认；权威仍在总账，但几何只有这一份推导） */
    CHECK(stfs_st_geometry_default(g_vol.sectors, g_vol.cluster_size, &geo) == STFS_OK);
    CHECK(geo.segment_count >= 1u);
    CHECK(geo.bitmap_lba != 0u);
    CHECK(geo.partition_sectors == g_vol.sectors);

    rc = joint_mount(STFS_MOUNT_READ_ONLY, &mctx, &vol, &info, &st, &writes);
    printf("    （只读挂载返回码 %d，挂载期写调用 %u 次）\n", (int)rc, (unsigned)writes);
    CHECK(rc == STFS_OK);
    if (rc != STFS_OK) {
        return;
    }

    /* —— 跨包不变量 ①：40 读到的 == 夹具写下的 —— */
    check_view_vs_facts(&mctx.ledger, &g_vol.facts, g_vol.facts.txn_primary);
    CHECK(mctx.ledger.from_secondary == 0u);
    CHECK(mctx.ledger.primary_corrupt == 0u);
    CHECK(mctx.ledger.secondary_differ == 0u);

    /* —— 跨包不变量 ②：40 的视图 == 20 的解析结果（两个读取者必须一致）—— */
    stfs_fx_mk_safe_ctx(&g_vol, &safe);
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&safe, &lr) == STFS_OK);
    CHECK(mctx.ledger.txn_id == lr.txn_id);
    CHECK(mctx.ledger.cluster_size == lr.cluster_size);
    CHECK(mctx.ledger.checkpoint_cluster == lr.checkpoint_cluster);
    CHECK(mctx.ledger.root_log_cluster == lr.root_log_cluster);
    CHECK(mctx.ledger.crossfile_start_cluster == lr.crossfile_start_cluster);
    CHECK(mctx.ledger.crossfile_clusters == lr.crossfile_clusters);
    CHECK(mctx.ledger.journal_total_bytes == lr.journal_total_bytes);

    /* —— 跨包不变量 ③：30 在挂载中实际用的几何 == 默认几何 —— */
    CHECK(mctx.storage.segment_count == geo.segment_count);
    {
        uint32_t i;
        for (i = 0; i < geo.segment_count; i++) {
            clusters_from_geo += geo.segments[i].sectors / (uint64_t)(g_vol.cluster_size / 512u);
        }
    }
    CHECK(mctx.storage.cluster_count == clusters_from_geo);

    /* —— 只读语义：零写 + 只读可见 —— */
    CHECK(writes == 0u);
    CHECK(mctx.status.read_only == 1u);
    CHECK(mctx.status.mounted == 1u);
    CHECK(mctx.status.degraded == 0u);
    CHECK(mctx.status.copies_differ == 0u);
    CHECK(mctx.read_only == 1u);
    CHECK(vol != STFS_HANDLE_INVALID);

    CHECK(stfs_meta_volume_close(vol) == STFS_OK);
}

/* ---------------------------------------------------------------- J3 */

static void case_j3_primary_corrupt_degrade(void)
{
    stfs_meta_context_t mctx;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_volume_info_t info;
    stfs_meta_volume_status_t st;
    stfs_safe_context_t safe;
    stfs_safe_ledger_result_t lr;
    stfs_status_t rc;
    uint32_t writes = 0u;

    fixture_reset();
    /* 两份 txn 不同：降级后读到的是哪一份，一眼可辨 */
    CHECK(stfs_fx_set_txn(&g_vol, 0x2000ull, 0x1999ull) == STFS_OK);
    CHECK(stfs_fx_corrupt_primary(&g_vol) == STFS_OK);
    stfs_fx_reset_counters(&g_vol);

    /* ① 包 20（L4）是**自愈式**降级：返回 OK + from_secondary=1 */
    stfs_fx_mk_safe_ctx(&g_vol, &safe);
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&safe, &lr) == STFS_OK);
    CHECK(lr.from_secondary == 1u);
    CHECK(lr.txn_id == 0x1999ull);

    /* ② 包 40 不静默降级：未显式允许时挂载必须失败 */
    rc = joint_mount(STFS_MOUNT_READ_ONLY, &mctx, &vol, &info, &st, &writes);
    printf("    （未允许降级的挂载返回码 %d，期望 %d）\n", (int)rc,
           (int)STFS_ERR_LEDGER_PRIMARY_CORRUPT);
    CHECK(rc != STFS_OK);
    CHECK(rc == STFS_ERR_LEDGER_PRIMARY_CORRUPT);

    /* ③ 显式允许降级：挂载成功，且降级可见、读到的是副份 */
    rc = joint_mount(STFS_MOUNT_READ_ONLY | STFS_MOUNT_ALLOW_DOWNGRADE_SECONDARY,
                     &mctx, &vol, &info, &st, &writes);
    CHECK(rc == STFS_OK);
    if (rc == STFS_OK) {
        /* 挂载级契约（下游可观察面）：降级必须可见、且读到的是副份 */
        CHECK(mctx.status.degraded == 1u);
        CHECK(mctx.status.primary_corrupt == 1u);
        CHECK(mctx.status.read_only == 1u);
        CHECK(mctx.ledger.from_secondary == 1u);
        check_view_vs_facts(&mctx.ledger, &g_vol.facts, 0x1999ull);
        /*
         * 观察项 O-1（登记待裁定，不擅改别包冻结代码）：
         *   view.primary_corrupt 未随 from_secondary 一起置位，而挂载级
         *   status.primary_corrupt 已置位。两者的语义关系应由包 40 澄清
         *   （见 verify/joint/README.md 的观察项登记）。
         */
        if (mctx.ledger.primary_corrupt != 1u) {
            printf("    O-1 观察：view.primary_corrupt=%u 而 status.primary_corrupt=%u"
                   "（from_secondary=%u）\n",
                   (unsigned)mctx.ledger.primary_corrupt,
                   (unsigned)mctx.status.primary_corrupt,
                   (unsigned)mctx.ledger.from_secondary);
        }
        CHECK(writes == 0u);
        CHECK(stfs_meta_volume_close(vol) == STFS_OK);
    }
}

/* ---------------------------------------------------------------- J4 */

static void case_j4_half_write_window(void)
{
    stfs_meta_context_t mctx;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_volume_info_t info;
    stfs_meta_volume_status_t st;
    stfs_status_t rc;
    uint32_t writes = 0u;

    fixture_reset();
    /* 上半写窗口：主总账已提交、副总账还没跟上（两份 txn 不一致） */
    CHECK(stfs_fx_set_txn(&g_vol, 0x3000ull, 0x2FFFull) == STFS_OK);
    stfs_fx_reset_counters(&g_vol);

    rc = joint_mount(STFS_MOUNT_READ_ONLY, &mctx, &vol, &info, &st, &writes);
    printf("    （半写窗口下挂载返回码 %d，copies_differ=%u）\n",
           (int)rc, (unsigned)mctx.status.copies_differ);
    CHECK(rc == STFS_OK);
    if (rc == STFS_OK) {
        CHECK(mctx.ledger.txn_id == 0x3000ull);      /* 取较高的已提交份 */
        CHECK(mctx.ledger.secondary_differ == 1u);   /* 不一致必须可见 */
        CHECK(mctx.status.copies_differ == 1u);      /* 纪律三：不静默 */
        CHECK(mctx.status.degraded == 0u);           /* 不是降级，是"落后" */
        CHECK(writes == 0u);
        CHECK(stfs_meta_volume_close(vol) == STFS_OK);
    }
}

/* ---------------------------------------------------------------- J5 */

static void case_j5_device_injection(void)
{
    stfs_meta_context_t mctx;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_volume_info_t info;
    stfs_meta_volume_status_t st;
    stfs_status_t rc;
    uint32_t writes = 0u;

    /* ① 设备首次读失败（包 20 注入旋钮）→ 必须经 30/40 传播为 TIMEOUT */
    fixture_reset();
    g_vol.fail_next_reads = 1u;
    rc = joint_mount(STFS_MOUNT_READ_ONLY, &mctx, &vol, &info, &st, &writes);
    printf("    （注入首次读失败 → 挂载返回码 %d）\n", (int)rc);
    CHECK(rc == STFS_ERR_TIMEOUT);

    /* ② 设备到点掐断（延迟 > 100ms）→ 同样是 TIMEOUT，不是静默成功 */
    fixture_reset();
    g_vol.read_delay_ms = 250u;
    rc = joint_mount(STFS_MOUNT_READ_ONLY, &mctx, &vol, &info, &st, &writes);
    printf("    （注入读延迟 → 挂载返回码 %d）\n", (int)rc);
    CHECK(rc == STFS_ERR_TIMEOUT);

    /* ③ 复位后必须恢复正常（证明失败不是"环境坏了"） */
    fixture_reset();
    rc = joint_mount(STFS_MOUNT_READ_ONLY, &mctx, &vol, &info, &st, &writes);
    CHECK(rc == STFS_OK);
    if (rc == STFS_OK) {
        CHECK(stfs_meta_volume_close(vol) == STFS_OK);
    }
}

/* ---------------------------------------------------------------- J6 */

/**
 * J6 用：把包 30 直接开在共用夹具卷上（带位图缓存；flags 传 NO_BITMAP 可做对照）。
 *
 * 为什么不经 `joint_mount()`：那是 40 的挂载路径，且它固定用 `NO_BITMAP`
 * （J1~J5 的"只读零写"断言依赖这一点，不能改）。本助手只借用夹具的设备与几何默认，
 * **不改任何既有用例的行为**。
 */
static stfs_status_t st_open_fixture(uint32_t flags, stfs_st_context_t *ctx,
                                    stfs_handle_t *h)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->struct_size = (uint32_t)sizeof(*ctx);
    ctx->flags = flags;
    stfs_fx_mk_safe_ctx(&g_vol, &ctx->safe);
    ctx->cluster_scratch = g_cluster_scratch;
    ctx->cluster_scratch_bytes = (uint32_t)sizeof(g_cluster_scratch);
    ctx->cache_memory = (uint8_t *)g_bitmap_cache_words;
    ctx->cache_slots = STFS_ST_BITMAP_CACHE_SLOTS;
    /* ★2026-11-20（库改动跟进，Lead 派单）：30 层现在**库自证**——
     *   cache_memory != NULL 时要求 cache_bytes >= cache_slots × 分片记录，cache_bytes==0 直接拒。
     *   这正是今晚根因（驱动侧 cache_mem 恒 0 字节）在库侧的刹车：
     *   不传事实大小，就等于让库替我们背“0 字节缓冲”的锅。 */
    ctx->cache_bytes = (uint32_t)(ctx->cache_slots * (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    ctx->partition_sectors = g_vol.sectors;
    ctx->geometry.struct_size = (uint32_t)sizeof(ctx->geometry); /* segment_count=0 → 默认几何 */
    return stfs_st_open(ctx, h);
}

/**
 * J6  包 30 位图路径（在**共用夹具卷**上）：报告 §3.1「端到端异常路径」里 30 侧的那半。
 *
 * J1~J5 的合练挂载一律用 `STFS_ST_OPEN_NO_BITMAP`，所以坏道登记 / 位图重建 / 重扫
 * 这三条路径没进过合练。本条补上，且**不改 30 一行**（入口早已在 `storage.h` 导出），
 * 顺带把两条对 40/70 生效的契约钉在跨包环境里：
 *   ① "已格式化但空"的卷 ⇒ 位图**重建**且 `needs_rescan == 1`（可见，不是静默）；
 *   ② 重扫跑完一轮 ⇒ `needs_rescan` 自动归零（位图恢复可信），且已登记的坏道不被抹掉；
 *   ③ 跨挂载：同一世代（`epoch`）的位图分片被**采信**而不是再次重建。
 */
static void case_j6_bitmap_paths(void)
{
    stfs_st_context_t ctx;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_st_report_result_t rep;
    stfs_st_scan_options_t so;
    stfs_st_scan_result_t sr;
    stfs_st_shard_info_t sh;
    uint64_t bad_lba = 70000u + 4096u; /* 数据区内、避开内核文件与夹具元数据 */
    uint32_t isbad = 0u;
    uint32_t shard_index;
    stfs_status_t rc;

    fixture_reset();

    /* —— 打开：带位图（不设 NO_BITMAP）—— */
    rc = st_open_fixture(0u, &ctx, &h);
    CHECK(rc == STFS_OK);
    if (rc != STFS_OK) {
        return;
    }
    CHECK(ctx.bitmap_enabled == 1u);
    CHECK(ctx.bitmap_rebuilt > 0u);       /* 夹具无位图 ⇒ 重建（不是挂载失败） */
    CHECK(ctx.bitmap_needs_rescan == 1u); /* 契约①：重建必须可见"需重扫" */

    /* —— 坏道登记：写穿落盘 + 责任主体（分片）可见 —— */
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    CHECK(stfs_st_bad_sector_report(h, bad_lba, 1u, STFS_BADSECTOR_MARK_ONLY, &rep) ==
          STFS_OK);
    CHECK(rep.marked == 1u);
    CHECK(rep.affected_valid == 1u);
    CHECK(rep.affected_shard.kind == (uint32_t)STFS_SUBJECT_BAD_SECTOR_SHARD);
    CHECK(stfs_st_is_bad_sector(h, bad_lba, &isbad) == STFS_OK);
    CHECK(isbad == 1u);

    shard_index = (uint32_t)(bad_lba / STFS_STORAGE_BITMAP_COVER_SECTORS);
    memset(&sh, 0, sizeof(sh));
    sh.struct_size = (uint32_t)sizeof(sh);
    CHECK(stfs_st_shard_info(h, shard_index, &sh) == STFS_OK);
    CHECK(sh.valid == 1u);
    CHECK(sh.generation == 2u); /* 新片从 1 起，本次变更 → 2 */
    CHECK(sh.bad_count == 1u);

    /* —— 重扫：跑完一轮后"需重扫"收敛，可信状态恢复 —— */
    memset(&so, 0, sizeof(so));
    so.struct_size = (uint32_t)sizeof(so);
    so.from_lba = 0u;
    so.sectors = 4096u; /* 小范围：只证明机制与标记收敛，不扫整卷 */
    so.scratch = g_cluster_scratch;
    so.scratch_len = (uint32_t)sizeof(g_cluster_scratch);
    memset(&sr, 0, sizeof(sr));
    sr.struct_size = (uint32_t)sizeof(sr);
    CHECK(stfs_st_bad_sector_scan(h, &so, &sr) == STFS_OK);
    CHECK(sr.truncated == 0u);
    CHECK(ctx.bitmap_needs_rescan == 0u); /* 契约②：扫完即恢复"可信" */
    CHECK(stfs_st_is_bad_sector(h, bad_lba, &isbad) == STFS_OK);
    CHECK(isbad == 1u); /* 重扫不会抹掉已登记的事实 */

    CHECK(stfs_st_close(h) == STFS_OK);

    /* —— 跨挂载：同代位图被采信（不重建），登记事实与世代号都在 —— */
    rc = st_open_fixture(0u, &ctx, &h);
    CHECK(rc == STFS_OK);
    if (rc != STFS_OK) {
        return;
    }
    CHECK(ctx.bitmap_rebuilt == 0u);      /* 契约③：并没有再重建一次 */
    CHECK(ctx.bitmap_needs_rescan == 0u); /* 头部标志已随重扫同步落盘 */
    CHECK(stfs_st_is_bad_sector(h, bad_lba, &isbad) == STFS_OK);
    CHECK(isbad == 1u);
    memset(&sh, 0, sizeof(sh));
    sh.struct_size = (uint32_t)sizeof(sh);
    CHECK(stfs_st_shard_info(h, shard_index, &sh) == STFS_OK);
    CHECK(sh.generation == 2u); /* 世代号来自盘上记录，不是重建出的 1 */
    CHECK(stfs_st_close(h) == STFS_OK);

    /* —— 对照：显式 NO_BITMAP 时不启用位图（开关有效，不是"总开着"）—— */
    rc = st_open_fixture(STFS_ST_OPEN_NO_BITMAP, &ctx, &h);
    CHECK(rc == STFS_OK);
    if (rc == STFS_OK) {
        CHECK(ctx.bitmap_enabled == 0u);
        CHECK(stfs_st_close(h) == STFS_OK);
    }
}

/* ---------------------------------------------------------------- J6-a */

/*
 * J6-a 用的聚类缓冲（不借用 g_cluster_scratch：那份内存正被 40 的上下文持有）。
 * 64 KiB = 本夹具支持的最大簇大小。
 */
static uint8_t g_j6a_cluster[65536];

/**
 * 段内簇号 → 介质 LBA。**只用包 30 给出的几何**（段起点 + 段内偏移 × 每簇扇区），
 * 不复算布局公式、不碰 §15 的 `stfs_st_cluster_lba`（那是包内共享面）。
 */
static uint64_t j6a_cluster_lba(const stfs_st_geometry_t *geo, uint32_t cluster,
                                uint32_t cluster_sectors)
{
    return geo->segments[0].start_lba + (uint64_t)cluster * (uint64_t)cluster_sectors;
}

/** 按布局头组装一个合法对象头（测试侧独立构造，不用包 40 的构建助手——那是包内面）。 */
static void j6a_build_head(stfs_meta_object_head_t *head, uint32_t kind, uint64_t id,
                           uint32_t payload_len, uint32_t clusters)
{
    memset(head, 0, sizeof(*head));
    head->magic = STFS_META_OBJECT_MAGIC;
    head->struct_size = (uint32_t)sizeof(*head);
    head->version = STFS_META_FORMAT_VERSION;
    head->kind = kind;
    head->flags = STFS_META_OBJ_FLAG_NONE;
    head->id = id;
    head->gen = 1u;                       /* 世代号 0 是非法值 */
    head->epoch = 1u;
    head->payload_len = payload_len;
    head->cluster_count = clusters;
    head->crc32c = stfs_sp_crc32c((const uint8_t *)head,
                                  offsetof(stfs_meta_object_head_t, crc32c));
}

/**
 * J6-a  数据簇 CRC 失败经 40 读栈上浮**失败位置**（协同文件 U2 的底层侧那半）。
 *
 * 为什么需要它：J1~J5 只覆盖"挂载期"的读写，**数据簇上的对象读取**从未进过合练。
 * 包 30 校验载荷的簇头 CRC32C，失败时在 `stfs_st_io_result_t` 里回报 `bad_cluster`
 * 与 `bad_lba`；包 40 的职责是把这两个字段**原样带给上层**（否则 50 的修复与 B0 的
 * 只读诊断只知道"读失败"，无法定位该处理哪一块）。
 *
 * 本条钉住四件事：
 *   ① 正对照：合法对象**必须先读得出来**——否则后面的 CORRUPT 说明不了问题；
 *   ② 载荷簇 CRC 不符 → `CORRUPT` + `bad_cluster`/`bad_lba` 指向该簇（位置不丢）；
 *   ③ 分层校验：簇头 CRC**自洽**、但对象头 CRC 不符 → 仍须 `CORRUPT`（不是"读出来就算过"）；
 *   ④ 只读/诊断路径**零设备写**（不静默"修复"）；且便捷入口 `stfs_meta_object_load()`
 *      与可报告入口走同一实现（不复制路径）。
 *
 * 只用公开面：`meta.h` + `stfs_meta_layout.h`（布局头）+ `storage.h` **§1~14**。
 * 包 40 的 `stfs_meta_object_build()` / `stfs_meta_alloc_clusters()` 在 `meta_internal.h`
 * （包内面），本条**刻意不用**——夹具也没有分配器回调，对象位置由本条显式选定的自由簇给出。
 */
static void case_j6a_object_crc_reported(void)
{
    stfs_st_context_t sctx;
    stfs_handle_t sh = STFS_HANDLE_INVALID;
    stfs_meta_context_t mctx;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_volume_info_t info;
    stfs_meta_volume_status_t st;
    stfs_st_geometry_t geo;
    stfs_meta_object_head_t head;
    stfs_st_io_result_t io, wio;
    const uint8_t *payload = NULL;
    uint8_t content[8192];
    uint32_t clusters = 1u;
    uint32_t cluster = 100u;   /* 数据区内自由簇：避开夹具元数据（簇 1~11）与内核文件 */
    uint32_t spc;
    uint32_t payload_bytes;
    uint64_t lba, off;
    uint32_t writes_before;
    uint32_t head_fail_before;
    stfs_status_t rc;
    uint32_t i;

    fixture_reset();
    /*
     * ★判据（memcpy 边界，2026-11-10）：下面两处 memcpy 的**长度**是 g_vol.cluster_size，
     *   目的缓冲 g_j6a_cluster 按**最大**簇大小（65536）开。这一条把
     *   "上游一定 ≤ 65536"从**信念**变成**判据**：谁把簇上限放宽到这里，当场红，
     *   而不是让人每次去核 fixture_reset() 里那个初始化实参。
     */
    CHECK((uint64_t)g_vol.cluster_size <= (uint64_t)sizeof(g_j6a_cluster));
    if ((uint64_t)g_vol.cluster_size > (uint64_t)sizeof(g_j6a_cluster)) {
        return;
    }
    CHECK(stfs_st_geometry_default(g_vol.sectors, g_vol.cluster_size, &geo) == STFS_OK);
    CHECK(geo.segment_count >= 1u);
    if (geo.segment_count < 1u) {
        return;
    }
    spc = g_vol.cluster_size / 512u;
    CHECK((uint64_t)(cluster + clusters) * spc <= geo.segments[0].sectors);
    if ((uint64_t)(cluster + clusters) * spc > geo.segments[0].sectors) {
        return;
    }
    lba = j6a_cluster_lba(&geo, cluster, spc);
    off = lba * 512u;
    payload_bytes = g_vol.cluster_size - 8u;   /* 簇头 8 B */

    /* —— ① 造合法对象并经包 30 的公开写路径落盘（簇头 CRC 由 30 封）—— */
    memset(content, 0, sizeof(content));
    j6a_build_head(&head, STFS_META_OBJ_FILE, 7u, 600u, clusters);
    memcpy(content, &head, sizeof(head));
    for (i = 0u; i < 600u; i++) {
        content[STFS_META_OBJECT_HEAD_BYTES + i] = (uint8_t)(0xA5u ^ (uint8_t)i);
    }
    rc = st_open_fixture(STFS_ST_OPEN_NO_BITMAP, &sctx, &sh);
    CHECK(rc == STFS_OK);
    if (rc != STFS_OK) {
        return;
    }
    memset(&wio, 0, sizeof(wio));
    wio.struct_size = (uint32_t)sizeof(wio);
    CHECK(stfs_st_cluster_write(sh, (stfs_cluster_t)cluster, content, payload_bytes,
                                (uint32_t)STFS_ST_PURPOSE_NORMAL, &wio) == STFS_OK);
    CHECK(stfs_st_close(sh) == STFS_OK);

    /* —— ② 40 只读挂载在同一份夹具镜像上 —— */
    rc = joint_mount(STFS_MOUNT_READ_ONLY, &mctx, &vol, &info, &st, NULL);
    CHECK(rc == STFS_OK);
    if (rc != STFS_OK) {
        return;
    }
    head_fail_before = stfs_meta_stats(vol)->head_crc_failures;

    /* 正对照：此时对象合法 → 必须读得出来 */
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = stfs_meta_object_load_reported(&mctx, (stfs_cluster_t)cluster, clusters,
                                        (uint32_t)STFS_META_OBJ_FILE, &head, &payload, &io);
    CHECK(rc == STFS_OK);
    CHECK(head.kind == (uint32_t)STFS_META_OBJ_FILE);
    CHECK(head.id == 7u);
    CHECK(payload != NULL && payload[0] == 0xA5u);

    /* —— ③ 载荷簇 CRC 不符（改一字节、**不重封**）→ CORRUPT + 位置 —— */
    writes_before = g_vol.write_calls;
    memcpy(g_j6a_cluster, g_vol.image + off, g_vol.cluster_size);
    g_j6a_cluster[8u + STFS_META_OBJECT_HEAD_BYTES + 300u] ^= 0xFFu;
    memcpy(g_vol.image + off, g_j6a_cluster, g_vol.cluster_size);

    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = stfs_meta_object_load_reported(&mctx, (stfs_cluster_t)cluster, clusters,
                                        (uint32_t)STFS_META_OBJ_FILE, &head, &payload, &io);
    CHECK(rc == STFS_ERR_CORRUPT);
    CHECK(io.bad_cluster == cluster);         /* 上浮具体簇号 */
    CHECK(io.bad_lba == lba);                 /* 上浮具体 LBA */
    CHECK(stfs_meta_stats(vol)->head_crc_failures > head_fail_before);
    /* 便捷入口与可报告入口同一实现（不复制路径） */
    CHECK(stfs_meta_object_load(&mctx, (stfs_cluster_t)cluster, clusters,
                                (uint32_t)STFS_META_OBJ_FILE, &head, &payload) ==
          STFS_ERR_CORRUPT);
    /* 只读/诊断路径零设备写：从读失败到读失败，设备没被写过 */
    CHECK(g_vol.write_calls == writes_before);

    /* —— ④ 分层校验：簇头 CRC 自洽、对象头 CRC 不符 → 仍须 CORRUPT —— */
    memcpy(g_j6a_cluster, g_vol.image + off, g_vol.cluster_size);
    g_j6a_cluster[8u] ^= 0xFFu;               /* 对象头 magic 首字节（仍在载荷内） */
    stfs_st_cluster_seal(g_j6a_cluster, g_vol.cluster_size);   /* 重封簇头：让 30 放行 */
    memcpy(g_vol.image + off, g_j6a_cluster, g_vol.cluster_size);

    head_fail_before = stfs_meta_stats(vol)->head_crc_failures;
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = stfs_meta_object_load_reported(&mctx, (stfs_cluster_t)cluster, clusters,
                                        (uint32_t)STFS_META_OBJ_FILE, &head, &payload, &io);
    CHECK(rc == STFS_ERR_CORRUPT);
    CHECK(stfs_meta_stats(vol)->head_crc_failures > head_fail_before);

    CHECK(stfs_meta_volume_close(vol) == STFS_OK);
}

/* ---------------------------------------------------------------- J7 */

/**
 * J7  v1.1.0 副本地址：**夹具事实 == 20 上报 == 容量推导**（§14.5(b) 裁定的机械面）。
 *
 * 为什么需要它：`§14.5(b)` 的裁定是"同一格式版本内，盘上自描述值必须与推导规则一致，
 * 否则判损坏"。(a) 段把规则单点化后，20 的解析只做了**不依赖容量**的自洽校验
 * （对齐格点 / R2 关系 / 非零），"与容量推导一致"这一半**只能在这里验**——
 * 因为只有合练同时握有三样东西：夹具写下的字面量、20 上报的值、以及夹具卷容量。
 *
 * 钉四件事：
 *   ① 三种来源两两相等（夹具字面量 / 20 上报 / 由容量现场推导）；
 *   ② 40 的挂载视图消费了同一个值（不各自再算一遍）；
 *   ③ 降级路径（主总账损坏）上报的仍是**副份自己的**自描述地址；
 *   ④ 上报值与夹具的 R2 关系一致（副引导表 = 副总账 + 总账区扇区数）。
 */
static void case_j7_reported_addresses(void)
{
    stfs_meta_context_t mctx;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_volume_info_t info;
    stfs_meta_volume_status_t st;
    stfs_safe_context_t safe;
    stfs_safe_ledger_result_t lr;
    stfs_status_t rc;
    uint32_t writes = 0u;

    fixture_reset();
    stfs_fx_mk_safe_ctx(&g_vol, &safe);

    /* ① 只读解析：三种来源必须指出同一个副总账地址 */
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&safe, &lr) == STFS_OK);
    CHECK(lr.secondary_lba == g_vol.facts.secondary_lba);          /* 盘上自描述 == 夹具写下 */
    CHECK(lr.secondary_lba == stfs_layout_secondary_ledger_lba(g_vol.sectors)); /* == 容量推导 */
    CHECK(stfs_layout_secondary_ledger_usable(g_vol.sectors) == 1);
    CHECK(lr.boot_table_lba == g_vol.facts.boot_table_lba);
    CHECK(lr.boot_table_lba == (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA);
    CHECK(lr.boot_table_backup_lba == g_vol.facts.boot_table_backup_lba);
    CHECK(lr.boot_table_backup_lba == stfs_layout_boot_table_backup_lba(lr.secondary_lba));

    /* ② 40 只读挂载：视图里的副本地址必须来自同一处（不各自再算一遍） */
    rc = joint_mount(STFS_MOUNT_READ_ONLY, &mctx, &vol, &info, &st, &writes);
    CHECK(rc == STFS_OK);
    if (rc == STFS_OK) {
        CHECK(mctx.ledger.secondary_lba == lr.secondary_lba);
        CHECK(mctx.ledger.boot_table_lba == lr.boot_table_lba);
        CHECK(mctx.ledger.boot_table_backup_lba == lr.boot_table_backup_lba);
        CHECK(writes == 0u);
        CHECK(stfs_meta_volume_close(vol) == STFS_OK);
    }

    /* ③ 降级路径：主总账损坏后读到的是副份，其自描述地址仍须自洽且与推导值一致 */
    fixture_reset();
    CHECK(stfs_fx_corrupt_primary(&g_vol) == STFS_OK);
    stfs_fx_mk_safe_ctx(&g_vol, &safe);
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&safe, &lr) == STFS_OK);
    CHECK(lr.from_secondary == 1u);
    CHECK(lr.secondary_lba == stfs_layout_secondary_ledger_lba(g_vol.sectors));
    CHECK(lr.boot_table_backup_lba == stfs_layout_boot_table_backup_lba(lr.secondary_lba));
}

/* ---------------------------------------------------------------- J8 */

/* J8 用（4 KiB 簇；不占栈）。位图缓存必须 8 字节对齐——槽内存就是盘上记录。 */
#define J8_CLUSTER 4096u
#define J8_PAYLOAD (J8_CLUSTER - 8u)
/* 夹具写下的根日志区簇号，**照字面量断言**（理由见 `case_j8_journal_tree_and_degrade()` 顶部） */
#define J8_ROOT_CLUSTER_LITERAL 2u
static uint8_t g_j8_head[J8_PAYLOAD];
static uint8_t g_j8_jscratch[STFS_JOURNAL_SCRATCH_BYTES(J8_PAYLOAD)];
static uint8_t g_j8_st_scratch[J8_CLUSTER];
static uint64_t g_j8_bmp_words[(8u * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES) / 8u];
static stfs_meta_context_t g_j8_meta;

/**
 * J8 用：把 40 的上下文**直接绑到夹具**（不经 `joint_mount`）。
 *
 * 50 的总账探测/装载**不需要 40 处于已挂载状态**（它只经 `meta.h` 读总账），
 * 这条路径本身就是跨包事实：`50 → 40 的 ledger_load → 20 的 ledger_parse`。
 */
static void j8_bind_meta(void)
{
    stfs_safepath_v1_t sp;

    memset(&g_j8_meta, 0, sizeof(g_j8_meta));
    g_j8_meta.struct_size = (uint32_t)sizeof(g_j8_meta);
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    CHECK(stfs_sp_get_safepath_v1(&sp) == STFS_OK);
    g_j8_meta.safepath = sp;
    stfs_fx_mk_safe_ctx(&g_vol, &g_j8_meta.storage.safe);
    g_j8_meta.storage.partition_sectors = g_vol.sectors;
}

/** J8 用：打开 50 的日志层（root 取自总账 ⇒ 必须经 40 + 20 读总账）。 */
static stfs_status_t j8_open(stfs_journal_context_t *jctx, uint32_t flags)
{
    stfs_journal_open_options_t o;

    memset(jctx, 0, sizeof(*jctx));
    jctx->struct_size = (uint32_t)sizeof(*jctx);
    jctx->meta = &g_j8_meta;
    stfs_fx_mk_safe_ctx(&g_vol, &jctx->storage.safe);
    jctx->storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    jctx->storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    jctx->storage.geometry.cluster_size = J8_CLUSTER;
    jctx->storage.geometry.segment_count = 0u;   /* 交给包 30 的唯一推导 */
    jctx->storage.cache_memory = (uint8_t *)g_j8_bmp_words;
    jctx->storage.cache_slots = 8u;
    /* ★2026-11-20（同 445 行）：必须给出**事实大小**，否则 30 层按 cache_bytes==0 直接拒。 */
    jctx->storage.cache_bytes = (uint32_t)(jctx->storage.cache_slots * (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    jctx->storage.cluster_scratch = g_j8_st_scratch;
    jctx->storage.cluster_scratch_bytes = J8_CLUSTER;
    jctx->scratch = g_j8_jscratch;
    jctx->scratch_bytes = (uint32_t)sizeof(g_j8_jscratch);

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.flags = flags;
    o.cluster_size = J8_CLUSTER;
    o.root_cluster = 0u;                          /* 0 = 取总账（ctx->meta 必须非 NULL） */
    return stfs_journal_open(jctx, &o);
}

/** J8 用：建一个日志区（本包自己的格式 API，写盘经包 30）。 */
static int j8_make_area(stfs_journal_context_t *jctx, stfs_cluster_t cluster,
                        uint32_t folder_id, uint32_t parent_folder_id,
                        uint32_t parent_slot, uint32_t log_clusters, uint32_t layer)
{
    stfs_journal_head_init_options_t init;

    memset(&init, 0, sizeof(init));
    init.struct_size = (uint32_t)sizeof(init);
    init.layer = layer;
    init.folder_id = folder_id;
    init.parent_folder_id = parent_folder_id;
    init.parent_slot = parent_slot;
    init.log_clusters = log_clusters;
    init.entry_area_clusters = 1u;
    init.data_cluster = 0u;
    init.data_clusters = log_clusters - 1u;
    init.generation = 1u;
    if (stfs_journal_head_init(g_j8_head, J8_PAYLOAD, &init) != STFS_OK) {
        return 0;
    }
    return stfs_journal_head_write(jctx, cluster, g_j8_head, J8_PAYLOAD) == STFS_OK;
}

/** J8 用：在父日志区追加一条指向 `child` 的条目；返回槽位（失败 0xFFFFFFFF）。
 *  `len_clusters` 必须与**子区头的 `log_clusters`** 一致——50 的结构链自校验会核对这一点
 *  （不一致返回 CORRUPT；这一条在写 J8 时就真的抓到了硬编长度）。 */
static uint32_t j8_add_child(stfs_journal_context_t *jctx, stfs_cluster_t parent,
                             stfs_cluster_t child, uint32_t len_clusters)
{
    stfs_journal_parent_entry_t e;
    uint32_t slot = 0u;

    memset(&e, 0, sizeof(e));
    e.child_cluster = child;
    e.length_clusters = len_clusters;
    e.state = (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL;
    e.type = (uint8_t)STFS_JOURNAL_ENTRY_TYPE_NORMAL;
    if (stfs_journal_entry_append(jctx, parent, &e, &slot) != STFS_OK) {
        return 0xFFFFFFFFu;
    }
    return slot;
}

/**
 * J8  环节2 入口包接入合练：**日志树直寻 + 总账降级链**（跨 20/30/40/50 四包）。
 *
 * 为什么必须在合练里再钉一次：50 的包内测试已覆盖首步四条，但那是在**它自己的上下文**里；
 * 本条把链路接到**共用夹具 + 40 的总账事实**上，钉住三件只有跨包才看得见的事：
 *
 *   ① **直寻的读次数**：`50 → 40 读总账取根（root_log_cluster）→ 逐层直寻`。
 *      定位深度 d 的读次数必须是 `d + 1`（根一次 + 每条边一次），且**与日志规模无关**
 *      ——每个日志区里都塞了无关条目，退化成扫描就会超标。设备层计数（夹具）与
 *      50 自己的计数**两处都要对**：前者证"没有偷偷多读"，后者证"统计没撒谎"。
 *   ② **降级如实上报**：主总账损坏后，未显式同意 → `LEDGER_PRIMARY_CORRUPT` **且报告已填好**
 *      （来源＝副、原因＝主副本损坏、`degraded == 1`）；显式同意 → 可用但**来源仍是副**。
 *      与包 40 的挂载闸门**同一口径**（纪律三：不静默降级）。
 *   ③ **半写窗口的两个观察面同时置位**：40 的挂载视图 `secondary_differ` 与
 *      50 的报告 `copies_differ` 必须**同时**为 1（O-1 那类"同一事实两个观察面"的复查）。
 */
static void case_j8_journal_tree_and_degrade(void)
{
    stfs_journal_context_t jctx;
    stfs_journal_location_t loc;
    stfs_journal_step_t steps[3];
    stfs_journal_probe_options_t po;
    stfs_journal_recovery_report_t rep;
    const stfs_journal_stats_t *jst;
    stfs_cluster_t root, child, grand;
    uint32_t slot_root_child = 0xFFFFFFFFu;
    uint32_t slot_child_grand = 0xFFFFFFFFu;
    uint32_t writes0;
    uint32_t i;
    stfs_status_t rc;

    fixture_reset();
    j8_bind_meta();
    /*
     * 夹具**刻意用字面量**写下根日志区簇号（测试侧独立复算，见 `fixtures/README.md`）。
     * 这里也按字面量断言，而**不是**读 `facts.root_log_cluster` 当期望——否则"建树位置"
     * 与"期望值"来自同一个源，一起漂，本条就没有牙（写这段时的第一次变异探针正是这样漏过去的）。
     * 于是两个方向都被钉住：① 夹具自描述漂了 → 下面第二条 CHECK 红；
     * ② 50 没真的从总账取根 → 第一条 CHECK 红。
     */
    root = (stfs_cluster_t)J8_ROOT_CLUSTER_LITERAL;

    /* —— ① 建一棵两层日志树（每层先塞 6 条无关条目，让"不扫描"有意义）—— */
    rc = j8_open(&jctx, 0u);
    CHECK(rc == STFS_OK);
    if (rc != STFS_OK) {
        return;
    }
    CHECK(jctx.root_cluster == root);          /* 根确实取自总账（50→40→20） */
    CHECK(g_vol.facts.root_log_cluster == J8_ROOT_CLUSTER_LITERAL); /* 夹具自描述与之一致 */
    CHECK(jctx.recovery.source == STFS_JOURNAL_SOURCE_PRIMARY);
    CHECK(jctx.recovery.degraded == 0u);

    child = (stfs_cluster_t)(root + 8u + 1u);
    grand = (stfs_cluster_t)(child + 8u + 1u);
    CHECK(j8_make_area(&jctx, root, 100u, 0u, 0u, 8u, STFS_JOURNAL_LAYER_TOP) != 0);
    for (i = 0u; i < 6u; i++) {
        CHECK(j8_add_child(&jctx, root, 4095u, 1u) == i);   /* 无关条目（空哨兵簇） */
    }
    slot_root_child = j8_add_child(&jctx, root, child, 8u);
    CHECK(slot_root_child == 6u);
    CHECK(j8_make_area(&jctx, child, 101u, 100u, slot_root_child, 8u,
                       STFS_JOURNAL_LAYER_BOTTOM) != 0);
    for (i = 0u; i < 6u; i++) {
        CHECK(j8_add_child(&jctx, child, 4095u, 1u) == i);
    }
    slot_child_grand = j8_add_child(&jctx, child, grand, 8u);
    CHECK(slot_child_grand == 6u);
    CHECK(j8_make_area(&jctx, grand, 102u, 101u, slot_child_grand, 8u,
                       STFS_JOURNAL_LAYER_BOTTOM) != 0);

    /* depth 0：定位根自身 ⇒ 恰好 1 次读 */
    stfs_fx_reset_counters(&g_vol);
    memset(&loc, 0, sizeof(loc));
    loc.struct_size = (uint32_t)sizeof(loc);
    CHECK(stfs_journal_locate(&jctx, NULL, 0u, &loc) == STFS_OK);
    CHECK(loc.folder_id == 100u);
    CHECK(loc.log_cluster == root);
    CHECK(loc.head_reads == 1u);
    CHECK(g_vol.read_calls == 1u);

    /* depth 1 / 2：读次数 = 层数 + 1，且与"每层 7 条条目"无关 */
    memset(steps, 0, sizeof(steps));
    steps[0].slot = slot_root_child;
    steps[0].expect_folder_id = 101u;
    stfs_fx_reset_counters(&g_vol);
    memset(&loc, 0, sizeof(loc));
    loc.struct_size = (uint32_t)sizeof(loc);
    rc = stfs_journal_locate(&jctx, steps, 1u, &loc);
    printf("    （depth 1 locate 返回 %d）\n", (int)rc);
    CHECK(rc == STFS_OK);
    CHECK(loc.depth == 1u);
    CHECK(loc.log_cluster == child);
    CHECK(loc.folder_id == 101u);
    CHECK(loc.head_reads == 2u);
    CHECK(loc.entry_reads == 0u);      /* 内联条目：零额外读 */
    CHECK(loc.spill_levels == 0u);
    CHECK(g_vol.read_calls == 2u);     /* 设备层也没有多读 */

    steps[1].slot = slot_child_grand;
    steps[1].expect_folder_id = 102u;
    stfs_fx_reset_counters(&g_vol);
    memset(&loc, 0, sizeof(loc));
    loc.struct_size = (uint32_t)sizeof(loc);
    rc = stfs_journal_locate(&jctx, steps, 2u, &loc);
    printf("    （depth 2 locate 返回 %d）\n", (int)rc);
    CHECK(rc == STFS_OK);
    CHECK(loc.depth == 2u);
    CHECK(loc.log_cluster == grand);
    CHECK(loc.folder_id == 102u);
    CHECK(loc.head_reads == 3u);
    CHECK(g_vol.read_calls == 3u);

    /* 锚点不符（目录项给错文件夹 ID）→ NOT_FOUND，不得"定位成功" */
    steps[1].expect_folder_id = 999u;
    CHECK(stfs_journal_locate(&jctx, steps, 2u, &loc) == STFS_ERR_NOT_FOUND);
    steps[1].expect_folder_id = 102u;

    /* 观测计数可读（不是"仅测试可见"的旁路统计） */
    jst = stfs_journal_stats((stfs_handle_t)(uintptr_t)&jctx);
    CHECK(jst != NULL);
    if (jst != NULL) {
        CHECK(jst->head_reads >= 6u);
        CHECK(jst->locates >= 3u);       /* 3 次成功的定位（NOT_FOUND 那次不计） */
        CHECK(jst->located_steps >= 3u);
    }
    stfs_journal_close(&jctx);

    /* —— ② 降级链：未同意 → 明确拒绝且报告已填好；同意 → 可用但来源仍是副 —— */
    memset(&po, 0, sizeof(po));
    po.struct_size = (uint32_t)sizeof(po);
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    stfs_fx_reset_counters(&g_vol);
    CHECK(stfs_journal_ledger_probe(&g_j8_meta, &po, &rep) == STFS_OK);
    CHECK(rep.valid == 1u);
    CHECK(rep.source == STFS_JOURNAL_SOURCE_PRIMARY);
    CHECK(rep.reason == STFS_JOURNAL_REASON_NONE);
    CHECK(rep.degraded == 0u);
    CHECK(rep.root_log_cluster == root);
    CHECK(g_vol.write_calls == 0u);            /* 探测零设备写 */

    CHECK(stfs_fx_corrupt_primary(&g_vol) == STFS_OK);
    po.consent_degrade = 0u;
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    CHECK(stfs_journal_ledger_probe(&g_j8_meta, &po, &rep) ==
          STFS_ERR_LEDGER_PRIMARY_CORRUPT);              /* 未同意：不放行 */
    CHECK(rep.valid == 1u);                              /* 但报告仍有效 */
    CHECK(rep.source == STFS_JOURNAL_SOURCE_SECONDARY);  /* 绝不报成主 */
    CHECK(rep.reason == STFS_JOURNAL_REASON_PRIMARY_CORRUPT);
    CHECK(rep.degraded == 1u);
    CHECK(rep.root_log_cluster == root);

    po.consent_degrade = 1u;
    CHECK(stfs_journal_ledger_probe(&g_j8_meta, &po, &rep) == STFS_OK);
    CHECK(rep.source == STFS_JOURNAL_SOURCE_SECONDARY);  /* 同意不改变"来源是副" */
    CHECK(rep.degraded == 1u);

    /* 装载路径同口径：未同意拒绝装载，同意后可用且报告仍是降级事实 */
    CHECK(j8_open(&jctx, 0u) == STFS_ERR_LEDGER_PRIMARY_CORRUPT);
    CHECK(jctx.state == STFS_JOURNAL_STATE_CLOSED);
    CHECK(jctx.recovery.degraded == 1u);
    rc = j8_open(&jctx, STFS_JOURNAL_OPEN_ALLOW_DEGRADE);
    CHECK(rc == STFS_OK);
    if (rc == STFS_OK) {
        CHECK(jctx.root_cluster == root);
        jst = stfs_journal_stats((stfs_handle_t)(uintptr_t)&jctx);
        CHECK(jst != NULL);
        CHECK(stfs_journal_recovery((stfs_handle_t)(uintptr_t)&jctx) != NULL);
        stfs_journal_close(&jctx);
    }

    /* —— ③ 半写窗口：40 的视图与 50 的报告**同时**置位 —— */
    fixture_reset();
    CHECK(stfs_fx_set_txn(&g_vol, 0x3000ull, 0x2FFFull) == STFS_OK);
    {
        stfs_meta_context_t mctx;
        stfs_handle_t vol = STFS_HANDLE_INVALID;
        stfs_volume_info_t info;
        stfs_meta_volume_status_t st;
        uint32_t writes = 0u;

        j8_bind_meta();
        memset(&po, 0, sizeof(po));
        po.struct_size = (uint32_t)sizeof(po);
        po.consent_degrade = 0u;
        memset(&rep, 0, sizeof(rep));
        rep.struct_size = (uint32_t)sizeof(rep);
        CHECK(stfs_journal_ledger_probe(&g_j8_meta, &po, &rep) == STFS_OK);
        CHECK(rep.copies_differ == 1u);                    /* 50 的观察面 */
        CHECK(rep.reason == STFS_JOURNAL_REASON_COPIES_DIFFER);
        CHECK(rep.degraded == 0u);                         /* 不一致 ≠ 降级 */

        CHECK(joint_mount(STFS_MOUNT_READ_ONLY, &mctx, &vol, &info, &st, &writes) == STFS_OK);
        CHECK(mctx.ledger.secondary_differ == 1u);         /* 40 的观察面 */
        CHECK(mctx.status.copies_differ == 1u);
        CHECK(writes == 0u);
        CHECK(stfs_meta_volume_close(vol) == STFS_OK);
    }
    writes0 = g_vol.write_calls;
    CHECK(writes0 == 0u);
}

/* ---------------------------------------------------------------- main */

int main(void)
{
    if (stfs_sp_get_safepath_v1(&g_sp) != STFS_OK) {
        printf("vtable 构造失败\n");
        return 1;
    }

    run_case("J1  夹具 ↔ 包 20（L4 读到的 == 夹具写下的）", case_j1_fixture_vs_l4);
    run_case("J2  跨包不变量（40 只读挂载 == 20/30 的写入与推导，零写）",
             case_j2_cross_package_invariant);
    run_case("J3  主总账损坏：20 自愈降级 / 40 需显式允许", case_j3_primary_corrupt_degrade);
    run_case("J4  半写窗口：两份 txn 不一致必须可见", case_j4_half_write_window);
    run_case("J5  设备级注入：超时经 30/40 栈传播", case_j5_device_injection);
    run_case("J6  30 位图路径（重建 / 登记 / 重扫 / 跨挂载采信）", case_j6_bitmap_paths);
    run_case("J6-a 数据簇 CRC 失败经 40 读栈上浮失败位置（U2）",
             case_j6a_object_crc_reported);
    run_case("J7  副本地址：夹具事实 == 20 上报 == 容量推导（v1.1.0）",
             case_j7_reported_addresses);
    run_case("J8  日志树直寻 + 总账降级链（50 接入；20/30/40/50 四包）",
             case_j8_journal_tree_and_degrade);

    printf("\n==== 合练检查通过 %d 项，失败 %d 项 ====\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
