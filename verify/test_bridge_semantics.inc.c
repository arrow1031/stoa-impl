/* verify/test_bridge_semantics.inc.c
 * ----------------------------------------------------------------------------
 * 桥语义纯函数回归（由 verify/bridge_semantics_selftest.py 生成 TU 后 include）。
 *
 * 被测代码**不是抄本**：产品 windows-driver/stfs_win.c 里 `BRIDGE-SEM-BEGIN/END` 之间那一块
 * 被机械抽取进 TU（带 #line 指回原文件），函数名/签名一改这边就编译不过 ——
 * 判据跟着产品走，不会因为「产品重构了、测试还测着老抄本」而变成假绿。
 *
 * 判据分三组：
 *   ① 单值：一个事实一个码（未知类 / 无缓冲 / 两种缓冲口径互不混用）
 *   ② 真值表：MDL 跨度闸门（4 种输入组合，含边界 mdl_bytes == want）
 *   ③ 等价性：卷名来源 16 种开关组合，收敛后的判定必须与**改前两段 if 的抄本**逐个相同
 *      —— 这一组是「默认行为逐字不变」的机器证据，不是人情判断。
 */

static int g_cases = 0;
static int g_fails = 0;

static void chk(int cond, const char *what, unsigned long got, unsigned long want)
{
    g_cases++;
    if (!cond) {
        g_fails++;
        printf("  FAIL %-46s got=0x%08lX want=0x%08lX\n", what, got, want);
    }
}

/* **改前实现的抄本**（dd78be0:14340-14358 两段 if 的最终效果）：只用来做等价性对照，
 * 不参与产品判定。抄本写在这里而不是顺手写进产品，是因为它的价值只是「对照物」。 */
static unsigned long old_name_pick(unsigned long is_child, unsigned long have_arrive,
                                  unsigned long mgrprobe, unsigned long have_vol)
{
    unsigned long src = 0ul;   /* 0 = FSD 名 */

    if (is_child == 0ul && have_arrive != 0ul && mgrprobe != 0ul) { src = 1ul; }
    if (is_child == 0ul && have_vol != 0ul) { src = 2ul; }   /* 卷名覆盖到达名 */
    return src;
}

