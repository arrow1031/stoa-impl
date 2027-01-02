/*
 * test_recycle_grace.c — 包 05 · task-131：回收站宽限秒数的**接线**判据
 * ============================================================================
 * 裁定：docs/POLICY-RULINGS-2026-12-16-B.md 第一节 —— 默认（30 天宽限）不改、**不开新 ABI**，
 *   把 Parameters\RecycleGraceSeconds 接到 40 已有的 stfs_meta_recycle_configure，
 *   只在诊断构建/诊断开关打开时生效；产品构建恒 7 天软保留（2026-12-21 取代 30 天）。
 *
 * 本文件钉的是**通道**这一段（driver → meta_mem → 05 → 40 上下文）：
 *   ① 给了 meta_mem.recycle_grace_seconds = 2 ⇒ 40 的 ctx->recycle 真的是 (开, 2 秒)
 *      （旧口径：这个字段没人接，永远 30 天；2026-12-21 起默认 7 天）；
 *   ② 给了字段但值为 0 ⇒ **仍走默认 7 天**（0 = "调用方没给"，产品构建就是这条）；
 *   ③ 旧调用方（按旧 struct_size 自述，覆盖不到本字段）⇒ **一个字节都不读** ⇒ 默认 7 天
 *      （加性承诺：旧宿主行为逐字不变）；
 *   ④ 自述尺寸**刚好停在字段起点**（够加性下限、但覆盖不到这个 4 字节字段）⇒ 同样按"没给"处理
 *      （存在性按 offsetof+sizeof 判，不按"有没有越界"猜）。
 *
 * 诚实边界（别把这条写成"端到端已过"）：
 *   · 本文件**不挂真卷**（volume_open 在无设备时由 40 拒），它证明的是"值在 open 之前
 *     被搬进 40 上下文"这一步 —— 而"期满后 sweep 真放簇"由 40 的用例
 *     （test_main.c 的 [R9F] 段：宽限 2 秒 + 测试时钟推 3 秒 + force=0 清扫 ⇒ 已用簇数下降）
 *     与本文件合起来构成一条链；合并后的单仪器需要 VM 轮（不在本窗口）。
 *   · 产品构建里驱动**根本不读**注册表（stfs_win.c 的读取点在 #ifdef STFS_WIN_TEST_DIAG_ON
 *     内）⇒ 本字段恒 0 ⇒ 上面 ② 那条就是产品口径。
 *
 * 不带 main：由 test/test_assembly.c 的 main 调用（框架硬约定）。
 * ========================================================================== */
#include "stfs_api_assembly.h"
#include "meta.h"        /* 判据要读 40 的上下文（与 test_assembly.c 同一用法） */
#include <stdio.h>
#include <string.h>
#include <stddef.h>

static int rg_checks;
static int rg_fails;

#define RG_CHECK(cond, what)                                               \
    do {                                                                   \
        rg_checks++;                                                       \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));        \
            rg_fails++;                                                    \
        }                                                                  \
    } while (0)

/* ctx 存储按 40 上下文的**语义**对齐（裸 uint8_t 数组不保证 8 字节对齐）。 */
static union {
    stfs_meta_context_t align8;
    uint8_t             raw[4u << 20];
} rg_ctx;

/* 一次"带 meta_mem 的打开"：返回 rc（由 40 决定），并给出 40 上下文里生效的回收站参数。 */
static stfs_status_t rg_open_with_grace(uint32_t declared_bytes, uint32_t grace_seconds,
                                        uint32_t *out_enabled, uint64_t *out_grace)
{
    const stfs_api_v1_t *api = stfs_ea_table();
    stfs_volume_open_options_t vo;
    stfs_volume_info_t vinf;
    stfs_handle_t vh = STFS_HANDLE_INVALID;
    /* 夹具：mm 后面多留 8 字节，好把"声明尺寸之外"的哨兵值摆上去。
     * 为什么要这么摆：存在性判据（offsetof + sizeof）的全部意义就是"声明没覆盖到时一个字节都不读"。
     * 若只把字段本身清零，那么"删掉判据"的变异者读到的也是 0 ⇒ 用例没牙（这一步真踩过）。 */
    union {
        stfs_volume_meta_mem_t mm;
        uint8_t raw[sizeof(stfs_volume_meta_mem_t) + 8u];
    } mmbuf;
    stfs_volume_meta_mem_t *mm = &mmbuf.mm;
    stfs_meta_context_t *ctx = (stfs_meta_context_t *)(void *)rg_ctx.raw;
    stfs_status_t rc;

    (void)memset(rg_ctx.raw, 0, sizeof(rg_ctx.raw));
    (void)memset(&vo, 0, sizeof(vo));
    (void)memset(&vinf, 0, sizeof(vinf));
    (void)memset(&mmbuf, 0, sizeof(mmbuf));
    mm->struct_size = declared_bytes;
    /* 哨兵：无论声明尺寸多大，都把这个值摆在**字段偏移**上 ——
     * 声明覆盖到它 ⇒ 这是"调用方给的值"；覆盖不到 ⇒ 它是"结构之外的垃圾"，
     * 谁读它谁就该被判据抓住。 */
    (void)memcpy(mmbuf.raw + offsetof(stfs_volume_meta_mem_t, recycle_grace_seconds),
                 &grace_seconds, sizeof(grace_seconds));
    vo.struct_size = (uint32_t)sizeof(vo);
    vo.ctx_storage = (void *)rg_ctx.raw;
    vo.ctx_size    = stfs_ea_main_bytes();
    vo.meta_mem    = mm;
    rc = (api != NULL && api->volume_open != NULL) ? api->volume_open(&vo, &vh, &vinf)
                                                   : STFS_ERR_NOT_SUPPORTED;
    *out_enabled = 0u;
    *out_grace   = 0u;
    stfs_meta_recycle_effective(ctx, out_enabled, out_grace);
    return rc;
}

