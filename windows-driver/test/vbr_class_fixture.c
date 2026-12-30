/*
 * vbr_class_fixture.c — 首扇区归类「改前 / 改后」判定对照（驱动薄层化 ① 的取证夹具）
 * ============================================================================
 * 做什么：对同一批 512 B 首扇区样本，同时算两条腿的结论并逐行对照：
 *   改前腿 = 旧驱动 `StfsWinOemHint`（4 字节弱）/ `StfsWinOemHintStrict`（8 字节 + 55 AA 强）；
 *   改后腿 = D0 的 `d0_selfdesc_vbr_class`（三态）+ 驱动两条谓词（弱：DefinitelyNot；
 *            强/择路：RejectHint；择路正面：DefinitelyMine）。
 *
 * 为什么两条腿都是「抽出来的」而不是「抄进来的」（本仓纪律）：
 *   改前腿由 `vbr_class_fixture.py` 从 `git show <rev>:windows-driver/stfs_win.c` 机械抽出
 *   （`old_hints.inc`）；改后腿的两个谓词从**工作树**的 stfs_win.c 机械抽出
 *   （`driver_preds.inc`）。夹具里因此没有第三份实现 —— 这次改动要消灭的正是「第二份」。
 *
 * 判读：`weak_rej` / `strict_rej` / `kind1` 三列是**改前**该样本在各调用点的结论，
 *       `new_*` 三列是**改后**同一调用点的结论。`same=1` 才算「判定一致」。
 *       `NOTE` 列写明唯一一处**故意不一致**（入参不足一整扇），以及为什么它不可达。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "d0_selfdesc.h"

/* 旧驱动的 BOOLEAN/UCHAR 垫片（内核类型在宿主上不存在；只给夹具用） */
typedef unsigned char BOOLEAN;
typedef unsigned char UCHAR;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif

#include "old_hints.inc"     /* 改前腿（git 抽出，一句不改） */
#include "driver_preds.inc"  /* 改后腿的三条谓词 + 值域宏（工作树抽出） */

#define SEC 512u

static const char *g_fail = 0;

static void fill(uint8_t *s, uint8_t v)
{
    memset(s, v, SEC);
}

/* 样本表：id / 说明 / 期望（改后） / 构造 */
typedef struct sample {
    const char *id;
    const char *what;
    uint32_t    want;       /* 期望的 D0_VBR_* */
    void      (*build)(uint8_t *s);
    uint32_t    bytes;      /* 入参长度（正常 512；故意短的那一行单独说明） */
    uint32_t    known_diff; /* 1 = **声明过的**改前/改后不一致（必须写明为什么新的对） */
} sample_t;

/* ★2026-12-20（task-228）：原 b_real/b_real16k 调 D0 的 d0_selfdesc_build_vbr()——那是
 * v2 卷头（BPB 形状）的构造器，已随 task-228 清理删除（卷头 v3 经包 40 落盘）。
 * 这两个样本仍是「旧 v2 首扇区」形态的**字面夹具**（夹具本来就是样本制造者，不是生产代码）：
 * 字节照旧 v2 构造器当时的输出摆（跳转 + OEM "STFS    " + BPB 样字段 + 55 AA）。 */
