/*
 * d0_selfdesc.c — 首扇区归类（提示层）的唯一实现；实现契约见 d0_selfdesc.h 头注释。
 * ============================================================================
 * ★2026-12-20（task-228）：v2 卷头构造器/校验器（build_vbr / build_super / verify）已删除。
 *   原因与落点见 d0_selfdesc.h 头注释。本文件现只留 d0_selfdesc_vbr_class()。
 *
 * 纯函数层：无系统头（freestanding）、无 IO、无分配、无打印、不调 CRC（归类只看定长字节）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_selfdesc.h"
#include "stfs_volhead.h"   /* 卷头 v3 的魔数（`STFSHEAD`）唯一来源（包 20） */

uint32_t d0_selfdesc_vbr_class(const uint8_t *vbr, uint32_t bytes)
{
    static const char oem[] = D0_VBR_OEM_ID;   /* 头文件宏单一事实源（恰 8 字节 + NUL） */
    static const char vh_magic[] = STFS_VOLHEAD_MAGIC;
    uint32_t i;

    if (vbr == 0 || bytes < (uint32_t)STFS_ST_SECTOR_BYTES) {
        return D0_VBR_NOT_MINE;   /* 读不满一整扇 ⇒ 没有证据；负判据上「没证据」= 不是 */
    }
    /* ⓪ 卷头 v3（偏移 0 的 `STFSHEAD`）——本版起的首扇区形态。它没有 OEM 槽、没有 55 AA，
     * 必须先于下面旧 v2 的两档判，否则新卷会被提示层判成「不是我们的」。
     * 仍然只是提示层：真正的认卷只有卷头判定（stfs_volhead_decide，包 20）这一条路。 */
    {
        uint32_t eq = 1u;

        for (i = 0u; i < STFS_VOLHEAD_MAGIC_BYTES; i++) {
            if (vbr[i] != (uint8_t)vh_magic[i]) {
                eq = 0u;
                break;
            }
        }
        if (eq != 0u) {
            return D0_VBR_MINE;
        }
    }
    /* ① 旧 v2 弱档：前 4 字节名字（与旧驱动 StfsWinOemHint 逐字同口径）。 */
    for (i = 0u; i < 4u; i++) {
        if (vbr[D0_VBR_OFF_OEM_ID + i] != (uint8_t)oem[i]) {
            return D0_VBR_NOT_MINE;
        }
    }
    /* ② 旧 v2 强档：8 字节 OEM + 55 AA（与旧驱动 StfsWinOemHintStrict 逐字同口径）。
     * 命中只是「旧卷像我们的」：它随后会走到 volume_identify ⇒ LEGACY ⇒ 如实拒（需重格式化）。 */
    for (i = 4u; i < 8u; i++) {
        if (vbr[D0_VBR_OFF_OEM_ID + i] != (uint8_t)oem[i]) {
            return D0_VBR_PARTIAL;   /* 名字对、名字尾巴不对 */
        }
    }
    if (vbr[D0_VBR_OFF_SIGNATURE] != 0x55u || vbr[D0_VBR_OFF_SIGNATURE + 1u] != 0xAAu) {
        return D0_VBR_PARTIAL;       /* 名字全对、签名不对 */
    }
    return D0_VBR_MINE;
}
