/*
 * test/test_layout_align.c —— 动作 80（翻译层与热缓存）批 W3 证据用例：
 *                              父日志条目同簇布局对齐（AC-80.12）
 * ============================================================================
 * 覆盖：`AC-80.12`（父日志条目中**偏移与类型标记在同一簇内**；验证方式：布局断言）。
 *
 * 组织：本文件**不带 main**（框架硬约定：全包只能有一个 main），导出具名入口
 * `stfs_run_layout_align_tests()`，由 `test/test_cache_invalidate.c` 的 main 调用。
 *
 * 本用例做三件事（沿用 §14.4"测试侧独立复算"的既有做法）：
 *   ① **独立复算**：不引用包 80 的同簇宏，只按包 50 的**常量**自己推一遍 ——
 *      对 4/16/64 KiB 三个簇档、对**每一个**槽位（内联段 + 溢出段）分别算出
 *      "偏移字段所在簇下标"与"类型标记所在簇下标"，要求**逐槽位相等**；
 *      逐槽位的结果累进 `checked` / `bad` 两个计数器，只在末尾断言一次
 *      （逐槽位各断一次会把计数刷成几万，反而看不清）；
 *   ② **互校**：包 80 的 `STFS_TL_PARENT_ENTRY_SAME_CLUSTER()` 必须与 ① 同结论
 *      （实现侧判据与测试侧复算不许各说各话）；
 *   ③ **负对照（有牙）**：把"条目跨簇"这种**真的会跨簇**的排法（把条目数组一路
 *      连续铺过去、不做"每簇向下取整"）当场算出来，同一个判据必须**报出跨簇**
 *      ⇒ 判据不是恒真。
 *
 * 为什么"跨簇"不是假想：50 的 `STFS_JOURNAL_ENTRIES_PER_CLUSTER` 向下取整正是
 * 为了让溢出簇里的条目**整条落在簇内**。若哪天有人把它改成"连续铺"，条目就会跨簇：
 * 15 B 宽度下 4 KiB 簇的第 536 槽，头落在簇内偏移 4080，`+13` 的类型标记跨进下一簇
 * ⇒ 本条用例（负对照）立刻报出跨簇。
 */

#include <stdio.h>
#include <stddef.h>
#include "stfs_translate.h"

static unsigned la_asserts = 0u;
static unsigned la_fails = 0u;

#define LA_EXPECT(cond) \
    do { la_asserts++; if (!(cond)) { la_fails++; } } while (0)

static void la_mark(const char *ac, unsigned fails_before, const char *detail)
{
    printf("%s %s (%s)\n", ac, (la_fails == fails_before) ? "PASS" : "FAIL", detail);
}

/* ================================================================== */
/* 测试侧独立复算（只用包 50 的常量，不引用包 80 的宏）                 */
/* ================================================================== */

#define LA_STRIDE       ((uint32_t)STFS_JOURNAL_PARENT_ENTRY_BYTES)
#define LA_AREA_OFF     ((uint32_t)STFS_JOURNAL_ENTRY_AREA_OFFSET)
#define LA_CRC_TRAILER  ((uint32_t)STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES)
#define LA_OFF_FIELD    0u   /* child_cluster 在条目内的偏移 */
#define LA_TYPE_FIELD   13u  /* type 在条目内的偏移（包 50 的布局；B9 宽化后 +11 → +13） */

/** 头簇内联容量：按 50 的口径**自己算一遍**（含扣掉 CRC 尾）。 */
static uint32_t la_inline_cap(uint32_t head_bytes)
{
    if (head_bytes <= (LA_AREA_OFF + LA_CRC_TRAILER)) {
        return 0u;
    }
    return (head_bytes - LA_AREA_OFF - LA_CRC_TRAILER) / LA_STRIDE;
}

/** 溢出簇每簇条数：50 的口径是**向下取整**（零头字节不参与条目数组）。 */
static uint32_t la_per_cluster(uint32_t head_bytes)
{
    return head_bytes / LA_STRIDE;
}

