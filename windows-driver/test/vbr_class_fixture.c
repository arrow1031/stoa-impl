/*
 * vbr_class_fixture.c — 首扇区归类（R-05 v3-only）样本夹具
 * ============================================================================
 * d0_selfdesc_vbr_class() 自 2026-12-31（R-05 / task-1）起只认偏移 0 的 v3 卷头魔数
 * STFSHEAD：命中 ⇒ D0_VBR_MINE；其余一切（含旧 v2 的 BPB/OEM/55AA、外来引导扇区、
 * 全零、短缓冲、大小写不符、魔数挪到偏移 3）⇒ D0_VBR_NOT_MINE。
 *
 * 旧 v2 卷的 LEGACY 归类由 20 层 stfs_volhead_decide 凭偏移 1024 的总账魔数完成，
 * 不由本提示层负责；这里不把 BPB 形状当作 StFS 证据。
 *
 * 驱动的谓词不抄第二份：vbr_class_fixture.py 从**工作树** stfs_win.c 机械抽出
 * STFS_WIN_VBR_* 宏与 StfsWinVbrDefinitelyNot/DefinitelyMine 到 driver_preds.inc。
 * 逐样本断言「归类 → 谓词」一致；STFS_WIN_VBR_UNKNOWN(3) 两条谓词都必须为 FALSE
 * （不早拒：认领路径只在 DefinitelyNot 时早退，UNKNOWN 继续走 volume_identify）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "d0_selfdesc.h"
#include "stfs_volhead.h"

/* 旧驱动的 BOOLEAN 垫片（内核类型在宿主上不存在；只给夹具/抽出的谓词用） */
typedef unsigned char BOOLEAN;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif

#include "driver_preds.inc"   /* 工作树 stfs_win.c 抽出的值域宏 + 两条谓词 */

#define SEC 512u

static void fill(uint8_t *s, uint8_t v) { memset(s, v, SEC); }

static void b_v3(uint8_t *s)
{
    fill(s, 0x00u);
    memcpy(s, STFS_VOLHEAD_MAGIC, STFS_VOLHEAD_MAGIC_BYTES);
}
static void b_zero(uint8_t *s) { fill(s, 0x00u); }
static void b_random(uint8_t *s) { fill(s, 0xA5u); }
static void b_mbr(uint8_t *s)
{
    fill(s, 0x00u);
    s[446 + 4] = 0xEEu; s[446 + 8] = 0x01u; s[446 + 12] = 0xFFu;
    s[510] = 0x55u; s[511] = 0xAAu;
}
static void b_ntfs(uint8_t *s)
{
    fill(s, 0x00u);
    s[0] = 0xEBu; s[1] = 0x52u; s[2] = 0x90u;
    memcpy(s + 3, "NTFS    ", 8u);
    s[510] = 0x55u; s[511] = 0xAAu;
}
static void b_exfat(uint8_t *s)
{
    fill(s, 0x00u);
    memcpy(s + 3, "EXFAT   ", 8u);
    s[510] = 0x55u; s[511] = 0xAAu;
}
/* 旧 v2 首扇区字面夹具：BPB 形状（跳转 + OEM STFS + 55AA）。R-05 后不得再判成 MINE。 */
static void b_v2_bpb(uint8_t *s)
{
    fill(s, 0x00u);
    s[0] = 0xEBu; s[1] = 0x52u; s[2] = 0x90u;
    memcpy(s + 3, "STFS    ", 8u);
    s[0x0Bu] = 0x00u; s[0x0Cu] = 0x02u; s[0x0Du] = 8u;
    s[0x15u] = 0xF8u;
    s[510] = 0x55u; s[511] = 0xAAu;
}
static void b_v2_oem_only(uint8_t *s)
{
    fill(s, 0x00u);
    memcpy(s + 3, "STFS    ", 8u);
}
static void b_magic_at3(uint8_t *s)
{
    fill(s, 0x00u);
    memcpy(s + 3, STFS_VOLHEAD_MAGIC, STFS_VOLHEAD_MAGIC_BYTES);
}
static void b_lower(uint8_t *s)
{
    fill(s, 0x00u);
    memcpy(s, "stfshead", 8u);
}
static void b_magic_bad8(uint8_t *s)
{
    fill(s, 0x00u);
    memcpy(s, "STFSHEA?", 8u);
}

typedef struct sample {
    const char *id;
    const char *what;
    uint32_t    want;
    void      (*build)(uint8_t *s);
    uint32_t    bytes;
} sample_t;

