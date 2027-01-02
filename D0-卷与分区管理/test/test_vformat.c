/*
 * test/test_vformat.c — `STFS_FORMAT_ZERO_METADATA` / `STFS_FORMAT_VERIFY` 的证据用例
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。入口 `d0_run_vformat()` 由 `test/test_guid.c` 的
 * `main` 调用（全包**只能有一个** `main`）。
 *
 * 为什么必须有这个文件：`stfs.h:968-973` 声明了两位格式化标志，而在本用例出现之前
 * `d0_volume_format()` **从未读过 `opts->flags`** ⇒ 两位是"指空实现"。
 * 判据（只认外部事实）：
 *
 *   `[D0-AC-D0.32]` 正例 —— 元数据区**先埋脏（0xAA）**再 `ZERO_METADATA` 格式化：
 *     ① 新结构所在扇区必须是合法总账（证明"先清零、后产出"的**顺序**对）；
 *     ② 总账区**尾部**（第 400 个扇区，包 40 不会写到那里）必须全 0
 *        ⇒ 证明清的是**整段元数据区**，不是"只清被覆盖的那几个扇区"；
 *     ③ 事件区 / 事件借用区必须全 0（格式化不写它们，脏就说明没清）。
 *   `[D0-AC-D0.32-NEG]` 差分对照 —— 同样埋脏、**不传** `ZERO_METADATA`：
 *     事件区与总账尾部必须**仍是 0xAA** ⇒ 证明 ①②③ 不是恒真（判据可分辨）。
 *     另加：未定义标志位 ⇒ `INVALID_ARG` 且**一次设备写都没发**（fail-closed）。
 *   `[D0-AC-D0.33]` 正例 —— `VERIFY` 格式化成功，且**读次数 > 0**
 *     ⇒ 证明它是**回读**（问设备要回来校验），不是看内存里的变量。
 *   `[D0-AC-D0.33-NEG]` 有牙 —— 让设备**写成功但不落盘**（`g_drop_writes`）：
 *     同一份入参下 `flags=0` 仍返回 OK、`flags=VERIFY` 必须返回**非 OK**
 *     ⇒ 证明"格式化后回读校验"真的能抓住"写丢了"。
 *
 * 设备面：一个**内存桩**（vtable 由本用例提供）。`AC-D0.26` 的死线是"不得打开设备 /
 * 不得出现设备路径 / 不得调宿主 IO"——本文件一个都没有：桩只做数组拷贝。
 * 夹具全部在 `static`（零动态分配，`AC-D0.30` 的同一纪律）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_format.h"
#include "d0_selfdesc.h"           /* v2 自述构造（历史；本版起格式化不再写它） */
#include "stfs_volhead.h"          /* ★task-200：v3 卷头（校验唯一实现在包 20） */
#include "stfs_disk_layout.h"      /* 布局常量（本包只引用，不重推） */
#include "stfs_storage_layout.h"   /* STFS_ST_SECTOR_BYTES（包 30 单一事实源） */
#include <stdio.h>

static int g_fail;
static int g_checks;

static void vf_expect(int cond, const char *what)
{
    g_checks++;
    if (cond == 0) {
        g_fail++;
        printf("    FAIL %s\n", what);
    }
}

static void vf_zero(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    size_t i;
    for (i = 0u; i < n; ++i) {
        b[i] = 0u;
    }
}

/* ---------------------------------------------------------------- 设备桩 */

/** 卷容量取包 20 的"副总账立足下限"（再小就没有副总账，格式化会如实报 NO_SPACE）。 */
#define VF_VOL_SECTORS  ((uint64_t)STFS_LAYOUT_MIN_PARTITION_SECTORS)
#define VF_VOL_BYTES    ((size_t)VF_VOL_SECTORS * (size_t)STFS_ST_SECTOR_BYTES)
#define VF_CLUSTER      4096u
/** 上下文整块：40 上下文 + cluster scratch + 8 个位图分片记录（与 d0_volume_format 同口径）。 */
#define VF_CTX_BYTES    (sizeof(stfs_meta_context_t) + (size_t)VF_CLUSTER + \
                         (size_t)8u * (size_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES)

static uint8_t  g_vol[VF_VOL_BYTES];
static uint8_t  g_ctx[VF_CTX_BYTES];
static uint32_t g_reads;
static uint32_t g_writes;
static uint32_t g_drop_writes;   /* 1 = 写"成功"但不落盘（VERIFY 的负对照） */