/**
 * 把槽位落到"（簇下标, 簇内字节偏移）"。返回 0 = 该槽位在该档下不存在。
 * `naive != 0` 时改用**连续铺**的错排法（跨簇的负对照用）。
 */
static int la_place(uint32_t head_bytes, uint32_t slot, int naive,
                    uint32_t *out_cluster, uint32_t *out_off)
{
    uint32_t cap = la_inline_cap(head_bytes);
    uint32_t per = la_per_cluster(head_bytes);

    if (slot < cap) {
        *out_cluster = 0u;
        *out_off = LA_AREA_OFF + slot * LA_STRIDE;
        return 1;
    }
    if (per == 0u) {
        return 0;
    }
    if (naive) {
        /* 错排法：从头簇内联段之后**连续**铺，不管簇边界（这就是"跨簇"的来源）。 */
        uint64_t abs_off = (uint64_t)LA_AREA_OFF + (uint64_t)slot * (uint64_t)LA_STRIDE;
        *out_cluster = (uint32_t)(abs_off / head_bytes);
        *out_off = (uint32_t)(abs_off % head_bytes);
        return 1;
    }
    {
        uint32_t k = slot - cap;
        *out_cluster = 1u + (k / per);
        *out_off = (k % per) * LA_STRIDE;
    }
    return 1;
}

/** 某字段所在的**簇下标**（加上字段偏移后再除一次簇宽，不假设"一定没跨"）。 */
static int la_field_cluster(uint32_t head_bytes, uint32_t slot, int naive,
                            uint32_t field_off, uint64_t *out_cluster)
{
    uint32_t cl = 0u;
    uint32_t off = 0u;

    if (!la_place(head_bytes, slot, naive, &cl, &off)) {
        return 0;
    }
    *out_cluster = ((uint64_t)cl * (uint64_t)head_bytes + (uint64_t)off +
                    (uint64_t)field_off) /
                   (uint64_t)head_bytes;
    return 1;
}

/** 判据本体（测试侧）：该槽位的偏移字段与类型标记**同簇**。 */
static int la_slot_same_cluster(uint32_t head_bytes, uint32_t slot, int naive)
{
    uint64_t c_off = 0u;
    uint64_t c_type = 0u;

    if (!la_field_cluster(head_bytes, slot, naive, LA_OFF_FIELD, &c_off)) {
        return -1;
    }
    if (!la_field_cluster(head_bytes, slot, naive, LA_TYPE_FIELD, &c_type)) {
        return -1;
    }
    return (c_off == c_type) ? 1 : 0;
}

/* ================================================================== */
/* AC-80.12  父日志条目中偏移与类型标记在同一簇内                      */
/* ================================================================== */

