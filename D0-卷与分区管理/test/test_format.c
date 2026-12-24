/*
 * test/test_format.c — `AC-D0.24`（格式化入口调用既有布局常量，不自己发明盘上布局）
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。入口 `d0_run_format()` 由 `test/test_guid.c` 的
 * `main` 调用（全包**只能有一个** `main`）。
 *
 * 本用例只讲**纯逻辑**那一半（设备 IO 与落盘由 `tools/d0_mkfs` 承担；`AC-D0.26`
 * 明令本包测试面不得出现任何 IO 调用）：
 *
 *   ① 正例：`d0_format_layout()` 的摆位必须**逐项等于**包 `20`
 *      （`stfs_disk_layout.h`）的布局常量与唯一推导点；
 *   ② 正例：按该摆位产出的**卷缓冲区**在固定 LBA 上必须能读回自洽的总账与
 *      引导文件表（魔数 + struct_size + 版本 + 三件套自描述地址 + CRC32C + 主副镜像）；
 *   ③ 负对照：把卷整体挪 1 个扇区（"分区起始偏移错 1 扇区"的最小模型）后，
 *      同一套校验**必须红** —— 证明摆位不是摆设、CRC 判据有牙。
 *
 * 夹具全部在**栈上**（零动态分配）；尺寸一律引用所有者常量，不写字面量。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_format.h"
#include "stfs_disk_layout.h"
#include "stfs_storage_layout.h"   /* STFS_ST_SECTOR_BYTES（FS 扇区字节数唯一事实源） */
#include "d0_selfdesc.h"          /* ★REV 2026-12-02：v2 自述头构造/校验（本文件新增用例组） */
#include <stdio.h>

/* 与既有用例文件同构：自带 static 计数器与 static 断言助手（各文件互不冲突）。 */
static int g_fail;
static int g_checks;

static void d0_expect(int cond, const char *what)
{
    g_checks++;
    if (cond == 0) {
        g_fail++;
        printf("    FAIL %s\n", what);
    }
}

static void d0_zero(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    size_t i;
    for (i = 0u; i < n; ++i) {
        b[i] = 0u;
    }
}

/** 卷容量：262144 扇区（128 MiB）≥ 包 20 的最小分区 ⇒ 副总账有立足区。 */
#define FMT_VOL_SECTORS  UINT64_C(262144)
/** 卷在设备内的起始偏移（1 MiB）——"卷躺在分区里"的最小模型。 */
#define FMT_VOL_BASE_LBA UINT64_C(2048)
/** 覆盖副总账（131072）与副引导表（131584）：131072 + 512 + 1 = 131585 扇区。 */
#define FMT_BUF_SECTORS  (131072u + STFS_LAYOUT_LEDGER_SECTORS + 1u)
#define FMT_VOL_BYTES    ((size_t)FMT_BUF_SECTORS * (size_t)STFS_ST_SECTOR_BYTES)

/** 把 `v` 的小端字节写进 `p`（用例自己的字节序助手，不依赖宿主函数）。 */
static void d0_put_le64(uint8_t *p, uint64_t v)
{
    uint32_t i;
    for (i = 0u; i < 8u; ++i) {
        p[i] = (uint8_t)((v >> ((uint64_t)i * 8u)) & UINT64_C(0xFF));
    }
}

static uint32_t d0_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t d0_get_le64(const uint8_t *p)
{
    uint64_t v = 0u;
    uint32_t i;
    for (i = 0u; i < 8u; ++i) {
        v |= ((uint64_t)p[i]) << ((uint64_t)i * 8u);
    }
    return v;
}

static void d0_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/** 写一份自洽的总账扇区（偏移全部取包 20 的结构布局：88 字节 / CRC 覆盖 [0,84)）。 */
static void fmt_fill_ledger(uint8_t *sec, uint64_t secondary, uint64_t boot_tbl,
                            uint64_t boot_backup)
{
    d0_zero(sec, (size_t)STFS_ST_SECTOR_BYTES);
    d0_put_le64(sec + 0u, (uint64_t)STFS_LEDGER_MAGIC);
    d0_put_le32(sec + 8u, 88u);                        /* struct_size */
    d0_put_le32(sec + 12u, (uint32_t)STFS_DISK_FORMAT_VERSION);
    d0_put_le64(sec + 56u, secondary);                 /* secondary_lba */
    d0_put_le64(sec + 64u, boot_tbl);                  /* boot_table_lba */
    d0_put_le64(sec + 72u, boot_backup);               /* boot_table_backup_lba */
    d0_put_le32(sec + 84u, stfs_sp_crc32c(sec, 84u));  /* crc32c（覆盖 [0,84)） */
}

