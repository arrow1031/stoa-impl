/*
 * d0_selfdesc.h — 首扇区归类（提示层：D0_VBR_* 两态）
 * ============================================================================
 * 归属：开发包 D0-卷与分区管理。
 *
 * ★2026-12-20（task-228 清理）：本模块的 v2 构造器/校验器已删。
 *   v3 卷头的唯一写点在包 40 的 stfs_meta_ledger_format()（委托关系见 d0_format.c:10），
 *   唯一构造/判定/校验实现在包 20 的 stfs_volhead.h / stfs_volhead.c。
 *
 * ★2026-12-31（R-05 / task-1）：BPB 残余清理。StFS 不需要 BPB（不从卷启动；v3 STFSHEAD
 *   非跳转/非 OEM/非法 BPB 几何/无 55AA ⇒ NTFS/FAT/exFAT 干净拒绝）。旧 v2 从未公开发布、
 *   政策如实拒挂，因此 d0_selfdesc_vbr_class() 只认 v3 卷头魔数 STFSHEAD（偏移 0）；
 *   旧 v2 的 BPB 形状 / OEM "STFS    " / 55AA 锚点全部删除（D0_VBR_OFF_* / D0_VBR_OEM_ID），
 *   旧 v2 盘在驱动早门按「不是 v3」拒绝；真实旧 v2 卷在 20 层仍由偏移 1024 的总账魔数
 *   STFSLDG1 归为 LEGACY 并如实拒（需重格式化），不再依赖 BPB。
 *
 * 本文件只保留一件事：**首扇区归类**（d0_selfdesc_vbr_class()）——驱动早门/提示层用的
 * 廉价**负**判据（不做 IO、不读总账）。它只认 v3 卷头（偏移 0 的 "STFSHEAD"）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_D0_SELFDESC_H
#define STFS_D0_SELFDESC_H

#include "stfs.h"
#include "stfs_disk_layout.h"   /* STFS_VOLHEAD_PRIMARY_LBA（v3 卷头常量的单一事实源） */
#include "stfs_storage_layout.h" /* STFS_ST_SECTOR_BYTES（包 30 单一事实源） */

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 首扇区归类（D0_VBR_*）——**盘上首扇区知识的唯一对外入口**
 * ==========================================================================
 * 为什么要有它（2026-12-16，驱动薄层化第 ① 条）：驱动原来自己在 5 处按
 *   sec[3..6] == "STFS"（弱）与 sec[3..10] == "STFS    " && sec[510..511]==55 AA
 *   （强）判「这块盘像不像我的」，即把盘上布局抄了第二遍。布局一改，D0 编译期红、
 *   驱动不会 —— 现象是「认盘静默失准」，不是「代码分叉了」。
 *
 * 两态而不是布尔：D0_VBR_NOT_MINE = 不是 v3 STFSHEAD（含读不满一整扇 / 旧 v2 / 外来卷）；
 *   D0_VBR_MINE = 偏移 0 命中 v3 STFSHEAD。D0_VBR_PARTIAL 已退役（不再产生，保留数值）。
 *
 * **任何一态都不是身份**：它只是廉价**负**判据（本函数不做 IO、不读总账）。要问「是不是
 *   我的卷」仍然只有一条路 —— 卷头判定（stfs_volhead_decide，包 20）。
 * 纯函数：不分配、不打印、不做 IO（freestanding 可编）。
 */
#define D0_VBR_NOT_MINE  0u  /* 不是 v3 STFSHEAD（或入参不足一整扇区）⇒ 一定不是我们的 */
#define D0_VBR_PARTIAL   1u  /* 退役：旧 v2 半识别档；R-05 起不再产生（保留数值避免表漂移） */
#define D0_VBR_MINE      2u  /* v3 卷头魔数全对（**仍是提示层**，不是身份） */

/**
 * 首扇区归类。入参 bytes 必须 >= 512（读不满的扇区不能当证据 ⇒ 回 D0_VBR_NOT_MINE）。
 * 只检查偏移 0 的 STFSHEAD（不读 OEM/55AA/BPB）。返回 D0_VBR_*。
 * 为什么用返回值而不是出参 + stfs_status_t：本函数**不能失败**
 * （NULL / 短缓冲都有确定答案），一个负错误码会让调用方以为「也许是我们的」，而正确方向是
 * 「没证据 ⇒ 一定不是」—— 负判据上的「也许」是最贵的那种错。
 */
uint32_t d0_selfdesc_vbr_class(const uint8_t *vbr, uint32_t bytes);

#ifdef __cplusplus
}
#endif

#endif /* STFS_D0_SELFDESC_H */
