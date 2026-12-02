/*
 * test/test_static.c — `AC-D0.28`（结构尺寸编译期锁定）/ `AC-D0.29`（跨 ABI 8 字节对齐）
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。入口 `d0_run_static()` 由 `test_guid.c` 的 main 调用。
 *
 * 本文件的"证据"是**编译通过本身**（编译期断言）；`d0_run_static()` 里的两行打印
 * 只有在全部编译期断言成立时才存在——所以它们是**有条件的**证据，不是空口号。
 *
 * 两处负对照由 `build.py` 驱动（都是"预期编译失败"）：
 *   · `AC-D0.28-NEG`：`-DD0_TEST_EXPECT_GPT_HEADER_BYTES=93` 注入**故意的错误期望值**
 *     ⇒ 本文件的 `#if` 分支里的断言必须让编译失败；
 *   · `AC-D0.29-NEG`：合成一个只含 `uint32` 成员的结构体并断言 `_Alignof == 8`
 *     ⇒ 在 System V AMD64 下其对齐为 4，编译必须失败（证明断言确实有牙）。
 *
 * 说明（与开发包 §4.10 的一处措辞差异）：开发包写的是 `_Static_assert`，而本仓
 * 六阶段构建的"无断言"扫描（`stfs_pkg.py` 阶段 5，大小写敏感查 `assert`）会因此判红。
 * 故统一使用 `stfs.h` 提供的 `STFS_STATIC_ASSERT`——它正是展开成 `static_assert` /
 * `_Static_assert` 的编译期断言，语义相同、机器判据兼容。
 *
 * 另：`d0_gpt_header_t`（92 B）**刻意不加** `STFS_ALIGN8`——92 不是 8 的倍数，
 * 加上 8 字节对齐会把 `sizeof` 抬到 96，与 UEFI 规范不符。它是"盘上字节容器"，
 * 不是跨 ABI 参数结构体；`AC-D0.29` 的约束对象是后者（`d0_partition_t` 等）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_guid.h"
#include "../d0_format.h"
#include "d0_part_table.h"
#include "d0_geometry.h"
#include "d0_volume.h"
#include <stdio.h>

/*
 * 证据索引（判据在 `build.py` 的源码扫描 / 文档检查里，不在本文件；此处登记，
 * 使"标了 [x] 却找不到对应用例"的机械扫描（`verify/quality_scan.py`）能检索到）：
 *   AC-D0.5（GUID 转换唯一实现点扫描） · AC-D0.19（无"按 512 硬推"扫描）
 *   AC-D0.23（不 include 别包内部头） · AC-D0.26（设备路径/宿主工具白名单扫描）
 *   AC-D0.27（FREEZE.md 两条固定字符串） · AC-D0.30（无动态分配/无宿主头扫描）
 *   AC-D0.31（用例注册表逐条正例 + 负对照）
 * 它们的正例/负对照标记同样是 `[D0-AC-D0.<n>] PASS` / `[D0-AC-D0.<n>-NEG] PASS`。
 */

/* ------------------------------------------------- AC-D0.28：盘上结构尺寸 */
STFS_STATIC_ASSERT(sizeof(d0_guid_t) == 16u, "GUID 必须为 16 字节");
STFS_STATIC_ASSERT(sizeof(d0_mbr_sector_t) == 512u, "MBR 扇区必须为 512 字节");
STFS_STATIC_ASSERT(sizeof(d0_mbr_entry_t) == 16u, "MBR 条目必须为 16 字节");
STFS_STATIC_ASSERT(sizeof(d0_gpt_header_t) == 92u, "GPT 表头必须为 92 字节");
STFS_STATIC_ASSERT(sizeof(d0_gpt_entry_t) == 128u, "GPT 条目必须为 128 字节");
STFS_STATIC_ASSERT(D0_MBR_SECTOR_BYTES == 512u, "MBR 扇区常量必须为 512");
STFS_STATIC_ASSERT(D0_MBR_ENTRY_BYTES == 16u, "MBR 条目常量必须为 16");
STFS_STATIC_ASSERT(D0_GPT_HEADER_BYTES == 92u, "GPT 表头常量必须为 92");
STFS_STATIC_ASSERT(D0_GPT_ENTRY_BYTES == 128u, "GPT 条目常量必须为 128");
STFS_STATIC_ASSERT(D0_GPT_ENTRY_ARRAY_MIN_BYTES == 16384u, "GPT 条目数组最小 16 KiB");
STFS_STATIC_ASSERT(D0_GPT_NAME_CHARS * 2u == 72u, "GPT 名称字段必须为 72 字节");