static void test_recycle_grace_wiring(void)
{
    RG_CHECK(stfs_ea_main_bytes() <= (uint32_t)sizeof(rg_ctx.raw), "H-16: rg_ctx.raw >= stfs_ea_main_bytes()");
    const uint32_t cur = (uint32_t)sizeof(stfs_volume_meta_mem_t);
    const uint32_t old_v2312_one =
        (uint32_t)(offsetof(stfs_volume_meta_mem_t, commit_flush) +
                   sizeof(((stfs_volume_meta_mem_t *)0)->commit_flush));
    const uint32_t just_below_field =
        (uint32_t)offsetof(stfs_volume_meta_mem_t, recycle_grace_seconds);
    uint32_t en = 0u;
    uint64_t grace = 0u;
    stfs_status_t rc;

    printf("-- task-131：回收站宽限秒数经 meta_mem 接进 40（只诊断通道；产品恒 7 天软保留） --\n");

    /* ① 给了 2 秒 ⇒ 40 上下文里真的是 (开, 2 秒)。旧口径下这里恒 2592000。 */
    rc = rg_open_with_grace(cur, 2u, &en, &grace);
    RG_CHECK(rc != STFS_OK,
             "无设备时 volume_open 如实失败（本用例判的是 值搬进上下文，不是 挂上了）");
    RG_CHECK(en == 1u, "① 宽限只压时长：enabled 仍为 1（不改开/关语义）");
    RG_CHECK(grace == 2u, "① 给了 2 秒 ⇒ 40 上下文宽限 = 2（接线生效）");
    RG_CHECK(grace != (uint64_t)STFS_META_RECYCLE_DEFAULT_GRACE_SECONDS,
             "① 与默认 7 天可区分（不是 看起来生效）");

    /* ② 字段存在但值为 0 = "调用方没给" ⇒ 默认 30 天（产品构建口径）。 */
    rc = rg_open_with_grace(cur, 0u, &en, &grace);
    (void)rc;
    RG_CHECK(en == 1u, "② 值为 0 时回收站仍开启（默认语义）");
    RG_CHECK(grace == (uint64_t)STFS_META_RECYCLE_DEFAULT_GRACE_SECONDS,
             "② 值为 0 ⇒ 默认 7 天软保留（0 = 没给，不是 立即回收）");

    /* ③ 旧调用方（v1.31.2·一的尺寸 = 64，覆盖不到本字段）⇒ 不读本字段 ⇒ 默认 30 天。
     *   负对照：把存在性判据从 offsetof+sizeof 改成"结构够长就读" ⇒ 这条会读到 64 之外的
     *   字节（本用例在 mm 里摆了 2u，若被读进来就会变成 2 ⇒ 本断言红）。 */
    rc = rg_open_with_grace(old_v2312_one, 2u, &en, &grace);
    (void)rc;
    RG_CHECK(grace == (uint64_t)STFS_META_RECYCLE_DEFAULT_GRACE_SECONDS,
             "③ 旧 struct_size（64）⇒ 本字段不读，宽限仍是默认 7 天");

    /* ④ 自述尺寸刚好停在字段起点（够加性下限、覆盖不到 4 字节字段）⇒ 同样按"没给"。 */
    rc = rg_open_with_grace(just_below_field, 2u, &en, &grace);
    (void)rc;
    RG_CHECK(grace == (uint64_t)STFS_META_RECYCLE_DEFAULT_GRACE_SECONDS,
             "④ struct_size 停在字段起点 ⇒ 不读半截字段，宽限仍是默认");

    /* ⑤ 结构尺寸本身要能装下本字段（推导点健全性）：64 → 72 的加性追加。 */
    RG_CHECK(cur > old_v2312_one, "⑤ 当前 meta_mem 尺寸大于 v1.31.2·一的旧尺寸（加性追加）");
    RG_CHECK(just_below_field + sizeof(((stfs_volume_meta_mem_t *)0)->recycle_grace_seconds) <=
             cur, "⑤ 字段整块落在结构内（存在性判据不会越界）");
}

int stfs_run_recycle_grace_tests(int *out_checks, int *out_fails)
{
    rg_checks = 0;
    rg_fails = 0;
    test_recycle_grace_wiring();
    printf("[05-RECYCLE131] %s 回收站宽限接线（2 秒生效 / 0 与旧尺寸走默认），检查 %d 项，失败 %d 项\n",
           rg_fails == 0 ? "PASS" : "FAIL", rg_checks, rg_fails);
    if (out_checks != NULL) { *out_checks = rg_checks; }
    if (out_fails != NULL) { *out_fails = rg_fails; }
    return rg_fails == 0 ? 0 : 1;
}