static void test_ac80_12_same_cluster(void)
{
    unsigned before = la_fails;
    uint32_t sizes[3];
    uint32_t i;
    uint32_t checked = 0u;
    uint32_t bad = 0u;
    uint32_t naive_straddles = 0u;

    printf("-- AC-80.12 父日志条目「偏移与类型标记同簇」--\n");

    /* 字段偏移先锚一次（漂移即红） */
    LA_EXPECT(LA_OFF_FIELD == 0u);
    LA_EXPECT(LA_TYPE_FIELD == 13u);
    LA_EXPECT(LA_STRIDE == (uint32_t)sizeof(stfs_journal_parent_entry_t));
    LA_EXPECT(offsetof(stfs_journal_parent_entry_t, child_cluster) == LA_OFF_FIELD);
    LA_EXPECT(offsetof(stfs_journal_parent_entry_t, type) == LA_TYPE_FIELD);
    LA_EXPECT(LA_TYPE_FIELD + 1u <= LA_STRIDE);

    /* 三个默认簇档：4 KiB / 16 KiB / 64 KiB（与包 50 的断言同一批档位） */
    sizes[0] = (uint32_t)STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(4096u);
    sizes[1] = (uint32_t)STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(16384u);
    sizes[2] = (uint32_t)STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(65536u);

    for (i = 0u; i < 3u; i++) {
        uint32_t cap = la_inline_cap(sizes[i]);
        uint32_t per = la_per_cluster(sizes[i]);
        uint32_t slots = cap + per; /* 头簇内联 + 一个溢出簇（覆盖两种落位） */
        uint32_t slot;

        printf("   簇载荷 %u B：内联容量 %u，每簇条数 %u，逐槽位复算 %u 槽\n", sizes[i],
               cap, per, slots);

        /* ① 测试侧独立复算：逐槽位同簇（结果进计数器） */
        for (slot = 0u; slot < slots; slot++) {
            checked++;
            if (la_slot_same_cluster(sizes[i], slot, 0) != 1) {
                bad++;
            }
        }
        /* ② 与实现侧判据互校：实现侧说"整体同簇"，测试侧逐槽位也必须是同簇 */
        if (STFS_TL_PARENT_ENTRY_SAME_CLUSTER(sizes[i]) == 0) {
            bad++;
        }
        /* 溢出段首条确实落在**簇 1**（证明真走到了溢出分支，不是只查内联段） */
        {
            uint32_t cl = 0u;
            uint32_t off = 0u;

            if (la_place(sizes[i], cap, 0, &cl, &off) != 1 || cl != 1u || off != 0u) {
                bad++;
            }
        }
        /* ③ 负对照：换成"连续铺"的错排法，必须**真的出现跨簇**。
         *
         * 扫描范围取 4 个溢出簇：15 B 宽度下连续铺的首次跨簇落得比一个溢出簇远
         * （4 KiB 档在第 536 槽，而一个溢出簇只有 272 槽）——范围放宽是让负对照
         * **真的跑到跨簇**，判据本身（必须跨簇）不变。
         */
        for (slot = cap; slot < cap + per * 4u; slot++) {
            if (la_slot_same_cluster(sizes[i], slot, 1) == 0) {
                naive_straddles++;
                if (naive_straddles == 1u) {
                    printf("   负对照：簇载荷 %u B 的第 %u 槽在连续铺下跨簇\n", sizes[i],
                           slot);
                }
                break;
            }
        }
    }

    LA_EXPECT(checked > 1000u);      /* 三个档加起来真的覆盖了大量槽位 */
    LA_EXPECT(bad == 0u);            /* ← AC-80.12 的核心：逐槽位同簇、零例外 */
    LA_EXPECT(naive_straddles == 3u); /* ← 判据有牙：三个档在错排法下都跨簇 */

    /* 负对照之二：簇宽小到装不下头前缀 + CRC 尾时，实现侧判据必须为假 */
    LA_EXPECT(STFS_TL_PARENT_ENTRY_SAME_CLUSTER(20u) == 0);
    LA_EXPECT(STFS_TL_ENTRY_INLINE_INSIDE_ONE_CLUSTER(20u) == 0);

    /* 负对照之三：父日志条目与通用索引条目**不是**同一结构（"挤一挤也一样"是错的） */
    LA_EXPECT(LA_STRIDE != 1u);
    LA_EXPECT(STFS_JOURNAL_PARENT_ENTRY_BYTES != STFS_JOURNAL_INDEX_ENTRY_BYTES);

    la_mark("AC-80.12", before,
            "父日志条目偏移(+0)与类型标记(+13)逐槽位同簇（4/16/64 KiB，"
            "零例外）；负对照：连续铺三档都跨簇、簇宽过小判据为假");
}

int stfs_run_layout_align_tests(void)
{
    printf("==== 包 80 批 W3：父日志条目同簇布局对齐（AC-80.12） ====\n");

    test_ac80_12_same_cluster();

    printf("== 包 80 批 W3 汇总：断言 %u 项，通过 %u，失败 %u ==\n", la_asserts,
           la_asserts - la_fails, la_fails);

    return (la_fails == 0u) ? 0 : 1;
}
