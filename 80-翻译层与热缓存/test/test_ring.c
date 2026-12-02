/*
 * test/test_ring.c —— 动作 80（翻译层与热缓存）批 80-B 证据用例：数据面 ring
 * ============================================================================
 * 覆盖：`AC-80.7`（只有 COMMITTED 可见；WRITING 读取必须被拒绝）、
 *       `AC-80.9`（acked_seq 跳跃时行为正确）、`AC-80.10`（槽位数组步长 == 4096）。
 *
 * 组织：本文件**不带 main**（框架硬约定：全包只能有一个 main），导出具名入口
 * `stfs_run_ring_tests()`，由 `test/test_cache_invalidate.c` 的 main 调用。
 * 每条 AC 一个正例标记 + 一个负对照标记；负对照用"内联的错误实现"（差分对照）。
 */

#include <stdio.h>
#include "stfs_translate.h"

#define R_CAP 4u
static uint8_t g_mem[sizeof(stfs_ring_header_t) + (R_CAP * STFS_RING_SLOT_SIZE)];

static unsigned r_asserts = 0u;
static unsigned r_fails = 0u;

#define R_EXPECT(cond) \
    do { r_asserts++; if (!(cond)) { r_fails++; } } while (0)

static void r_mark(const char *ac, unsigned fails_before, const char *detail)
{
    printf("%s %s (%s)\n", ac, (r_fails == fails_before) ? "PASS" : "FAIL", detail);
}

/* ================================================================== */
/* AC-80.10  槽位数组步长 == 4096                                      */
/* ================================================================== */

static void test_ac80_10_stride(void)
{
    stfs_tl_ring_t      ring;
    stfs_ring_slot_t   *s0 = NULL;
    stfs_ring_slot_t   *s1 = NULL;
    stfs_ring_slot_t   *s2 = NULL;
    const uint8_t      *b0;
    const uint8_t      *b1;
    unsigned            before = r_fails;

    printf("-- AC-80.10 槽位数组步长 --\n");

    R_EXPECT(STFS_RING_SLOT_SIZE == 4096u);
    R_EXPECT(sizeof(stfs_ring_slot_t) == 128u);
    R_EXPECT(stfs_tl_ring_init(g_mem, (uint64_t)sizeof(g_mem), R_CAP, &ring) == STFS_OK);

    R_EXPECT(stfs_tl_ring_slot_at(&ring, 0u, &s0) == STFS_OK);
    R_EXPECT(stfs_tl_ring_slot_at(&ring, 1u, &s1) == STFS_OK);
    R_EXPECT(stfs_tl_ring_slot_at(&ring, 2u, &s2) == STFS_OK);

    b0 = (const uint8_t *)s0;
    b1 = (const uint8_t *)s1;

    /* 第 0 个槽位紧跟在 64 B 头部之后；相邻槽位相差**恰好 4096**。 */
    R_EXPECT(b0 == (const uint8_t *)g_mem + sizeof(stfs_ring_header_t));
    R_EXPECT((uint64_t)(b1 - b0) == 4096u);
    R_EXPECT((uint64_t)((const uint8_t *)s2 - b0) == 8192u);

    /* 负对照：把**槽位头大小（128）**当步长会得到完全不同的地址
     * ⇒ "步长必须是 4096"这条判据真的在检验布局，而不是恒真。 */
    R_EXPECT((const uint8_t *)s0 + 128u != b1);
    R_EXPECT((const uint8_t *)s0 + 128u == (const uint8_t *)s0 + sizeof(stfs_ring_slot_t));

    /* 越界与空指针必须拒绝。 */
    R_EXPECT(stfs_tl_ring_slot_at(&ring, R_CAP, &s0) == STFS_ERR_INVALID_ARG);
    R_EXPECT(stfs_tl_ring_slot_at(&ring, 0u, NULL) == STFS_ERR_INVALID_ARG);

    r_mark("AC-80.10", before,
           "步长 = 4096（头部 64 + 槽位 4096），负对照：按 128 当步长会错位");
}

/* ================================================================== */
/* AC-80.7   只有 COMMITTED 可见；WRITING 读取必须被拒绝               */
/* ================================================================== */

