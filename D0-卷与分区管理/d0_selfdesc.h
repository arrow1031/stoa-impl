/*
 * d0_selfdesc.h — 首扇区归类（提示层：D0_VBR_* 三态）
 * ============================================================================
 * 归属：开发包 D0-卷与分区管理。
 *
 * ★2026-12-20（task-228 清理）：**本模块的 v2 构造器/校验器已删**。
 *   d0_selfdesc_build_vbr() / d0_selfdesc_build_super() / d0_selfdesc_verify() 是卷头 v2
 *   （首扇区 BPB 形状 + 偏移 1024 的 128 B 精简超级块）的旧路；task-200（卷头 v3，512 B，
 *   无跳转/无 55AA/无 BPB）落地后它们已无任何生产调用点，只剩 test_format.c 与
 *   vbr_class_fixture.c 还在构造旧形态的样本。留着的后果：一段**能写出被自己判据拒掉的
 *   格式**的代码（v2 形态落盘即被判 LEGACY/CORRUPT），等于给下一个人留了个坑。故整体删除。
 *   v3 卷头的**唯一**写点在包 40 的 stfs_meta_ledger_format()（委托关系见 d0_format.c:10），
 *   唯一构造/判定/校验实现在包 20 的 stfs_volhead.h / stfs_volhead.c。
 *
 * 本文件现在只保留一件事：**首扇区归类**（d0_selfdesc_vbr_class()）——驱动早门/提示层用的
 * 廉价**负**判据（不做 IO、不读总账）。它认两种「像我们的」形态：
 *   ① **v3 卷头**（偏移 0 的 "STFSHEAD"，本版起的首扇区形态）；
 *   ② **旧 v2 首扇区**（偏移 3 的 OEM "STFS    " + 偏移 0x1FE 的 55 AA，BPB 形状）——
 *      保留这一档**不是**兼容读路径：它只让旧卷走到「归类=MINE ⇒ 进 volume_identify ⇒
 *      LEGACY ⇒ 如实拒（需重格式化）」，而不是在早门被误报成「不是我的卷」而丢掉分类码。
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

/* 旧 v2 首扇区（BPB 形状）的归类锚点 —— **只用于认旧卷**，不用于构造（构造器已删）：
 *   偏移 3  8 字节 OEM ID "STFS    "（全大写 4 字节名 + 4 空格）
 *   偏移 0x1FE 2 字节 55 AA（引导扇区签名；旧 v2 形态的强档判据之一） */
#define D0_VBR_OFF_OEM_ID        0x03u
#define D0_VBR_OFF_SIGNATURE     0x1FEu
#define D0_VBR_OEM_ID            "STFS    "   /* 恰 8 字节 + NUL */

/* ==========================================================================
 * 首扇区归类（D0_VBR_*）——**盘上首扇区知识的唯一对外入口**
 * ==========================================================================
 * 为什么要有它（2026-12-16，驱动薄层化第 ① 条）：驱动原来自己在 5 处按
 *   sec[3..6] == 'S','T','F','S'（弱）与 sec[3..10] == "STFS    " && sec[510..511]==55 AA
 *   （强）判「这块盘像不像我的」，即把本头的布局抄了第二遍。布局一改（偏移 / 名字 / 签名
 *   位置），D0 侧编译期红、驱动不会 —— 现象是「认盘静默失准」，不是「代码分叉了」。
 *
 * 三态而不是布尔：驱动两处的判据强度不同（早门 / 晚门 / 水泥 probe 用 4 字节弱判据，
 *   认领闸门用 8 字节 + 55 AA 强判据）⇒ 必须能分清「4 字节名字就不对」与「名字对、
 *   8 字节或签名不对」，否则「改前改后判定一致」这条判据根本无从逐样本核对。
 *
 * v3 卷头（偏移 0 的 "STFSHEAD"）命中即 MINE（先于旧 v2 两档判：它没有 OEM 槽、没有 55 AA）。
 *
 * **任何一态都不是身份**：它只是廉价**负**判据（本函数不做 IO、不读总账）。要问「是不是
 *   我的卷」仍然只有一条路 —— 卷头判定（stfs_volhead_decide，包 20）。
 * 纯函数：不分配、不打印、不做 IO（freestanding 可编）。
 */
#define D0_VBR_NOT_MINE  0u  /* 名字/魔数都不符（或入参不足一整扇区）⇒ 一定不是我们的 */
#define D0_VBR_PARTIAL   1u  /* 旧 v2 4 字节名字对，但 8 字节 OEM / 55 AA 不符（半写 / 被改写） */
#define D0_VBR_MINE      2u  /* v3 卷头魔数全对，或旧 v2 8 字节 OEM + 55 AA 全对（**仍是提示层**） */

/**
 * 首扇区归类。入参 bytes 必须 >= 512（读不满的扇区不能当证据 ⇒ 回 D0_VBR_NOT_MINE）。
 * 返回 D0_VBR_*。为什么用返回值而不是出参 + stfs_status_t：本函数**不能失败**
 * （NULL / 短缓冲都有确定答案），一个负错误码会让调用方以为「也许是我们的」，而正确方向是
 * 「没证据 ⇒ 一定不是」—— 负判据上的「也许」是最贵的那种错。
 */
uint32_t d0_selfdesc_vbr_class(const uint8_t *vbr, uint32_t bytes);

#ifdef __cplusplus
}
#endif

#endif /* STFS_D0_SELFDESC_H */