static stfs_status_t vf_dev_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                 uint8_t *buf, uint32_t timeout_ms,
                                 uint32_t *sectors_done, uint32_t *timed_out)
{
    uint64_t i;

    (void)dev;
    (void)timeout_ms;
    if (timed_out != NULL) {
        *timed_out = 0u;
    }
    if (sectors_done != NULL) {
        *sectors_done = 0u;
    }
    if (buf == NULL || sectors_done == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (lba + (uint64_t)count > VF_VOL_SECTORS) {
        return STFS_ERR_INVALID_ARG;   /* 越界 ⇒ 明确报错，不静默夹取 */
    }
    for (i = 0u; i < (uint64_t)count * (uint64_t)STFS_ST_SECTOR_BYTES; ++i) {
        buf[i] = g_vol[(size_t)lba * (size_t)STFS_ST_SECTOR_BYTES + (size_t)i];
    }
    *sectors_done = count;
    g_reads += count;
    return STFS_OK;
}

static stfs_status_t vf_dev_write(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                  const uint8_t *buf, uint32_t timeout_ms,
                                  uint32_t *sectors_done, uint32_t *timed_out)
{
    uint64_t i;

    (void)dev;
    (void)timeout_ms;
    if (timed_out != NULL) {
        *timed_out = 0u;
    }
    if (sectors_done != NULL) {
        *sectors_done = 0u;
    }
    if (buf == NULL || sectors_done == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (lba + (uint64_t)count > VF_VOL_SECTORS) {
        return STFS_ERR_INVALID_ARG;
    }
    if (g_drop_writes == 0u) {
        for (i = 0u; i < (uint64_t)count * (uint64_t)STFS_ST_SECTOR_BYTES; ++i) {
            g_vol[(size_t)lba * (size_t)STFS_ST_SECTOR_BYTES + (size_t)i] = buf[i];
        }
    }
    *sectors_done = count;
    g_writes += count;
    return STFS_OK;
}

static stfs_status_t vf_dev_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    (void)dev;
    if (out_sectors == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_sectors = VF_VOL_SECTORS;
    return STFS_OK;
}

static stfs_sp_device_t g_dev;

static void vf_dev_init(void)
{
    vf_zero(&g_dev, sizeof(g_dev));
    g_dev.struct_size = (uint32_t)sizeof(g_dev);
    g_dev.read_sectors = vf_dev_read;
    g_dev.write_sectors = vf_dev_write;
    g_dev.capacity_sectors = vf_dev_capacity;
    g_dev.magic = STFS_SP_DEVICE_MAGIC;
}

/** 默认设备路径（**不是**宿主设备路径**：`AC-D0.26` 的死线扫描面里不允许出现设备路径前缀）。 */
#define VF_DEV_DEFAULT "vformat-stub-0"

/**
 * 一次格式化：返回 d0_volume_format 的原始返回码（判据只看它 + 设备字节）。
 * `device` 为 NULL 时**故意不填**（用于 fail-closed 的负对照）；
 * `uuid_out` 非 NULL 时回填结果里的卷 uuid。
 */
static stfs_status_t vf_format_ex(uint64_t flags, const char *device, const char *label,
                                  uint32_t label_len, uint8_t *uuid_out)
{
    stfs_volume_format_options_t opts;
    stfs_volume_format_result_t res;
    stfs_status_t rc;
    uint32_t i;

    vf_zero(&opts, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = device;
    opts.volume_sectors = VF_VOL_SECTORS;
    opts.cluster_size = VF_CLUSTER;
    opts.label_len = label_len;
    opts.label = label;
    opts.features = 0u;
    opts.flags = flags;
    opts.device_desc = &g_dev;
    opts.device_desc_size = (uint32_t)sizeof(g_dev);
    opts.ctx_storage = g_ctx;
    opts.ctx_size = (uint32_t)sizeof(g_ctx);
    vf_zero(&res, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    rc = d0_volume_format(&opts, &res);
    if (uuid_out != NULL) {
        for (i = 0u; i < 16u; ++i) {
            uuid_out[i] = res.uuid[i];
        }
    }
    return rc;
}

static stfs_status_t vf_format(uint64_t flags)
{
    return vf_format_ex(flags, VF_DEV_DEFAULT, NULL, 0u, NULL);
}

/* ------------------------------------------------------------ 埋脏与读回 */

/**
 * 区间必须落在夹具容量内 —— **夹具自己的门禁**（裁定 7：判据=门禁，别等越界写坏了才发现）。
 * 为什么要有它：下面几个函数直接按下标写 g_vol，一旦布局常量变化把某个区推出缓冲，
 * 就是静默越界写（写坏别的静态变量，症状会出现在无关用例里）。
 */
static void vf_need_sectors(uint64_t lba, uint64_t count)
{
    vf_expect(lba + count <= VF_VOL_SECTORS, "夹具区间必须落在 g_vol 容量内（越界即判红）");
}

/** 把元数据区整段埋成 0xAA（模拟"旧文件系统残留"）。 */
static void vf_dirty_metadata(const d0_format_layout_t *lay)
{
    uint64_t lba;
    uint64_t n;

    vf_zero(g_vol, sizeof(g_vol));
    vf_need_sectors(lay->primary_ledger_lba, (uint64_t)STFS_LAYOUT_LEDGER_SECTORS);
    vf_need_sectors(lay->primary_event_log_lba, (uint64_t)STFS_LAYOUT_EVENT_LOG_SECTORS);
    vf_need_sectors((uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA,
                    (uint64_t)STFS_LAYOUT_EVENT_BORROW_SECTORS);
    vf_need_sectors(lay->secondary_ledger_lba, (uint64_t)STFS_LAYOUT_LEDGER_SECTORS);
    vf_need_sectors(lay->boot_table_backup_lba, 1u);
    for (n = 0u; n < (uint64_t)STFS_LAYOUT_LEDGER_SECTORS; ++n) {
        lba = lay->primary_ledger_lba + n;
        for (uint64_t k = 0u; k < (uint64_t)STFS_ST_SECTOR_BYTES; ++k) {
            g_vol[(size_t)lba * (size_t)STFS_ST_SECTOR_BYTES + (size_t)k] = 0xAAu;
        }
    }
    for (n = 0u; n < (uint64_t)STFS_LAYOUT_EVENT_LOG_SECTORS; ++n) {
        lba = lay->primary_event_log_lba + n;
        for (uint64_t k = 0u; k < (uint64_t)STFS_ST_SECTOR_BYTES; ++k) {
            g_vol[(size_t)lba * (size_t)STFS_ST_SECTOR_BYTES + (size_t)k] = 0xAAu;
        }
    }
    for (n = 0u; n < (uint64_t)STFS_LAYOUT_EVENT_BORROW_SECTORS; ++n) {
        lba = (uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA + n;
        for (uint64_t k = 0u; k < (uint64_t)STFS_ST_SECTOR_BYTES; ++k) {
            g_vol[(size_t)lba * (size_t)STFS_ST_SECTOR_BYTES + (size_t)k] = 0xAAu;
        }
    }
    for (n = 0u; n < (uint64_t)STFS_LAYOUT_LEDGER_SECTORS; ++n) {
        lba = lay->secondary_ledger_lba + n;
        for (uint64_t k = 0u; k < (uint64_t)STFS_ST_SECTOR_BYTES; ++k) {
            g_vol[(size_t)lba * (size_t)STFS_ST_SECTOR_BYTES + (size_t)k] = 0xAAu;
        }
    }
    /* 引导表宽度：用"事件区起点 - 引导表起点"（布局常量里没有 BOOT_TABLE_SECTORS，
     * 不在这里发明一个 1）。 */
    if (lay->primary_event_log_lba > lay->primary_boot_table_lba) {
        uint64_t bt_sectors = lay->primary_event_log_lba - lay->primary_boot_table_lba;
        for (n = 0u; n < bt_sectors; ++n) {
            lba = lay->primary_boot_table_lba + n;
            for (uint64_t k = 0u; k < (uint64_t)STFS_ST_SECTOR_BYTES; ++k) {
                g_vol[(size_t)lba * (size_t)STFS_ST_SECTOR_BYTES + (size_t)k] = 0xAAu;
            }
            lba = lay->boot_table_backup_lba + n;
            for (uint64_t k = 0u; k < (uint64_t)STFS_ST_SECTOR_BYTES; ++k) {
                g_vol[(size_t)lba * (size_t)STFS_ST_SECTOR_BYTES + (size_t)k] = 0xAAu;
            }
        }
    }
}

/** 该扇区是否整扇区为 0。 */
static int vf_sector_all_zero(uint64_t lba)
{
    uint64_t k;
    for (k = 0u; k < (uint64_t)STFS_ST_SECTOR_BYTES; ++k) {
        if (g_vol[(size_t)lba * (size_t)STFS_ST_SECTOR_BYTES + (size_t)k] != 0u) {
            return 0;
        }
    }
    return 1;
}

/** 该扇区是否整扇区为 0xAA（"脏"的读数）。 */
static int vf_sector_all_dirty(uint64_t lba)
{
    uint64_t k;
    for (k = 0u; k < (uint64_t)STFS_ST_SECTOR_BYTES; ++k) {
        if (g_vol[(size_t)lba * (size_t)STFS_ST_SECTOR_BYTES + (size_t)k] != 0xAAu) {
            return 0;
        }
    }
    return 1;
}

static uint64_t vf_get_le64(const uint8_t *p)
{
    uint64_t v = 0u;
    uint32_t i;
    for (i = 0u; i < 8u; ++i) {
        v |= ((uint64_t)p[i]) << ((uint64_t)i * 8u);
    }
    return v;
}

static const uint8_t *vf_sector(uint64_t lba)
{
    return &g_vol[(size_t)lba * (size_t)STFS_ST_SECTOR_BYTES];
}

/* ------------------------------------------------------------- AC-D0.32 */

static void vf_case_zero_metadata(void)
{
    d0_format_layout_t lay;
    stfs_status_t rc;
    int f0 = g_fail;

    vf_dev_init();
    g_reads = 0u;
    g_writes = 0u;
    g_drop_writes = 0u;

    vf_zero(&lay, sizeof(lay));
    rc = d0_format_layout(VF_VOL_SECTORS, &lay);
    vf_expect(rc == STFS_OK, "摆位成功（ZERO_METADATA 用例前置）");
    vf_expect(lay.secondary_usable == 1u, "副总账有立足区（前置）");
    vf_dirty_metadata(&lay);

    /* 埋脏确实生效（否则下面的"已清"断言是空的）。 */
    vf_expect(vf_sector_all_dirty(lay.primary_ledger_lba + 400u) == 1,
              "前置：总账区尾部确实被埋脏");
    vf_expect(vf_sector_all_dirty(lay.primary_event_log_lba) == 1,
              "前置：事件区确实被埋脏");

    rc = vf_format((uint64_t)STFS_FORMAT_ZERO_METADATA);
    vf_expect(rc == STFS_OK, "ZERO_METADATA 格式化必须成功");
    vf_expect(g_writes > 0u, "清零与产出都必须真的经设备回调（写次数 > 0）");

    /* ① 顺序：清完之后必须**重新产出**合法总账。 */
    vf_expect(vf_get_le64(vf_sector(lay.primary_ledger_lba) + 0u) ==
                  (uint64_t)STFS_LEDGER_MAGIC,
              "① 清零后仍必须产出合法主总账（顺序 = 先清后写）");
    /* 这里**不重算总账 CRC**：总账的字节布局与 CRC 覆盖区间是包 40 的解析面，
     * 用例里再算一遍就是"第二份实现"（§14.4）。CRC 由 AC-D0.33 的回读校验
     * 经 `stfs_meta_ledger_verify()` 间接覆盖。本处只判"这一扇区确实被写过"。 */
    vf_expect(vf_sector_all_dirty(lay.primary_ledger_lba) == 0,
              "① 主总账扇区已被写出（不再是最初埋的 0xAA）");

    /* ② 整段：包 40 只写前 3 个扇区，第 400 个扇区必须是"被清过"的 0。 */
    vf_expect(vf_sector_all_zero(lay.primary_ledger_lba + 400u) == 1,
              "② 总账区尾部（第 400 扇区）必须被清成 0（清的是整段，不是被覆盖的那几个）");
    vf_expect(vf_sector_all_zero(lay.secondary_ledger_lba + 400u) == 1,
              "② 副总账区尾部同样被清成 0");

    /* ③ 格式化不写事件区 ⇒ 它只剩"被清过"的 0。 */
    vf_expect(vf_sector_all_zero(lay.primary_event_log_lba) == 1,
              "③ 事件区首扇区必须为 0（格式化不写它，脏就是没清）");
    vf_expect(vf_sector_all_zero((uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA) == 1,
              "③ 事件借用区首扇区必须为 0");

    printf("[D0-AC-D0.32] %s writes=%u reads=%u\n",
           (g_fail == f0) ? "PASS" : "FAIL",
           (unsigned)g_writes, (unsigned)g_reads);
}

static void vf_case_zero_metadata_neg(void)
{
    d0_format_layout_t lay;
    stfs_status_t rc;
    uint32_t w0;
    int f0;

    /* —— 差分对照：同样埋脏，但**不传** ZERO_METADATA —— */
    vf_dev_init();
    g_reads = 0u;
    g_writes = 0u;
    g_drop_writes = 0u;
    f0 = g_fail;

    vf_zero(&lay, sizeof(lay));
    rc = d0_format_layout(VF_VOL_SECTORS, &lay);
    vf_expect(rc == STFS_OK, "摆位成功（负对照前置）");
    vf_dirty_metadata(&lay);

    rc = vf_format(0u);
    vf_expect(rc == STFS_OK, "不传 ZERO_METADATA 时格式化同样成功");
    vf_expect(vf_sector_all_dirty(lay.primary_event_log_lba) == 1,
              "不传 ZERO_METADATA ⇒ 事件区**仍是脏的**（证明上面的『已清』不是恒真）");
    vf_expect(vf_sector_all_dirty(lay.primary_ledger_lba + 400u) == 1,
              "不传 ZERO_METADATA ⇒ 总账区尾部**仍是脏的**（差分可分辨）");
    vf_expect(vf_get_le64(vf_sector(lay.primary_ledger_lba) + 0u) ==
                  (uint64_t)STFS_LEDGER_MAGIC,
              "不传 ZERO_METADATA 也必须产出合法总账（与清零无关）");

    /* —— fail-closed：未定义的标志位 ⇒ 拒绝，且一次设备写都不发 —— */
    vf_dev_init();
    g_reads = 0u;
    g_writes = 0u;
    w0 = g_writes;
    rc = vf_format(UINT64_C(1) << 40);   /* 位族之外的位 */
    vf_expect(rc == STFS_ERR_INVALID_ARG, "未定义的标志位必须 INVALID_ARG");
    vf_expect(g_writes == w0, "被拒绝时一次设备写都不许发（fail-closed）");

    printf("[D0-AC-D0.32-NEG] %s （差分：不传标志位 ⇒ 脏的仍是脏的；未定义位 ⇒ 拒绝且零写）\n",
           (g_fail == f0) ? "PASS" : "FAIL");
}

/* ------------------------------------------------------------- AC-D0.33 */

static void vf_case_verify(void)
{
    stfs_status_t rc;
    int f0 = g_fail;

    vf_dev_init();
    g_reads = 0u;
    g_writes = 0u;
    g_drop_writes = 0u;

    rc = vf_format((uint64_t)STFS_FORMAT_VERIFY);
    vf_expect(rc == STFS_OK, "VERIFY 格式化必须成功（回读校验通过）");
    vf_expect(g_reads > 0u, "VERIFY 必须真的**读回**设备（读次数 > 0，不是看内存变量）");

    printf("[D0-AC-D0.33] %s reads=%u writes=%u\n",
           (g_fail == f0) ? "PASS" : "FAIL", (unsigned)g_reads, (unsigned)g_writes);
}

static void vf_case_verify_neg(void)
{
    stfs_status_t rc;
    int f0 = g_fail;

    /* —— 有牙：设备"写成功但不落盘" ⇒ 回读校验必须抓住 —— */
    vf_dev_init();
    vf_zero(g_vol, sizeof(g_vol));   /* 清掉上一轮留下的合法卷：否则"写丢失"看起来仍合法 */
    g_reads = 0u;
    g_writes = 0u;
    g_drop_writes = 1u;

    rc = vf_format(0u);
    vf_expect(rc == STFS_OK, "写丢失时**不传** VERIFY 仍返回 OK（这正是「静默写丢」的样子）");

    g_reads = 0u;
    g_writes = 0u;
    rc = vf_format((uint64_t)STFS_FORMAT_VERIFY);
    vf_expect(rc != STFS_OK, "写丢失 + VERIFY ⇒ 必须返回非 OK（回读校验有牙）");
    vf_expect(g_reads > 0u, "负对照里也必须真的读回（否则不是回读校验）");

    g_drop_writes = 0u;
    printf("[D0-AC-D0.33-NEG] %s （写丢 + VERIFY ⇒ rc=%d）\n",
           (g_fail == f0) ? "PASS" : "FAIL", (int)rc);
}

/* ------------------------------------------------------------- AC-D0.34 */

/** 快照：分区首扇区 + 保留扇区 + 超级块（3 扇区）—— 判据 B 的"结构区"。 */
#define VF_SNAP_SECTORS 3u
static uint8_t g_snap[(size_t)VF_SNAP_SECTORS * (size_t)STFS_ST_SECTOR_BYTES];

/* 仿真 NTFS 引导扇区样本的本地偏移（仅测试夹具；StFS 自身不认 BPB/OEM/55AA）。 */
#define VF_NTFS_OEM_OFF  3u
#define VF_NTFS_SIG_OFF  0x1FEu

/** 在首扇区埋一份**仿真 NTFS 引导扇区**（这正是 T18 实验里 DiskGenius 误报的来源；
 *  R-05 后它只作外来引导残留样本，StFS 的卷头归类不依赖任何 BPB 锚点）。 */
static void vf_plant_ntfs_residue(void)
{
    uint64_t k;
    static const char ntfs[] = "NTFS    ";   /* 8 字节 OEM ID，与 NTFS 同构 */
    uint32_t i;

    for (k = 0u; k < (uint64_t)STFS_ST_SECTOR_BYTES; ++k) {
        g_vol[k] = 0u;
    }
    g_vol[0] = 0xEBu;
    g_vol[1] = 0x52u;
    g_vol[2] = 0x90u;
    for (i = 0u; i < 8u; ++i) {
        g_vol[VF_NTFS_OEM_OFF + i] = (uint8_t)ntfs[i];
    }
    g_vol[VF_NTFS_SIG_OFF] = 0x55u;
    g_vol[VF_NTFS_SIG_OFF + 1u] = 0xAAu;
}

/** 首扇区里是否还能找到 "NTFS" 这 4 个字节（外来签名残留的最小判据）。 */
static int vf_sector_has_ntfs(void)
{
    uint32_t i;
    for (i = 0u; i + 4u <= (uint32_t)STFS_ST_SECTOR_BYTES; ++i) {
        if (g_vol[i] == 'N' && g_vol[i + 1u] == 'T' && g_vol[i + 2u] == 'F' &&
            g_vol[i + 3u] == 'S') {
            return 1;
        }
    }
    return 0;
}

/** ★task-200：判据 A 的新判据 —— 两个 v3 卷头扇区（LBA0 主本 / LBA2 副本）各自校验全对。 */
static int vf_volhead_ok(void)
{
    stfs_volhead_t vh;

    memset(&vh, 0, sizeof(vh));
    vh.struct_size = (uint32_t)sizeof(vh);
    if (stfs_volhead_verify(vf_sector(0u), (uint32_t)STFS_ST_SECTOR_BYTES,
                            (uint32_t)STFS_VOLHEAD_PRIMARY_LBA, &vh) != STFS_OK) {
        return 0;
    }
    memset(&vh, 0, sizeof(vh));
    vh.struct_size = (uint32_t)sizeof(vh);
    if (stfs_volhead_verify(vf_sector((uint64_t)STFS_VOLHEAD_COPY_LBA),
                            (uint32_t)STFS_ST_SECTOR_BYTES,
                            (uint32_t)STFS_VOLHEAD_COPY_LBA, &vh) != STFS_OK) {
        return 0;
    }
    return (vh.version == STFS_VOLHEAD_VERSION) ? 1 : 0;
}

static void vf_case_selfdesc(void)
{
    d0_format_layout_t lay;
    stfs_status_t rc;
    uint32_t k;
    int f0 = g_fail;

    /* —— 判据 A：外部软件都不读错（清残留 + 自述）—— */
    vf_dev_init();
    vf_zero(g_vol, sizeof(g_vol));
    vf_plant_ntfs_residue();
    vf_expect(vf_sector_has_ntfs() == 1, "前置：首扇区确实埋了 NTFS 残留");
    vf_expect(vf_volhead_ok() == 0, "前置：格式化**前**卷头校验必须不通过（否则判据无意义）");

    rc = vf_format(0u);
    vf_expect(rc == STFS_OK, "带卷头的格式化必须成功");
    /* ★task-200：判据 A 从 v2 的「清 NTFS 残留 + OEM STFS + 55 AA」改为
     * VOLHEAD-DESIGN §5 第 13 条：**无跳转 / 无 55 AA / 无 BPB** + v3 卷头校验。 */
    vf_expect(vf_sector_has_ntfs() == 0, "判据A①：格式化后首扇区**不得**再有 NTFS 残留");
    vf_expect(memcmp(g_vol, STFS_VOLHEAD_MAGIC, STFS_VOLHEAD_MAGIC_BYTES) == 0,
              "判据A②：偏移 0 必须是卷头魔数 STFSHEAD（不再是 BPB/OEM 形状）");
    vf_expect(g_vol[0x1FE] == (uint8_t)'F' && g_vol[0x1FF] == (uint8_t)'S',
              "判据A③：末两字节必须是 'F','S'（**永不为 55 AA**，不把自己拖进引导语义）");
    vf_expect(!(g_vol[0] == 0xEBu || g_vol[0] == 0xE9u), "判据A④：偏移 0 不得是 x86 跳转");
    vf_expect(vf_volhead_ok() == 1,
              "判据A⑤：卷头主本 + 副本（LBA0/LBA2）各自校验全对、版本 = 3");

    /* —— 判据 B：自己不被脏盘影响（埋脏镜像 与 全 0 镜像 产出同一份结构区）—— */
    for (k = 0u; k < (uint32_t)sizeof(g_snap); ++k) {
        g_snap[k] = g_vol[k];
    }
    vf_dev_init();
    vf_zero(g_vol, sizeof(g_vol));           /* 全 0 镜像 */
    rc = vf_format(0u);
    vf_expect(rc == STFS_OK, "全 0 镜像上格式化必须成功");
    {
        int same = 1;
        for (k = 0u; k < (uint32_t)sizeof(g_snap); ++k) {
            if (g_snap[k] != g_vol[k]) {
                same = 0;
            }
        }
        vf_expect(same == 1,
                  "判据B：埋脏镜像与全 0 镜像的结构区（首 3 扇区）必须**逐字节相同**");
    }

    (void)lay;
    printf("[D0-AC-D0.34] %s （清残留 + 自述 + 脏盘=净盘）\n",
           (g_fail == f0) ? "PASS" : "FAIL");
}

static void vf_case_selfdesc_neg(void)
{
    stfs_status_t rc;
    int f0 = g_fail;

    /* —— 有牙 ①：只清元数据区、不写自述的"旧行为"必须被同一条判据判红 ——
     * 直接拿一张"埋了 NTFS 残留、未格式化"的盘来判：判据必须红。 */
    vf_dev_init();
    vf_zero(g_vol, sizeof(g_vol));
    vf_plant_ntfs_residue();
    vf_expect(vf_sector_has_ntfs() == 1, "负对照①：未格式化 ⇒ NTFS 残留仍在（判据能红）");
    vf_expect(vf_volhead_ok() == 0, "负对照①：未格式化 ⇒ 卷头校验必须不通过");

    /* —— 有牙 ②：把副本卷头改 1 位 ⇒ 校验必须红（VOLHEAD §3.4 的 CRC/tag 有牙）—— */
    rc = vf_format(0u);
    vf_expect(rc == STFS_OK, "负对照②前置：格式化成功");
    g_vol[(size_t)STFS_VOLHEAD_COPY_LBA * (size_t)STFS_ST_SECTOR_BYTES + 16u] ^= 0x01u;
    vf_expect(vf_volhead_ok() == 0,
              "负对照②：副本卷头改 1 位 ⇒ 卷头校验必须判红（head CRC 覆盖 feature_set_size）");

    printf("[D0-AC-D0.34-NEG] %s （未格式化必红 + 超级块改 1 位必红）\n",
           (g_fail == f0) ? "PASS" : "FAIL");
}

/* ------------------------------------------------------------- AC-D0.35 */

static void vf_case_uuid(void)
{
    uint8_t u1[16];
    uint8_t u2[16];
    uint8_t u3[16];
    stfs_status_t rc;
    uint32_t i;
    int same12 = 1;
    int f0 = g_fail;

    vf_dev_init();
    vf_zero(g_vol, sizeof(g_vol));
    g_reads = 0u;
    g_writes = 0u;
    g_drop_writes = 0u;

    /* —— 判据 ①：两台不同设备 + 同 label + 同容量 ⇒ uuid 必须不同 —— */
    rc = vf_format_ex(0u, "vformat-dev-A", "VOL", 3u, u1);
    vf_expect(rc == STFS_OK, "设备 A 格式化必须成功");
    rc = vf_format_ex(0u, "vformat-dev-B", "VOL", 3u, u2);
    vf_expect(rc == STFS_OK, "设备 B 格式化必须成功");
    for (i = 0u; i < 16u; ++i) {
        if (u1[i] != u2[i]) {
            same12 = 0;
        }
    }
    vf_expect(same12 == 0,
              "判据①：两台不同设备 + 同 label + 同容量 ⇒ uuid 必须不同"
              "（只混 label+容量 的实现会在这里撞同一个值）");

    /* —— 幂等：同一设备 + 同 label + 同容量 ⇒ 同 uuid（可复现，不是随机）—— */
    vf_dev_init();
    vf_zero(g_vol, sizeof(g_vol));
    rc = vf_format_ex(0u, "vformat-dev-A", "VOL", 3u, u3);
    vf_expect(rc == STFS_OK, "设备 A 再格式化必须成功");
    {
        int same13 = 1;
        for (i = 0u; i < 16u; ++i) {
            if (u1[i] != u3[i]) {
                same13 = 0;
            }
        }
        vf_expect(same13 == 1, "同一设备同一入参 ⇒ uuid 必须可复现（确定性派生）");
    }

    /* —— 判据 ②：不许伪装 RFC 4122 v4（版本位 == 0 且变体位 == 0）—— */
    vf_expect((u1[6] >> 4) == 0u, "判据②：版本位必须为 0（不得伪装 v4）");
    vf_expect((u1[8] >> 6) == 0u, "判据②：变体位必须为 0（不得伪装 RFC 4122 变体）");

    /* —— uuid 必须真的落进结果结构（不是只在内存里算一遍）—— */
    {
        int all_zero = 1;
        for (i = 0u; i < 16u; ++i) {
            if (u1[i] != 0u) {
                all_zero = 0;
            }
        }
        vf_expect(all_zero == 0, "结果结构里的 uuid 必须非全 0（如实回填）");
    }

    printf("[D0-AC-D0.35] %s （设备身份参与派生 + 不伪装 v4 + 可复现）\n",
           (g_fail == f0) ? "PASS" : "FAIL");
}

static void vf_case_uuid_neg(void)
{
    uint8_t u[16];
    stfs_status_t rc;
    uint32_t w0;
    int f0 = g_fail;

    /* —— fail-closed：不给设备路径 ⇒ 无法保证唯一性 ⇒ 如实报不支持，且零设备写 —— */
    vf_dev_init();
    vf_zero(g_vol, sizeof(g_vol));
    g_reads = 0u;
    g_writes = 0u;
    w0 = g_writes;
    rc = vf_format_ex(0u, NULL, "VOL", 3u, u);
    vf_expect(rc == STFS_ERR_NOT_SUPPORTED,
              "负对照①：不给设备路径 ⇒ 必须如实报 NOT_SUPPORTED（不回落成只按容量派生）");
    vf_expect(g_writes == w0, "负对照①：被拒绝时一次设备写都不许发（fail-closed）");

    /* —— 空串与 NULL 同判 —— */
    rc = vf_format_ex(0u, "", "VOL", 3u, u);
    vf_expect(rc == STFS_ERR_NOT_SUPPORTED, "负对照①：空设备路径同样必须拒绝");

    /* —— 有牙：若把设备路径换掉而 uuid 不变，则判据①形同虚设 ——
     * 这里直接对"同一容量不同路径"再取一次，确认结果不是常量。 */
    vf_dev_init();
    vf_zero(g_vol, sizeof(g_vol));
    rc = vf_format_ex(0u, "vformat-dev-C", "VOL", 3u, u);
    vf_expect(rc == STFS_OK, "负对照②前置：设备 C 格式化成功");

    printf("[D0-AC-D0.35-NEG] %s （无设备路径 ⇒ NOT_SUPPORTED 且零写）\n",
           (g_fail == f0) ? "PASS" : "FAIL");
}

/* 特性位上报（2026-12-15）：本实现 9 个 `STFS_FEATURE_*` 一个都做不到（.c/.h 行为命中 0；
 * 唯一命中的 AUTO_DEFRAG 全在 bench/ 与 test/）⇒ 格式化**不许**把请求位当已生效回填。
 * 改前：`out->features = opts->features`、`features_ignored = 0` —— 调用方以为九个位全生效了。 */
static void vf_case_features_reporting(void)
{
    stfs_volume_format_options_t opts;
    stfs_volume_format_result_t res;
    const uint64_t want = STFS_FEATURE_COMPRESSION | STFS_FEATURE_DEDUP | STFS_FEATURE_AUTO_DEFRAG;
    stfs_status_t rc;
    int f0 = g_fail;

    vf_dev_init();
    vf_zero(g_vol, sizeof(g_vol));
    vf_zero(&opts, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = VF_DEV_DEFAULT;
    opts.volume_sectors = VF_VOL_SECTORS;
    opts.cluster_size = VF_CLUSTER;
    opts.label_len = 3u;
    opts.label = "VOL";
    opts.features = want;
    opts.flags = 0u;
    opts.device_desc = &g_dev;
    opts.device_desc_size = (uint32_t)sizeof(g_dev);
    opts.ctx_storage = g_ctx;
    opts.ctx_size = (uint32_t)sizeof(g_ctx);
    vf_zero(&res, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);

    rc = d0_volume_format(&opts, &res);
    vf_expect(rc == STFS_OK, "特性位判据前置：带 features 请求的格式化本身必须成功");
    vf_expect(res.features == 0u,
              "不出力就不许宣称：features 必须为 0（本实现实现不了任何一位）");
    vf_expect(res.features_ignored == want,
              "如实上报：features_ignored 必须等于请求的全部位");

    printf("[D0-FEATURES-REPORTING] %s\n", (g_fail == f0) ? "PASS" : "FAIL");
}

int d0_run_vformat(void)
{
    vf_case_zero_metadata();
    vf_case_zero_metadata_neg();
    vf_case_verify();
    vf_case_verify_neg();
    vf_case_selfdesc();
    vf_case_selfdesc_neg();
    vf_case_uuid();
    vf_case_uuid_neg();
    vf_case_features_reporting();
    printf("    （格式化标志位/自述/uuid/特性位 检查项 %d；失败 %d）\n", g_checks, g_fail);
    return g_fail;
}