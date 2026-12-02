/*
 * d0_guid.c — 显示序 ↔ 盘上序（GPT 混合端序）转换的**唯一实现点**
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`（契约见 `10-公共约定.md` §16.5）。
 *
 * 本文件是全仓唯一允许出现"GUID 端序转换"的地方（`AC-D0.5` 机器扫描：命中数 1）。
 * 置换规则（UEFI `EFI_GUID`，自反 ⇒ 正反两向同一个置换）：
 *
 *   显示序下标:  0 1 2 3 | 4 5 | 6 7 | 8 .. 15
 *   盘上序内容:  3 2 1 0 | 5 4 | 7 6 | 8 .. 15
 *                └ Data1 ┘ └D2┘ └D3┘ └─ Data4（原序）─┘
 *
 * 例（本 FS 的分区类型标识，值取自 `10-公共约定.md` §3 的单一事实源）：
 *   显示序 13 07 3c 46 c0 da 46 96 81 7f 6d 12 90 25 15 e3
 *   盘上序 46 3c 07 13 da c0 96 46 81 7f 6d 12 90 25 15 e3
 *
 * 纪律：零动态分配；只依赖 `<stdint.h>` 级能力（经 `stfs.h` 引入）；
 *       不 include 任何宿主头。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_guid.h"

#if defined(D0_TEST_MUTATE_GUID_IDENTITY)
/*
 * 仅**测试构建**（`build.py --mutate-guid-identity`）用：把转换退化为恒等映射，
 * 用来证明 `AC-D0.3` / `AC-D0.4` 的负对照**有牙**（该模式下二者必须报红）。
 * 正常构建不含这一段代码。
 */
static void d0_guid_copy16(uint8_t *dst, const uint8_t *src)
{
    uint32_t i;
    for (i = 0u; i < D0_GUID_BYTES; ++i) {
        dst[i] = src[i];
    }
}
#endif

void d0_guid_display_to_disk(const uint8_t display[D0_GUID_BYTES],
                             uint8_t disk[D0_GUID_BYTES])
{
#if defined(D0_TEST_MUTATE_GUID_IDENTITY)
    d0_guid_copy16(disk, display);
#else
    uint32_t i;
    /* Data1（4 B）小端 */
    disk[0] = display[3];
    disk[1] = display[2];
    disk[2] = display[1];
    disk[3] = display[0];
    /* Data2（2 B）小端 */
    disk[4] = display[5];
    disk[5] = display[4];
    /* Data3（2 B）小端 */
    disk[6] = display[7];
    disk[7] = display[6];
    /* Data4（8 B）原序 */
    for (i = 8u; i < D0_GUID_BYTES; ++i) {
        disk[i] = display[i];
    }
#endif
}

void d0_guid_disk_to_display(const uint8_t disk[D0_GUID_BYTES],
                             uint8_t display[D0_GUID_BYTES])
{
#if defined(D0_TEST_MUTATE_GUID_IDENTITY)
    d0_guid_copy16(display, disk);
#else
    uint32_t i;
    display[0] = disk[3];
    display[1] = disk[2];
    display[2] = disk[1];
    display[3] = disk[0];
    display[4] = disk[5];
    display[5] = disk[4];
    display[6] = disk[7];
    display[7] = disk[6];
    for (i = 8u; i < D0_GUID_BYTES; ++i) {
        display[i] = disk[i];
    }
#endif
}

int32_t d0_guid_equal(const uint8_t a[D0_GUID_BYTES], const uint8_t b[D0_GUID_BYTES])
{
    uint32_t i;
    for (i = 0u; i < D0_GUID_BYTES; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}
