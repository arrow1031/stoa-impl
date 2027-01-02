/*
 * d0_guid.h — GUID 两种字节序的**唯一实现点**（归属：开发包 `D0-卷与分区管理`）
 * ============================================================================
 * 契约出处：`10-公共约定.md` §16.5（GUID 字节序契约）+ `stfs.h` ABI 1.2。
 *
 * 两种表示：
 *   · **显示序（display）**：GUID 字符串的书写顺序，例如
 *     `13 07 3c 46 c0 da 46 96 81 7f 6d 12 90 25 15 e3`。
 *     总账（`fs_type_guid[16]`）、夹具与工具的内部表示**都是显示序**（冻结格式不变）。
 *   · **盘上序（disk）**：GPT 条目 / GPT 表头里的 16 字节，按 UEFI `EFI_GUID` 的
 *     **混合端序**编码——前 3 个字段（Data1 4B / Data2 2B / Data3 2B）**小端**，
 *     后 2 个字段（Data4 8B）**原序**。同一例子的盘上序为
 *     `46 3c 07 13 da c0 96 46 81 7f 6d 12 90 25 15 e3`。
 *
 * 纪律（全仓强制）：
 *   · 端序转换**只允许**出现在 `d0_guid.c`（`AC-D0.5` 机器扫描：命中数必须为 1）；
 *     别处（含别包、含宏包装形式）再写一份即违规；
 *   · **不得**把总账那 16 字节直接 `memcpy` 进 GPT 条目（§2.2 / §16.5）；
 *   · 测试侧的独立复算**永久允许**（`10-公共约定` §14.4 表内），
 *     且测试**不得** include 本头来冒充"独立实现"（见 `AC-D0.3`）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_D0_GUID_H
#define STFS_D0_GUID_H

#include "stfs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* GUID 恒为 16 字节（UEFI 规范 / `AC-D0.28` 编译期锁定）。 */
#define D0_GUID_BYTES 16u

/* 16 字节 GUID 的值容器。8 字节对齐：跨 ABI 结构体纪律（`10-公共约定` §8，
 * `AC-D0.29`）。16 是 8 的倍数，故对齐不改变 sizeof。 */
typedef struct d0_guid {
    uint8_t b[D0_GUID_BYTES];
} STFS_ALIGN8 d0_guid_t;

/**
 * 显示序 → 盘上序（GPT 条目 / 表头用）。
 *
 * display 与 disk 都是 16 字节；允许同一缓冲区传入（自反变换，逐字节原地安全）。
 */
void d0_guid_display_to_disk(const uint8_t display[D0_GUID_BYTES],
                             uint8_t disk[D0_GUID_BYTES]);

/**
 * 盘上序 → 显示序（从 GPT 字节还原成内部表示用）。
 *
 * 与上面的变换互为逆运算（两者都是"前 3 字段反转"这一自反置换）。
 */
void d0_guid_disk_to_display(const uint8_t disk[D0_GUID_BYTES],
                             uint8_t display[D0_GUID_BYTES]);

/**
 * 逐字节比较两个 GUID（表示形式必须相同：同为显示序或同为盘上序）。
 *
 * 返回 1 = 相等，0 = 不等。**不做**端序归一——"拿显示序去比盘上序"是本包
 * 最想防的错误，静默归一反而会把它藏起来。
 */
int32_t d0_guid_equal(const uint8_t a[D0_GUID_BYTES], const uint8_t b[D0_GUID_BYTES]);

/* 尺寸锁（`AC-D0.28`：编译期，禁止运行期）。 */
STFS_STATIC_ASSERT(D0_GUID_BYTES == 16u, "GUID 必须为 16 字节");
STFS_STATIC_ASSERT(sizeof(d0_guid_t) == 16u, "d0_guid_t 的 sizeof 必须为 16");

#ifdef __cplusplus
}
#endif

#endif /* STFS_D0_GUID_H */