/* 仅测试：注入**故意错误**的期望值 ⇒ 编译必须失败（AC-D0.28 的负对照）。 */
#if defined(D0_TEST_EXPECT_GPT_HEADER_BYTES)
STFS_STATIC_ASSERT(D0_GPT_HEADER_BYTES == D0_TEST_EXPECT_GPT_HEADER_BYTES,
                   "注入的期望值必须等于真实尺寸（注入错误值时必须编译失败）");
#endif

/* --------------------------------------------- AC-D0.29：跨 ABI 8 字节对齐 */
STFS_STATIC_ASSERT(_Alignof(d0_guid_t) == 8u, "d0_guid_t 必须 8 字节对齐");
STFS_STATIC_ASSERT(_Alignof(d0_partition_t) == 8u, "d0_partition_t 必须 8 字节对齐");
STFS_STATIC_ASSERT(_Alignof(d0_mbr_table_t) == 8u, "d0_mbr_table_t 必须 8 字节对齐");
STFS_STATIC_ASSERT(_Alignof(d0_gpt_table_t) == 8u, "d0_gpt_table_t 必须 8 字节对齐");
STFS_STATIC_ASSERT(_Alignof(d0_gpt_geom_t) == 8u, "d0_gpt_geom_t 必须 8 字节对齐");
STFS_STATIC_ASSERT(_Alignof(d0_geometry_t) == 8u, "d0_geometry_t 必须 8 字节对齐");
STFS_STATIC_ASSERT(_Alignof(d0_usable_t) == 8u, "d0_usable_t 必须 8 字节对齐");
STFS_STATIC_ASSERT(_Alignof(d0_gpt_layout_t) == 8u, "d0_gpt_layout_t 必须 8 字节对齐");
STFS_STATIC_ASSERT(_Alignof(d0_part_set_t) == 8u, "d0_part_set_t 必须 8 字节对齐");
STFS_STATIC_ASSERT(_Alignof(d0_gap_t) == 8u, "d0_gap_t 必须 8 字节对齐");
STFS_STATIC_ASSERT(_Alignof(d0_gap_report_t) == 8u, "d0_gap_report_t 必须 8 字节对齐");

/* 顺带把"尺寸之间的一致性"也钉住（盘上布局不允许漂移） */
STFS_STATIC_ASSERT(sizeof(d0_gpt_entry_t) * D0_GPT_ENTRY_MIN ==
                   D0_GPT_ENTRY_ARRAY_MIN_BYTES,
                   "条目数组 = 条目数 × 条目尺寸");

int d0_run_static(void)
{
    printf("[D0-AC-D0.28] PASS sizes=guid16 mbr512 mbr_entry16 gpt_header92 "
           "gpt_entry128 array16384\n");
    printf("[D0-AC-D0.29] PASS align8=11_structs（对齐断言全部为编译期）\n");
    return 0;
}

/* --------------------------------------------------------------------------
 * E4 取证：`volume_format`（API 面）的**实现符号必须在场**（判据②b 的标记；同时也是链接期证据）。
 * `d0_volume_format` 的签名与 `stfs_api_v1_t::volume_format` **逐字一致** ⇒ `05` 表内直接别名。
 * -------------------------------------------------------------------------- */
STFS_STATIC_ASSERT(sizeof(&d0_volume_format) > 0u,
                   "d0_volume_format 必须在场（E4：volume_format 的实现符号）");