static const sample_t g_samples[] = {
    { "S01", "v3 卷头 STFSHEAD @0（512 B）",          D0_VBR_MINE,     b_v3,          SEC },
    { "S02", "全零（未写过 / 空槽）",                 D0_VBR_NOT_MINE, b_zero,        SEC },
    { "S03", "全 0xA5 随机",                          D0_VBR_NOT_MINE, b_random,      SEC },
    { "S04", "GPT 保护性 MBR（55AA 是分区表签名）",    D0_VBR_NOT_MINE, b_mbr,         SEC },
    { "S05", "NTFS 引导扇区",                         D0_VBR_NOT_MINE, b_ntfs,        SEC },
    { "S06", "exFAT 引导扇区",                        D0_VBR_NOT_MINE, b_exfat,       SEC },
    { "S07", "旧 v2 BPB 形状（跳转 + OEM + 55AA）",    D0_VBR_NOT_MINE, b_v2_bpb,      SEC },
    { "S08", "旧 v2 仅 OEM 名字、无签名",              D0_VBR_NOT_MINE, b_v2_oem_only, SEC },
    { "S09", "STFSHEAD 错位到偏移 3",                 D0_VBR_NOT_MINE, b_magic_at3,   SEC },
    { "S10", "小写 stfshead",                         D0_VBR_NOT_MINE, b_lower,       SEC },
    { "S11", "魔数末字节错 STFSHEA?",                 D0_VBR_NOT_MINE, b_magic_bad8,  SEC },
    { "S12", "v3 卷头但只给 256 B（读不满一扇）",      D0_VBR_NOT_MINE, b_v3,          256u },
};

int main(void)
{
    uint32_t i;
    uint32_t n = (uint32_t)(sizeof(g_samples) / sizeof(g_samples[0]));
    uint32_t fails = 0u;

    /* 值域必须与 D0 一致；UNKNOWN 是驱动本地档（不是 D0 的第三态） */
    if (STFS_WIN_VBR_NOT_MINE != D0_VBR_NOT_MINE || STFS_WIN_VBR_MINE != D0_VBR_MINE ||
        STFS_WIN_VBR_UNKNOWN == STFS_WIN_VBR_NOT_MINE || STFS_WIN_VBR_UNKNOWN == STFS_WIN_VBR_MINE) {
        printf("FAIL 宏值域不符：NOT_MINE=%u MINE=%u UNKNOWN=%u（D0 %u/%u）\n",
               (unsigned)STFS_WIN_VBR_NOT_MINE, (unsigned)STFS_WIN_VBR_MINE,
               (unsigned)STFS_WIN_VBR_UNKNOWN, (unsigned)D0_VBR_NOT_MINE, (unsigned)D0_VBR_MINE);
        fails++;
    }
    /* UNKNOWN(3) 不早拒：两条谓词都为 FALSE（只有 DefinitelyNot 才早拒） */
    if (StfsWinVbrDefinitelyNot(STFS_WIN_VBR_UNKNOWN) != FALSE ||
        StfsWinVbrDefinitelyMine(STFS_WIN_VBR_UNKNOWN) != FALSE) {
        printf("FAIL UNKNOWN(%u)：DefinitelyNot/DefinitelyMine 必须都为 FALSE（不早拒）\n",
               (unsigned)STFS_WIN_VBR_UNKNOWN);
        fails++;
    }

    printf("%-4s %-44s %-12s %-12s %-6s %-6s %s\n",
           "id", "样本", "cls", "want", "newNot", "newMine", "ok");
    for (i = 0u; i < n; i++) {
        uint8_t sec[SEC];
        uint32_t cls;
        BOOLEAN new_not;
        BOOLEAN new_mine;
        int ok;
        fill(sec, 0xA5u);
        g_samples[i].build(sec);
        cls = d0_selfdesc_vbr_class(sec, g_samples[i].bytes);
        new_not = StfsWinVbrDefinitelyNot(cls);
        new_mine = StfsWinVbrDefinitelyMine(cls);
        ok = (cls == g_samples[i].want);
        if (g_samples[i].want == D0_VBR_NOT_MINE) {
            if (new_not != TRUE || new_mine != FALSE) { ok = 0; }
        } else if (g_samples[i].want == D0_VBR_MINE) {
            if (new_not != FALSE || new_mine != TRUE) { ok = 0; }
        } else {
            ok = 0;
        }
        printf("%-4s %-44s %-12u %-12u %-6u %-6u %s\n", g_samples[i].id, g_samples[i].what,
               (unsigned)cls, (unsigned)g_samples[i].want,
               (unsigned)new_not, (unsigned)new_mine, ok ? "OK" : "FAIL");
        if (ok == 0) { fails++; }
    }
    /* NULL / 短缓冲：无证据 ⇒ NOT_MINE */
    if (d0_selfdesc_vbr_class(NULL, SEC) != D0_VBR_NOT_MINE) {
        printf("FAIL NULL/512 期望 NOT_MINE\n"); fails++;
    }
    {
        uint8_t sec[SEC];
        b_v3(sec);
        if (d0_selfdesc_vbr_class(sec, 511u) != D0_VBR_NOT_MINE) {
            printf("FAIL v3/511（短缓冲）期望 NOT_MINE\n"); fails++;
        }
    }
    printf("\n样本 %u 个；失败 %u 个\n", n, fails);
    return (fails == 0u) ? 0 : 1;
}
