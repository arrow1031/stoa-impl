/*
 * uefi_journal.c — **40 / 50 的真机取证**：在真 OVMF + 真 StFS 镜像上把
 *                  「40 读总账 → 50 开日志 → 检查点推进 → 逐点中断 → 续作 → 重放核树」
 *                  跑起来，并**实测重放/检查点的墙钟耗时**（`AC-50.10` 的标定落点）。
 * ============================================================================
 * 归属：`tools/vm/`（共享工程工具，底层/协调）。不是任何包的交付面。
 *
 * 为什么需要它：`40`（元数据引擎）与 `50`（日志体系与恢复）各自用例全绿，但**从未在
 * 真固件上跑过**。由此 `AC-50.10`（断电后重放计时 `≤ 60s / ≤ 180s`）只有**内存夹具**
 * 证据（实测 `0.00s`），上界在本规模下不可能被触发。本文件把这条链搬到真机：
 *
 *   真 StFS 卷（L1 工具 `format` 出来的 vol.img）
 *     → 30 打开存储（`stfs_journal_open` 内部的 `stfs_st_open`，真卷、真簇读写）
 *     → 40 读总账（`stfs_meta_ledger_load`）拿卷级事实；再真挂一次只读卷（`stfs_meta_volume_open`）
 *     → 50 打开日志（`stfs_journal_open`，root 取自总账 = 跨包路径 50→40→20）
 *     → 50 用**公开格式 API** 在真卷上建一棵三节点日志树（`head_init`/`entry_append`）
 *     → 50 直寻（`locate`）+ 检查点推进（`checkpoint_step`）+ **注入中断 → 续作**
 *     → 50 重放（`replay_timed`）并核树自洽（`tree_consistent`：无悬空 / 无环 / 世代不倒退）
 *     → **真实耗时**：`BootServices.Stall(10 ms)` 当量尺标定固件侧的 ACPI PM 定时器
 *        （I/O 端口 0x608），再用它量重放与检查点的墙钟微秒数。
 *
 * 负对照（**每一个都必须能红**；这是本文件存在的主要理由）：
 *   ① 悬空引用：子区头记录的 `parent_folder_id` 写成不存在的文件夹 ⇒ `dangling ≥ 1`
 *   ② 重复引用（环）：两个同 ID 文件夹各有一条条目指向同一个子区 ⇒ `cycles ≥ 1`，
 *      且**悬空与世代倒退必须仍为 0**（针对性：只让"无环"这一项出错）
 *   ③ 世代倒退：只抬根本身世代（走公开的 `head_patch_layer`）⇒ `generation_regress ≥ 1`
 *   ④ 重放诚实：检查点层序表建好后，把根条目区一条条目的**校验字节**改掉（并重算头记录
 *      CRC，使头记录本身仍自洽）⇒ 重放必须 `entries_rejected ≥ 1` 且 `tree_ok == 0`，
 *      **不许静默吞掉坏条目**
 *   ⑤ 边界：中断点下标 ≥ `STFS_JOURNAL_CHECKPOINT_STEP_MAX` ⇒ 必须 `INVALID_ARG`（不静默截断）
 *
 * 输出纪律：**只打印 ASCII**（探针的 ConOut 包装是"逐字节拓宽"，非 ASCII 会乱码，
 * 宿主脚本就按标记判不了）。
 * 内存纪律：**零动态分配**——所有缓冲是静态数组（尺寸按 4 KiB 簇档算死）。
 * 头文件纪律：只 include 公开头（`safepath.h` / `storage.h` / `meta.h` / `journal.h`）；
 * `meta_internal.h` 与 `storage.h` 的包内共享节一律不碰。
 */

#include "safepath.h"
#include "storage.h"
#include "meta.h"
#include "journal.h"

/* 打印与时钟由探针提供（复用它的 ConOut；时钟来自 BootServices） */
extern void stfs_vm_wprint(const char *s);
extern void stfs_vm_wprint_dec(const char *tag, uint64_t v);
extern int  stfs_vm_stall_us(uint64_t microseconds);
extern int  stfs_vm_monotonic(uint64_t *out);

/* **故障注入面**（归测试器具，见交付说明 §「注入面设计」）：由探针的块设备包装层提供，
 * 对 `[lba_lo, lba_hi)` 这个**块号区间**的读返回 `EFI_DEVICE_ERROR`（写路径不受影响）。
 * 包 20 一字未动——注入发生在 20 拿到的那个 `EFI_BLOCK_IO_PROTOCOL` 指针上。 */
extern void     stfs_vm_io_fault_arm(uint64_t lba_lo, uint64_t lba_hi);
extern void     stfs_vm_io_fault_disarm(void);
extern uint64_t stfs_vm_io_fault_hits(void);
extern uint64_t stfs_vm_io_reads(void);
extern uint64_t stfs_vm_io_sectors(void);
extern void     stfs_vm_io_reset(void);
extern uint64_t stfs_vm_io_block_sectors(void);

#define JFAIL(msg)                                                             \
    do {                                                                       \
        stfs_vm_wprint("WIRE 50 FAIL " msg);                                    \
        return 0;                                                              \
    } while (0)

/* ---------------------------------------------------------------- 常量 */

#define J_CLUSTER_SIZE   4096u
#define J_PAYLOAD        (J_CLUSTER_SIZE - 8u)   /* 簇头 8 B 不在载荷路径上（30 的自述） */
#define J_AREA_CLUSTERS  8u                      /* 每个日志区 8 簇（与 L1 工具的根区同档） */
/* 日志区起始簇（卷内簇号，由 30 的簇号寻址；避开元数据区、内核与接线临时区） */
#define J_CHILD_CLUSTER  1024u
#define J_GRAND_CLUSTER  1056u
#define J_DUP_CLUSTER    1088u
#define J_SHARED_CLUSTER 1120u
/* 根条目区里指向第一个子区的槽位（前两条是"已回收子树"的填充条目，不该被下探） */
#define J_ROOT_SLOT      2u
#define J_DUP_SLOT       3u
#define J_FILLER_CLUSTER 4095u
#define J_FOLDER_ROOT    1u    /* L1 工具的 format 把根文件夹定为 1 */
#define J_FOLDER_CHILD   101u
#define J_FOLDER_GRAND   102u
#define J_FOLDER_SHARED  103u

/* —— AC-50.10 的**规模点**（本轮新增）：宽条目区（跨出头簇内联容量）——
 * 4 KiB 簇的条目布局（**不写第二份常量**：直接调 50 的布局宏推导；批 B9 ③ 条目宽 15 B）：
 * 头簇内联容量 = (4088−128−4)/15 = **263**；溢出簇每簇容量 = 4088/15 = **272**。
 * 故条目区 **3** 簇时总容量 = 263 + 272×2 = **807**。
 * 三个规模点都落在同一个区里，靠 `entry_append` **逐条长大**（120 → 500 → 600），
 * 于是"耗时 vs 簇读数"的锚点来自同一形状、同一介质，只差规模。 */
#define J_WIDE_CLUSTER     3000u
#define J_WIDE_ENTRY_AREA  3u
#define J_WIDE_INLINE                                                             \
    ((uint32_t)STFS_JOURNAL_INLINE_CAPACITY(J_PAYLOAD, STFS_JOURNAL_ENTRY_AREA_OFFSET, \
                                            STFS_JOURNAL_PARENT_ENTRY_BYTES))
#define J_WIDE_PER_CLUSTER                                                        \
    ((uint32_t)STFS_JOURNAL_ENTRIES_PER_CLUSTER(J_PAYLOAD,                         \
                                                STFS_JOURNAL_PARENT_ENTRY_BYTES))
#define J_WIDE_CAPACITY                                                           \
    (J_WIDE_INLINE + (J_WIDE_ENTRY_AREA - 1u) * J_WIDE_PER_CLUSTER)
#define J_SCALE_N1         120u
#define J_SCALE_N2         500u
#define J_SCALE_N3         600u
#define J_FOLDER_WIDE      106u

/* —— AC-50.11 的**分片恢复用例**（本轮新增）：两棵子树分落两个物理区域 ——
 * 区域 0 = 簇 [0,1024)（根区），区域 1 = 簇 [1024,2048)（A/B 子树），
 * 区域 2 = 簇 [2048,7703)（C/D 子树 + 宽条目区）。
 * "整片不可读"时：只丢**该区域**的日志，其余区域的条目必须**逐条在册**。 */
#define J_SHARD_C_CLUSTER  2048u
#define J_SHARD_D_CLUSTER  2080u
#define J_FOLDER_C         104u
#define J_FOLDER_D         105u
#define J_ZONE0_CLUSTERS   1024u
#define J_ZONE1_CLUSTERS   1024u
#define J_ZONE2_CLUSTERS   5655u   /* 2048 .. 7702：段 A 的簇空间尾部（只用于 zone_of 判定） */
#define J_ZONE_COUNT       3u
#define J_SHARD_REGION     1u      /* 正例的"整片不可读"目标区域 */
#define J_SHARD_WIDE_CL    2048u   /* 放宽注入时：簇 [0, 2×1024) —— 根区也一起坏 */

/* ACPI PM_TMR：QEMU q35 的 ACPI 定时器（I/O 端口 0x608），规范频率 3579545 Hz */
#define J_PM_TMR_PORT          0x608u
#define J_CALIB_US             10000u            /* 校准窗：Stall 10 ms */
#define J_SPEC_TICKS_PER_CALIB 35795u            /* 3579545 * 10000 / 1000000 */
/* 回绕补偿的量程（收尾批 E 项）：PM_TMR 是 24 位自由运行计数器 ⇒ 跨边界时
 * ticks = (2^24 − t0) + t1。只对 `clock kind == 1` 成立；`kind == 2` 的
 * GetNextMonotonicCount 是固件的 64 位单调计数器，**不回绕** ⇒ 读数变小属异常，
 * 绝不用 24 位公式硬凑一个假值。定义放在这里：`j_clock_init()` 也要打印它。 */
#define J_PM_TMR_MODULO ((uint64_t)1u << 24)

/* ---------------------------------------------------------------- 静态内存（零分配） */

static uint8_t  g_st_scratch[J_CLUSTER_SIZE + 64u];  /* 30 的簇工作区 */
static uint64_t g_bmp[(STFS_ST_BITMAP_CACHE_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES) / 8u];
static uint8_t  g_jscratch[STFS_JOURNAL_SCRATCH_BYTES(J_PAYLOAD)]; /* 50 的工作缓冲 */
static uint8_t  g_head[J_PAYLOAD];                   /* 头记录原始字节工作区 */
static uint8_t  g_stage[STFS_META_STAGE_BYTES(J_PAYLOAD)];         /* 40 的暂存区 */
static uint8_t  g_obj[STFS_META_OBJ_SCRATCH_BYTES(J_PAYLOAD)];     /* 40 的对象读缓冲 */
static stfs_meta_context_t    g_mmeta;               /* 40：真挂一次只读卷用 */
static stfs_meta_context_t    g_jmeta;               /* 40：借给 50 做总账探测用 */
static stfs_journal_context_t g_jctx;                /* 50：日志层上下文 */

static uint32_t g_pm_calib;      /* 校准窗内的 PM 滴答数 */
static uint64_t g_mo_calib;      /* 校准窗内的单调计数 */
static uint32_t g_clock_kind;    /* 1 = ACPI PM 定时器；2 = GetNextMonotonicCount；0 = 无 */
static uint32_t g_fail_40;       /* 40 侧不通过时置 1（仍继续跑 50 的核心链） */

/* ---------------------------------------------------------------- 小工具 */

static void j_z(void *p, uint32_t n)
{
    uint8_t *b = (uint8_t *)p;
    uint32_t i;

    for (i = 0u; i < n; i++) {
        b[i] = 0u;
    }
}

/** 读 ACPI PM_TMR（自由运行；差值用无符号减，回绕安全）。 */
static uint32_t j_tick(void)
{
    uint32_t v = 0u;

    __asm__ __volatile__("inl %w1, %0" : "=a"(v) : "Nd"((unsigned short)J_PM_TMR_PORT));
    return v;
}

static uint64_t j_monotonic(void)
{
    uint64_t v = 0u;

    if (stfs_vm_monotonic(&v) == 0) {
        return 0u;
    }
    return v;
}

/**
 * 时钟初始化：用 `BootServices.Stall(10 ms)` 当**量尺**去标定固件里的自由运行计数器。
 * 于是"毫秒"不靠猜计数器频率得到，而是"10 ms 里走了多少滴答"量出来的；同时把量出来的
 * PM 滴答数与 ACPI 规范常数（3579545 Hz）对照——两把量尺互相证伪。
 */
static void j_clock_init(void)
{
    uint32_t t0, t1;
    uint64_t m0, m1;
    int st;
    uint32_t lo, hi, ok;

    t0 = j_tick();
    m0 = j_monotonic();
    st = stfs_vm_stall_us((uint64_t)J_CALIB_US);
    t1 = j_tick();
    m1 = j_monotonic();

    g_pm_calib = (uint32_t)(t1 - t0);
    g_mo_calib = (m1 >= m0) ? (m1 - m0) : 0u;
    g_clock_kind = 0u;
    if (st != 0 && g_pm_calib != 0u) {
        g_clock_kind = 1u;
    } else if (m1 > m0) {
        g_clock_kind = 2u;
    }

    stfs_vm_wprint("WIRE 50 clock ruler=acpi_pm_tmr port=0x608 spec_hz=3579545");
    stfs_vm_wprint_dec("WIRE 50 clock stall_us=", (uint64_t)J_CALIB_US);
    stfs_vm_wprint_dec("WIRE 50 clock pm_ticks=", (uint64_t)g_pm_calib);
    stfs_vm_wprint_dec("WIRE 50 clock pm_spec_ticks=", (uint64_t)J_SPEC_TICKS_PER_CALIB);
    lo = J_SPEC_TICKS_PER_CALIB - (J_SPEC_TICKS_PER_CALIB / 4u);
    hi = J_SPEC_TICKS_PER_CALIB + (J_SPEC_TICKS_PER_CALIB / 4u);
    ok = (g_pm_calib >= lo && g_pm_calib <= hi) ? 1u : 0u;
    stfs_vm_wprint_dec("WIRE 50 clock pm_ok=", (uint64_t)ok);
    stfs_vm_wprint_dec("WIRE 50 clock monotonic_ticks=", g_mo_calib);
    stfs_vm_wprint_dec("WIRE 50 clock kind=", (uint64_t)g_clock_kind);
    /* 回绕补偿自述（E 项）：量程与"本次是否启用补偿"都要能被真机日志核对。 */
    stfs_vm_wprint_dec("WIRE 50 clock wrap_modulo=", (uint64_t)J_PM_TMR_MODULO);
    stfs_vm_wprint_dec("WIRE 50 clock wrap_comp=",
                       (uint64_t)((g_clock_kind == 1u) ? 1u : 0u));
}