int main(void)
{
    /* ---------- ① 一个事实一个码 ---------- */
    chk((unsigned long)StfsWinUnknownInfoClass() == 0xC0000003ul,
        "未知信息类 ⇒ STATUS_INVALID_INFO_CLASS",
        (unsigned long)StfsWinUnknownInfoClass(), 0xC0000003ul);
    chk((unsigned long)StfsWinUnknownInfoClass() != 0xC000000Dul,
        "未知信息类 != INVALID_PARAMETER（不许回退成参数错误）",
        (unsigned long)StfsWinUnknownInfoClass(), 0xC000000Dul);
    chk((unsigned long)StfsWinNoBufferStatus() == 0xC00000E8ul,
        "无缓冲 ⇒ STATUS_INVALID_USER_BUFFER",
        (unsigned long)StfsWinNoBufferStatus(), 0xC00000E8ul);
    chk((unsigned long)StfsWinNoBufferStatus() != 0xC000000Dul,
        "无缓冲 ≠ INVALID_PARAMETER（与三处查询面同码）",
        (unsigned long)StfsWinNoBufferStatus(), 0xC000000Dul);
    chk((unsigned long)StfsWinOverflowInfo(4096ul) == 4096ul,
        "OVERFLOW 口径 = 已写字节数（原样交出）",
        (unsigned long)StfsWinOverflowInfo(4096ul), 4096ul);
    chk((unsigned long)StfsWinTooSmallInfo(4096ul) == 4096ul,
        "TOO_SMALL 口径 = 需要多少字节（原样交出）",
        (unsigned long)StfsWinTooSmallInfo(4096ul), 4096ul);
    chk((unsigned long)StfsWinOverflowInfo(2ul) != (unsigned long)StfsWinTooSmallInfo(0ul),
        "两族口径不混用（2 字节已写 ≠ 0 需要）",
        (unsigned long)StfsWinOverflowInfo(2ul), (unsigned long)StfsWinTooSmallInfo(0ul));

    /* ---------- ② MDL 跨度闸门真值表 ---------- */
    chk((unsigned long)StfsWinBufSpanCheck(4096ul, 0ul, 0ul) == 0x00000000ul,
        "无 MDL（buffered）⇒ 不看跨度",
        (unsigned long)StfsWinBufSpanCheck(4096ul, 0ul, 0ul), 0ul);
    chk((unsigned long)StfsWinBufSpanCheck(4096ul, 4096ul, 1ul) == 0x00000000ul,
        "MDL 跨度 == 请求长度（边界）⇒ 放行",
        (unsigned long)StfsWinBufSpanCheck(4096ul, 4096ul, 1ul), 0ul);
    chk((unsigned long)StfsWinBufSpanCheck(4096ul, 8192ul, 1ul) == 0x00000000ul,
        "MDL 跨度 > 请求长度 ⇒ 放行",
        (unsigned long)StfsWinBufSpanCheck(4096ul, 8192ul, 1ul), 0ul);
    chk((unsigned long)StfsWinBufSpanCheck(4096ul, 4095ul, 1ul) == 0xC0000206ul,
        "MDL 跨度 < 请求长度 ⇒ INVALID_BUFFER_SIZE（一个字节都不碰）",
        (unsigned long)StfsWinBufSpanCheck(4096ul, 4095ul, 1ul), 0xC0000206ul);

    /* ---------- ③ 卷名来源：16 组真值表 × 与改前抄本逐个相同 ---------- */
    {
        unsigned long ic, ha, mp, hv;

        for (ic = 0ul; ic < 2ul; ic++) {
            for (ha = 0ul; ha < 2ul; ha++) {
                for (mp = 0ul; mp < 2ul; mp++) {
                    for (hv = 0ul; hv < 2ul; hv++) {
                        unsigned long now = StfsWinProvNamePick(ic, ha, mp, hv);
                        unsigned long old = old_name_pick(ic, ha, mp, hv);
                        char label[96];

                        snprintf(label, sizeof(label),
                                 "卷名来源等价 is_child=%lu arrive=%lu mgrprobe=%lu vol=%lu",
                                 ic, ha, mp, hv);
                        chk(now == old, label, now, old);
                    }
                }
            }
        }
    }
    /* 优先级单点：卷名可用时压过 MgrProbe 的到达名（改前是第二段 if 覆盖第一段）。 */
    chk(StfsWinProvNamePick(0ul, 1ul, 1ul, 1ul) == 2ul,
        "卷名可用 ⇒ 压过到达名（MgrProbe=1 也一样）",
        StfsWinProvNamePick(0ul, 1ul, 1ul, 1ul), 2ul);
    /* 子设备永远回自己的名字：即使卷名可用。 */
    chk(StfsWinProvNamePick(1ul, 1ul, 1ul, 1ul) == 0ul,
        "子设备 FDO ⇒ 恒 FSD 名（不被卷名抢）",
        StfsWinProvNamePick(1ul, 1ul, 1ul, 1ul), 0ul);

    /* ---------- ⑥ 三形态矩阵：buffered / direct / neither / 空 ----------
     * 这一组就是「三种缓冲形态对照用例」的**可执行**那一半：形态判定（谁给的缓冲）与
     * 可用性判定（本层接不接受这种形态）分开测。改前这两件事被塞在同一句
     * `if (va == NULL) return INVALID_USER_BUFFER` 里，只有"能/不能"两态；
     * 现在 neither 与空缓冲仍然是同码，但**形态本身**可读、可测、可回归。
     * 端到端那一半（真让 I/O 管理器按三种形态各发一次 IRP）要 VM，登记为跨层需求。 */
    {
        struct {
            unsigned long has_mdl;
            unsigned long has_system;
            unsigned long has_user;
            unsigned long form;
            unsigned long st;
            const char *why;
        } mx[] = {
            { 1ul, 0ul, 0ul, 1ul, 0x00000000ul, "direct：只有 MDL ⇒ MDL 形态、放行" },
            { 0ul, 1ul, 0ul, 2ul, 0x00000000ul, "buffered：只有 SystemBuffer ⇒ 放行" },
            { 0ul, 0ul, 1ul, 3ul, 0xC00000E8ul, "neither：只有 UserBuffer ⇒ 读/写不支持" },
            { 0ul, 0ul, 0ul, 0ul, 0xC00000E8ul, "三种全空 ⇒ 无缓冲" },
            { 1ul, 1ul, 0ul, 1ul, 0x00000000ul, "MDL + SystemBuffer ⇒ MDL 优先（与改前取缓冲顺序一致）" },
            { 1ul, 0ul, 1ul, 1ul, 0x00000000ul, "MDL + UserBuffer ⇒ MDL" },
            { 0ul, 1ul, 1ul, 2ul, 0x00000000ul, "SystemBuffer + UserBuffer ⇒ SYSTEM" },
            { 1ul, 1ul, 1ul, 1ul, 0x00000000ul, "三者都在 ⇒ MDL（direct 优先）" },
        };
        unsigned long k;

        for (k = 0ul; k < (unsigned long)(sizeof(mx) / sizeof(mx[0])); k++) {
            unsigned long form = StfsWinBufForm(mx[k].has_mdl, mx[k].has_system, mx[k].has_user);

            chk(form == mx[k].form, mx[k].why, form, mx[k].form);
            chk((unsigned long)StfsWinBufFormStatus(form) == mx[k].st,
                "  ↳ 形态 ⇒ 状态码", (unsigned long)StfsWinBufFormStatus(form), mx[k].st);
        }
    }

    printf("cases=%d fails=%d\n", g_cases, g_fails);
    if (g_fails != 0) { printf("BRIDGE-SEM: RED\n"); return 1; }
    printf("BRIDGE-SEM: GREEN\n");
    return 0;
}
