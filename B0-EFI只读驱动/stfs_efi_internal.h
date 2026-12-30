/*
 * stfs_efi_internal.h — B0-EFI只读驱动：**驱动内部 helper**，不进固件可见的协议面
 * ============================================================================
 * 归属：开发包 `B0-EFI只读驱动`。
 *
 * 为什么有这一层（2026-11-13 表面收窄，Lead 批准）
 * ----------------------------------------------------------------------------
 * B0 的对外面**不是函数库，是 EFI 协议表**：固件只经 `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL` /
 * `EFI_FILE_PROTOCOL` / `EFI_DRIVER_BINDING_PROTOCOL` / 厂商协议里的**函数指针**调用本驱动。
 * 所以 `stfs_efi.h` 只留「协议面 + 厂商协议类型 + GUID 宏」；
 * 下面这些**只在 B0 自己的 TU 之间共享、固件永远看不到**的 helper 挪到这里。
 *
 * 纪律（改这里之前先读）：**本文件不许放协议表成员**。
 * 任何被固件经协议表调用的函数（即被装进方法表 / 协议结构字段、或经协议安装发布出去的），
 * 声明必须留在 `stfs_efi.h` —— 那是固件可见的 ABI；本文件只放包内 helper。
 * 判据：`grep -rn "stfs_b0_" B0-EFI只读驱动/stfs_efi.h` 只剩协议面与类型/GUID；
 * 举证命令与逐条调用点见 `FREEZE.md` 的「表面收窄」条。
 *
 * SPDX-License-Identifier: Apache-2.0（与实现源一致；引导层必须开源，Apache-2.0 满足）
 */

#ifndef STFS_B0_EFI_INTERNAL_H
#define STFS_B0_EFI_INTERNAL_H

#include "stfs_efi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* —— 卷生命周期（实现：stfs_efi.c）—— */
stfs_status_t stfs_b0_volume_attach(stfs_efi_block_io_t *bio,
                                    const stfs_sp_uefi_timer_fns_t *timers,
                                    stfs_b0_volume_t *vol);
stfs_status_t stfs_b0_volume_detach(stfs_b0_volume_t *vol);
/** 认卷判据 = 总账（魔数/版本，经 20 的 ledger_parse），**不**看分区类型字节。 */
stfs_status_t stfs_b0_volume_mount(stfs_b0_volume_t *vol);
/** 把当前卷状态（总账/引导表/阶段/最近状态）刷进厂商协议字段。 */
void stfs_b0_volume_info_fill(stfs_b0_volume_t *vol);
/** 记录最近一次内部 stfs 状态：**同时**写卷内字段与厂商协议可观测字段
 *  （后者是 AC-B0.3/AC-B0.7 在固件里的观察面，必须是活值而不是安装时的快照）。 */
void stfs_b0_volume_note_status(stfs_b0_volume_t *vol, stfs_status_t rc);
/** 释放该卷占用的全部文件句柄（Close/Stop/detach 与单测清理用）。
 *  ⚠️ 它**不能**收成 `static`：宿主单测 `test/test_main.c` 直接调它做清理
 *  （定义在 `stfs_efi.c`、调用在另一个 TU）⇒ 需要跨 TU 可见，故留在本头。 */
void stfs_b0_volume_release_files(stfs_b0_volume_t *vol);

/* —— 路径解析（纯函数，可宿主单测）——
 * 深度判据**唯一实现点**在 20（`stfs_sp_check_depth`，AC-20.6）；
 * 本函数只数段数并调用它，不复制规则（10-公共约定 §14.4/F 段）。 */
stfs_status_t stfs_b0_path_resolve(const stfs_safe_context_t *ctx, const stfs_b0_c16_t *path,
                                   uint32_t *out_role, uint32_t *out_depth,
                                   uint32_t *out_is_dir);

/* —— 阶段机（stfs_efi_boot.c）——
 * `stfs_b0_boot_load_kernel` / `stfs_b0_boot_stage` 仍在 `stfs_efi.h`（已登记
 * `verify/wired-baseline.txt`），本节只搬判据被裁定为 helper 的那两个。 */
stfs_status_t stfs_b0_boot_stage_one(stfs_b0_volume_t *vol);

/**
 * 阶段交接（`stfs.h` §12；AC-B0.8 / `.9` / `.10` / `.11` 的**唯一实现点**）。
 *
 * 已落地的四条判据（每一处都只判一次，调用图见 `FREEZE.md` §9）：
 *   ① **只允许推进**：`target < 当前阶段` ⇒ 拒收（`STFS_ERR_INVALID_ARG`），且
 *      `out->previous == out->current`，卷状态一字不动；`target == 当前` ⇒ **幂等成功**
 *      （不推进、不涨世代）；`target` 不在 `{0,1,2}` 内（含 `NOT_BOOT_VOLUME = 255`）⇒ 拒收
 *      ——`255` 不是阶段，是"本卷不承担引导"的**显式状态**。
 *   ② **EFI 侧缓存整体作废**：交接**必须**带上 `STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE`，
 *      缺位 ⇒ 拒收（它不是可选项；与 `stfs.h` 里"保留位必须为 1"同类）。落地形态见 README §6。
 *   ③ **卷级世代只涨一次**：仅**成功推进**的那一次 `volume_gen += 1`；幂等与拒收都不涨。
 *   ④ **数据盘不参与引导 API**：`bootable == 0` ⇒ `STFS_ERR_NOT_BOOT_VOLUME (-62)`。
 *
 * 还没落地的（如实登记，见 `FREEZE.md` §9）：**消费侧接线**——谁拿 `out->volume_gen` + 哪个
 * 主体的世代去作废缓存（`80` 的 `stfs_tl_cache_stage/commit`），以及在保护性关机时把长期
 * 稳定区写进引导表/父日志（`90` + `50`）。本包只负责**发布**这个世代与权威方。
 */
stfs_status_t stfs_b0_boot_handover(stfs_b0_volume_t *vol,
                                    const stfs_boot_handover_options_t *opts,
                                    stfs_boot_handover_result_t *out);

/**
 * 内核载荷下设备的**唯一**通道（实现源里只有这一处调 `sp.kernel_read`）。
 * 为什么要有它而不是两个调用点各调一次：AC-B0.9 的判据是"**每次读都真下设备**"
 * （`kernel_reads` 与实际设备调用次数 1:1），它必须只有**一个**计数点；否则"计数"
 * 本身就成了第二个与事实不同源的观察面（本项目真话第一条的老坑）。
 */
stfs_status_t stfs_b0_kernel_read_pass(stfs_b0_volume_t *vol,
                                       const stfs_safe_boot_entry_t *entry,
                                       uint8_t *buf, size_t buf_len,
                                       stfs_safe_io_result_t *out);

/* —— 协议安装/卸载（stfs_efi_driver.c）：包内实现，固件只经 DriverBinding 协议看到
 * `stfs_b0_driver_start` / `_stop` 本身，看不到这两个。 */
stfs_efi_status_t stfs_b0_driver_install(stfs_b0_volume_t *vol, void *controller_handle);
stfs_efi_status_t stfs_b0_driver_uninstall(stfs_b0_volume_t *vol, void *controller_handle);

#ifdef __cplusplus
}
#endif

#endif /* STFS_B0_EFI_INTERNAL_H */