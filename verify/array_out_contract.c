/*
 * array_out_contract.c — 门禁器件：「**调用方的出参数组契约**」多档位回归（2026-11-13）
 * ============================================================================
 * 为什么必须有它（三个资深判词先后判错的那种事）：
 *   有一类接口的**出参是数组**：调用方必须按 `sizeof(element) * count` 开缓冲，
 *   只给一个元素 ⇒ 被调方回填时**写穿调用方帧**。它有三个欺骗性：
 *     ① `-O0` 经常侥幸通过（栈布局宽松）；② 从 `main` 直接调也常常侥幸通过；
 *     ③ 加/删无关的局部变量就能让它"翻面"（布局摇奖）—— 于是"不崩了"被当成修好。
 *   **静态 lint 判不了「这个指针后面到底有没有 count 个元素」**（那正是判错的地方），
 *   能抓住它的只有：**多档位 + 哨兵 + 负对照**。
 *
 * 本条判据的对象（第一个纳入者）：
 *   `stfs_journal_payload_link_append_chain(ctx, log_cluster, links, count, out_slot)`
 *   —— `out_slot` 是数组（journal.h：`out_slot[i] == out_slot[0] + i`，需 `sizeof(uint32_t)*count`）。
 *
 * 三段（都从**非 main 帧**调用 —— 少这一条，本判据会经常抓不到）：
 *   [pos] 正确用法：`slots[6]` + 后贴 4 个 u32 哨兵 ⇒ 槽位单调 +1 **且**哨兵一个都不动；
 *   [neg] 负对照：只给 1 个 u32、后面用 8 个 u32 兜住 ⇒ 兜底区**必须被打**
 *         （若这条不红，说明哨兵判据没牙：被调方根本没在这个方向写，整条回归就是假绿）；
 *   [read] 追加后回读头记录：`entry_count` 必须前进 count（写进去了才谈得上"回填越界"）。
 *
 * 判据只认 stdout 的机器行（`[result]` / `ARRAY_OUT_CONTRACT: PASS`），不认"没崩"。
 * SPDX-License-Identifier: Apache-2.0
 */
#include "journal.h"
#include "stfs_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AOC_CLUSTER   4096u
#define AOC_PAYLOAD   (AOC_CLUSTER - 8u)
#define AOC_SCRATCH   STFS_JOURNAL_SCRATCH_BYTES(AOC_PAYLOAD)
#define AOC_SLOTS     8u
#define AOC_ROOT      16u
#define AOC_COUNT     6u      /* 一条链最多 6 个槽对（与各包装层的 LINK_MAX 同量级） */
#define AOC_CANARY    0xA5A5A5A5u

static uint64_t   g_bmp[AOC_SLOTS * 1024u / 8u];
static uint8_t    g_st[AOC_CLUSTER];
static uint8_t    g_scratch[AOC_SCRATCH];
static uint8_t    g_head[AOC_PAYLOAD];
static stfs_fx_volume_t     g_fx;
static stfs_journal_context_t g_j;

static int g_fail;

static void expect(int cond, const char *what) {
    if (!cond) {
        printf("[fail] %s\n", what);
        g_fail += 1;
    }
}

