/* test_ktbl_handshake.c — 内核子表尺寸握手的**宿主判据**（不引 NT 头、不连库）
 * ============================================================================
 * 为什么要这个文件：task-188 的验收标准是「造三个表 ⇒ 分别全功能 / 降级+记账 /
 *   fail-closed」。这三格以前只能靠真机挂载去碰（一次冷启动几分钟，还得有 VM），
 *   结果就是没人碰。判定逻辑已经在 `windows-driver/ktbl_handshake.h` 里做成纯函数，
 *   驱动和本文件 include 的是**同一份** —— 不存在"测的是另一份实现"。
 *
 * 跑法：`python windows-driver/test/run_ktbl_handshake.py`
 */
#include "ktbl_handshake.h"
#include <stdio.h>
#include <string.h>

static int g_fails = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);        \
            g_fails++;                                                    \
        }                                                                 \
    } while (0)

/* 造一张"成员已知够"的表：整块填 0xAA ⇒ 所有函数指针都非 NULL（判定只看 NULL/偏移，
 * 不调用它们）。`struct_size` 由每个用例自己设 —— 它就是被握手的那一格。 */
static void mk_table(stfs_kernel_v1_t *k, uint32_t struct_size)
{
    memset(k, 0xAA, sizeof(*k));
    k->struct_size = struct_size;
}

int main(void)
{
    stfs_win_ktbl_check_t c;
    stfs_kernel_v1_t k;
    uint32_t i;

    printf("== ktbl 尺寸握手判据（必需前缀 %u B / 必需 %u 个 / 可选 %u 个；表 %u B）==\n",
           (unsigned)STFS_WIN_KTBL_REQUIRED_BYTES,
           (unsigned)STFS_WIN_KTBL_MEMBERS_EXPECTED,
           (unsigned)STFS_WIN_KTBL_OPT_COUNT,
           (unsigned)sizeof(stfs_kernel_v1_t));

    /* ① 完整表 ⇒ 全功能（verdict=OK，两个缺失计数都是 0）。 */
    mk_table(&k, (uint32_t)sizeof(k));
    stfs_win_ktbl_judge(&k, (uint32_t)sizeof(k), &c);
    CHECK(c.verdict == STFS_WIN_KTBL_OK);
    CHECK(c.required_missing == 0u);
    CHECK(c.optional_missing == 0u);
    CHECK(c.written == (uint32_t)sizeof(k));
    CHECK(c.extra_bytes == 0u);

    /* ② 库比驱动老（只写 384 B，即 v1.30 及更早的形状）：必需齐全、可选缺 ⇒ 降级 + 记账。
     *   这一格正是 walk_diag 落地时手工绕开的那个坑：**不许 fail-closed**。 */
    mk_table(&k, STFS_WIN_KTBL_REQUIRED_BYTES);
    stfs_win_ktbl_judge(&k, (uint32_t)sizeof(k), &c);
    CHECK(c.verdict == STFS_WIN_KTBL_DEGRADED);
    CHECK(c.required_missing == 0u);
    /* 缺几个由**可选单**决定（此刻 walk_diag@392 / lock_diag@400 / vbr_class@408 ⇒ 三个全缺）。
     *   这一格问的是「缺了要**如实记账**」，不是「一共几个」⇒ 断言取 `STFS_WIN_KTBL_OPT_COUNT`：
     *   写死数字会让每次尾追加都红一次（2026-12-16 两条流同日追 vbr_class / lock_diag 时踩过）。 */
    CHECK(c.optional_missing == (uint32_t)STFS_WIN_KTBL_OPT_COUNT);
    CHECK(c.optional_first == 1u);          /* 必需单之外的第 1 个 = walk_diag */

    /* ③ 必需成员缺（库写了 NULL）：fail-closed，并报出"缺几个 / 第一个是谁"。 */
    mk_table(&k, (uint32_t)sizeof(k));
    k.consts = NULL;                        /* 必需单第 35 个（见 ktbl_handshake.h 的顺序） */
    stfs_win_ktbl_judge(&k, (uint32_t)sizeof(k), &c);
    CHECK(c.verdict == STFS_WIN_KTBL_BAD);
    CHECK(c.required_missing == 1u);
    CHECK(c.required_first == 35u);

    /* ④ 库回报的尺寸连必需前缀都不到（坏值/极老库）：fail-closed，不是"少几个成员"。 */
    mk_table(&k, 16u);
    stfs_win_ktbl_judge(&k, (uint32_t)sizeof(k), &c);
    CHECK(c.verdict == STFS_WIN_KTBL_BAD);

    /* ⑤ 库比驱动新（驱动按 384 B 编译、库报 392 B）：必需齐、可选项在驱动缓冲之外 ⇒
     *   降级，但 `extra_bytes == 16` 让现场一眼看出"库多认识 16 字节"（v1.31.1：walk_diag + lock_diag）。 */
    mk_table(&k, (uint32_t)sizeof(k));
    stfs_win_ktbl_judge(&k, STFS_WIN_KTBL_REQUIRED_BYTES, &c);
    CHECK(c.extra_bytes == (uint32_t)(sizeof(k) - STFS_WIN_KTBL_REQUIRED_BYTES));
    CHECK(c.written == STFS_WIN_KTBL_REQUIRED_BYTES);
    CHECK(c.verdict == STFS_WIN_KTBL_DEGRADED);

    /* ⑥ 尺寸对、成员全空（库写了 392 但一个成员都没接）：必需 46 个全缺 ⇒ BAD，第一个是 1。 */
    memset(&k, 0, sizeof(k));
    k.struct_size = (uint32_t)sizeof(k);
    stfs_win_ktbl_judge(&k, (uint32_t)sizeof(k), &c);
    CHECK(c.verdict == STFS_WIN_KTBL_BAD);
    CHECK(c.required_missing == STFS_WIN_KTBL_MEMBERS_EXPECTED);
    CHECK(c.required_first == 1u);

    /* ⑥b 尺寸字段本身是 0（库没填 / 表根本没写出来）：同样 BAD，但走的是「回报值不可信」
     *    这条早退分支 —— 与「成员缺」分开，现场才分得清是库坏了还是表没接。 */
    mk_table(&k, 0u);
    stfs_win_ktbl_judge(&k, (uint32_t)sizeof(k), &c);
    CHECK(c.verdict == STFS_WIN_KTBL_BAD);
    CHECK(c.required_missing == 0u);

    /* ⑦ 空指针：BAD（不是崩）。 */
    stfs_win_ktbl_judge(NULL, (uint32_t)sizeof(k), &c);
    CHECK(c.verdict == STFS_WIN_KTBL_BAD);

    /* ⑧ 逐成员边界：必需成员全部落在前缀内、可选成员全部在前缀之后（编译期已断言，
     *   这里再取一遍偏移，让"前缀"这个数字在输出里有据可查）。 */
    i = 0u;
    CHECK(offsetof(stfs_kernel_v1_t, usn_read) + sizeof(k.usn_read) <= STFS_WIN_KTBL_REQUIRED_BYTES);
    CHECK(offsetof(stfs_kernel_v1_t, walk_diag) >= STFS_WIN_KTBL_REQUIRED_BYTES);
    (void)i;

    if (g_fails == 0) { printf("PASS  ktbl 尺寸握手（8 组 / 三态齐全）\n"); return 0; }
    printf("FAIL  ktbl 尺寸握手：%d 项\n", g_fails);
    return 1;
}