/* PM_TMR 是 **24 位**（3579545 Hz ⇒ 量程 ≈ 4.69 s）：**超过量程会回绕**。
 * 此前把"回绕"静默写成 0 µs（与"真的 0 µs"不可区分）——2026-09-27 慢介质诊断踩到
 * （`n600_cold ticks=0 us=0` 而同一轮 `n600_warm` 正常 1.79 s）。现在回绕会置位并**打印**。 */
static uint32_t g_wrap;

/** 自由运行计数器的原始读数（种类由校准决定）。 */
static uint64_t j_now(void)
{
    if (g_clock_kind == 1u) {
        return (uint64_t)j_tick();
    }
    if (g_clock_kind == 2u) {
        return j_monotonic();
    }
    return 0u;
}

/** 原始差值 → 微秒（用校准窗换算；校准窗 = J_CALIB_US 微秒）。 */
static uint64_t j_to_us(uint64_t d)
{
    uint64_t calib = (g_clock_kind == 2u) ? g_mo_calib : (uint64_t)g_pm_calib;

    if (g_clock_kind == 0u || calib == 0u) {
        return 0u;
    }
    return (d * (uint64_t)J_CALIB_US) / calib;
}

/**
 * 原始读数差值 → 滴答数（含**回绕补偿**；收尾流 E 项）。
 *
 * PM_TMR 跨过 2^24 边界时后一次读数比前一次小。此前这种跨边界被**静默**写成 0 µs
 * （与"真的 0 µs"不可区分）；现在既置 `*out_wrap = 1` 响亮标记，又按
 * `ticks = (2^24 − t0) + t1` **补偿**，于是慢介质下最大规模点那次的耗时不再是一个假 0。
 *
 * 仅 `g_clock_kind == 1`（ACPI PM_TMR）适用；`kind == 2`（GetNextMonotonicCount）是
 * 固件的 64 位单调计数器、不回绕，出现"变小"只可能是异常 ⇒ 明确留 0 并靠 `wrap=1`
 * 暴露，**不许补偿**（补了就是把异常伪装成一个看起来合理的数）。
 */
static uint64_t j_elapsed(uint64_t t0, uint64_t t1, uint32_t *out_wrap)
{
    if (t1 >= t0) {
        if (out_wrap != NULL) {
            *out_wrap = 0u;
        }
        return t1 - t0;
    }
    if (out_wrap != NULL) {
        *out_wrap = 1u;
    }
    if (g_clock_kind == 1u) {
        return (J_PM_TMR_MODULO - t0) + t1;
    }
    return 0u;
}

/* ---------------------------------------------------------------- 30 / 40 装配 */

/** 把 30 的配置填进一个 `stfs_st_context_t`（几何一律交给 30 的唯一推导）。 */
static void j_bind_storage(stfs_st_context_t *st, const stfs_safe_context_t *safe,
                           uint64_t partition_sectors)
{
    j_z(st, (uint32_t)sizeof(*st));
    st->struct_size = (uint32_t)sizeof(*st);
    st->flags = 0u;
    st->safe = *safe;
    st->cluster_scratch = g_st_scratch;
    st->cluster_scratch_bytes = (uint32_t)sizeof(g_st_scratch);
    st->cache_memory = (uint8_t *)g_bmp;
    st->cache_slots = STFS_ST_BITMAP_CACHE_SLOTS;
    (*st).cache_bytes = (uint32_t)((uint64_t)STFS_ST_BITMAP_CACHE_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    st->partition_sectors = partition_sectors;
    st->geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    st->geometry.cluster_size = J_CLUSTER_SIZE;
    st->geometry.segment_count = 0u;   /* 交给包 30 推导（本文件不写第二份布局） */
}

/** 把 40 的上下文绑到真设备（只读探测用：不 open、零写）。 */
static void j_bind_meta(stfs_meta_context_t *m, const stfs_safe_context_t *safe,
                        uint64_t partition_sectors)
{
    j_z(m, (uint32_t)sizeof(*m));
    m->struct_size = (uint32_t)sizeof(*m);
    (void)stfs_sp_get_safepath_v1(&m->safepath);
    j_bind_storage(&m->storage, safe, partition_sectors);
}

/* ---------------------------------------------------------------- 50 的树操作 */

/** 用 50 的公开格式 API 建一个空日志区（头记录构造 + 落盘）。 */
static stfs_status_t j_area_write_ex(stfs_journal_context_t *ctx, stfs_cluster_t cluster,
                                     uint32_t folder_id, uint32_t parent_folder_id,
                                     uint32_t parent_slot, uint64_t generation, uint32_t layer,
                                     uint32_t entry_area_clusters)
{
    stfs_journal_head_init_options_t init;
    stfs_status_t rc;

    j_z(&init, (uint32_t)sizeof(init));
    init.struct_size = (uint32_t)sizeof(init);
    init.layer = layer;
    init.folder_id = folder_id;
    init.parent_folder_id = parent_folder_id;
    init.parent_slot = parent_slot;
    init.log_clusters = J_AREA_CLUSTERS;
    init.entry_area_clusters = entry_area_clusters;
    init.data_cluster = 0u;                       /* 0 = 紧跟条目区（50 的推导） */
    init.data_clusters = J_AREA_CLUSTERS - entry_area_clusters;
    init.generation = generation;
    rc = stfs_journal_head_init(g_head, J_PAYLOAD, &init);
    if (rc != STFS_OK) {
        return rc;
    }
    return stfs_journal_head_write(ctx, cluster, g_head, J_PAYLOAD);
}

/** 常规日志区：条目区 1 簇（只有头簇内联段）。 */
static stfs_status_t j_area_write(stfs_journal_context_t *ctx, stfs_cluster_t cluster,
                                  uint32_t folder_id, uint32_t parent_folder_id,
                                  uint32_t parent_slot, uint64_t generation, uint32_t layer)
{
    return j_area_write_ex(ctx, cluster, folder_id, parent_folder_id, parent_slot,
                           generation, layer, 1u);
}

/** 在父区的条目区追加一条父日志条目（长度必须与子区头记录的 log_clusters 一致）。 */
static stfs_status_t j_append(stfs_journal_context_t *ctx, stfs_cluster_t parent,
                              stfs_cluster_t child, uint8_t state, uint32_t expect_slot)
{
    stfs_journal_parent_entry_t e;
    stfs_status_t rc;
    uint32_t slot = 0xFFFFFFFFu;

    j_z(&e, (uint32_t)sizeof(e));
    e.child_cluster = child;
    e.length_clusters = (uint32_t)J_AREA_CLUSTERS;
    e.state = state;
    e.type = (uint8_t)STFS_JOURNAL_ENTRY_TYPE_NORMAL;
    rc = stfs_journal_entry_append(ctx, parent, &e, &slot);
    if (rc != STFS_OK) {
        return rc;
    }
    if (slot != expect_slot) {
        return STFS_ERR_CORRUPT;   /* 槽位与预期不符：本文件的构造顺序是确定的 */
    }
    return STFS_OK;
}

/**
 * 建（或重建）整棵三节点日志树：
 *   root(folder 1, 顶层) --槽 2--> A(folder 101, 底层) --槽 0--> B(folder 102, 底层)
 * 根条目区里另有槽 0/1 两条"已回收子树"填充条目：它们**不该**被检查点/重放/核树下探。
 * 每次调用都从零重建（头记录重置 + 条目重排），故可反复用于负对照后的还原。
 */
static stfs_status_t j_build_tree(stfs_journal_context_t *ctx, stfs_cluster_t root,
                                  uint64_t generation)
{
    stfs_status_t rc;

    rc = j_area_write(ctx, root, J_FOLDER_ROOT, 0u, 0u, generation, STFS_JOURNAL_LAYER_TOP);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, root, (stfs_cluster_t)J_FILLER_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_RECLAIM_PENDING, 0u);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, root, (stfs_cluster_t)J_FILLER_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_RECLAIM_PENDING, 1u);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_area_write(ctx, (stfs_cluster_t)J_CHILD_CLUSTER, J_FOLDER_CHILD, J_FOLDER_ROOT,
                      J_ROOT_SLOT, generation, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, root, (stfs_cluster_t)J_CHILD_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, J_ROOT_SLOT);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_area_write(ctx, (stfs_cluster_t)J_GRAND_CLUSTER, J_FOLDER_GRAND, J_FOLDER_CHILD,
                      0u, generation, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        return rc;
    }
    return j_append(ctx, (stfs_cluster_t)J_CHILD_CLUSTER, (stfs_cluster_t)J_GRAND_CLUSTER,
                    (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, 0u);
}

/**
 * 负对照②的构造：**重复引用**（两个同 ID 文件夹各指同一个子区）。
 *   root(folder 1) --槽 2--> A(folder 101) --槽 0--> S(folder 103)
 *                  --槽 3--> D(folder 101, **同 ID**) --槽 0--> S（同一个 S！）
 * 结构链的父身份/父槽位/父侧长度全部自洽、头记录 CRC 也自洽，唯一的问题就是
 * 同一个日志区被走到两次 ⇒ `tree_consistent` 的"无环"一项必须亮。
 */
static stfs_status_t j_build_dup_tree(stfs_journal_context_t *ctx, stfs_cluster_t root)
{
    stfs_status_t rc;

    rc = j_area_write(ctx, root, J_FOLDER_ROOT, 0u, 0u, 1u, STFS_JOURNAL_LAYER_TOP);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, root, (stfs_cluster_t)J_FILLER_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_RECLAIM_PENDING, 0u);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, root, (stfs_cluster_t)J_FILLER_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_RECLAIM_PENDING, 1u);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 共享子区 S：父身份 = folder 101 的槽 0（两个同 ID 文件夹都能满足） */
    rc = j_area_write(ctx, (stfs_cluster_t)J_SHARED_CLUSTER, J_FOLDER_SHARED, J_FOLDER_CHILD,
                      0u, 1u, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        return rc;
    }
    /* A：父 = root 槽 2，槽 0 → S */
    rc = j_area_write(ctx, (stfs_cluster_t)J_CHILD_CLUSTER, J_FOLDER_CHILD, J_FOLDER_ROOT,
                      J_ROOT_SLOT, 1u, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, (stfs_cluster_t)J_CHILD_CLUSTER, (stfs_cluster_t)J_SHARED_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, 0u);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, root, (stfs_cluster_t)J_CHILD_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, J_ROOT_SLOT);
    if (rc != STFS_OK) {
        return rc;
    }
    /* D：父 = root 槽 3，folder ID 与 A 相同（101），槽 0 → 同一个 S */
    rc = j_area_write(ctx, (stfs_cluster_t)J_DUP_CLUSTER, J_FOLDER_CHILD, J_FOLDER_ROOT,
                      J_DUP_SLOT, 1u, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, (stfs_cluster_t)J_DUP_CLUSTER, (stfs_cluster_t)J_SHARED_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, 0u);
    if (rc != STFS_OK) {
        return rc;
    }
    return j_append(ctx, root, (stfs_cluster_t)J_DUP_CLUSTER,
                    (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, J_DUP_SLOT);
}

/** 打一条 `"<pfx><field>=<v>"` 的标记（标签在运行期拼，保证每处报告的键唯一）。 */
static void j_kv(const char *pfx, const char *field, uint64_t v)
{
    char tag[72];
    uint32_t i = 0u, k;

    for (k = 0u; pfx[k] != '\0' && i < 56u; k++) {
        tag[i++] = pfx[k];
    }
    for (k = 0u; field[k] != '\0' && i < 62u; k++) {
        tag[i++] = field[k];
    }
    tag[i++] = '=';
    tag[i] = '\0';
    stfs_vm_wprint_dec(tag, v);
}

/** 把一个核树报告打成可判读标记（`pfx` 逐处不同，宿主按整串判定）。 */
static void j_report_tree(const char *pfx, const stfs_tree_report_t *t)
{
    stfs_vm_wprint(pfx);
    j_kv(pfx, " consistent", (uint64_t)t->consistent);
    j_kv(pfx, " nodes", (uint64_t)t->nodes);
    j_kv(pfx, " links", (uint64_t)t->links);
    j_kv(pfx, " entries", (uint64_t)t->entry_count);
    j_kv(pfx, " dangling", (uint64_t)t->dangling);
    j_kv(pfx, " cycles", (uint64_t)t->cycles);
    j_kv(pfx, " regress", (uint64_t)t->generation_regress);
}

/* ---------------------------------------------------------------- 规模点与分片（C 单元） */

/** 拼一条 `"<pfx><field>=<字符串>"` 的标记（用于"逐条在册"的区域向量）。 */
static void j_kv_str(const char *pfx, const char *field, const char *val)
{
    char line[160];
    uint32_t i = 0u, k;

    for (k = 0u; pfx[k] != '\0' && i < 60u; k++) {
        line[i++] = pfx[k];
    }
    for (k = 0u; field[k] != '\0' && i < 100u; k++) {
        line[i++] = field[k];
    }
    line[i++] = '=';
    for (k = 0u; val[k] != '\0' && i < 150u; k++) {
        line[i++] = val[k];
    }
    line[i] = '\0';
    stfs_vm_wprint(line);
}

/** 把"逐条在册"的区域号拼成数字串（第 i 位 = 第 i 条在册条目所在节点的区域号）。 */
static void j_vec_regions(const stfs_region_report_t *r, char *out, uint32_t cap)
{
    uint32_t i;
    uint32_t n = r->kept_count;

    if (n > cap - 1u) {
        n = cap - 1u;
    }
    for (i = 0u; i < n; i++) {
        out[i] = (char)('0' + (char)(r->kept_entry_region[i] % 10u));
    }
    out[n] = '\0';
}

/** 把一次分片恢复报告打成判定标记。 */
static void j_shard_report(const char *label, const stfs_region_report_t *r)
{
    char vec[40];

    j_kv(label, " region_count", (uint64_t)r->region_count);
    j_kv(label, " region_readable", (uint64_t)r->region_readable);
    j_kv(label, " nodes_total", (uint64_t)r->nodes_total);
    j_kv(label, " nodes_lost", (uint64_t)r->nodes_lost);
    j_kv(label, " links_lost", (uint64_t)r->links_lost);
    j_kv(label, " entries_kept", (uint64_t)r->entries_kept);
    j_kv(label, " kept_count", (uint64_t)r->kept_count);
    j_kv(label, " lost_in_region", (uint64_t)r->entries_lost_in_region);
    j_kv(label, " lost_node_count", (uint64_t)r->lost_node_count);
    j_kv(label, " lost0", (uint64_t)(r->lost_node_count > 0u ? r->lost_node_cluster[0] : 0u));
    j_vec_regions(r, vec, (uint32_t)sizeof(vec));
    j_kv_str(label, " kept_regions", vec);
}