static int aoc_open(void) {
    stfs_journal_open_options_t o;
    stfs_journal_head_init_options_t hi;
    uint8_t *img = (uint8_t *)calloc((size_t)STFS_FX_VOLUME_SECTORS, 512u);

    if (img == NULL) {
        return 0;
    }
    if (stfs_fx_init(&g_fx, img, (uint64_t)STFS_FX_VOLUME_SECTORS * 512u, AOC_CLUSTER) !=
        STFS_OK) {
        return 0;
    }
    if (stfs_fx_build_minimal(&g_fx) != STFS_OK) {
        return 0;
    }
    memset(&g_j, 0, sizeof(g_j));
    g_j.struct_size = (uint32_t)sizeof(g_j);
    g_j.meta = NULL;                       /* 本判据不碰总账：显式给 root */
    stfs_fx_mk_safe_ctx(&g_fx, &g_j.storage.safe);
    g_j.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    g_j.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    g_j.storage.geometry.cluster_size = AOC_CLUSTER;
    g_j.storage.geometry.segment_count = 0u;
    g_j.storage.cache_memory = (uint8_t *)g_bmp;
    g_j.storage.cache_slots = AOC_SLOTS;
    /* ★2026-11-20（库改动跟进，Lead 派单）：30 层现在**库自证** —— cache_memory != NULL 时
     *   要求 cache_bytes >= cache_slots × 分片记录；cache_bytes==0 直接拒。
     *   g_bmp 的真实大小就是 AOC_SLOTS × 1024 B（见 :40），这里按同一表达式给事实大小，
     *   不硬编码常量 —— 改 SLOTS 时缓冲与声明一起变。 */
    g_j.storage.cache_bytes = (uint32_t)(AOC_SLOTS * (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    g_j.storage.cluster_scratch = g_st;
    g_j.storage.cluster_scratch_bytes = AOC_CLUSTER;
    g_j.scratch = g_scratch;
    g_j.scratch_bytes = AOC_SCRATCH;
    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = AOC_CLUSTER;
    o.root_cluster = AOC_ROOT;
    if (stfs_journal_open(&g_j, &o) != STFS_OK) {
        return 0;
    }
    memset(&hi, 0, sizeof(hi));
    hi.struct_size = (uint32_t)sizeof(hi);
    hi.layer = STFS_JOURNAL_LAYER_TOP;
    hi.folder_id = 100u;
    hi.log_clusters = 2u;
    hi.entry_area_clusters = 1u;
    hi.data_cluster = 1u;
    hi.data_clusters = 1u;
    hi.generation = 1u;
    if (stfs_journal_head_init(g_head, AOC_PAYLOAD, &hi) != STFS_OK) {
        return 0;
    }
    return stfs_journal_head_write(&g_j, AOC_ROOT, g_head, AOC_PAYLOAD) == STFS_OK;
}

static void aoc_fill_links(stfs_journal_payload_link_t *lk, uint32_t n) {
    uint32_t i;

    for (i = 0u; i < n; ++i) {
        lk[i].value = (uint64_t)(i + 1u) * 10u;   /* 10/20/...：非零即可 */
        lk[i].tag = i + 1u;                       /* 链序严格递增（1..n） */
    }
}

/* ---- [pos]：正确用法（数组 + 尾部哨兵）——**从非 main 帧调用** ---- */
static void aoc_positive_from_nested_frame(void) {
#ifdef AOC_SELFTEST_BAD_POS
    /* 判据自检用：**故意**只给 1 个槽位 + 兜底区 ⇒ 哨兵必被打 ⇒ 本次必须判红。
     * 它证明"哨兵没动"这条断言会真的咬，而不是永远绿。 */
    struct {
        uint32_t slots[1];
        uint32_t guard[4];
    } g;
#else
    struct {
        uint32_t slots[AOC_COUNT];
        uint32_t guard[4];
    } g;
#endif
    stfs_journal_payload_link_t lk[AOC_COUNT];
    stfs_status_t rc;
    uint32_t i;

    memset(&g, 0, sizeof(g));
    for (i = 0u; i < 4u; ++i) {
        g.guard[i] = AOC_CANARY + i;
    }
    aoc_fill_links(lk, AOC_COUNT);
    rc = stfs_journal_payload_link_append_chain(&g_j, AOC_ROOT, lk, AOC_COUNT, g.slots);
    expect(rc == STFS_OK, "pos: append_chain 必须成功");
#ifndef AOC_SELFTEST_BAD_POS
    for (i = 1u; i < AOC_COUNT; ++i) {
        expect(g.slots[i] == g.slots[0] + i, "pos: 槽位必须单调 +1（out_slot[i]==out_slot[0]+i）");
    }
#endif
    for (i = 0u; i < 4u; ++i) {
        expect(g.guard[i] == AOC_CANARY + i, "pos: 数组后哨兵被打 = out_slot 开了不够长");
    }
    printf("[pos] rc=%d slot0=%u guard_intact=1\n", (int)rc, (unsigned)g.slots[0]);
}

/* ---- [neg]：负对照（只给 1 个 u32 + 兜底区）——哨兵**必须**被打 ---- */
static void aoc_negative_from_nested_frame(uint32_t expect_slot0) {
    struct {
        uint32_t one;
        uint32_t pad[8];
    } bad;
    stfs_journal_payload_link_t lk[AOC_COUNT];
    stfs_status_t rc;
    uint32_t i;
    uint32_t smashed = 0u;

    for (i = 0u; i < 8u; ++i) {
        bad.pad[i] = AOC_CANARY + 100u + i;
    }
    bad.one = 0u;
    aoc_fill_links(lk, AOC_COUNT);
    rc = stfs_journal_payload_link_append_chain(&g_j, AOC_ROOT, lk, AOC_COUNT, &bad.one);
    expect(rc == STFS_OK, "neg: 单值 out_slot 也会被接受（契约不设护栏 ⇒ 越界由调用方承担）");
    for (i = 0u; i < 8u; ++i) {
        if (bad.pad[i] != AOC_CANARY + 100u + i) {
            smashed += 1u;
        }
    }
    /* 这条是**判据有牙**的证据：如果被调方不往 out_slot 方向回填，哨兵不会被打，
     * 那 [pos] 的"哨兵没动"就毫无意义（永远是绿的）。 */
    expect(smashed != 0u, "neg: 单值 out_slot 的兜底区必须被打（否则哨兵判据没牙）");
    /* 单值 `one` 收到的是 `out_slot[0]`，其余槽位逐个落进后面的 4 字节格子
     * （pad[0] = out_slot[1]、pad[1] = out_slot[2] …）—— 这就是现场那些"连续小整数"
     * （调用方帧里出现 {1,2} / {3,4}）的来源。 */
    expect(bad.one == expect_slot0, "neg: 单值收到 out_slot[0]（= 追加前条目数）");
    expect(bad.pad[0] == expect_slot0 + 1u, "neg: 越界第一个 4 字节 = out_slot[1]");
    printf("[neg] rc=%d pad_smashed=%u\n", (int)rc, (unsigned)smashed);
}

int main(void) {
    stfs_journal_head_prefix_t head;
    uint32_t slot0;
    stfs_status_t rc;

    if (!aoc_open()) {
        printf("[fail] 夹具/日志区初始化失败\n");
        printf("ARRAY_OUT_CONTRACT: FAIL\n");
        return 1;
    }
    memset(&head, 0, sizeof(head));
    rc = stfs_journal_head_read(&g_j, AOC_ROOT, g_head, AOC_PAYLOAD, &head);
    expect(rc == STFS_OK && head.entry_count == 0u, "初始头记录：0 条");

    aoc_positive_from_nested_frame();
    slot0 = 0u;

    rc = stfs_journal_head_read(&g_j, AOC_ROOT, g_head, AOC_PAYLOAD, &head);
    expect(rc == STFS_OK, "pos 之后头记录仍可读（写穿调用方帧会在这里崩）");
    expect(head.entry_count == AOC_COUNT, "pos: entry_count 前进 count");
    slot0 = head.entry_count;             /* 负对照的首次回填 = 当前条目数 */

    aoc_negative_from_nested_frame(slot0);

    rc = stfs_journal_head_read(&g_j, AOC_ROOT, g_head, AOC_PAYLOAD, &head);
    expect(rc == STFS_OK && head.entry_count == AOC_COUNT * 2u, "neg 之后头记录仍自洽");

    stfs_journal_close(&g_j);
    if (g_fail != 0) {
        printf("ARRAY_OUT_CONTRACT: FAIL（%d 条断言红）\n", g_fail);
        return 1;
    }
    printf("ARRAY_OUT_CONTRACT: PASS\n");
    return 0;
}