static void b_v2_bpb(uint8_t *s, uint64_t total_sectors, uint32_t cluster_size)
{
    uint32_t spc = cluster_size / 512u;
    uint32_t i;

    fill(s, 0x00u);
    s[0] = 0xEBu; s[1] = 0x52u; s[2] = 0x90u;
    memcpy(s + 3, "STFS    ", 8u);
    s[0x0Bu] = 0x00u; s[0x0Cu] = 0x02u;                 /* bps = 512（小端） */
    s[0x0Du] = (uint8_t)spc;                             /* spc */
    s[0x15u] = 0xF8u;                                    /* media */
    s[0x18u] = 63u; s[0x19u] = 0x00u;                    /* spt = 63 */
    s[0x1Au] = 255u; s[0x1Bu] = 0x00u;                   /* heads = 255 */
    for (i = 0u; i < 8u; i++) {                          /* total_sectors @0x28 (u64 LE) */
        s[0x28u + i] = (uint8_t)((total_sectors >> (8u * i)) & 0xFFu);
    }
    s[510] = 0x55u; s[511] = 0xAAu;
}
static void b_real(uint8_t *s)         /* 旧 v2 首扇区形态（BPB 形状，夹具字面） */
{
    b_v2_bpb(s, 4096ull * 1000ull, 4096u);
}
static void b_real16k(uint8_t *s)
{
    b_v2_bpb(s, 20480ull, 16384u);
}
static void b_zero(uint8_t *s)         { fill(s, 0x00u); }
static void b_mbr(uint8_t *s)          /* GPT 保护性 MBR：55 AA 在，OEM 区不是我们 */
{
    fill(s, 0x00u);
    s[446 + 4] = 0xEEu; s[446 + 8] = 0x01u; s[446 + 12] = 0xFFu;
    s[510] = 0x55u; s[511] = 0xAAu;
}
static void b_ntfs(uint8_t *s)         /* NTFS 引导扇区（同构布局、别人的名字） */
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
static void b_oem8_bad(uint8_t *s)     /* 4 字节名字对、第 5 字节起就错（半写） */
{
    fill(s, 0x00u);
    memcpy(s + 3, "STFSX   ", 8u);
    s[510] = 0x55u; s[511] = 0xAAu;
}
static void b_sig_bad(uint8_t *s)      /* 8 字节 OEM 全对、签名位置 0 */
{
    fill(s, 0x00u);
    memcpy(s + 3, "STFS    ", 8u);
}
static void b_jump_bad(uint8_t *s)     /* 8 字节 + 55 AA 全对、跳转字节不对（旧判据也不看它） */
{
    fill(s, 0x00u);
    memcpy(s + 3, "STFS    ", 8u);
    s[0] = 0x00u; s[1] = 0x00u; s[2] = 0x00u;
    s[510] = 0x55u; s[511] = 0xAAu;
}
static void b_case_bad(uint8_t *s)     /* 小写 stfs */
{
    fill(s, 0x00u);
    memcpy(s + 3, "stfs    ", 8u);
    s[510] = 0x55u; s[511] = 0xAAu;
}
static void b_short_name(uint8_t *s)   /* 只有 "STFS" 后接零（4 字节对，其余全错） */
{
    fill(s, 0x00u);
    memcpy(s + 3, "STFS", 4u);
}
static void b_sig_only(uint8_t *s)     /* 只有 55 AA、名字区是垃圾 */
{
    fill(s, 0x5Au);
    s[510] = 0x55u; s[511] = 0xAAu;
}
static void b_6byte(uint8_t *s)        /* "STFS  " 只写 6 字节：第 7/8 字节是 0 */
{
    fill(s, 0x00u);
    memcpy(s + 3, "STFS  ", 6u);
    s[510] = 0x55u; s[511] = 0xAAu;
}

static const sample_t g_samples[] = {
    { "S01", "真 StFS VBR（D0 构造，4 KiB 簇）",        D0_VBR_MINE,     b_real,       SEC,  0u },
    { "S02", "真 StFS VBR（16 KiB 簇）",                D0_VBR_MINE,     b_real16k,    SEC,  0u },
    { "S03", "全零（未写过 / 空槽）",                   D0_VBR_NOT_MINE, b_zero,       SEC,  0u },
    { "S04", "GPT 保护性 MBR（55 AA 在，不是我们）",    D0_VBR_NOT_MINE, b_mbr,        SEC,  0u },
    { "S05", "NTFS 引导扇区",                           D0_VBR_NOT_MINE, b_ntfs,       SEC,  0u },
    { "S06", "exFAT 引导扇区",                          D0_VBR_NOT_MINE, b_exfat,      SEC,  0u },
    { "S07", "名字对 4 B、第 5 字节起错（半写）",       D0_VBR_PARTIAL,  b_oem8_bad,   SEC,  0u },
    { "S08", "8 B 名字全对、签名 0x0000",               D0_VBR_PARTIAL,  b_sig_bad,    SEC,  0u },
    { "S09", "8 B + 55 AA 全对、跳转字节错",            D0_VBR_MINE,     b_jump_bad,   SEC,  0u },
    { "S10", "小写 stfs（大小写敏感）",                 D0_VBR_NOT_MINE, b_case_bad,   SEC,  0u },
    { "S11", "只有 \"STFS\" 四个字节",                    D0_VBR_PARTIAL,  b_short_name, SEC,  0u },
    { "S12", "只有 55 AA、名字区垃圾",                   D0_VBR_NOT_MINE, b_sig_only,   SEC,  0u },
    { "S13", "名字只写 6 字节",                          D0_VBR_PARTIAL,  b_6byte,      SEC,  0u },
    /* 唯一的**声明过的**不一致：读不满一扇时旧弱判据仍说「是」（它只看 7 字节就能判），
     * 新归类说「一定不是」（读不满的扇区不能当证据）。驱动五个调用点**恒传 512 B**
     * （每次都是整扇 IOCTL 读），所以这一格不可达；新的判法在这里更严，方向是对的。 */
    { "S14", "入参只有 256 B（**不可达**：驱动恒传 512）", D0_VBR_NOT_MINE, b_real,      256u, 1u },
};

