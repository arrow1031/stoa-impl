/*
 * test_b7_width.c — B7 负向字节 fixture：头前缀的宽度字段错 ⇒ 腐败（不是「不认识」）
 * ============================================================================
 *
 * 裁定（维护者，2026-10-25）：「旧格式不存在」⇒ 读到旧宽度（9 B / 13 B 父条目）的
 * 字节就是读到坏数据，唯一正确结论是 `STFS_ERR_CORRUPT`，**不是**
 * `STFS_ERR_NOT_SUPPORTED`——后者等于承认「存在一个我们认识的旧格式」，会把
 * 兼容层分支引回来（与包 20「单一格式、无兼容层」同一条纪律）。
 *
 * 为什么必须用**真实字节**而不是只改判据：`stfs_journal_head_verify()` 吃的是纯字节；
 * 夹具造「CRC 有效、只有宽度字段错」的记录 ⇒ 唯一变量就是 `entry_stride`。
 *
 * 三个用例（都有牙）：
 *   ① stride=9（B7 之前的旧宽度）⇒ CORRUPT，且**不是** NOT_SUPPORTED；
 *   ② stride=13（B9 之前的宽度）⇒ 同上（同一条判据覆盖两代旧宽度）；
 *   ③ 正对照：改非宽度字段（`folder_id`）并重算 CRC ⇒ 仍然 OK
 *      （证明判据只咬宽度字段，没有把整条校验变成「任何改动都红」）。
 *
 * **无 main**：导出 `stfs_run_b7_width_tests()`，由 `test/test_main.c` 的 main 调用。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "journal.h"
#include "journal_internal.h"   /* 公开面收窄批：格式编解码 / 批量追加 / ctx_of 的实现面 */
#include "stfs_journal_layout.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int g_b7w_checks = 0;
static int g_b7w_fails = 0;

static void b7w_fail(int line, const char *msg)
{
    g_b7w_fails += 1;
    printf("  FAIL  line %d: %s\n", line, msg);
}

#define B7W_CHECK(cond, msg)                                                   \
    do {                                                                       \
        g_b7w_checks += 1;                                                     \
        if (!(cond)) {                                                         \
            b7w_fail(__LINE__, msg);                                           \
        }                                                                      \
    } while (0)

#define B7W_CHECK_EQ_I(actual, expect, msg)                                    \
    do {                                                                       \
        int _a = (int)(actual);                                                \
        int _e = (int)(expect);                                                \
        g_b7w_checks += 1;                                                     \
        if (_a != _e) {                                                        \
            printf("  FAIL  line %d: %s（实际 %d，期望 %d）\n", __LINE__,      \
                   (msg), _a, _e);                                             \
            g_b7w_fails += 1;                                                  \
        }                                                                      \
    } while (0)

#define B7W_PAYLOAD (4096u - 8u)   /* 4 KiB 簇的载荷（与真实日志区同形） */

static void b7w_put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static int b7w_make_head(uint8_t *head)
{
    stfs_journal_head_init_options_t init;

    memset(&init, 0, sizeof(init));
    init.struct_size = (uint32_t)sizeof(init);
    init.layer = STFS_JOURNAL_LAYER_TOP;
    init.folder_id = 1u;
    init.parent_folder_id = 0u;
    init.parent_slot = 0u;
    init.log_clusters = 8u;
    init.entry_area_clusters = 1u;
    init.data_cluster = 0u;
    init.data_clusters = 7u;
    init.generation = 1u;
    return stfs_journal_head_init(head, B7W_PAYLOAD, &init) == STFS_OK;
}

static void b7w_rewrite_with(uint8_t *head, uint32_t off, uint32_t value)
{
    b7w_put_u32le(head + off, value);
    b7w_put_u32le(head + stfs_journal_head_crc_bytes(B7W_PAYLOAD),
                  stfs_journal_head_crc(head, B7W_PAYLOAD));
}

static void b7w_case_stride_is_corrupt(uint32_t stride)
{
    uint8_t head[B7W_PAYLOAD];
    stfs_journal_head_prefix_t pre;
    stfs_status_t rc;

    B7W_CHECK(b7w_make_head(head), "构造 CRC 有效的头记录");
    B7W_CHECK_EQ_I(stfs_journal_head_verify(head, B7W_PAYLOAD), STFS_OK, "基线自验证通过");

    /* 只改宽度字段 + 重算 CRC ⇒ 唯一变量是 stride */
    b7w_rewrite_with(head, (uint32_t)offsetof(stfs_journal_head_prefix_t, entry_stride),
                     stride);
    rc = stfs_journal_head_verify(head, B7W_PAYLOAD);
    printf("  （stride=%u ⇒ rc=%d）\n", (unsigned)stride, (int)rc);
    B7W_CHECK_EQ_I(rc, STFS_ERR_CORRUPT, "宽度字段错 ⇒ CORRUPT");
    B7W_CHECK(rc != STFS_ERR_NOT_SUPPORTED, "**不是** NOT_SUPPORTED（不承认旧格式）");
    rc = stfs_journal_head_parse(head, B7W_PAYLOAD, &pre);
    B7W_CHECK_EQ_I(rc, STFS_ERR_CORRUPT, "parse 同口径（CORRUPT）");
}

static void b7w_case_non_width_field_ok(void)
{
    uint8_t head[B7W_PAYLOAD];
    stfs_journal_head_prefix_t pre;

    B7W_CHECK(b7w_make_head(head), "构造 CRC 有效的头记录");
    /* folder_id 不是宽度字段：改了并重算 CRC ⇒ 仍可解析（判据只咬宽度） */
    b7w_rewrite_with(head, (uint32_t)offsetof(stfs_journal_head_prefix_t, folder_id), 0x55u);
    B7W_CHECK_EQ_I(stfs_journal_head_verify(head, B7W_PAYLOAD), STFS_OK,
                   "非宽度字段改动 ⇒ 仍 OK");
    B7W_CHECK_EQ_I(stfs_journal_head_parse(head, B7W_PAYLOAD, &pre), STFS_OK, "可解析");
    B7W_CHECK_EQ_I(pre.folder_id, 0x55u, "改动可见");
}

int stfs_run_b7_width_tests(void)
{
    g_b7w_checks = 0;
    g_b7w_fails = 0;
    printf("--- B7：头前缀宽度字段错 ⇒ CORRUPT（含旧 9 B / 13 B 两代）---\n");
    B7W_CHECK_EQ_I((int)offsetof(stfs_journal_head_prefix_t, entry_stride), 28,
                   "wire 偏移 = 28（stfs_journal_layout.h 声明）");
    b7w_case_stride_is_corrupt(9u);
    b7w_case_stride_is_corrupt(13u);
    b7w_case_non_width_field_ok();
    printf("  （B7 宽度 fixture：检查 %d 项，失败 %d 项）\n", g_b7w_checks, g_b7w_fails);
    return g_b7w_fails;
}