/**
 * 两条路径的"丢失诊断"是否**逐项同义**（`O-50.11-1/-2` 的判据本体）：
 * 同一个物理事实（某片读不出来）由"声明"或由"真读错误"发现，四项必须一致。
 */
static uint32_t j_diag_same(const stfs_region_report_t *a, const stfs_region_report_t *b)
{
    if (a->nodes_lost != b->nodes_lost || a->links_lost != b->links_lost ||
        a->entries_lost_in_region != b->entries_lost_in_region ||
        a->lost_node_count != b->lost_node_count) {
        return 0u;
    }
    if (a->lost_node_count != 0u && a->lost_node_cluster[0] != b->lost_node_cluster[0]) {
        return 0u;
    }
    return 1u;
}

/* ---------------------------------------------------------------- W1 输入侧探针（真机加性） */

/**
 * 器具注入的"已知坏簇"表。
 *
 * **为什么不在真卷上真去位图上置位**：本单元的判据是 **50 的消费语义**
 * （提前跳过 + 报告同义），不是 30 的位图持久化（那由宿主用例
 * `30/test/test_main.c::盘面区域划分 + 簇级坏道查询` 钉住）。在真卷上置位会留下
 * **跨轮持久的坏道标记**，可能污染同一镜像的后续轮次——取证器具不该制造这种副作用。
 * 因此真机上：① 只**只读**查询 30 的簇级坏道入口（证明它在真几何上可用）；
 * ② "已知坏"由器具注入，50 走的是与生产完全同一条消费路径。
 */
static const stfs_cluster_t g_bc_bad[] = { J_GRAND_CLUSTER };
static uint64_t g_bc_calls;

static stfs_status_t j_bc_probe(void *cookie, stfs_cluster_t cluster, uint32_t *out_bad)
{
    uint32_t i;
    uint32_t n = (uint32_t)(sizeof(g_bc_bad) / sizeof(g_bc_bad[0]));

    (void)cookie;
    g_bc_calls += 1u;
    *out_bad = 0u;
    for (i = 0u; i < n; i++) {
        if (g_bc_bad[i] == cluster) {
            *out_bad = 1u;
            break;
        }
    }
    return STFS_OK;
}

/** 区域表自检：四个关键簇必须分别落在预期的区域里。 */static uint32_t j_zone_selftest(const stfs_journal_zone_t *zones, uint32_t n,
                                stfs_cluster_t root, stfs_cluster_t a, stfs_cluster_t c)
{
    uint32_t idx = 0u;
    uint32_t ok = 1u;

    if (stfs_journal_zone_of(zones, n, root, &idx) != STFS_OK || idx != 0u) {
        ok = 0u;
    }
    if (stfs_journal_zone_of(zones, n, a, &idx) != STFS_OK || idx != J_SHARD_REGION) {
        ok = 0u;
    }
    if (stfs_journal_zone_of(zones, n, c, &idx) != STFS_OK || idx != 2u) {
        ok = 0u;
    }
    if (stfs_journal_zone_of(zones, n, (stfs_cluster_t)J_WIDE_CLUSTER, &idx) != STFS_OK ||
        idx != 2u) {
        ok = 0u;
    }
    return ok;
}

/** 簇号 → 介质 LBA（**只用包 30 自述的段映射**，本文件不写第二份布局）。 */
static int j_cluster_lba(const stfs_st_context_t *st, stfs_cluster_t c, uint64_t *out)
{
    uint32_t s;

    for (s = 0u; s < st->segment_count; s++) {
        uint64_t base = st->segment_cluster_base[s];
        uint64_t cnt = st->segment_cluster_count[s];
        if ((uint64_t)c >= base && (uint64_t)c < base + cnt) {
            *out = st->geometry.segments[s].start_lba +
                   ((uint64_t)c - base) * (uint64_t)st->cluster_sectors;
            return 1;
        }
    }
    return 0;
}

/**
 * AC-50.10 的**规模树**：root → A(1024) → B(1056)，另有 root → W(3000, 宽条目区)。
 * W 的条目区是 **3 簇**（内联 263 + 溢出 272×2 = 807 条容量），靠 `entry_append` 逐条长大，
 * 于是"120 条（全内联）/ 500 条 / 600 条（跨出头簇）"三个规模点共用同一形状与介质。
 */