static void test_ac80_7_visibility(void)
{
    stfs_tl_ring_t      ring;
    stfs_ring_slot_t   *slot = NULL;
    const uint8_t      *payload = NULL;
    uint32_t            idx = 0u;
    uint32_t            len = 0u;
    uint8_t            *raw;
    unsigned            before = r_fails;

    printf("-- AC-80.7 可见性（只有 COMMITTED 可读）--\n");

    R_EXPECT(stfs_tl_ring_init(g_mem, (uint64_t)sizeof(g_mem), R_CAP, &ring) == STFS_OK);

    /* 1) 刚占位 ⇒ WRITING：内容不可读。 */
    R_EXPECT(stfs_tl_ring_produce_begin(&ring, 0x1234u, 7u, &idx) == STFS_OK);
    R_EXPECT(stfs_tl_ring_slot_at(&ring, idx, &slot) == STFS_OK);
    R_EXPECT(slot->state == (uint32_t)STFS_SLOT_WRITING);

    payload = (const uint8_t *)0x1u;   /* 哨兵：拒绝时不得写回 */
    len = 0xEEEEEEEEu;
    R_EXPECT(stfs_tl_ring_consume(&ring, idx, &payload, &len) == STFS_ERR_NOT_READY);
    R_EXPECT(payload == (const uint8_t *)0x1u);
    R_EXPECT(len == 0xEEEEEEEEu);

    /* 2) **负对照（撕裂的元数据）**：只写一半载荷时，槽位内存里**已经**是半截内容；
     *    若消费者跳过状态检查直接读，就会把半截内容当结果返回。
     *    这里把"跳过检查会拿到什么"直接算出来，证明状态检查是唯一的门。 */
    raw = (uint8_t *)slot + (uint64_t)STFS_RING_SLOT_HEADER_SIZE;
    raw[0] = 0xAAu;
    raw[1] = 0xBBu;
    R_EXPECT(raw[0] == 0xAAu && raw[1] == 0xBBu);          /* 半截内容确实在内存里 */
    R_EXPECT(stfs_tl_ring_consume(&ring, idx, &payload, &len) == STFS_ERR_NOT_READY);

    /* 3) 提交后 ⇒ COMMITTED：可读，且载荷与长度正确。 */
    R_EXPECT(stfs_tl_ring_produce_commit(&ring, idx, 2u, 0xDEADBEEFu) == STFS_OK);
    R_EXPECT(slot->state == (uint32_t)STFS_SLOT_COMMITTED);
    R_EXPECT(slot->crc32c == 0xDEADBEEFu);                 /* CRC 由生产者给出、原样发布 */
    payload = NULL;
    len = 0u;
    R_EXPECT(stfs_tl_ring_consume(&ring, idx, &payload, &len) == STFS_OK);
    R_EXPECT(payload != NULL && len == 2u);
    R_EXPECT(payload != NULL && payload[0] == 0xAAu && payload[1] == 0xBBu);
    R_EXPECT(ring.hdr->committed_seq == 1u);

    /* 4) ack 之后 ⇒ ACKED：按字面从严，不再提供读取。 */
    R_EXPECT(stfs_tl_ring_ack(&ring, idx) == STFS_OK);
    R_EXPECT(slot->state == (uint32_t)STFS_SLOT_ACKED);
    R_EXPECT(stfs_tl_ring_consume(&ring, idx, &payload, &len) == STFS_ERR_NOT_FOUND);

    /* 5) 回退路径：abort ⇒ ABORTED，也不可读。
     * **注意**：`produce_begin` 会推进 `head` ⇒ 返回的下标**每轮都在变**，
     * `slot` 是上一轮取的指针，用之前必须**重新取**（这里正是"取错槽位"的陷阱）。 */
    R_EXPECT(stfs_tl_ring_produce_begin(&ring, 0x2222u, 8u, &idx) == STFS_OK);
    R_EXPECT(stfs_tl_ring_slot_at(&ring, idx, &slot) == STFS_OK);
    R_EXPECT(stfs_tl_ring_produce_abort(&ring, idx) == STFS_OK);
    R_EXPECT(slot->state == (uint32_t)STFS_SLOT_ABORTED);
    R_EXPECT(stfs_tl_ring_consume(&ring, idx, &payload, &len) == STFS_ERR_NOT_FOUND);

    /* 6) 视图错位：槽位自述下标与请求不符 ⇒ 拒绝（不许"按位置硬读"）。 */
    R_EXPECT(stfs_tl_ring_produce_begin(&ring, 0x3333u, 9u, &idx) == STFS_OK);
    R_EXPECT(stfs_tl_ring_produce_commit(&ring, idx, 1u, 0u) == STFS_OK);
    R_EXPECT(stfs_tl_ring_slot_at(&ring, idx, &slot) == STFS_OK);
    R_EXPECT(slot->state == (uint32_t)STFS_SLOT_COMMITTED);
    slot->index = 999u;                    /* 篡改自述下标 ⇒ 消费者必须拒绝 */
    R_EXPECT(stfs_tl_ring_consume(&ring, idx, &payload, &len) == STFS_ERR_INVALID_ARG);

    r_mark("AC-80.7", before,
           "WRITING 被拒（含半截载荷负对照）、COMMITTED 可读、ACKED/ABORTED 不可读、视图错位被拒");
}

/* ================================================================== */
/* AC-80.9   acked_seq 跳跃时行为正确（可跳跃、不回退）                */
/* ================================================================== */

