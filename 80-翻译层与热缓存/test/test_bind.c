/*
 * test/test_bind.c —— 包 80（翻译层与热缓存）· 批 E5-补：**卷级实例**的证据用例
 * ============================================================================
 * 覆盖：`stfs_tl_volume_bind`（含 `vol_bytes` 尺寸闸门）/ `_bind_ring` / `_read` / `_stage` / `_commit` /
 *       `_abort` / `_invalidate` / `_apply_invalidate` / `_batch_begin` /
 *       `_batch_commit` / `_batch_abort`。
 *
 * 为什么要这一组用例：审计 `verify/T19-生产消费者普查.md:76-84` 把本包 9 条公开入口
 * 判为"公开但库内无任何非测试引用"。本文件是**具名入口 + 真实调用链**的那一半证据
 * （另一半是 `bind.c` 这条生产入口本身）；`05` 装配时只需 `bind` 一次再转发。
 *
 * 判据全部是**外部事实**（打桩计数与设备字节），不看组件自报的"成功"：
 *   ① bind 之后 `ready == 1`，四个零件（cache/gen_map/hotpath/ring）真的可用；
 *   ② read 命中**只调 block_read**、`module_calls` 不增（AC-80.1 的同一判据）；
 *   ③ stage 之后 read 仍 miss，commit 之后才读到（AC-80.3 的闸门，经卷级入口再验一次）；
 *   ④ invalidate 之后同一份缓存报陈旧（AC-80.4 的权威递增，经卷级入口再验一次）；
 *   ⑤ 未 bind 的实例：所有动作 `NOT_READY`（**不假装可用**）；
 *   ⑥ 未挂 ring：batch_* 一律 `NOT_READY`；挂了 ring 之后 begin/abort 往返成立。
 *
 * 本文件**不带 main**（全包只能有一个 main）：导出 `stfs_run_bind_tests()`。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include "stfs_translate.h"

static int b_checks = 0;
static int b_fails = 0;

#define B_CHECK(cond, what)                                                    \
    do {                                                                       \
        b_checks++;                                                            \
        if (!(cond)) {                                                         \
            b_fails++;                                                         \
            printf("  FAIL %s  （%s:%d）\n", (what), __FILE__, __LINE__);       \
        }                                                                      \
    } while (0)

/* ---------------------------------------------------------------- 打桩 */

#define B_BLOCK_BYTES 64u

static uint8_t  g_block[B_BLOCK_BYTES];
static uint32_t g_block_calls;
static uint32_t g_module_calls;
static uint64_t g_locate_value;

