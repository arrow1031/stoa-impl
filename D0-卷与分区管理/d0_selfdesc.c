/*
 * d0_selfdesc.c — 首扇区归类（提示层）的唯一实现；实现契约见 d0_selfdesc.h 头注释。
 * ============================================================================
 * ★2026-12-20（task-228）：v2 卷头构造器/校验器（build_vbr / build_super / verify）已删除。
 * ★2026-12-31（R-05）：BPB 残余清理后只认偏移 0 的 v3 卷头魔数 STFSHEAD；
 *   旧 v2 的 OEM/55AA 锚点与中间档全部删除。
 *
 * 纯函数层：无系统头（freestanding）、无 IO、无分配、无打印、不调 CRC（归类只看定长字节）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_selfdesc.h"
#include "stfs_volhead.h"   /* 卷头 v3 的魔数（`STFSHEAD`）唯一来源（包 20） */

uint32_t d0_selfdesc_vbr_class(const uint8_t *vbr, uint32_t bytes)
{
    static const char vh_magic[] = STFS_VOLHEAD_MAGIC;
    uint32_t i;

    if (vbr == 0 || bytes < (uint32_t)STFS_ST_SECTOR_BYTES) {
        return D0_VBR_NOT_MINE;   /* 读不满一整扇 ⇒ 没有证据；负判据上「没证据」= 不是 */
    }
    /* 只认卷头 v3（偏移 0 的 STFSHEAD）。旧 v2 BPB / OEM / 55AA / 任意外来引导扇区 → NOT_MINE。
     * 仍然只是提示层：真正的认卷只有卷头判定（stfs_volhead_decide，包 20）这一条路。 */
    for (i = 0u; i < STFS_VOLHEAD_MAGIC_BYTES; i++) {
        if (vbr[i] != (uint8_t)vh_magic[i]) {
            return D0_VBR_NOT_MINE;
        }
    }
    return D0_VBR_MINE;
}