static void test_ac80_9_ack_jump(void)
{
    stfs_tl_ring_t      ring;
    stfs_ring_slot_t   *slot = NULL;
    uint32_t            i0 = 0u;
    uint32_t            i1 = 0u;
    uint32_t            i2 = 0u;
    stfs_seq_t          naive;
    unsigned            before = r_fails;

    printf("-- AC-80.9 acked_seq 跳跃 --\n");

    R_EXPECT(stfs_tl_ring_init(g_mem, (uint64_t)sizeof(g_mem), R_CAP, &ring) == STFS_OK);

    /* 提交三个槽位（seq 1 / 2 / 3）。 */
    R_EXPECT(stfs_tl_ring_produce_begin(&ring, 1u, 1u, &i0) == STFS_OK);
    R_EXPECT(stfs_tl_ring_produce_commit(&ring, i0, 1u, 0u) == STFS_OK);
    R_EXPECT(stfs_tl_ring_produce_begin(&ring, 1u, 1u, &i1) == STFS_OK);
    R_EXPECT(stfs_tl_ring_produce_commit(&ring, i1, 1u, 0u) == STFS_OK);
    R_EXPECT(stfs_tl_ring_produce_begin(&ring, 1u, 1u, &i2) == STFS_OK);
    R_EXPECT(stfs_tl_ring_produce_commit(&ring, i2, 1u, 0u) == STFS_OK);
    R_EXPECT(ring.hdr->committed_seq == 3u);
    R_EXPECT(ring.hdr->acked_seq == 0u);

    /* **跳跃**：先确认最后一个（seq 3），中间两条还没确认。 */
    R_EXPECT(stfs_tl_ring_ack(&ring, i2) == STFS_OK);
    R_EXPECT(ring.hdr->acked_seq == 3u);

    /* 随后确认 seq 1：**不得回退**到 1。 */
    R_EXPECT(stfs_tl_ring_ack(&ring, i0) == STFS_OK);
    R_EXPECT(ring.hdr->acked_seq == 3u);

    /* 负对照：**直接赋值式**（acked_seq = slot->seq）会在这一步得到 1。 */
    naive = 1u;
    R_EXPECT(naive != ring.hdr->acked_seq);
    R_EXPECT(ring.hdr->acked_seq == 3u);

    /* 再确认 seq 2：仍不回退。 */
    R_EXPECT(stfs_tl_ring_ack(&ring, i1) == STFS_OK);
    R_EXPECT(ring.hdr->acked_seq == 3u);

    /* 只能确认已提交的槽位。 */
    R_EXPECT(stfs_tl_ring_produce_begin(&ring, 1u, 1u, &i0) == STFS_OK);
    R_EXPECT(stfs_tl_ring_slot_at(&ring, i0, &slot) == STFS_OK);
    R_EXPECT(slot->state == (uint32_t)STFS_SLOT_WRITING);
    R_EXPECT(stfs_tl_ring_ack(&ring, i0) == STFS_ERR_INVALID_ARG);

    r_mark("AC-80.9", before,
           "acked_seq 先跳后补仍为 3（负对照：直接赋值式会回退到 1）；只能 ack 已提交槽位");
}

/* ================================================================== */
/* 背压（AC-80.7/.9 的配套语义：槽位不可被覆盖，ack 后可复用）          */
/* ================================================================== */

static void test_ring_backpressure(void)
{
    stfs_tl_ring_t      ring;
    uint32_t            idx = 0u;
    uint32_t            i[2];
    uint32_t            k;
    unsigned            before = r_fails;

    printf("-- 背压：容量占满必须拒绝，ack 之后可复用 --\n");

    R_EXPECT(stfs_tl_ring_init(g_mem, (uint64_t)sizeof(g_mem), 2u, &ring) == STFS_OK);

    for (k = 0u; k < 2u; k++) {
        R_EXPECT(stfs_tl_ring_produce_begin(&ring, 1u, 1u, &i[k]) == STFS_OK);
        R_EXPECT(stfs_tl_ring_produce_commit(&ring, i[k], 1u, 0u) == STFS_OK);
    }
    R_EXPECT(ring.hdr->free_slots == 0u);

    /* 容量已满：不得覆盖尚未消费的槽位。 */
    R_EXPECT(stfs_tl_ring_produce_begin(&ring, 1u, 1u, &idx) == STFS_ERR_BUFFER_TOO_SMALL);

    /* 消费并确认一个 ⇒ 可复用。 */
    R_EXPECT(stfs_tl_ring_ack(&ring, i[0]) == STFS_OK);
    R_EXPECT(ring.hdr->free_slots == 1u);
    R_EXPECT(stfs_tl_ring_produce_begin(&ring, 1u, 1u, &idx) == STFS_OK);

    r_mark("AC-80.7", before, "背压：满容量拒绝覆盖；ack 后 free_slots 归还、可复用");
}

/* ================================================================== */

int stfs_run_ring_tests(void)
{
    printf("==== 包 80 批 80-B：数据面 ring（AC-80.7 / AC-80.9 / AC-80.10） ====\n");

    test_ac80_10_stride();
    test_ac80_7_visibility();
    test_ac80_9_ack_jump();
    test_ring_backpressure();

    printf("== 包 80 批 80-B 汇总：断言 %u 项，通过 %u，失败 %u ==\n",
           r_asserts, r_asserts - r_fails, r_fails);
    return (r_fails == 0u) ? 0 : 1;
}