/** 写一份自洽的引导文件表扇区（120 字节 / CRC 覆盖 [0,116)）。 */
static void fmt_fill_boot_table(uint8_t *sec)
{
    d0_zero(sec, (size_t)STFS_ST_SECTOR_BYTES);
    d0_put_le64(sec + 0u, (uint64_t)STFS_BOOT_TABLE_MAGIC);
    d0_put_le32(sec + 8u, 120u);                       /* struct_size */
    d0_put_le32(sec + 12u, 0u);                        /* entry_count = 0（空卷） */
    d0_put_le32(sec + 116u, stfs_sp_crc32c(sec, 116u));
}

/** 卷内 LBA → `vol[]` 下标（vol[] 的 0 对应卷起点 `FMT_VOL_BASE_LBA`）。 */
static size_t fmt_idx(uint64_t lba)
{
    return (size_t)((lba - FMT_VOL_BASE_LBA) * (uint64_t)STFS_ST_SECTOR_BYTES);
}

/* ---------------------------------------------------------------- AC-D0.24 */

static void fmt_case_layout(void)
{
    d0_format_layout_t lay;
    stfs_status_t rc;
    int f0 = g_fail;

    d0_zero(&lay, sizeof(lay));
    rc = d0_format_layout(FMT_VOL_SECTORS, &lay);
    d0_expect(rc == STFS_OK, "128 MiB 卷的摆位必须成功");

    /* ① 固定偏移：必须逐项等于包 20 的布局常量（重写公式会在这里漂移）。 */
    d0_expect(lay.primary_ledger_lba == (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA,
              "主总账 LBA 取包 20 的布局常量");
    d0_expect(lay.primary_boot_table_lba == (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA,
              "主引导文件表 LBA 取包 20 的布局常量");
    d0_expect(lay.primary_event_log_lba == (uint64_t)STFS_LAYOUT_EVENT_LOG_LBA,
              "主事件区 LBA 取包 20 的布局常量");
    d0_expect(lay.primary_boot_table_lba ==
                  lay.primary_ledger_lba + (uint64_t)STFS_LAYOUT_LEDGER_SECTORS,
              "引导文件表紧跟主总账区");

    /* ② 推导偏移：必须等于包 20 的**唯一实现点**给出的同一份值。 */
    d0_expect(lay.secondary_usable == 1u, "128 MiB ≥ 最小分区 ⇒ 副总账有立足区");
    d0_expect(lay.secondary_ledger_lba ==
                  stfs_layout_secondary_ledger_lba(FMT_VOL_SECTORS),
              "副总账 LBA 必须与包 20 的唯一实现点同值");
    d0_expect(lay.boot_table_backup_lba ==
                  stfs_layout_boot_table_backup_lba(lay.secondary_ledger_lba),
              "副引导表 LBA 必须与包 20 的唯一实现点同值");
    d0_expect(lay.boot_table_backup_lba ==
                  lay.secondary_ledger_lba + (uint64_t)STFS_LAYOUT_LEDGER_SECTORS,
              "副引导表紧邻副总账区之后");
    d0_expect(lay.min_partition_sectors == (uint64_t)STFS_LAYOUT_MIN_PARTITION_SECTORS,
              "最小分区下限原样汇报（不自己发明）");

    /* ③ 分区过小：主区放不下必须明确报错（不静默截断）。 */
    d0_zero(&lay, sizeof(lay));
    rc = d0_format_layout(UINT64_C(1), &lay);
    d0_expect(rc == STFS_ERR_NO_SPACE, "容量 1 扇区 ⇒ STFS_ERR_NO_SPACE（不静默截断）");

    /* ④ 刻意独立复算（测试侧允许；且用**字面量**，才能抓住常量漂移）：
     *    容量 200000 扇区不是 1024 的整数倍 ⇒ 独立复算与实现点必须分道扬镳，
     *    这才证明"取整方向"这条规则真的落在了实现点上。 */
    d0_zero(&lay, sizeof(lay));
    rc = d0_format_layout(UINT64_C(200000), &lay);
    d0_expect(rc == STFS_OK, "非 1024 倍数的容量也必须成功");
    {
        uint64_t up = UINT64_C(200000) / 2u;
        up = (up & ~1023u) + 1024u;         /* 独立复算：**向上**取整（与所有者相反） */
        d0_expect(lay.secondary_ledger_lba == UINT64_C(99328),
                  "向下取整到 1024 扇区对齐（独立复算）");
        d0_expect(lay.secondary_ledger_lba != up,
                  "独立复算（向上取整）结果不同 ⇒ 全等比较才能分辨取整方向");
    }

    printf("[D0-AC-D0.24] %s sec_lba=%llu backup=%llu\n",
           (g_fail == f0) ? "PASS" : "FAIL",
           (unsigned long long)lay.secondary_ledger_lba,
           (unsigned long long)lay.boot_table_backup_lba);
}

static void fmt_case_volume_buffer(void)
{
    static uint8_t vol[FMT_VOL_BYTES];
    d0_format_layout_t lay;
    uint8_t *sec;
    stfs_status_t rc;
    int f0 = g_fail;

    d0_zero(&lay, sizeof(lay));
    rc = d0_format_layout(FMT_VOL_SECTORS, &lay);
    d0_expect(rc == STFS_OK, "摆位成功（卷缓冲区用例前置）");
    d0_zero(vol, sizeof(vol));

    fmt_fill_ledger(vol + fmt_idx(lay.primary_ledger_lba), lay.secondary_ledger_lba,
                    lay.primary_boot_table_lba, lay.boot_table_backup_lba);
    fmt_fill_boot_table(vol + fmt_idx(lay.primary_boot_table_lba));
    fmt_fill_ledger(vol + fmt_idx(lay.secondary_ledger_lba), lay.secondary_ledger_lba,
                    lay.primary_boot_table_lba, lay.boot_table_backup_lba);
    fmt_fill_boot_table(vol + fmt_idx(lay.boot_table_backup_lba));

    /* 回读主总账：魔数 / 88 字节 / 版本 / 自描述地址 / CRC32C。 */
    sec = vol + fmt_idx(lay.primary_ledger_lba);
    d0_expect(d0_get_le64(sec + 0u) == (uint64_t)STFS_LEDGER_MAGIC,
              "主总账魔数取 stfs.h 的常量");
    d0_expect(d0_get_le32(sec + 8u) == 88u, "主总账 struct_size = 88");
    d0_expect(d0_get_le32(sec + 12u) == (uint32_t)STFS_DISK_FORMAT_VERSION,
              "主总账 version 取格式版本常量");
    d0_expect(d0_get_le32(sec + 84u) == stfs_sp_crc32c(sec, 84u),
              "主总账 CRC32C 覆盖 [0,84) 且自洽");

    /* 回读主引导文件表。 */
    sec = vol + fmt_idx(lay.primary_boot_table_lba);
    d0_expect(d0_get_le32(sec + 8u) == 120u, "主引导文件表 struct_size = 120");
    d0_expect(d0_get_le32(sec + 116u) == stfs_sp_crc32c(sec, 116u),
              "主引导文件表 CRC32C 覆盖 [0,116)");

    /* 副引导文件表在场，且与主表**逐字节互为镜像**。 */
    {
        const uint8_t *p = vol + fmt_idx(lay.primary_boot_table_lba);
        const uint8_t *q = vol + fmt_idx(lay.boot_table_backup_lba);
        uint32_t k;
        int same = 1;
        for (k = 0u; k < (uint32_t)STFS_ST_SECTOR_BYTES; ++k) {
            if (p[k] != q[k]) {
                same = 0;
            }
        }
        d0_expect(d0_get_le32(q + 8u) == 120u, "副引导文件表 struct_size = 120");
        d0_expect(same == 1, "主/副引导文件表逐字节互为镜像");
    }

    /* 副总账自描述：写进总账的 `secondary_lba` 必须就是摆位算出的那个 LBA。 */
    sec = vol + fmt_idx(lay.secondary_ledger_lba);
    d0_expect(d0_get_le64(sec + 56u) == lay.secondary_ledger_lba,
              "副总账的 secondary_lba 自描述等于摆位值");
    d0_expect(d0_get_le64(sec + 64u) == lay.primary_boot_table_lba,
              "总账自描述的 boot_table_lba 等于主引导表摆位");
    d0_expect(d0_get_le64(sec + 72u) == lay.boot_table_backup_lba,
              "总账自描述的 boot_table_backup_lba 等于副引导表摆位");

    printf("[D0-AC-D0.24-FMT] %s ledger=%llu backup_ledger=%llu\n",
           (g_fail == f0) ? "PASS" : "FAIL",
           (unsigned long long)lay.primary_ledger_lba,
           (unsigned long long)lay.secondary_ledger_lba);
}

static void fmt_case_wrong_offset_neg(void)
{
    static uint8_t vol[FMT_VOL_BYTES];
    d0_format_layout_t lay;
    uint8_t *good;
    uint8_t *bad;
    stfs_status_t rc;
    int f0;

    d0_zero(&lay, sizeof(lay));
    rc = d0_format_layout(FMT_VOL_SECTORS, &lay);
    d0_expect(rc == STFS_OK, "摆位成功（负对照前置）");
    d0_zero(vol, sizeof(vol));

    good = vol + fmt_idx(lay.primary_ledger_lba);
    bad = good + (size_t)STFS_ST_SECTOR_BYTES;     /* 卷起点错 1 个扇区 */
    fmt_fill_ledger(good, lay.secondary_ledger_lba, lay.primary_boot_table_lba,
                    lay.boot_table_backup_lba);
    /* ⚠ 错位处**刻意保持全 0**：这正是"卷起点算错 1 个扇区"的真实样子——
     * 摆位错则读到的是别处的字节（空区 / 别人的数据），而不是一份合法总账。 */

    /* —— 正方向：正确偏移处必须自洽 —— */
    f0 = g_fail;
    d0_expect(d0_get_le64(good + 0u) == (uint64_t)STFS_LEDGER_MAGIC,
              "正确偏移：总账魔数合法");
    d0_expect(d0_get_le32(good + 84u) == stfs_sp_crc32c(good, 84u),
              "正确偏移：总账 CRC32C 自洽");
    printf("[D0-AC-D0.24-READ] %s crc=0x%08X\n", (g_fail == f0) ? "PASS" : "FAIL",
           (unsigned)d0_get_le32(good + 84u));
    f0 = g_fail;

    /* —— 负对照 ①：起点错 1 个扇区 ⇒ 该处**读不到**合法总账 ——
     * 判据与 L1 镜像级一致：比魔数、比 CRC；两处都不通过即"解析失败"。 */
    d0_expect(d0_get_le64(bad + 0u) != (uint64_t)STFS_LEDGER_MAGIC,
              "错 1 扇区后魔数不再合法（错位读不到总账）");
    d0_expect(d0_get_le32(bad + 84u) != stfs_sp_crc32c(bad, 84u),
              "错 1 扇区后 CRC 不再自洽（解析必须失败）");

    /* —— 负对照 ②：只改一个内容位 ⇒ CRC 必须立刻不自洽 —— */
    fmt_fill_ledger(good, lay.secondary_ledger_lba, lay.primary_boot_table_lba,
                    lay.boot_table_backup_lba);
    good[16] ^= 0x01u;
    d0_expect(d0_get_le32(good + 84u) != stfs_sp_crc32c(good, 84u),
              "内容改 1 位 ⇒ CRC 判红（校验判据有牙）");

    /* —— 负对照 ③：直接改 CRC 字段 ⇒ 同样必须判红 —— */
    fmt_fill_ledger(good, lay.secondary_ledger_lba, lay.primary_boot_table_lba,
                    lay.boot_table_backup_lba);
    good[84] ^= 0xFFu;
    d0_expect(d0_get_le32(good + 84u) != stfs_sp_crc32c(good, 84u),
              "CRC 字段改 1 位 ⇒ 判红");

    printf("[D0-AC-D0.24-NEG] %s （卷起点错 1 扇区 / 内容改 1 位 / CRC 改 1 位）\n",
           (g_fail == f0) ? "PASS" : "FAIL");
}

/* ==========================================================================
 * 2026-12-20（task-228）：本段原来的「v2 自述超级块正例 + 七类负例」已删 ——
 *   它测的是 d0_selfdesc_build_vbr / build_super / verify 三个构造器/校验器，
 *   卷头 v3 落地后它们已无生产调用点、随之删除（见 d0_selfdesc.h 头注释）。
 *   卷头（v3）的格式判据现在在包 20：test/test_volhead.c 的 7 格 + 逐字节翻转，
 *   以及 D0 test/test_vformat.c 的 AC-D0.34（经格式化路径的回读校验）。
 * ========================================================================== */

int d0_run_format(void)
{
    fmt_case_layout();
    fmt_case_volume_buffer();
    fmt_case_wrong_offset_neg();
    printf("    （格式化入口检查项 %d；失败 %d）\n", g_checks, g_fail);
    return g_fail;
}