int main(void)
{
    uint32_t i;
    uint32_t n = (uint32_t)(sizeof(g_samples) / sizeof(g_samples[0]));
    uint32_t diff = 0u;

    printf("%-4s %-40s %-13s %-9s %-9s %-7s %-9s %-9s %-7s %s\n",
           "id", "样本", "new_class", "weak_rej", "strict_rej", "kind1",
           "new_weak", "new_str", "new_1", "same");
    for (i = 0u; i < n; i++) {
        uint8_t sec[SEC];
        uint32_t cls;
        BOOLEAN old_weak_rej;
        BOOLEAN old_strict_rej;
        BOOLEAN old_kind1;
        BOOLEAN new_weak_rej;
        BOOLEAN new_strict_rej;
        BOOLEAN new_kind1;
        int same;

        fill(sec, 0xA5u);
        g_samples[i].build(sec);
        cls = d0_selfdesc_vbr_class(sec, g_samples[i].bytes);

        /* 改前：弱判据 = 旧 StfsWinOemHint；强/择路 = 旧 StfsWinOemHintStrict。*/
        old_weak_rej   = (StfsWinOemHint(sec, g_samples[i].bytes) == FALSE) ? TRUE : FALSE;
        old_strict_rej = (StfsWinOemHintStrict(sec, g_samples[i].bytes) == FALSE) ? TRUE : FALSE;
        old_kind1      = StfsWinOemHintStrict(sec, g_samples[i].bytes);

        /* 改后：谓词从工作树抽出（DefinitelyNot / RejectHint / DefinitelyMine）。*/
        new_weak_rej   = StfsWinVbrDefinitelyNot(cls);
        new_strict_rej = StfsWinVbrRejectHint(cls);
        new_kind1      = StfsWinVbrDefinitelyMine(cls);

        same = (old_weak_rej == new_weak_rej) && (old_strict_rej == new_strict_rej) &&
               (old_kind1 == new_kind1);
        if (cls != g_samples[i].want) {
            printf("FAIL %s 归类 = %u，期望 %u\n", g_samples[i].id, cls, g_samples[i].want);
            g_fail = g_samples[i].id;
        }
        if (same == 0) {
            if (g_samples[i].known_diff != 0u) {
                printf("  （%s 是**声明过**的不一致：入参不足一整扇，驱动恒传 512 ⇒ 不可达）\n",
                       g_samples[i].id);
            } else {
                diff++;
            }
        }
        printf("%-4s %-40s %-13u %-9u %-9u %-7u %-9u %-9u %-7u %d%s\n",
               g_samples[i].id, g_samples[i].what, cls,
               (unsigned)old_weak_rej, (unsigned)old_strict_rej, (unsigned)old_kind1,
               (unsigned)new_weak_rej, (unsigned)new_strict_rej, (unsigned)new_kind1,
               same, (same == 0) ? "  <-- DIFF" : "");
    }
    printf("\n样本 %u 个：判定不一致 %u 个；期望归类不符 %s\n", n, diff,
           (g_fail == 0) ? "0 个" : g_fail);
    printf("  声明过的有意不一致：S14（入参不足一整扇；驱动恒传 512 ⇒ 不可达，新判法更严）\n");
    if (diff != 0u || g_fail != 0) {
        return 1;
    }
    return 0;
}