static stfs_status_t j_build_scale_tree(stfs_journal_context_t *ctx, stfs_cluster_t root)
{
    stfs_status_t rc;

    rc = j_area_write(ctx, root, J_FOLDER_ROOT, 0u, 0u, 1u, STFS_JOURNAL_LAYER_TOP);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_area_write(ctx, (stfs_cluster_t)J_CHILD_CLUSTER, J_FOLDER_CHILD, J_FOLDER_ROOT,
                      0u, 1u, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, root, (stfs_cluster_t)J_CHILD_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, 0u);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_area_write(ctx, (stfs_cluster_t)J_GRAND_CLUSTER, J_FOLDER_GRAND, J_FOLDER_CHILD,
                      0u, 1u, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, (stfs_cluster_t)J_CHILD_CLUSTER, (stfs_cluster_t)J_GRAND_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, 0u);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_area_write_ex(ctx, (stfs_cluster_t)J_WIDE_CLUSTER, J_FOLDER_WIDE, J_FOLDER_ROOT,
                         1u, 1u, STFS_JOURNAL_LAYER_BOTTOM, J_WIDE_ENTRY_AREA);
    if (rc != STFS_OK) {
        return rc;
    }
    return j_append(ctx, root, (stfs_cluster_t)J_WIDE_CLUSTER,
                    (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, 1u);
}

/** 把宽条目区从 `from` 条长到 `to` 条（填充条目为"已回收子树"，核树/检查点都不下探）。 */
static stfs_status_t j_grow_wide(stfs_journal_context_t *ctx, uint32_t from, uint32_t to)
{
    uint32_t i;

    for (i = from; i < to; i++) {
        stfs_journal_parent_entry_t e;
        stfs_status_t rc;
        uint32_t slot = 0xFFFFFFFFu;

        j_z(&e, (uint32_t)sizeof(e));
        e.child_cluster = (stfs_cluster_t)J_FILLER_CLUSTER;
        e.length_clusters = (uint32_t)J_AREA_CLUSTERS;
        e.state = (uint8_t)STFS_JOURNAL_ENTRY_STATE_RECLAIM_PENDING;
        e.type = (uint8_t)STFS_JOURNAL_ENTRY_TYPE_NORMAL;
        rc = stfs_journal_entry_append(ctx, (stfs_cluster_t)J_WIDE_CLUSTER, &e, &slot);
        if (rc != STFS_OK) {
            return rc;
        }
        if (slot != i) {
            return STFS_ERR_CORRUPT;
        }
    }
    return STFS_OK;
}

/**
 * 量**一个规模点**：重放一次并回报"耗时 / 块设备读调用次数 / 扫到的条目数"。
 * `cold != 0` 时先 `checkpoint_begin`（层序表要重建 ⇒ 这是"断电后重放"的真实口径）；
 * `cold == 0` 时复用已建的层序表（只剩"逐条再读一遍"的那一趟）。
 */
static int j_scale_point(stfs_journal_context_t *ctx, const char *label, uint32_t cold,
                         uint64_t *out_reads, uint64_t *out_us, uint64_t *out_entries,
                         uint64_t *out_spill_reads)
{
    stfs_replay_timing_t tim;
    stfs_status_t rc;
    uint64_t t0, t1, ticks, us, reads;

    if (cold != 0u) {
        if (stfs_journal_checkpoint_begin(ctx) != STFS_OK) {
            stfs_vm_wprint("WIRE 50 scale FAIL begin");
            return 0;
        }
    }
    j_z(&tim, (uint32_t)sizeof(tim));
    tim.struct_size = (uint32_t)sizeof(tim);
    stfs_vm_io_reset();
    t0 = j_now();
    rc = stfs_journal_replay_timed(ctx, &tim);
    t1 = j_now();
    reads = stfs_vm_io_reads();
    {
        uint32_t wrap = 0u;

        /* 回绕补偿（E 项）：PM_TMR 跨 2^24 边界时不再把耗时写成 0；kind=2 不补偿。 */
        ticks = j_elapsed(t0, t1, &wrap);
        if (wrap != 0u) {
            g_wrap = 1u;
        }
        us = j_to_us(ticks);
        j_kv(label, " wrap", (uint64_t)wrap);
        j_kv(label, " wrap_any", (uint64_t)g_wrap);
    }
    tim.elapsed_ms = us / 1000u;

    j_kv(label, " rc", (uint64_t)(uint32_t)(-rc));
    j_kv(label, " entries", (uint64_t)tim.entries_seen);
    j_kv(label, " replayed", (uint64_t)tim.entries_replayed);
    j_kv(label, " nodes", (uint64_t)tim.nodes);
    j_kv(label, " tree_ok", (uint64_t)tim.tree_ok);
    j_kv(label, " reads", reads);
    j_kv(label, " ticks", ticks);
    j_kv(label, " us", us);
    if (out_reads != NULL) {
        *out_reads = reads;
    }
    if (out_us != NULL) {
        *out_us = us;
    }
    if (out_entries != NULL) {
        *out_entries = (uint64_t)tim.entries_seen;
    }
    if (out_spill_reads != NULL) {
        *out_spill_reads = (reads > (uint64_t)tim.nodes * 2u)
                               ? (reads - (uint64_t)tim.nodes * 2u)
                               : 0u;
    }
    if (rc != STFS_OK || tim.tree_ok != 1u || tim.entries_rejected != 0u) {
        return 0;
    }
    return 1;
}

/**
 * AC-50.11 的**分片树**：root(2, 区域0) → A(1024, 区域1) → B(1056, 区域1)；
 *                        root → C(2048, 区域2) → D(2080, 区域2)。
 * 两个子树的**节点与条目分落两个物理区域**，于是"整片不可读"只该吃掉其中一支。
 */
static stfs_status_t j_build_shard_tree(stfs_journal_context_t *ctx, stfs_cluster_t root)
{
    stfs_status_t rc;

    rc = j_area_write(ctx, root, J_FOLDER_ROOT, 0u, 0u, 1u, STFS_JOURNAL_LAYER_TOP);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_area_write(ctx, (stfs_cluster_t)J_CHILD_CLUSTER, J_FOLDER_CHILD, J_FOLDER_ROOT,
                      0u, 1u, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, root, (stfs_cluster_t)J_CHILD_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, 0u);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_area_write(ctx, (stfs_cluster_t)J_SHARD_C_CLUSTER, J_FOLDER_C, J_FOLDER_ROOT,
                      1u, 1u, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, root, (stfs_cluster_t)J_SHARD_C_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, 1u);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_area_write(ctx, (stfs_cluster_t)J_GRAND_CLUSTER, J_FOLDER_GRAND, J_FOLDER_CHILD,
                      0u, 1u, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_append(ctx, (stfs_cluster_t)J_CHILD_CLUSTER, (stfs_cluster_t)J_GRAND_CLUSTER,
                  (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, 0u);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = j_area_write(ctx, (stfs_cluster_t)J_SHARD_D_CLUSTER, J_FOLDER_D,
                      J_FOLDER_C, 0u, 1u, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        return rc;
    }
    return j_append(ctx, (stfs_cluster_t)J_SHARD_C_CLUSTER,
                    (stfs_cluster_t)J_SHARD_D_CLUSTER,
                    (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, 0u);
}

/* ---------------------------------------------------------------- 40 侧：总账 + 只读挂载 */

static void j_case_40(const stfs_safe_context_t *safe, uint64_t partition_sectors)
{
    stfs_meta_ledger_view_t view;
    stfs_volume_open_options_t opts;
    stfs_volume_info_t info;
    stfs_status_t rc;
    uint32_t degraded = 0u;
    stfs_handle_t vol = STFS_HANDLE_INVALID;

    j_bind_meta(&g_mmeta, safe, partition_sectors);

    /* —— ① 40 读总账（卷级事实的来源；经 40→20 的 L4 固定偏移路径）—— */
    j_z(&view, (uint32_t)sizeof(view));
    view.struct_size = (uint32_t)sizeof(view);
    rc = stfs_meta_ledger_load(&g_mmeta, &view);
    stfs_vm_wprint_dec("WIRE 40 ledger rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 40 ledger valid=", (uint64_t)view.valid);
    stfs_vm_wprint_dec("WIRE 40 ledger version=", (uint64_t)view.version);
    stfs_vm_wprint_dec("WIRE 40 ledger cluster_size=", (uint64_t)view.cluster_size);
    stfs_vm_wprint_dec("WIRE 40 ledger root_log_cluster=", (uint64_t)view.root_log_cluster);
    stfs_vm_wprint_dec("WIRE 40 ledger checkpoint_cluster=", (uint64_t)view.checkpoint_cluster);
    stfs_vm_wprint_dec("WIRE 40 ledger boot_entries=", (uint64_t)view.boot_entry_count);
    stfs_vm_wprint_dec("WIRE 40 ledger ext_valid=", (uint64_t)view.ext_valid);
    stfs_vm_wprint_dec("WIRE 40 ledger from_secondary=", (uint64_t)view.from_secondary);
    if (rc != STFS_OK && rc != STFS_ERR_LEDGER_PRIMARY_CORRUPT) {
        stfs_vm_wprint("WIRE 40 ledger FAILED");
        g_fail_40 = 1u;
        return;
    }

    /* —— ② 40 真挂一次只读卷（降级必须显式同意：先不带同意试，再按事实补）—— */
    j_z(&opts, (uint32_t)sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "stfs-vm-real-volume";
    opts.flags = STFS_MOUNT_READ_ONLY;
    opts.cluster_size = 0u;            /* 按总账记载 */
    j_z(&info, (uint32_t)sizeof(info));
    info.struct_size = (uint32_t)sizeof(info);
    /* 只读挂载不需要宿主分配器/时钟（零分配纪律）：留 NULL 就是"不知道"，不假装 */
    g_mmeta.host.struct_size = (uint32_t)sizeof(g_mmeta.host);
    g_mmeta.stage_memory = g_stage;
    g_mmeta.stage_bytes = (uint32_t)sizeof(g_stage);
    g_mmeta.obj_scratch = g_obj;
    g_mmeta.obj_scratch_bytes = (uint32_t)sizeof(g_obj);

    rc = stfs_meta_volume_open(&g_mmeta, &opts, &vol, &info);
    if (rc == STFS_ERR_LEDGER_PRIMARY_CORRUPT) {
        /* 主总账损坏：如实记下，并按"显式同意降级"重来一次（与 50/40 同一口径）。 */
        degraded = 1u;
        opts.flags |= STFS_MOUNT_ALLOW_DOWNGRADE_SECONDARY;
        j_z(&info, (uint32_t)sizeof(info));
        info.struct_size = (uint32_t)sizeof(info);
        rc = stfs_meta_volume_open(&g_mmeta, &opts, &vol, &info);
    }
    stfs_vm_wprint_dec("WIRE 40 mount rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 40 mount degraded=", (uint64_t)degraded);
    stfs_vm_wprint_dec("WIRE 40 mount tables_present=", (uint64_t)g_mmeta.tables_present);
    stfs_vm_wprint_dec("WIRE 40 mount cluster_size=", (uint64_t)info.cluster_size);
    stfs_vm_wprint_dec("WIRE 40 mount bitmap_rebuilt=", (uint64_t)g_mmeta.status.bitmap_rebuilt);
    stfs_vm_wprint_dec("WIRE 40 mount bitmap_needs_rescan=",
                       (uint64_t)g_mmeta.status.bitmap_needs_rescan);
    if (rc != STFS_OK) {
        stfs_vm_wprint("WIRE 40 mount FAILED");
        g_fail_40 = 1u;
        return;
    }
    stfs_vm_wprint_dec("WIRE 40 mount boot_stage=", (uint64_t)info.boot_stage);
    stfs_vm_wprint_dec("WIRE 40 mount segments=", (uint64_t)g_mmeta.storage.segment_count);
    /* 与 30 的自述对照：40 读到的几何与 30 的推导必须同源 */
    if (g_mmeta.storage.geometry.cluster_size != J_CLUSTER_SIZE ||
        g_mmeta.payload_bytes != J_PAYLOAD) {
        stfs_vm_wprint("WIRE 40 mount FAILED geometry_mismatch");
        g_fail_40 = 1u;
    }
    if (stfs_meta_volume_close(vol) != STFS_OK) {
        stfs_vm_wprint("WIRE 40 mount FAILED close");
        g_fail_40 = 1u;
    }
}

/* ---------------------------------------------------------------- 50 侧：主链 */

static int j_case_50(const stfs_safe_context_t *safe, uint64_t partition_sectors)
{
    stfs_journal_open_options_t opts;
    stfs_journal_probe_options_t po;
    stfs_journal_recovery_report_t rep;
    stfs_journal_location_t loc;
    stfs_journal_step_t steps[2];
    stfs_checkpoint_report_t ck;
    stfs_tree_report_t trep;
    stfs_replay_timing_t tim;
    const stfs_journal_stats_t *jst;
    stfs_status_t rc;
    stfs_cluster_t root;
    uint32_t consent = 0u;
    uint64_t t0, t1;
    uint64_t ck_ticks, rp_ticks, ck_us, rp_us;
    /* —— C 单元新增：规模点与分片恢复 —— */
    stfs_journal_zone_t zones[J_ZONE_COUNT];
    uint8_t readable[J_ZONE_COUNT];
    stfs_region_report_t rp_pos, rp_wide, rp_now;
    uint64_t sc_reads[3], sc_us[3], sc_entries[3], sc_spill[3];
    uint64_t region1_lo = 0u, region1_hi = 0u, region2_lo = 0u, region2_hi = 0u;
    uint64_t region01_lo = 0u;
    uint64_t partial_lo = 0u, partial_hi = 0u;  /* A 项：片内坏道（只坏区域 1 里的簇 B） */
    uint64_t spb = 0u;
    uint64_t shard_hits = 0u;
    uint32_t wide_ok = 1u;

    /* —— ① 50 的总账来源探测（AC-50.9）：未同意降级时降级必须被拒绝 —— */
    j_bind_meta(&g_jmeta, safe, partition_sectors);
    j_z(&po, (uint32_t)sizeof(po));
    po.struct_size = (uint32_t)sizeof(po);
    po.consent_degrade = 0u;
    j_z(&rep, (uint32_t)sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    rc = stfs_journal_ledger_probe(&g_jmeta, &po, &rep);
    stfs_vm_wprint_dec("WIRE 50 probe rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 50 probe source=", (uint64_t)rep.source);
    stfs_vm_wprint_dec("WIRE 50 probe degraded=", (uint64_t)rep.degraded);
    stfs_vm_wprint_dec("WIRE 50 probe root_cluster=", (uint64_t)rep.root_log_cluster);
    stfs_vm_wprint_dec("WIRE 50 probe checkpoint_cluster=", (uint64_t)rep.checkpoint_cluster);
    if (rep.valid == 0u || (rc != STFS_OK && rc != STFS_ERR_LEDGER_PRIMARY_CORRUPT)) {
        JFAIL("probe");
    }
    if (rep.degraded != 0u) {
        if (rc != STFS_ERR_LEDGER_PRIMARY_CORRUPT) {
            JFAIL("degrade_not_reported");
        }
        consent = 1u;
    } else if (rc != STFS_OK) {
        JFAIL("probe_rc");
    }

    /* —— ② 50 打开日志层（root 取自总账 ⇒ 跨包路径 50→40→20）—— */
    j_z(&g_jctx, (uint32_t)sizeof(g_jctx));
    g_jctx.struct_size = (uint32_t)sizeof(g_jctx);
    g_jctx.meta = &g_jmeta;
    j_bind_storage(&g_jctx.storage, safe, partition_sectors);
    g_jctx.scratch = g_jscratch;
    g_jctx.scratch_bytes = (uint32_t)sizeof(g_jscratch);
    j_z(&opts, (uint32_t)sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.cluster_size = J_CLUSTER_SIZE;
    opts.consent_degrade = consent;
    opts.root_cluster = 0u;             /* 0 = 取总账 */
    opts.flags = (consent != 0u) ? STFS_JOURNAL_OPEN_ALLOW_DEGRADE : 0u;
    rc = stfs_journal_open(&g_jctx, &opts);
    stfs_vm_wprint_dec("WIRE 50 open rc=", (uint64_t)(uint32_t)(-rc));
    if (rc != STFS_OK) {
        JFAIL("open");
    }
    root = g_jctx.root_cluster;
    stfs_vm_wprint_dec("WIRE 50 open root_cluster=", (uint64_t)root);
    stfs_vm_wprint_dec("WIRE 50 open payload_bytes=", (uint64_t)g_jctx.payload_bytes);
    if (root != (stfs_cluster_t)rep.root_log_cluster) {
        JFAIL("root_not_from_ledger");
    }
    if (root != (stfs_cluster_t)2u) {
        JFAIL("root_cluster_unexpected");
    }

    /* —— ③ 在真卷上建三节点日志树（公开格式 API）—— */
    rc = j_build_tree(&g_jctx, root, 1u);
    stfs_vm_wprint_dec("WIRE 50 build rc=", (uint64_t)(uint32_t)(-rc));
    if (rc != STFS_OK) {
        JFAIL("build_tree");
    }
    stfs_vm_wprint_dec("WIRE 50 build child_cluster=", (uint64_t)J_CHILD_CLUSTER);
    stfs_vm_wprint_dec("WIRE 50 build grand_cluster=", (uint64_t)J_GRAND_CLUSTER);

    /* —— ④ 核树自洽（无悬空 / 无环 / 世代不倒退）—— */
    j_z(&trep, (uint32_t)sizeof(trep));
    trep.struct_size = (uint32_t)sizeof(trep);
    rc = stfs_journal_tree_consistent(&g_jctx, &trep);
    j_report_tree("WIRE 50 tree_built", &trep);
    stfs_vm_wprint_dec("WIRE 50 tree_built rc=", (uint64_t)(uint32_t)(-rc));
    if (rc != STFS_OK || trep.consistent != 1u) {
        JFAIL("tree_built");
    }
    if (trep.nodes != 3u || trep.links != 2u || trep.entry_count != 4u) {
        JFAIL("tree_shape");
    }

    /* —— ⑤ 直寻（O(层数)：深度 2 恰好 3 次头读、0 次溢出条目读）—— */
    j_z(steps, (uint32_t)sizeof(steps));
    steps[0].slot = J_ROOT_SLOT;
    steps[0].expect_folder_id = J_FOLDER_CHILD;
    steps[1].slot = 0u;
    steps[1].expect_folder_id = J_FOLDER_GRAND;
    j_z(&loc, (uint32_t)sizeof(loc));
    loc.struct_size = (uint32_t)sizeof(loc);
    rc = stfs_journal_locate(&g_jctx, steps, 2u, &loc);
    stfs_vm_wprint_dec("WIRE 50 locate rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 50 locate depth=", (uint64_t)loc.depth);
    stfs_vm_wprint_dec("WIRE 50 locate folder=", (uint64_t)loc.folder_id);
    stfs_vm_wprint_dec("WIRE 50 locate head_reads=", (uint64_t)loc.head_reads);
    stfs_vm_wprint_dec("WIRE 50 locate entry_reads=", (uint64_t)loc.entry_reads);
    stfs_vm_wprint_dec("WIRE 50 locate spill_levels=", (uint64_t)loc.spill_levels);
    if (rc != STFS_OK || loc.depth != 2u || loc.folder_id != J_FOLDER_GRAND ||
        loc.head_reads != 3u || loc.entry_reads != 0u) {
        JFAIL("locate");
    }

    /* —— ⑥ 检查点推进 + 逐点中断 → 续作（AC-50.8）—— */
    rc = stfs_journal_checkpoint_begin(&g_jctx);
    stfs_vm_wprint_dec("WIRE 50 ck begin rc=", (uint64_t)(uint32_t)(-rc));
    if (rc != STFS_OK) {
        JFAIL("ck_begin");
    }
    rc = stfs_journal_checkpoint_set_interrupt(&g_jctx, 1u);
    if (rc != STFS_OK) {
        JFAIL("ck_set_interrupt");
    }
    j_z(&ck, (uint32_t)sizeof(ck));
    ck.struct_size = (uint32_t)sizeof(ck);
    rc = stfs_journal_checkpoint_step(&g_jctx, &ck);
    stfs_vm_wprint_dec("WIRE 50 ck step0 rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 50 ck step0 seq=", (uint64_t)ck.seq);
    stfs_vm_wprint_dec("WIRE 50 ck steps_total=", (uint64_t)ck.steps_total);
    stfs_vm_wprint_dec("WIRE 50 ck entries_total=", (uint64_t)ck.entries_total);
    if (rc != STFS_OK || ck.seq != 0u || ck.finished != 0u || ck.steps_total != 3u ||
        ck.entries_total != 4u) {
        JFAIL("ck_step0");
    }
    j_z(&ck, (uint32_t)sizeof(ck));
    ck.struct_size = (uint32_t)sizeof(ck);
    rc = stfs_journal_checkpoint_step(&g_jctx, &ck);
    stfs_vm_wprint_dec("WIRE 50 ck interrupt rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 50 ck interrupt affected=", (uint64_t)ck.interrupted);
    stfs_vm_wprint_dec("WIRE 50 ck interrupt seq=", (uint64_t)ck.seq);
    if (rc != STFS_ERR_INTERRUPTED || ck.interrupted != 1u || ck.seq != 1u) {
        JFAIL("ck_interrupt_not_respected");
    }
    /* 中断点上的树必须仍然自洽（"任意中断点都安全"的机器判据） */
    j_z(&trep, (uint32_t)sizeof(trep));
    trep.struct_size = (uint32_t)sizeof(trep);
    rc = stfs_journal_tree_consistent(&g_jctx, &trep);
    j_report_tree("WIRE 50 tree_atint", &trep);
    if (rc != STFS_OK || trep.consistent != 1u) {
        JFAIL("tree_at_interrupt");
    }
    /* 续作：清除中断点后必须从**同一格**接着推进到完成 */
    rc = stfs_journal_checkpoint_set_interrupt(&g_jctx, STFS_JOURNAL_NO_INTERRUPT);
    if (rc != STFS_OK) {
        JFAIL("ck_clear_interrupt");
    }
    j_z(&ck, (uint32_t)sizeof(ck));
    ck.struct_size = (uint32_t)sizeof(ck);
    rc = stfs_journal_checkpoint_step(&g_jctx, &ck);
    stfs_vm_wprint_dec("WIRE 50 ck resume1 rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 50 ck resume1 seq=", (uint64_t)ck.seq);
    if (rc != STFS_OK || ck.seq != 1u) {
        JFAIL("ck_resume1");
    }
    j_z(&ck, (uint32_t)sizeof(ck));
    ck.struct_size = (uint32_t)sizeof(ck);
    rc = stfs_journal_checkpoint_step(&g_jctx, &ck);
    stfs_vm_wprint_dec("WIRE 50 ck resume2 rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 50 ck resume2 seq=", (uint64_t)ck.seq);
    stfs_vm_wprint_dec("WIRE 50 ck finished=", (uint64_t)ck.finished);
    if (rc != STFS_OK || ck.seq != 2u || ck.finished != 1u) {
        JFAIL("ck_resume2");
    }
    j_z(&ck, (uint32_t)sizeof(ck));
    ck.struct_size = (uint32_t)sizeof(ck);
    rc = stfs_journal_checkpoint_step(&g_jctx, &ck);
    stfs_vm_wprint_dec("WIRE 50 ck idempotent rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 50 ck idempotent finished=", (uint64_t)ck.finished);
    if (rc != STFS_OK || ck.finished != 1u) {
        JFAIL("ck_idempotent");
    }
    stfs_vm_wprint_dec("WIRE 50 ck advanced_cells=", (uint64_t)3);

    /* 边界（能红的负对照）：越界的中断点下标必须被拒绝，不许静默截断 */
    rc = stfs_journal_checkpoint_set_interrupt(&g_jctx,
                                               (uint32_t)STFS_JOURNAL_CHECKPOINT_STEP_MAX);
    stfs_vm_wprint_dec("WIRE 50 ck negctrl invalid_index=",
                       (rc == STFS_ERR_INVALID_ARG) ? 1u : 0u);
    if (rc != STFS_ERR_INVALID_ARG) {
        JFAIL("ck_invalid_index");
    }
    rc = stfs_journal_checkpoint_set_interrupt(&g_jctx, STFS_JOURNAL_NO_INTERRUPT);
    if (rc != STFS_OK) {
        JFAIL("ck_clear_interrupt2");
    }

    /* —— ⑦ 检查点推进的真实耗时（墙钟，由校准过的固件计数器给出）—— */
    t0 = j_now();
    if (stfs_journal_checkpoint_begin(&g_jctx) != STFS_OK) {
        JFAIL("ck_timed_begin");
    }
    {
        uint32_t i;
        for (i = 0u; i < 3u; i++) {
            j_z(&ck, (uint32_t)sizeof(ck));
            ck.struct_size = (uint32_t)sizeof(ck);
            if (stfs_journal_checkpoint_step(&g_jctx, &ck) != STFS_OK) {
                JFAIL("ck_timed_step");
            }
        }
    }
    t1 = j_now();
    {
        uint32_t wrap = 0u;

        ck_ticks = j_elapsed(t0, t1, &wrap);
        if (wrap != 0u) {
            g_wrap = 1u;
        }
        ck_us = j_to_us(ck_ticks);
        stfs_vm_wprint_dec("WIRE 50 ck elapsed_ticks=", ck_ticks);
        stfs_vm_wprint_dec("WIRE 50 ck elapsed_us=", ck_us);
        stfs_vm_wprint_dec("WIRE 50 ck wrap=", (uint64_t)wrap);
        stfs_vm_wprint_dec("WIRE 50 ck wrap_any=", (uint64_t)g_wrap);
    }

    /* —— ⑧ 断电后重放（AC-50.10）：计时口径由调用方按自身时钟回填 —— */
    if (stfs_journal_checkpoint_begin(&g_jctx) != STFS_OK) {
        JFAIL("replay_begin");
    }
    j_z(&tim, (uint32_t)sizeof(tim));
    tim.struct_size = (uint32_t)sizeof(tim);
    t0 = j_now();
    rc = stfs_journal_replay_timed(&g_jctx, &tim);
    t1 = j_now();
    {
        uint32_t wrap = 0u;

        rp_ticks = j_elapsed(t0, t1, &wrap);
        if (wrap != 0u) {
            g_wrap = 1u;
        }
        rp_us = j_to_us(rp_ticks);
        stfs_vm_wprint_dec("WIRE 50 replay wrap=", (uint64_t)wrap);
        stfs_vm_wprint_dec("WIRE 50 replay wrap_any=", (uint64_t)g_wrap);
    }
    tim.elapsed_ms = rp_us / 1000u;   /* journal.h 的契约：实现层置 0，由调用方回填 */
    stfs_vm_wprint_dec("WIRE 50 replay rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 50 replay nodes=", (uint64_t)tim.nodes);
    stfs_vm_wprint_dec("WIRE 50 replay entries_seen=", (uint64_t)tim.entries_seen);
    stfs_vm_wprint_dec("WIRE 50 replay entries_replayed=", (uint64_t)tim.entries_replayed);
    stfs_vm_wprint_dec("WIRE 50 replay entries_rejected=", (uint64_t)tim.entries_rejected);
    stfs_vm_wprint_dec("WIRE 50 replay tree_ok=", (uint64_t)tim.tree_ok);
    stfs_vm_wprint_dec("WIRE 50 replay elapsed_ticks=", rp_ticks);
    stfs_vm_wprint_dec("WIRE 50 replay elapsed_us=", rp_us);
    stfs_vm_wprint_dec("WIRE 50 replay elapsed_ms=", tim.elapsed_ms);
    if (rc != STFS_OK || tim.nodes != 3u || tim.entries_seen != 4u ||
        tim.entries_replayed != 4u || tim.entries_rejected != 0u || tim.tree_ok != 1u) {
        JFAIL("replay");
    }

    /* —— ⑨ 负对照①：悬空引用（子区的父身份不符）——
     * 头记录本身仍自洽（CRC 由 50 的构造函数算），只有"结构链"是错的：
     * 这正是 tree_consistent 该抓、而"只看单簇自洽"抓不到的那一类。 */
    rc = j_area_write(&g_jctx, (stfs_cluster_t)J_CHILD_CLUSTER, J_FOLDER_CHILD, 999u,
                      J_ROOT_SLOT, 1u, STFS_JOURNAL_LAYER_BOTTOM);
    if (rc != STFS_OK) {
        JFAIL("negctrl_dangling_setup");
    }
    j_z(&trep, (uint32_t)sizeof(trep));
    trep.struct_size = (uint32_t)sizeof(trep);
    rc = stfs_journal_tree_consistent(&g_jctx, &trep);
    stfs_vm_wprint_dec("WIRE 50 negctrl dangling=", (uint64_t)trep.dangling);
    stfs_vm_wprint_dec("WIRE 50 negctrl dangling_consistent=", (uint64_t)trep.consistent);
    stfs_vm_wprint_dec("WIRE 50 negctrl dangling_rc=", (uint64_t)(uint32_t)(-rc));
    if (trep.dangling == 0u || trep.consistent != 0u || rc != STFS_ERR_CORRUPT) {
        JFAIL("negctrl_dangling_not_caught");
    }
    if (j_build_tree(&g_jctx, root, 1u) != STFS_OK) {
        JFAIL("restore_after_dangling");
    }
    j_z(&trep, (uint32_t)sizeof(trep));
    trep.struct_size = (uint32_t)sizeof(trep);
    rc = stfs_journal_tree_consistent(&g_jctx, &trep);
    stfs_vm_wprint_dec("WIRE 50 negctrl dangling_repaired=", (uint64_t)trep.consistent);
    if (rc != STFS_OK || trep.consistent != 1u) {
        JFAIL("restore_dangling");
    }

    /* —— ⑩ 负对照②：重复引用（环）——
     * 两个同 ID 文件夹各有一条条目指向同一个子区：父身份/父槽位/父侧长度全部自洽、
     * 头记录也自洽，唯一的问题是同一个日志区被走到两次。故这条**只**让"无环"亮。 */
    rc = j_build_dup_tree(&g_jctx, root);
    if (rc != STFS_OK) {
        JFAIL("negctrl_dup_setup");
    }
    j_z(&trep, (uint32_t)sizeof(trep));
    trep.struct_size = (uint32_t)sizeof(trep);
    rc = stfs_journal_tree_consistent(&g_jctx, &trep);
    stfs_vm_wprint_dec("WIRE 50 negctrl cycles=", (uint64_t)trep.cycles);
    stfs_vm_wprint_dec("WIRE 50 negctrl cycles_consistent=", (uint64_t)trep.consistent);
    stfs_vm_wprint_dec("WIRE 50 negctrl cycles_dangling=", (uint64_t)trep.dangling);
    stfs_vm_wprint_dec("WIRE 50 negctrl cycles_regress=", (uint64_t)trep.generation_regress);
    if (trep.cycles == 0u || trep.consistent != 0u || rc != STFS_ERR_CORRUPT) {
        JFAIL("negctrl_cycles_not_caught");
    }
    if (trep.dangling != 0u || trep.generation_regress != 0u) {
        JFAIL("negctrl_cycles_not_targeted");   /* 针对性：另两条判据必须干净 */
    }
    if (j_build_tree(&g_jctx, root, 1u) != STFS_OK) {
        JFAIL("restore_after_cycles");
    }

    /* —— ⑪ 负对照③：世代倒退（抬根世代、子区不动）——
     * 走的是公开的 `head_patch_layer`：它是"权威性变更必须递增世代"的唯一实现点。 */
    {
        uint64_t gen = 0u;
        rc = stfs_journal_head_patch_layer(&g_jctx, root, STFS_JOURNAL_LAYER_BOTTOM, &gen);
        stfs_vm_wprint_dec("WIRE 50 negctrl patch_to_bottom rc=", (uint64_t)(uint32_t)(-rc));
        if (rc != STFS_OK) {
            JFAIL("negctrl_regress_setup1");
        }
        rc = stfs_journal_head_patch_layer(&g_jctx, root, STFS_JOURNAL_LAYER_TOP, &gen);
        stfs_vm_wprint_dec("WIRE 50 negctrl root_generation=", gen);
        if (rc != STFS_OK || gen <= 1u) {
            JFAIL("negctrl_regress_setup2");
        }
        j_z(&trep, (uint32_t)sizeof(trep));
        trep.struct_size = (uint32_t)sizeof(trep);
        rc = stfs_journal_tree_consistent(&g_jctx, &trep);
        stfs_vm_wprint_dec("WIRE 50 negctrl regress=", (uint64_t)trep.generation_regress);
        stfs_vm_wprint_dec("WIRE 50 negctrl regress_consistent=", (uint64_t)trep.consistent);
        stfs_vm_wprint_dec("WIRE 50 negctrl regress_dangling=", (uint64_t)trep.dangling);
        if (trep.generation_regress == 0u || trep.consistent != 0u || rc != STFS_ERR_CORRUPT) {
            JFAIL("negctrl_regress_not_caught");
        }
        /* 修好：子区世代抬到根的世代 ⇒ 三条判据应当全过 */
        if (j_build_tree(&g_jctx, root, gen) != STFS_OK) {
            JFAIL("restore_after_regress");
        }
        j_z(&trep, (uint32_t)sizeof(trep));
        trep.struct_size = (uint32_t)sizeof(trep);
        rc = stfs_journal_tree_consistent(&g_jctx, &trep);
        stfs_vm_wprint_dec("WIRE 50 negctrl regress_repaired=", (uint64_t)trep.consistent);
        if (rc != STFS_OK || trep.consistent != 1u) {
            JFAIL("restore_regress");
        }
    }

    /* —— ⑫ 负对照④：重放诚实（坏条目不许被静默吞掉）——
     * 检查点层序表先建好，再把根条目区里一条条目的**校验字节**改掉：头记录 CRC 一并
     * 重算（故头记录自洽、簇头 CRC 由 30 重封），只有条目校验字节是坏的。 */
    if (stfs_journal_checkpoint_begin(&g_jctx) != STFS_OK) {
        JFAIL("negctrl_replay_begin");
    }
    j_z(&ck, (uint32_t)sizeof(ck));
    ck.struct_size = (uint32_t)sizeof(ck);
    if (stfs_journal_checkpoint_step(&g_jctx, &ck) != STFS_OK) {
        JFAIL("negctrl_replay_step");
    }
    {
        stfs_journal_head_prefix_t p;
        stfs_st_io_result_t io;
        uint32_t crc;

        rc = stfs_journal_head_read(&g_jctx, root, g_head, J_PAYLOAD, &p);
        if (rc != STFS_OK || p.entry_count == 0u) {
            JFAIL("negctrl_replay_read");
        }
        g_head[p.entry_area_off + 8u] ^= 0xFFu;    /* 第 0 条条目的校验字节 */
        crc = stfs_journal_head_crc(g_head, J_PAYLOAD);
        g_head[J_PAYLOAD - 4u] = (uint8_t)(crc & 0xFFu);
        g_head[J_PAYLOAD - 3u] = (uint8_t)((crc >> 8) & 0xFFu);
        g_head[J_PAYLOAD - 2u] = (uint8_t)((crc >> 16) & 0xFFu);
        g_head[J_PAYLOAD - 1u] = (uint8_t)((crc >> 24) & 0xFFu);
        if (stfs_journal_head_verify(g_head, J_PAYLOAD) != STFS_OK) {
            JFAIL("negctrl_replay_tamper_head_not_selfconsistent");
        }
        j_z(&io, (uint32_t)sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        rc = stfs_st_cluster_write(g_jctx.storage_handle, root, g_head, J_PAYLOAD,
                                   STFS_ST_PURPOSE_NORMAL, &io);
        if (rc != STFS_OK) {
            JFAIL("negctrl_replay_tamper");
        }
    }
    j_z(&tim, (uint32_t)sizeof(tim));
    tim.struct_size = (uint32_t)sizeof(tim);
    rc = stfs_journal_replay_timed(&g_jctx, &tim);
    stfs_vm_wprint_dec("WIRE 50 negctrl replay rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 50 negctrl replay seen=", (uint64_t)tim.entries_seen);
    stfs_vm_wprint_dec("WIRE 50 negctrl replay rejected=", (uint64_t)tim.entries_rejected);
    stfs_vm_wprint_dec("WIRE 50 negctrl replay tree_ok=", (uint64_t)tim.tree_ok);
    if (tim.entries_rejected == 0u || tim.tree_ok != 0u || tim.entries_replayed != 3u) {
        JFAIL("negctrl_replay_silent");
    }
    /* 还原并复核：坏条目清掉后重放必须重新变完整 */
    if (j_build_tree(&g_jctx, root, 1u) != STFS_OK) {
        JFAIL("restore_after_replay");
    }
    if (stfs_journal_checkpoint_begin(&g_jctx) != STFS_OK) {
        JFAIL("restore_replay_begin");
    }
    j_z(&tim, (uint32_t)sizeof(tim));
    tim.struct_size = (uint32_t)sizeof(tim);
    rc = stfs_journal_replay_timed(&g_jctx, &tim);
    stfs_vm_wprint_dec("WIRE 50 negctrl replay_repaired rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 50 negctrl replay_repaired=", (uint64_t)tim.tree_ok);
    if (rc != STFS_OK || tim.tree_ok != 1u || tim.entries_rejected != 0u) {
        JFAIL("restore_replay");
    }

    /* ==========================================================================
     * ⑬ AC-50.10 的**规模点**（C 单元新增）：上界不只有外推，还要有实测锚点
     *
     * 为什么必须"跨出头簇内联容量"：4 KiB 簇下内联条目读头簇时就已到手（零额外簇读），
     * 故条目数小的规模点几乎不产生成本——只有条目**溢出到头簇之外**，规模才真的
     * 变成"簇读数"。故本段把宽条目区（条目区 3 簇 = 内联 263 + 溢出 272×2 = 807）逐条长到
     * 120 → 500 → 600 条，每个规模点各测一次"冷重放（含层序表重建）"与"热重放"。
     * ========================================================================== */
    stfs_vm_wprint("WIRE 50 scale: AC-50.10 anchors (scale factor = block-device reads)");
    if (j_build_scale_tree(&g_jctx, root) != STFS_OK) {
        JFAIL("scale_tree");
    }
    j_z(&trep, (uint32_t)sizeof(trep));
    trep.struct_size = (uint32_t)sizeof(trep);
    rc = stfs_journal_tree_consistent(&g_jctx, &trep);
    stfs_vm_wprint_dec("WIRE 50 scale tree_nodes=", (uint64_t)trep.nodes);
    stfs_vm_wprint_dec("WIRE 50 scale tree_ok=", (uint64_t)trep.consistent);
    if (rc != STFS_OK || trep.consistent != 1u || trep.nodes != 4u) {
        JFAIL("scale_tree_shape");
    }
    stfs_vm_wprint_dec("WIRE 50 scale wide_capacity=", (uint64_t)J_WIDE_CAPACITY);
    j_z(sc_reads, (uint32_t)sizeof(sc_reads));
    j_z(sc_us, (uint32_t)sizeof(sc_us));
    j_z(sc_entries, (uint32_t)sizeof(sc_entries));
    j_z(sc_spill, (uint32_t)sizeof(sc_spill));

    if (j_grow_wide(&g_jctx, 0u, J_SCALE_N1) != STFS_OK) {
        JFAIL("scale_grow120");
    }
    if (j_scale_point(&g_jctx, "WIRE 50 scale n120_cold", 1u, &sc_reads[0], &sc_us[0],
                      &sc_entries[0], &sc_spill[0]) == 0) {
        JFAIL("scale_n120_cold");
    }
    if (j_scale_point(&g_jctx, "WIRE 50 scale n120_warm", 0u, NULL, NULL, NULL, NULL) == 0) {
        JFAIL("scale_n120_warm");
    }
    if (j_grow_wide(&g_jctx, J_SCALE_N1, J_SCALE_N2) != STFS_OK) {
        JFAIL("scale_grow500");
    }
    if (j_scale_point(&g_jctx, "WIRE 50 scale n500_cold", 1u, &sc_reads[1], &sc_us[1],
                      &sc_entries[1], &sc_spill[1]) == 0) {
        JFAIL("scale_n500_cold");
    }
    if (j_scale_point(&g_jctx, "WIRE 50 scale n500_warm", 0u, NULL, NULL, NULL, NULL) == 0) {
        JFAIL("scale_n500_warm");
    }
    if (j_grow_wide(&g_jctx, J_SCALE_N2, J_SCALE_N3) != STFS_OK) {
        JFAIL("scale_grow600");
    }
    if (j_scale_point(&g_jctx, "WIRE 50 scale n600_cold", 1u, &sc_reads[2], &sc_us[2],
                      &sc_entries[2], &sc_spill[2]) == 0) {
        JFAIL("scale_n600_cold");
    }
    if (j_scale_point(&g_jctx, "WIRE 50 scale n600_warm", 0u, NULL, NULL, NULL, NULL) == 0) {
        JFAIL("scale_n600_warm");
    }

    /* 头记录**自述**的容量与刚才真的塞进去的条目数（50 的布局常量 vs 盘上事实） */
    {
        stfs_journal_head_prefix_t p;

        rc = stfs_journal_head_read(&g_jctx, (stfs_cluster_t)J_WIDE_CLUSTER, g_head,
                                    J_PAYLOAD, &p);
        if (rc != STFS_OK) {
            JFAIL("scale_wide_head");
        }
        stfs_vm_wprint_dec("WIRE 50 scale wide_inline_capacity=", (uint64_t)J_WIDE_INLINE);
        stfs_vm_wprint_dec("WIRE 50 scale wide_entry_area_clusters=",
                           (uint64_t)p.entry_area_clusters);
        stfs_vm_wprint_dec("WIRE 50 scale wide_entry_capacity=", (uint64_t)p.entry_capacity);
        stfs_vm_wprint_dec("WIRE 50 scale wide_entry_count=", (uint64_t)p.entry_count);
        if (p.entry_capacity != (uint32_t)J_WIDE_CAPACITY || p.entry_count != J_SCALE_N3 ||
            p.entry_area_clusters != J_WIDE_ENTRY_AREA) {
            JFAIL("scale_wide_capacity");
        }
    }
    /* 规模确实跨出了内联段：条目数 > 内联容量 ⇒ 后 (N−263) 条只可能在溢出簇里 */
    stfs_vm_wprint_dec("WIRE 50 scale spill_entries=",
                       (uint64_t)(J_SCALE_N3 - J_WIDE_INLINE));
    stfs_vm_wprint_dec("WIRE 50 scale reads_grow_ok=",
                       (sc_reads[2] > sc_reads[1] && sc_reads[1] > sc_reads[0]) ? 1u : 0u);
    stfs_vm_wprint_dec("WIRE 50 scale entries_grow_ok=",
                       (sc_entries[2] == (uint64_t)(J_SCALE_N3 + 3u) &&
                        sc_entries[1] == (uint64_t)(J_SCALE_N2 + 3u) &&
                        sc_entries[0] == (uint64_t)(J_SCALE_N1 + 3u))
                           ? 1u
                           : 0u);
    if (sc_reads[2] <= sc_reads[1] || sc_reads[1] <= sc_reads[0]) {
        JFAIL("scale_reads_not_growing");
    }
    if (sc_entries[0] != (uint64_t)(J_SCALE_N1 + 3u) ||
        sc_entries[1] != (uint64_t)(J_SCALE_N2 + 3u) ||
        sc_entries[2] != (uint64_t)(J_SCALE_N3 + 3u)) {
        JFAIL("scale_entries");
    }
    /* 单次簇读成本（由最大规模点反解；供交付说明的"耗时 vs 簇读数"用） */
    {
        uint64_t per_read_ns = (sc_reads[2] != 0u) ? (sc_us[2] * 1000u) / sc_reads[2] : 0u;
        stfs_vm_wprint_dec("WIRE 50 scale per_read_ns_n600=", per_read_ns);
        stfs_vm_wprint_dec("WIRE 50 scale per_read_ns_n500=",
                           (sc_reads[1] != 0u) ? (sc_us[1] * 1000u) / sc_reads[1] : 0u);
        stfs_vm_wprint_dec("WIRE 50 scale per_read_ns_n120=",
                           (sc_reads[0] != 0u) ? (sc_us[0] * 1000u) / sc_reads[0] : 0u);
    }

    /* ==========================================================================
     * ⑭ AC-50.11 分片恢复（C 单元新增）：**真机上处理器具造的"整片读不出来"**
     *
     * 注入面归测试器具：探针的块设备包装层把 `[lba_lo, lba_hi)` 区间内的**读**直接
     * 返回 `EFI_DEVICE_ERROR`（块号区间，写路径不受影响）；包 20 一字未动。
     * 六种情形各打印一份 50 的恢复报告：健康 / 声明不可读（设计路径）/ 真读错误落
     * 区域 1 / 真读错误落区域 2 / 放宽成"整卷不可读"（负对照）/ 撤掉故障后复核。
     * ========================================================================== */
    stfs_vm_wprint("WIRE 50 shard: AC-50.11 region recovery on the real volume");
    if (j_build_shard_tree(&g_jctx, root) != STFS_OK) {
        JFAIL("shard_tree");
    }
    j_z(zones, (uint32_t)sizeof(zones));
    zones[0].start_cluster = 0u;
    zones[0].clusters = J_ZONE0_CLUSTERS;
    zones[1].start_cluster = 1024u;
    zones[1].clusters = J_ZONE1_CLUSTERS;
    zones[2].start_cluster = 2048u;
    zones[2].clusters = J_ZONE2_CLUSTERS;
    stfs_vm_wprint_dec("WIRE 50 shard zones_ok=",
                       (uint64_t)j_zone_selftest(zones, J_ZONE_COUNT, root,
                                                 (stfs_cluster_t)J_CHILD_CLUSTER,
                                                 (stfs_cluster_t)J_SHARD_C_CLUSTER));
    if (j_zone_selftest(zones, J_ZONE_COUNT, root, (stfs_cluster_t)J_CHILD_CLUSTER,
                        (stfs_cluster_t)J_SHARD_C_CLUSTER) == 0u) {
        JFAIL("shard_zones");
    }
    /* 区域 → 介质块号区间：簇号走 30 自述的段映射，再按设备块大小换算成块号 */
    spb = stfs_vm_io_block_sectors();
    stfs_vm_wprint_dec("WIRE 50 shard block_sectors=", spb);
    if (spb == 0u) {
        JFAIL("shard_block_sectors");
    }
    {
        uint64_t l0 = 0u, l1 = 0u, l2 = 0u, l3 = 0u, lB = 0u;
        const uint64_t cluster_sectors = (uint64_t)(J_CLUSTER_SIZE / 512u);

        if (j_cluster_lba(&g_jctx.storage, (stfs_cluster_t)0u, &l0) == 0 ||
            j_cluster_lba(&g_jctx.storage, (stfs_cluster_t)1024u, &l1) == 0 ||
            j_cluster_lba(&g_jctx.storage, (stfs_cluster_t)2048u, &l2) == 0 ||
            j_cluster_lba(&g_jctx.storage, (stfs_cluster_t)3072u, &l3) == 0 ||
            j_cluster_lba(&g_jctx.storage, (stfs_cluster_t)J_GRAND_CLUSTER, &lB) == 0) {
            JFAIL("shard_lba");
        }
        region01_lo = l0 / spb;
        region1_lo = l1 / spb;
        region1_hi = l2 / spb;
        region2_lo = l2 / spb;
        region2_hi = l3 / spb;
        /* A 项"片内坏道"的注入区间：**只覆盖簇 B(1056) 的簇内扇区**。
         * 与 (c) 的 [region1_lo, region1_hi)（整片 1）形成对照：同片的 A(1024) 不受影响。 */
        partial_lo = lB / spb;
        partial_hi = (lB + cluster_sectors) / spb;
        if (partial_hi <= partial_lo) {
            partial_hi = partial_lo + 1u; /* 设备块比簇大时至少盖住承载它的那一个块 */
        }
    }
    j_kv("WIRE 50 shard fault", " lo(region1)", region1_lo);
    j_kv("WIRE 50 shard fault", " hi(region1)", region1_hi);
    j_kv("WIRE 50 shard fault", " lo(region2)", region2_lo);
    j_kv("WIRE 50 shard fault", " hi(region2)", region2_hi);
    j_kv("WIRE 50 shard fault", " lo(partial B)", partial_lo);
    j_kv("WIRE 50 shard fault", " hi(partial B)", partial_hi);

    /* —— (a) 健康：无故障、三个区域全部声明可读 —— */
    readable[0] = 1u;
    readable[1] = 1u;
    readable[2] = 1u;
    stfs_vm_io_fault_disarm();
    if (stfs_journal_region_set(&g_jctx, zones, readable, J_ZONE_COUNT) != STFS_OK) {
        JFAIL("shard_region_set");
    }
    j_z(&rp_now, (uint32_t)sizeof(rp_now));
    rp_now.struct_size = (uint32_t)sizeof(rp_now);
    rc = stfs_journal_recover_region(&g_jctx, J_SHARD_REGION, &rp_now);
    j_shard_report("WIRE 50 shard healthy", &rp_now);
    j_kv("WIRE 50 shard healthy", " rc", (uint64_t)(uint32_t)(-rc));
    if (rc != STFS_OK || rp_now.nodes_total != 5u || rp_now.nodes_lost != 0u ||
        rp_now.entries_kept != 4u || rp_now.kept_count != 4u) {
        JFAIL("shard_healthy");
    }

    /* —— (b) 声明区域 1 整片不可读（50 的设计路径：连它的头簇都不读）—— */
    readable[1] = 0u;
    if (stfs_journal_region_set(&g_jctx, zones, readable, J_ZONE_COUNT) != STFS_OK) {
        JFAIL("shard_region_set_decl");
    }
    stfs_vm_io_reset();
    j_z(&rp_now, (uint32_t)sizeof(rp_now));
    rp_now.struct_size = (uint32_t)sizeof(rp_now);
    rc = stfs_journal_recover_region(&g_jctx, J_SHARD_REGION, &rp_now);
    j_shard_report("WIRE 50 shard decl", &rp_now);
    j_kv("WIRE 50 shard decl", " rc", (uint64_t)(uint32_t)(-rc));
    j_kv("WIRE 50 shard decl", " reads", stfs_vm_io_reads());
    if (rc != STFS_OK || rp_now.region_readable != 0u || rp_now.nodes_total != 3u ||
        rp_now.nodes_lost != 1u || rp_now.links_lost != 1u || rp_now.entries_kept != 3u ||
        rp_now.entries_lost_in_region != 1u || rp_now.lost_node_count != 1u ||
        rp_now.lost_node_cluster[0] != (stfs_cluster_t)J_CHILD_CLUSTER) {
        JFAIL("shard_decl");
    }

    /* —— (c) **真读错误**落在区域 1（声明仍说"可读"）⇒ 50 必须把这个真错误处理掉 —— */
    readable[1] = 1u;
    if (stfs_journal_region_set(&g_jctx, zones, readable, J_ZONE_COUNT) != STFS_OK) {
        JFAIL("shard_region_set_real1");
    }
    stfs_vm_io_fault_arm(region1_lo, region1_hi);
    stfs_vm_io_reset();
    j_z(&rp_pos, (uint32_t)sizeof(rp_pos));
    rp_pos.struct_size = (uint32_t)sizeof(rp_pos);
    rc = stfs_journal_recover_region(&g_jctx, J_SHARD_REGION, &rp_pos);
    shard_hits = stfs_vm_io_fault_hits();
    stfs_vm_io_fault_disarm();
    j_shard_report("WIRE 50 shard real1", &rp_pos);
    j_kv("WIRE 50 shard real1", " rc", (uint64_t)(uint32_t)(-rc));
    j_kv("WIRE 50 shard real1", " fault_hits", shard_hits);
    j_kv("WIRE 50 shard real1", " reads", stfs_vm_io_reads());
    if (rc != STFS_OK || shard_hits == 0u || rp_pos.nodes_total != 3u ||
        rp_pos.nodes_lost != 1u || rp_pos.entries_kept != 3u || rp_pos.kept_count != 3u) {
        JFAIL("shard_real1");
    }

    /* —— (c2) **片内坏道**（A 项：同一片内只有部分簇坏）——
     *
     * 区域 1 **声明可读**，但注入区间只覆盖簇 B(1056)：同一片里的 A(1024) 仍可读。
     * 于是 50 只该丢掉 B 这一个日志区，A 与另一支 (C/D) 全数在册。
     * 与 (b) 声明整片不可读 / (c) 整片真读错误（两者都丢 A(1024)）对照，判据是
     * **存活集严格更宽 + 点名的坏簇不同**：
     *   (b)/(c)  丢 A(1024)：nodes_total=3, entries_kept=3, kept_regions=002
     *   (c2)     丢 B(1056)：nodes_total=4, entries_kept=4, kept_regions=0012
     * 若哪天把"实测到的单个坏簇"当成整片不可读处理，nodes_total 会掉回 3 ⇒ 本断言报红。
     */
    {
        stfs_region_report_t rp_part;

        readable[1] = 1u;
        if (stfs_journal_region_set(&g_jctx, zones, readable, J_ZONE_COUNT) != STFS_OK) {
            JFAIL("shard_region_set_partial");
        }
        stfs_vm_io_fault_arm(partial_lo, partial_hi);
        stfs_vm_io_reset();
        j_z(&rp_part, (uint32_t)sizeof(rp_part));
        rp_part.struct_size = (uint32_t)sizeof(rp_part);
        rc = stfs_journal_recover_region(&g_jctx, J_SHARD_REGION, &rp_part);
        shard_hits = stfs_vm_io_fault_hits();
        stfs_vm_io_fault_disarm();
        j_shard_report("WIRE 50 shard partial", &rp_part);
        j_kv("WIRE 50 shard partial", " rc", (uint64_t)(uint32_t)(-rc));
        j_kv("WIRE 50 shard partial", " fault_hits", shard_hits);
        j_kv("WIRE 50 shard partial", " reads", stfs_vm_io_reads());
        if (rc != STFS_OK || shard_hits == 0u || rp_part.region_readable != 1u ||
            rp_part.nodes_total != 4u || rp_part.nodes_lost != 1u ||
            rp_part.links_lost != 1u || rp_part.entries_kept != 4u ||
            rp_part.entries_lost_in_region != 1u || rp_part.lost_node_count != 1u ||
            rp_part.lost_node_cluster[0] != (stfs_cluster_t)J_GRAND_CLUSTER) {
            JFAIL("shard_partial");
        }
        /* 存活集差异（"粒度不同"的机器判据）：片内坏必须**严格更宽**于整片坏。 */
        stfs_vm_wprint_dec("WIRE 50 shard partial_beats_decl=",
                           (uint64_t)((rp_part.nodes_total > rp_pos.nodes_total) ? 1u : 0u));
        stfs_vm_wprint_dec("WIRE 50 shard partial_nodes_extra=",
                           (uint64_t)(rp_part.nodes_total - rp_pos.nodes_total));
        stfs_vm_wprint_dec("WIRE 50 shard partial_entries_extra=",
                           (uint64_t)(rp_part.entries_kept - rp_pos.entries_kept));
        if (!(rp_part.nodes_total > rp_pos.nodes_total &&
              rp_part.entries_kept > rp_pos.entries_kept)) {
            JFAIL("shard_partial_not_finer");
        }
    }

    /* —— (d) 真读错误落在**另一个**区域（区域 2）⇒ 存活集必须随之改变 —— */
    stfs_vm_io_fault_arm(region2_lo, region2_hi);
    stfs_vm_io_reset();
    j_z(&rp_now, (uint32_t)sizeof(rp_now));
    rp_now.struct_size = (uint32_t)sizeof(rp_now);
    rc = stfs_journal_recover_region(&g_jctx, 2u, &rp_now);
    shard_hits = stfs_vm_io_fault_hits();
    stfs_vm_io_fault_disarm();
    j_shard_report("WIRE 50 shard real2", &rp_now);
    j_kv("WIRE 50 shard real2", " rc", (uint64_t)(uint32_t)(-rc));
    j_kv("WIRE 50 shard real2", " fault_hits", shard_hits);
    if (rc != STFS_OK || shard_hits == 0u || rp_now.nodes_total != 3u ||
        rp_now.nodes_lost != 1u || rp_now.entries_kept != 3u) {
        JFAIL("shard_real2");
    }

    /* —— (e) 负对照：把注入范围**放宽成整卷不可读**（区域 0 也一起坏）⇒ 必须多丢 —— */
    stfs_vm_io_fault_arm(region01_lo, region1_hi);
    stfs_vm_io_reset();
    j_z(&rp_wide, (uint32_t)sizeof(rp_wide));
    rp_wide.struct_size = (uint32_t)sizeof(rp_wide);
    rc = stfs_journal_recover_region(&g_jctx, J_SHARD_REGION, &rp_wide);
    shard_hits = stfs_vm_io_fault_hits();
    stfs_vm_io_fault_disarm();
    j_shard_report("WIRE 50 shard wide", &rp_wide);
    j_kv("WIRE 50 shard wide", " rc", (uint64_t)(uint32_t)(-rc));
    j_kv("WIRE 50 shard wide", " fault_hits", shard_hits);
    if (rc != STFS_OK || shard_hits == 0u || rp_wide.nodes_total != 0u ||
        rp_wide.entries_kept != 0u || rp_wide.kept_count != 0u) {
        JFAIL("shard_wide");
    }
    /* "多丢"的机器判据：正例（区域 1 坏）的在册条目与读到的节点都必须**多于**放宽后 */
    wide_ok = ((rp_pos.entries_kept > rp_wide.entries_kept) &&
               (rp_pos.nodes_total > rp_wide.nodes_total) &&
               (rp_pos.kept_count > rp_wide.kept_count))
                  ? 1u
                  : 0u;
    stfs_vm_wprint_dec("WIRE 50 shard pos_beats_wide=", (uint64_t)wide_ok);
    if (wide_ok == 0u) {
        JFAIL("shard_wide_not_worse");
    }

    /* —— (f) 撤掉故障后复核：健康报告必须原样回来（证明 (c)(d)(e) 的丢失是故障造成的）—— */
    stfs_vm_io_fault_disarm();
    readable[1] = 1u;
    if (stfs_journal_region_set(&g_jctx, zones, readable, J_ZONE_COUNT) != STFS_OK) {
        JFAIL("shard_region_set_after");
    }
    stfs_vm_io_reset();
    j_z(&rp_now, (uint32_t)sizeof(rp_now));
    rp_now.struct_size = (uint32_t)sizeof(rp_now);
    rc = stfs_journal_recover_region(&g_jctx, J_SHARD_REGION, &rp_now);
    j_shard_report("WIRE 50 shard after", &rp_now);
    j_kv("WIRE 50 shard after", " rc", (uint64_t)(uint32_t)(-rc));
    j_kv("WIRE 50 shard after", " fault_hits", stfs_vm_io_fault_hits());
    if (rc != STFS_OK || rp_now.nodes_total != 5u || rp_now.nodes_lost != 0u ||
        rp_now.entries_kept != 4u || stfs_vm_io_fault_hits() != 0u) {
        JFAIL("shard_after");
    }
    /* 分片恢复全程**零写**（恢复是只读判定；本器具也不给写注入） */
    stfs_vm_wprint_dec("WIRE 50 shard writes_injected=", (uint64_t)0u);

    /* —— (g) `O-50.11-1/-2` 的闭环：**同一个物理事实**（区域 1 整片读不出来），
     * 无论由"调用方声明"还是由"设备真读错误"发现，丢失诊断都必须**逐项同义**：
     * `links_lost` / `entries_lost_in_region` / `lost_node_count` / `lost_node_cluster[]`。
     * 修复前真故障路径只记 `nodes_lost`（另三项全 0），下游按丢失簇号定位时是哑的。 */
    {
        stfs_region_report_t decl;
        uint32_t same_ok;
        uint32_t reverted_same;

        /* 声明路径报告（与 (b) 同参数） */
        readable[1] = 0u;
        if (stfs_journal_region_set(&g_jctx, zones, readable, J_ZONE_COUNT) != STFS_OK) {
            JFAIL("shard_region_set_diag");
        }
        stfs_vm_io_reset();
        j_z(&decl, (uint32_t)sizeof(decl));
        decl.struct_size = (uint32_t)sizeof(decl);
        rc = stfs_journal_recover_region(&g_jctx, J_SHARD_REGION, &decl);
        readable[1] = 1u;
        if (stfs_journal_region_set(&g_jctx, zones, readable, J_ZONE_COUNT) != STFS_OK) {
            JFAIL("shard_region_set_diag2");
        }
        /* 真故障路径报告（与 (c) 同参数） */
        stfs_vm_io_fault_arm(region1_lo, region1_hi);
        stfs_vm_io_reset();
        j_z(&rp_pos, (uint32_t)sizeof(rp_pos));
        rp_pos.struct_size = (uint32_t)sizeof(rp_pos);
        rc = stfs_journal_recover_region(&g_jctx, J_SHARD_REGION, &rp_pos);
        stfs_vm_io_fault_disarm();
        if (rc != STFS_OK) {
            JFAIL("shard_diag_real");
        }
        same_ok = j_diag_same(&decl, &rp_pos);
        j_kv("WIRE 50 shard diag", " links_decl", (uint64_t)decl.links_lost);
        j_kv("WIRE 50 shard diag", " links_real", (uint64_t)rp_pos.links_lost);
        j_kv("WIRE 50 shard diag", " lostn_decl", (uint64_t)decl.lost_node_count);
        j_kv("WIRE 50 shard diag", " lostn_real", (uint64_t)rp_pos.lost_node_count);
        j_kv("WIRE 50 shard diag", " lost0_real", (uint64_t)rp_pos.lost_node_cluster[0]);
        j_kv("WIRE 50 shard diag", " inreg_decl", (uint64_t)decl.entries_lost_in_region);
        j_kv("WIRE 50 shard diag", " inreg_real", (uint64_t)rp_pos.entries_lost_in_region);
        j_kv("WIRE 50 shard diag", " same", (uint64_t)same_ok);
        if (same_ok == 0u) {
            JFAIL("shard_diag_mismatch");
        }
        /* 能红的负对照：把真故障报告的三项**抹回修复前的样子** ⇒ 同一判据必须变红 */
        {
            stfs_region_report_t reverted = rp_pos;

            reverted.links_lost = 0u;
            reverted.lost_node_count = 0u;
            reverted.entries_lost_in_region = 0u;
            reverted_same = j_diag_same(&decl, &reverted);
            j_kv("WIRE 50 shard nc", " revert_same", (uint64_t)reverted_same);
            if (reverted_same != 0u) {
                JFAIL("shard_diag_negctrl_not_red");
            }
        }
    }

    /* ==========================================================================
     * ⑯ W1 输入侧（带坏簇来源）+ W2 盘面区域划分（**真机加性断言**）
     *
     * W1：坏道位图的**唯一所有者是 30**；50 只**消费**调用方注入的查询回调
     *     （典型实现一行转发 `stfs_st_cluster_is_bad()`），**不新增第二份坏道清单**。
     *     "能查到 ⇒ 提前跳过（连头簇都不读）；查不到 ⇒ 靠读失败兜底"，两条路径的报告
     *     必须**逐项同义**（`j_diag_same`）。
     * W2：盘面 zone（外/中/内圈）划分归 **30**（`stfs_st_zone_plan()`）；50 只消费。
     *     本段把 **30 划分出的簇区间**与**真机读出的几何**对拍（段数 / 簇总数 / 首簇 LBA）。
     * ========================================================================== */
    stfs_vm_wprint("WIRE 50 badcluster: AC-50.11 input side (known-bad probe, no read fault)");
    {
        stfs_region_report_t rp_plain, rp_probe, rp_react;
        const stfs_journal_stats_t *bst;
        uint32_t bad = 0xFFFFu;
        uint64_t r0 = 0u, reads_plain = 0u, reads_probe = 0u, hits = 0u;
        uint32_t nc_same = 0u, nc_red = 0u;

        /* (0) 30 的簇级坏道查询在**真卷**上可用，且**不是一律报坏**：
         *     簇 1024（`J_CHILD_CLUSTER`）在**本单元前面的故障注入里真的读过并失败过**
         *     ⇒ 30 按设计把这次读错误登记进了持久位图（bad=1）；簇 4096 从未落在任何
         *     注入窗口里 ⇒ bad=0。这条对拍正好证明"输入侧"的**数据源**在真机上非空且可辨。
         *     先把 30 的脏位图分片落盘（客户机内部写），使"坏道登记是持久事实"在随后的
         *     只读查询里稳定可见（不依赖缓存是否被淘汰）。 */
        {
            stfs_st_flush_result_t fr;
            uint32_t b_hit = 0xFFFFu, b_clean = 0xFFFFu;
            stfs_status_t q1, q2;

            j_z(&fr, (uint32_t)sizeof(fr));
            fr.struct_size = (uint32_t)sizeof(fr);
            (void)stfs_st_flush(g_jctx.storage_handle, 1u, &fr);
            q1 = stfs_st_cluster_is_bad(g_jctx.storage_handle,
                                       (stfs_cluster_t)J_CHILD_CLUSTER, &b_hit);
            q2 = stfs_st_cluster_is_bad(g_jctx.storage_handle, (stfs_cluster_t)4096u,
                                        &b_clean);
            j_kv("WIRE 50 badcluster", " query_bad_rc", (uint64_t)(uint32_t)(-q1));
            j_kv("WIRE 50 badcluster", " query_bad", (uint64_t)b_hit);
            j_kv("WIRE 50 badcluster", " query_clean_rc", (uint64_t)(uint32_t)(-q2));
            j_kv("WIRE 50 badcluster", " query_clean", (uint64_t)b_clean);
            if (q1 != STFS_OK || b_hit != 1u || q2 != STFS_OK || b_clean != 0u) {
                JFAIL("badcluster_query");
            }
        }
        /* (0b) `STFS_ST_OPEN_NO_BITMAP` ⇒ 查询必须"查不到"（NOT_SUPPORTED，且不猜测） */
        {
            static stfs_st_context_t nb_st;
            stfs_handle_t nb_h = STFS_HANDLE_INVALID;
            stfs_status_t nrc;

            j_bind_storage(&nb_st, safe, partition_sectors);
            nb_st.flags = STFS_ST_OPEN_NO_BITMAP;
            nrc = stfs_st_open(&nb_st, &nb_h);
            bad = 0xFFFFu;
            if (nrc == STFS_OK) {
                nrc = stfs_st_cluster_is_bad(nb_h, (stfs_cluster_t)J_CHILD_CLUSTER, &bad);
                (void)stfs_st_close(nb_h);
            }
            j_kv("WIRE 50 badcluster", " nobitmap_rc", (uint64_t)(uint32_t)(-nrc));
            j_kv("WIRE 50 badcluster", " nobitmap_bad", (uint64_t)bad);
            if (nrc != STFS_ERR_NOT_SUPPORTED || bad != 0u) {
                JFAIL("badcluster_nobitmap");
            }
        }
        if (stfs_journal_region_set(&g_jctx, zones, readable, J_ZONE_COUNT) != STFS_OK) {
            JFAIL("badcluster_region_set");
        }
        /* (1) 标定：无探针、无故障 ⇒ 全量遍历（拿到读数基线） */
        stfs_vm_io_fault_disarm();
        stfs_vm_io_reset(); /* 计数归零：`fault_hits` 是本单元自己的判据（全局计数会被前面几段累加） */
        if (stfs_journal_bad_probe_set(&g_jctx, NULL, NULL) != STFS_OK) {
            JFAIL("badcluster_clear");
        }
        r0 = stfs_vm_io_reads();
        j_z(&rp_plain, (uint32_t)sizeof(rp_plain));
        rp_plain.struct_size = (uint32_t)sizeof(rp_plain);
        rc = stfs_journal_recover_region(&g_jctx, J_SHARD_REGION, &rp_plain);
        reads_plain = stfs_vm_io_reads() - r0;
        j_kv("WIRE 50 badcluster plain", " rc", (uint64_t)(uint32_t)(-rc));
        j_kv("WIRE 50 badcluster plain", " reads", reads_plain);
        j_kv("WIRE 50 badcluster plain", " nodes_total", (uint64_t)rp_plain.nodes_total);
        j_kv("WIRE 50 badcluster plain", " nodes_lost", (uint64_t)rp_plain.nodes_lost);
        if (rc != STFS_OK || rp_plain.nodes_lost != 0u || reads_plain < 2u) {
            JFAIL("badcluster_plain");
        }
        /* (2) **输入侧**：器具说簇 1056 已知坏 ⇒ 连它的头簇都不读（不注入故障） */
        g_bc_calls = 0u;
        if (stfs_journal_bad_probe_set(&g_jctx, j_bc_probe, NULL) != STFS_OK) {
            JFAIL("badcluster_set");
        }
        stfs_vm_io_fault_disarm();
        stfs_vm_io_reset(); /* 本次运行**一个读故障都没有**：hits 必须为 0 */
        r0 = stfs_vm_io_reads();
        j_z(&rp_probe, (uint32_t)sizeof(rp_probe));
        rp_probe.struct_size = (uint32_t)sizeof(rp_probe);
        rc = stfs_journal_recover_region(&g_jctx, J_SHARD_REGION, &rp_probe);
        reads_probe = stfs_vm_io_reads() - r0;
        hits = stfs_vm_io_fault_hits();
        j_shard_report("WIRE 50 badcluster probe", &rp_probe);
        j_kv("WIRE 50 badcluster probe", " rc", (uint64_t)(uint32_t)(-rc));
        j_kv("WIRE 50 badcluster probe", " reads", reads_probe);
        j_kv("WIRE 50 badcluster probe", " plain_reads", reads_plain);
        j_kv("WIRE 50 badcluster probe", " probe_calls", g_bc_calls);
        j_kv("WIRE 50 badcluster probe", " fault_hits", hits);
        bst = stfs_journal_stats((stfs_handle_t)(uintptr_t)&g_jctx);
        j_kv("WIRE 50 badcluster probe", " skips",
             (bst != NULL) ? bst->bad_cluster_skips : 0xFFFFFFFFFFFFFFFFULL);
        if (rc != STFS_OK || hits != 0u || g_bc_calls < 2u ||
            rp_probe.nodes_lost != 1u ||
            rp_probe.lost_node_cluster[0] != (stfs_cluster_t)J_GRAND_CLUSTER ||
            rp_probe.nodes_total != rp_plain.nodes_total - 1u ||
            reads_probe + 1u != reads_plain) {
            JFAIL("badcluster_probe");
        }
        /* (3) **反应式**：撤掉探针，让同一个簇的头簇真读失败 ⇒ 报告必须同义 */
        if (stfs_journal_bad_probe_set(&g_jctx, NULL, NULL) != STFS_OK) {
            JFAIL("badcluster_clear2");
        }
        stfs_vm_io_fault_arm(partial_lo, partial_hi);
        stfs_vm_io_reset(); /* 只统计本次注入的命中 */
        j_z(&rp_react, (uint32_t)sizeof(rp_react));
        rp_react.struct_size = (uint32_t)sizeof(rp_react);
        rc = stfs_journal_recover_region(&g_jctx, J_SHARD_REGION, &rp_react);
        hits = stfs_vm_io_fault_hits();
        stfs_vm_io_fault_disarm();
        nc_same = j_diag_same(&rp_probe, &rp_react);
        nc_red = j_diag_same(&rp_plain, &rp_react);
        j_kv("WIRE 50 badcluster react", " rc", (uint64_t)(uint32_t)(-rc));
        j_kv("WIRE 50 badcluster react", " fault_hits", hits);
        j_kv("WIRE 50 badcluster react", " nodes_total", (uint64_t)rp_react.nodes_total);
        j_kv("WIRE 50 badcluster react", " nodes_lost", (uint64_t)rp_react.nodes_lost);
        j_kv("WIRE 50 badcluster same", " probe_vs_react", (uint64_t)nc_same);
        j_kv("WIRE 50 badcluster nc", " ignored_probe_same", (uint64_t)nc_red);
        if (rc != STFS_OK || hits == 0u || nc_same != 1u || nc_red != 0u) {
            JFAIL("badcluster_same");
        }
    }

    stfs_vm_wprint("WIRE 50 zoneplan: W2 disk zones from 30's geometry (real volume)");
    {
        stfs_st_zone_t zp[STFS_STORAGE_ZONE_MAX];
        stfs_st_geometry_t gcopy;
        stfs_st_geometry_t gsave = g_jctx.storage.geometry;
        stfs_region_report_t rp_z;
        const uint64_t csz = (uint64_t)(J_CLUSTER_SIZE / 512u);
        uint64_t sum = 0u, total = 0u, first_lba = 0u, lba_i = 0u;
        uint32_t zn = 7u, i, contig = 1u, inside = 1u;
        stfs_status_t zrc, zrc_nc, zrc_from, zrc_bogus;
        uint32_t regions_ok = 1u, table_intact = 0u;

        j_z(zp, (uint32_t)sizeof(zp));
        zrc = stfs_st_zone_plan(&g_jctx.storage.geometry,
                                STFS_STORAGE_ZONE_DEFAULT_COUNT, zp,
                                STFS_STORAGE_ZONE_MAX, &zn);
        for (i = 0u; i < g_jctx.storage.geometry.segment_count; i++) {
            total += g_jctx.storage.geometry.segments[i].sectors / csz;
        }
        for (i = 0u; i < zn && i < STFS_STORAGE_ZONE_MAX; i++) {
            sum += (uint64_t)zp[i].clusters;
            if (i == 0u) {
                if (zp[i].start_cluster != 0u) {
                    contig = 0u;
                }
            } else if ((uint64_t)zp[i].start_cluster !=
                       (uint64_t)zp[i - 1u].start_cluster + zp[i - 1u].clusters) {
                contig = 0u;
            }
            if (j_cluster_lba(&g_jctx.storage, zp[i].start_cluster, &lba_i) == 0 ||
                lba_i < (uint64_t)STFS_STORAGE_DEFAULT_DATA_START_LBA) {
                inside = 0u; /* 片首落进元数据区（或映射不出 LBA） */
            }
            if (i == 0u) {
                first_lba = lba_i;
            }
        }
        j_kv("WIRE 50 zoneplan", " rc", (uint64_t)(uint32_t)(-zrc));
        j_kv("WIRE 50 zoneplan", " zones", (uint64_t)zn);
        j_kv("WIRE 50 zoneplan", " segments", (uint64_t)g_jctx.storage.geometry.segment_count);
        j_kv("WIRE 50 zoneplan", " total_clusters", total);
        j_kv("WIRE 50 zoneplan", " sum_clusters", sum);
        j_kv("WIRE 50 zoneplan", " contiguous", (uint64_t)contig);
        j_kv("WIRE 50 zoneplan", " inside_data", (uint64_t)inside);
        j_kv("WIRE 50 zoneplan", " first_lba", first_lba);
        j_kv("WIRE 50 zoneplan", " data_start", (uint64_t)STFS_STORAGE_DEFAULT_DATA_START_LBA);
        j_kv("WIRE 50 zoneplan", " z0_clusters", (uint64_t)zp[0].clusters);
        j_kv("WIRE 50 zoneplan", " z1_start", (uint64_t)zp[1].start_cluster);
        j_kv("WIRE 50 zoneplan", " z2_clusters", (uint64_t)zp[2].clusters);
        if (zrc != STFS_OK || zn != STFS_STORAGE_ZONE_DEFAULT_COUNT || sum != total ||
            contig != 1u || inside != 1u) {
            JFAIL("zoneplan");
        }
        /* 负对照（能红）：几何压住元数据 ⇒ 30 必须拒绝划分（区域边界不得被当成可写区域） */
        gcopy = g_jctx.storage.geometry;
        gcopy.segments[0].start_lba = 0u;
        zn = 7u;
        zrc_nc = stfs_st_zone_plan(&gcopy, STFS_STORAGE_ZONE_DEFAULT_COUNT, zp,
                                   STFS_STORAGE_ZONE_MAX, &zn);
        j_kv("WIRE 50 zoneplan nc", " metadata_overlap_rc",
             (uint64_t)(uint32_t)(-zrc_nc));
        j_kv("WIRE 50 zoneplan nc", " zones_after_fail", (uint64_t)zn);
        if (zrc_nc != STFS_ERR_INVALID_ARG) {
            JFAIL("zoneplan_nc");
        }
        /* 消费侧：按**真几何**登记区域表 ⇒ 三片都可询问 */
        zrc_from = stfs_journal_region_set_from_geometry(&g_jctx,
                                                         STFS_STORAGE_ZONE_DEFAULT_COUNT);
        for (i = 0u; i < STFS_STORAGE_ZONE_DEFAULT_COUNT; i++) {
            j_z(&rp_z, (uint32_t)sizeof(rp_z));
            rp_z.struct_size = (uint32_t)sizeof(rp_z);
            if (stfs_journal_recover_region(&g_jctx, i, &rp_z) != STFS_OK ||
                rp_z.region_count != STFS_STORAGE_ZONE_DEFAULT_COUNT) {
                regions_ok = 0u;
            }
        }
        /* 负对照：把几何临时改成"压住元数据" ⇒ 50 的入口必须报错，且**表不动** */
        g_jctx.storage.geometry = gcopy;
        zrc_bogus = stfs_journal_region_set_from_geometry(&g_jctx,
                                                          STFS_STORAGE_ZONE_DEFAULT_COUNT);
        g_jctx.storage.geometry = gsave; /* 立刻复原 */
        j_z(&rp_z, (uint32_t)sizeof(rp_z));
        rp_z.struct_size = (uint32_t)sizeof(rp_z);
        if (stfs_journal_recover_region(&g_jctx, 2u, &rp_z) == STFS_OK &&
            rp_z.region_count == STFS_STORAGE_ZONE_DEFAULT_COUNT) {
            table_intact = 1u;
        }
        j_kv("WIRE 50 zoneplan from_geometry", " rc", (uint64_t)(uint32_t)(-zrc_from));
        j_kv("WIRE 50 zoneplan from_geometry", " regions_ok", (uint64_t)regions_ok);
        j_kv("WIRE 50 zoneplan nc", " bogus_geometry_rc", (uint64_t)(uint32_t)(-zrc_bogus));
        j_kv("WIRE 50 zoneplan nc", " table_intact", (uint64_t)table_intact);
        if (zrc_from != STFS_OK || regions_ok != 1u ||
            zrc_bogus != STFS_ERR_INVALID_ARG || table_intact != 1u) {
            JFAIL("zoneplan_from_geometry");
        }
    }

    /* 恢复成常规三节点树，让终态复核与"只读诊断"看到的形状可预期 */
    if (j_build_tree(&g_jctx, root, 1u) != STFS_OK) {
        JFAIL("shard_restore_tree");
    }

    /* —— ⑮ 终态复核 + 观测计数（不是"仅测试可见"的旁路统计）—— */
    j_z(&trep, (uint32_t)sizeof(trep));
    trep.struct_size = (uint32_t)sizeof(trep);
    rc = stfs_journal_tree_consistent(&g_jctx, &trep);
    stfs_vm_wprint_dec("WIRE 50 final rc=", (uint64_t)(uint32_t)(-rc));
    stfs_vm_wprint_dec("WIRE 50 final consistent=", (uint64_t)trep.consistent);
    stfs_vm_wprint_dec("WIRE 50 final nodes=", (uint64_t)trep.nodes);
    if (rc != STFS_OK || trep.consistent != 1u) {
        JFAIL("final");
    }
    jst = stfs_journal_stats((stfs_handle_t)(uintptr_t)&g_jctx);
    if (jst == NULL) {
        JFAIL("stats_null");
    }
    stfs_vm_wprint_dec("WIRE 50 stats head_reads=", jst->head_reads);
    stfs_vm_wprint_dec("WIRE 50 stats entry_check_failures=", jst->entry_check_failures);
    if (jst->entry_check_failures == 0u) {
        JFAIL("stats_missing_check_failures");   /* 坏条目那次必须留下计数 */
    }
    stfs_journal_close(&g_jctx);
    return 1;
}

/* ---------------------------------------------------------------- 入口 */

int stfs_vm_journal(stfs_safe_context_t *safe, uint64_t partition_sectors,
                    uint32_t cluster_size)
{
    int ok;

    if (safe == 0 || partition_sectors == 0u) {
        stfs_vm_wprint("WIRE 50 FAIL bad_args");
        return 0;
    }
    if (cluster_size != J_CLUSTER_SIZE) {
        /* 本探针的镜像按 4 KiB 簇档格式化（L1 工具的默认档）；其它档不在本轮取证范围 */
        stfs_vm_wprint_dec("WIRE 50 FAIL unsupported_cluster_size=", (uint64_t)cluster_size);
        return 0;
    }

    stfs_vm_wprint("WIRE 50 journal: 40 ledger + 50 checkpoint/interrupt/resume/replay");
    stfs_vm_wprint_dec("WIRE 50 journal abi=", (uint64_t)STFS_ABI_MAJOR);
    j_clock_init();
    if (g_clock_kind == 0u) {
        JFAIL("no_clock");
    }

    g_fail_40 = 0u;
    j_case_40(safe, partition_sectors);
    stfs_vm_wprint_dec("WIRE 40 side_ok=", (uint64_t)(g_fail_40 == 0u ? 1u : 0u));
    ok = j_case_50(safe, partition_sectors);
    if (ok == 0 || g_fail_40 != 0u) {
        stfs_vm_wprint("WIRE 50 FAIL");
        return 0;
    }
    stfs_vm_wprint("WIRE 50 PASS");
    return 1;
}