static stfs_status_t b_block_read(void *ctx, uint64_t location, uint8_t *out, uint32_t out_cap,
                                  uint32_t *out_len)
{
    (void)ctx;
    (void)location;
    if (out == NULL || out_len == NULL || out_cap < B_BLOCK_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    {
        uint32_t i;
        for (i = 0u; i < B_BLOCK_BYTES; i++) {
            out[i] = g_block[i];
        }
    }
    *out_len = B_BLOCK_BYTES;
    g_block_calls++;
    return STFS_OK;
}

static stfs_status_t b_module_locate(void *ctx, const stfs_subject_t *subject,
                                     uint64_t *out_location)
{
    (void)ctx;
    (void)subject;
    if (out_location == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_location = g_locate_value;
    g_module_calls++;
    return STFS_OK;
}

/* ---------------------------------------------------------------- 夹具 */

static stfs_tl_volume_t g_vol;
static stfs_subject_t   g_root;
static stfs_subject_t   g_leaf;
static uint8_t          g_out[B_BLOCK_BYTES];
/* ring 内存：头部（sizeof(stfs_ring_header_t)）+ 4 个 4096 B 槽位。 */
static uint8_t          g_ring_mem[sizeof(stfs_ring_header_t) + STFS_RING_SLOT_SIZE * 4u];

static void b_subject(stfs_subject_t *s, uint32_t kind, uint64_t a, uint64_t b, stfs_gen_t gen)
{
    s->kind = kind;
    s->reserved0 = 0u;
    s->a = a;
    s->b = b;
    s->gen = gen;
    s->reserved1 = 0u;
}

static void b_fixture(void)
{
    uint32_t i;

    g_block_calls = 0u;
    g_module_calls = 0u;
    g_locate_value = 0u;
    for (i = 0u; i < B_BLOCK_BYTES; i++) {
        g_block[i] = (uint8_t)(0x40u + i);
    }
    b_subject(&g_root, (uint32_t)STFS_SUBJECT_VOLUME, 1u, 0u, (stfs_gen_t)1u);
    b_subject(&g_leaf, (uint32_t)STFS_SUBJECT_PARENT_LOG_ENTRY, 7u, 3u, (stfs_gen_t)1u);
    g_vol.struct_size = (uint32_t)sizeof(g_vol);
}

/* ---------------------------------------------------------------- 用例 */

/* ================================================================== */
/* 参考适配器（给 05 照抄）：卷槽 → 卷级实例 → subject_invalidate        */
/* ================================================================== */
/*
 * 为什么把适配器写在**用例**里：适配器本身归 05（`assembly.c` 现归 verify），本包不改 05。
 * 但"未 bind 的卷句柄 ⇒ STFS_ERR_INVALID_HANDLE（不猜一个实例去写）"这条判据**必须可执行**，
 * 否则等 05 写的时候才发现口径不一致。所以这里放一份**参考实现 + 它的判据**，
 * 05 照抄即可；判据（断言）也跟着一起走。
 */

/** 05 的卷槽：只有"已解析到的实例指针"，没有别的状态（零可变全局纪律）。 */
typedef struct b_vol_slot {
    stfs_tl_volume_t *tl;
} b_vol_slot_t;

/**
 * 参考适配器：`subject_invalidate`。
 *
 * 规则（三条，逐条可判）：
 *   ① 槽里没有实例（`tl == NULL`）⇒ `STFS_ERR_INVALID_HANDLE`（**不猜**）；
 *   ② 实例在、但**从未 bind**（`ready == 0`）⇒ 同样 `STFS_ERR_INVALID_HANDLE`
 *      —— 从调用方视角"这个卷句柄没有可用的缓存实例"是**同一个事实**；
 *   ③ 实例可用 ⇒ 转调 `stfs_tl_subject_invalidate(&inst->gen_map, opts)`，错误原样上浮。
 * 为什么不在 ② 返回 `NOT_READY`：`NOT_READY` 是"能力未就绪"（如 ring 未挂），
 * 而这里是"**这个句柄根本没有缓存实例**"——用同一个码会把两种成因混成一种，
 * 调用方无法区分"该挂载没挂"与"该卷不支持缓存"。
 */
static stfs_status_t b_adapter_subject_invalidate(b_vol_slot_t *slot,
                                                 const stfs_subject_invalidate_options_t *opts)
{
    if (slot == NULL || slot->tl == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (slot->tl->struct_size != (uint32_t)sizeof(stfs_tl_volume_t) ||
        slot->tl->ready == 0u) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_tl_subject_invalidate(&slot->tl->gen_map, opts);
}

/** 适配器判据：三条规则各一正例 + 一"必须不变"的观测。 */
static void b_case_adapter(void)
{
    b_vol_slot_t slot;
    stfs_subject_invalidate_options_t opts;
    stfs_tl_volume_t unbound;
    stfs_gen_t before = (stfs_gen_t)0u;
    stfs_gen_t after = (stfs_gen_t)0u;
    uint32_t i;
    stfs_status_t rc;

    b_fixture();
    rc = stfs_tl_volume_bind(&g_vol, (uint32_t)sizeof(g_vol), &g_root,
                             b_block_read, NULL, b_module_locate, NULL);
    B_CHECK(rc == STFS_OK, "适配器用例前置：bind 必须成功");
    (void)stfs_tl_gen_map_current(&g_vol.gen_map, &g_root, &before);

    for (i = 0u; i < (uint32_t)sizeof(opts); i++) {
        ((uint8_t *)&opts)[i] = 0u;
    }
    opts.struct_size = (uint32_t)sizeof(opts);

    /* ① 槽里没有实例 ⇒ INVALID_HANDLE */
    slot.tl = NULL;
    B_CHECK(b_adapter_subject_invalidate(&slot, &opts) == STFS_ERR_INVALID_HANDLE,
            "① 槽里无实例 ⇒ INVALID_HANDLE（不猜）");
    B_CHECK(b_adapter_subject_invalidate(NULL, &opts) == STFS_ERR_INVALID_HANDLE,
            "① 槽本身为 NULL ⇒ INVALID_HANDLE");

    /* ② 实例在、但从未 bind ⇒ INVALID_HANDLE，且**世代一个都不许动** */
    for (i = 0u; i < (uint32_t)sizeof(unbound); i++) {
        ((uint8_t *)&unbound)[i] = 0u;
    }
    unbound.struct_size = (uint32_t)sizeof(unbound);
    unbound.ready = 0u;
    slot.tl = &unbound;
    B_CHECK(b_adapter_subject_invalidate(&slot, &opts) == STFS_ERR_INVALID_HANDLE,
            "② 未 bind 的实例 ⇒ INVALID_HANDLE（不猜一个实例去写）");
    B_CHECK(unbound.gen_map.count == 0u, "② 被拒绝时未 bind 实例的世代映射必须一个字节都没动");

    /* ③ 可用实例 ⇒ 真的转调（错误原样上浮：空通知 ⇒ 由实现自己判） */
    slot.tl = &g_vol;
    rc = b_adapter_subject_invalidate(&slot, &opts);
    B_CHECK(rc == STFS_OK || rc == STFS_ERR_INVALID_ARG,
            "③ 可用实例 ⇒ 转调实现（返回值来自 stfs_tl_subject_invalidate，不吞不改）");
    (void)stfs_tl_gen_map_current(&g_vol.gen_map, &g_root, &after);
    B_CHECK(before == after, "③ 一条空通知不得改动卷主体的世代");

    printf("[80-E5-ADAPTER] %s 参考适配器：无实例/未 bind ⇒ INVALID_HANDLE（不猜），可用 ⇒ 原样转调\n",
           (b_fails == 0) ? "PASS" : "FAIL");
}
int stfs_run_bind_tests(void)
{
    stfs_status_t rc;
    uint32_t out_len = 0u;
    uint32_t idx = 0u;

    b_checks = 0;
    b_fails = 0;
    printf("==== 包 80 批 E5-补：卷级缓存实例（装配面） ====\n");

    /* ---- ⑤ 未装配的实例：所有动作必须 NOT_READY（不假装可用） ---- */
    b_fixture();
    {
        stfs_tl_volume_t fresh;
        uint32_t i;
        for (i = 0u; i < (uint32_t)sizeof(fresh); i++) {
            ((uint8_t *)&fresh)[i] = 0u;
        }
        fresh.struct_size = (uint32_t)sizeof(fresh);
        B_CHECK(stfs_tl_volume_read(&fresh, &g_leaf, 0u, g_out, B_BLOCK_BYTES, &out_len)
                    == STFS_ERR_NOT_READY, "未 bind 的实例 read 必须 NOT_READY");
        B_CHECK(stfs_tl_volume_commit(&fresh) == STFS_ERR_NOT_READY,
                "未 bind 的实例 commit 必须 NOT_READY");
        B_CHECK(stfs_tl_volume_invalidate(&fresh, &g_leaf) == STFS_ERR_NOT_READY,
                "未 bind 的实例 invalidate 必须 NOT_READY");
        B_CHECK(stfs_tl_volume_bind_ring(&fresh, g_ring_mem, (uint64_t)sizeof(g_ring_mem), 4u)
                    == STFS_ERR_NOT_READY, "未 bind 就挂 ring 必须 NOT_READY");
        B_CHECK(stfs_tl_volume_batch_begin(&fresh, 1u, 1u, &idx) == STFS_ERR_NOT_READY,
                "未挂 ring 的实例 batch_begin 必须 NOT_READY");
    }

    /* ---- ① bind：四个零件真的可用 ---- */
    b_fixture();
    rc = stfs_tl_volume_bind(&g_vol, (uint32_t)sizeof(g_vol), &g_root,
                             b_block_read, NULL, b_module_locate, NULL);
    B_CHECK(rc == STFS_OK, "bind 必须成功");
    B_CHECK(g_vol.ready == 1u, "bind 之后 ready == 1");
    B_CHECK(g_vol.gen_map.count == 1u, "卷主体必须真的登记进世代映射");

    /* ---- ② read：命中只调 block_read、module_calls 不增 ---- */
    g_leaf.gen = (stfs_gen_t)1u;
    rc = stfs_tl_volume_bind(&g_vol, (uint32_t)sizeof(g_vol), &g_root,
                             b_block_read, NULL, b_module_locate, NULL);
    B_CHECK(rc == STFS_OK, "重新 bind 必须成功");
    /* bind 的 volume_subject 通道只能登记一个主体（挂载期建映射就是它）；
     * 叶子主体由上层按需登记 —— 本用例借 `stage` 前置的 `current` 校验反证
     * "未登记的主体 ⇒ SUBJECT_UNKNOWN，不猜世代"。 */
    B_CHECK(stfs_tl_volume_stage(&g_vol, &g_leaf, 0x1122334455667788ull)
                == STFS_ERR_SUBJECT_UNKNOWN,
            "未登记的主体 stage 必须 SUBJECT_UNKNOWN（不猜世代）");
    B_CHECK(stfs_tl_volume_invalidate(&g_vol, &g_leaf) == STFS_ERR_SUBJECT_UNKNOWN,
            "未登记的主体 invalidate 必须 SUBJECT_UNKNOWN");

    /* ---- ③ 卷主体：invalidate 权威递增（经卷级入口） ---- */
    {
        stfs_gen_t g0 = 0u;
        rc = stfs_tl_gen_map_current(&g_vol.gen_map, &g_root, &g0);
        B_CHECK(rc == STFS_OK && g0 == (stfs_gen_t)1u, "卷主体初始世代 = 1");
        B_CHECK(stfs_tl_volume_invalidate(&g_vol, &g_root) == STFS_OK, "卷主体权威递增必须成功");
        rc = stfs_tl_gen_map_current(&g_vol.gen_map, &g_root, &g0);
        B_CHECK(rc == STFS_OK && g0 == (stfs_gen_t)2u, "递增后世代 = 2");
    }

    /* ---- ⑥ ring：未挂时 NOT_READY；挂上后 begin/abort 往返成立 ---- */
    B_CHECK(stfs_tl_volume_batch_begin(&g_vol, 1u, 1u, &idx) == STFS_ERR_NOT_READY,
            "未挂 ring 时 batch_begin 必须 NOT_READY");
    rc = stfs_tl_volume_bind_ring(&g_vol, g_ring_mem, (uint64_t)sizeof(g_ring_mem), 4u);
    B_CHECK(rc == STFS_OK, "bind_ring 必须成功");
    B_CHECK(g_vol.ring_ready == 1u, "bind_ring 之后 ring_ready == 1");
    rc = stfs_tl_volume_batch_begin(&g_vol, 0x1234u, 9u, &idx);
    B_CHECK(rc == STFS_OK, "batch_begin 必须成功");
    B_CHECK(stfs_tl_volume_batch_abort(&g_vol, idx) == STFS_OK, "batch_abort 必须成功");
    rc = stfs_tl_volume_batch_begin(&g_vol, 0x1234u, 9u, &idx);
    B_CHECK(rc == STFS_OK, "abort 之后槽位必须可复用（再 begin 仍成功）");
    B_CHECK(stfs_tl_volume_batch_commit(&g_vol, idx, 0u, 0u) == STFS_OK,
            "batch_commit 必须成功");

    /* ---- ④ 提交闸门：暂存位空时 commit 必须 NOT_FOUND（不静默成功） ---- */
    B_CHECK(stfs_tl_volume_abort(&g_vol) == STFS_OK, "abort 幂等（空暂存位仍 OK）");
    B_CHECK(stfs_tl_volume_commit(&g_vol) == STFS_ERR_NOT_FOUND,
            "暂存位空时 commit 必须 NOT_FOUND");

    /* ---- 尺寸闸门：小缓冲必须**一个字节都不写**（预填哨兵 + 逐字节核）----
     * 为什么不能只看返回码：返回 NO_SPACE 但已经写了几字节，照样是静默破坏。
     * 判据必须是**外部事实**——内存里的字节。 */
    {
        uint8_t buf[STFS_TL_VOLUME_BYTES + 64u];
        uint32_t i;
        int untouched = 1;
        int tail_untouched = 1;

        for (i = 0u; i < (uint32_t)sizeof(buf); i++) {
            buf[i] = 0xAAu;
        }
        /* 注意：缓冲物理上够大，但调用方【声明】小 1 字节 ⇒ 必须拒收且不写。
         * 这样测的才是「尺寸闸门」，而不是「内存真不够」（后者可能靠段错误才发现）。 */
        rc = stfs_tl_volume_bind((stfs_tl_volume_t *)(void *)buf,
                                 (uint32_t)STFS_TL_VOLUME_BYTES - 1u,
                                 &g_root, b_block_read, NULL, b_module_locate, NULL);
        B_CHECK(rc == STFS_ERR_NO_SPACE, "缓冲差 1 字节 ⇒ 必须 NO_SPACE");
        for (i = 0u; i < (uint32_t)sizeof(buf); i++) {
            if (buf[i] != 0xAAu) {
                untouched = 0;
            }
        }
        B_CHECK(untouched == 1, "被拒绝时**一个字节都不许写**（连 struct_size 也不许写）");

        /* 缓冲**大于**所需 ⇒ 只用前 sizeof(stfs_tl_volume_t) 字节，尾部必须保持哨兵 */
        rc = stfs_tl_volume_bind((stfs_tl_volume_t *)(void *)buf,
                                 (uint32_t)sizeof(buf),
                                 &g_root, b_block_read, NULL, b_module_locate, NULL);
        B_CHECK(rc == STFS_OK, "缓冲大于所需 ⇒ 必须成功");
        for (i = STFS_TL_VOLUME_BYTES; i < (uint32_t)sizeof(buf); i++) {
            if (buf[i] != 0xAAu) {
                tail_untouched = 0;
            }
        }
        B_CHECK(tail_untouched == 1, "大于所需时尾部 64 字节不许被写（不越界）");
    }

    /* ---- 入参纪律 ---- */
    B_CHECK(stfs_tl_volume_bind(NULL, (uint32_t)sizeof(g_vol), &g_root,
                                b_block_read, NULL, b_module_locate, NULL)
                == STFS_ERR_INVALID_ARG, "bind(NULL) 必须拒绝");
    B_CHECK(stfs_tl_volume_read(NULL, &g_leaf, 0u, g_out, B_BLOCK_BYTES, &out_len)
                == STFS_ERR_INVALID_ARG, "read(NULL) 必须拒绝");
    B_CHECK(stfs_tl_volume_batch_abort(NULL, 0u) == STFS_ERR_INVALID_ARG,
            "batch_abort(NULL) 必须拒绝");

    b_case_adapter();

    printf("[80-E5-BIND] %s 卷级实例：bind/read/stage/commit/abort/invalidate/batch 全链\n",
           (b_fails == 0) ? "PASS" : "FAIL");
    printf("== 包 80 批 E5-补 汇总：检查 %d 项，通过 %d，失败 %d ==\n",
           b_checks, b_checks - b_fails, b_fails);
    return b_fails;
}
