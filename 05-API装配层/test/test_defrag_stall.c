/*
 * test/test_defrag_stall.c —— 包 05：E3 整理执行面的**阻塞项诊断**用例（2026-11-13 第一步）
 * ============================================================================
 * 这一批**不搬任何东西**：`ea_defrag()` 对"需要搬日志区"的卷仍如实回 `STFS_ERR_NOT_SUPPORTED`。
 * 本用例钉住的是"**为什么搬不了**必须可判"——`stfs_ea_defrag_stall_reasons_of()` 是纯函数，
 * 只看 40 的卷上下文，所以用例可以**直接构造上下文**断言，不需要真挂载。
 *
 * 覆盖：
 *   ① 坏上下文 ⇒ `BAD_CTX`（不猜）；
 *   ② 空上下文 ⇒ `NO_JOURNAL | NO_ALLOC`（今天就缺这两样）；
 *   ③ **只补一件不算过**：装上分配通道但日志仍没绑 ⇒ `NO_JOURNAL` 还在（判据不是"有任一即过"）；
 *   ④ 两件都就绪 ⇒ 0（可搬）；
 *   ⑤ `journal` 与 `journal_ready` **必须同时成立**（只有指针没有 ready ⇒ 仍算没绑）。
 *
 * 负对照（定向变异，见 E3 计划 §4）：把 ②/③ 任一判据改坏（例如把"两件都要"改成"有任一即过"）
 * ⇒ 本用例必须红。
 */

#include <stdio.h>
#include <string.h>

#include "meta.h"                        /* 包 40 的卷上下文（本包已 include） */
#include "stfs_api_assembly_internal.h"  /* 包内 SPI：阻塞项位图 */

static unsigned g_checks;
static unsigned g_fails;

#define DS_CHECK(cond, what) \
    do { g_checks++; if (!(cond)) { g_fails++; printf("  FAIL %s\n", (what)); } } while (0)

static stfs_status_t ds_alloc(void *cookie, uint32_t count, uint32_t purpose,
                              stfs_cluster_t *out_cluster)
{
    (void)cookie;
    (void)count;
    (void)purpose;
    (void)out_cluster;
    return STFS_OK;
}

int stfs_run_defrag_stall_tests(int *out_checks, int *out_fails)
{
    /* H-16：stfs_meta_context_t 现约 2.3 MiB（R2 dbuf 256K/槽）⇒ 不能放栈上。 */
    static stfs_meta_context_t ctx;
    uint32_t            why;

    g_checks = 0u;
    g_fails = 0u;

    printf("== 05 · E3 整理执行面阻塞项诊断（第一步：只判不搬）==\n");

    /* ① 坏上下文 ⇒ 不猜 */
    DS_CHECK(stfs_ea_defrag_stall_reasons_of(NULL) == STFS_EA_DEFRAG_STALL_BAD_CTX,
             "NULL 上下文 ⇒ BAD_CTX");

    /* ② 今天最常见：宿主没绑日志 + 没装分配通道 ⇒ 两个 bit 都在 */
    (void)memset(&ctx, 0, sizeof(ctx));
    why = stfs_ea_defrag_stall_reasons_of(&ctx);
    DS_CHECK((why & STFS_EA_DEFRAG_STALL_NO_JOURNAL) != 0u,
             "空上下文 ⇒ NO_JOURNAL（宿主未绑 50 的日志 ctx）");
    DS_CHECK((why & STFS_EA_DEFRAG_STALL_NO_ALLOC) != 0u,
             "空上下文 ⇒ NO_ALLOC（70 分配通道未装）");

    /* ③ 只补一件不算过 */
    ctx.host.alloc_clusters = ds_alloc;
    why = stfs_ea_defrag_stall_reasons_of(&ctx);
    DS_CHECK((why & STFS_EA_DEFRAG_STALL_NO_JOURNAL) != 0u,
             "只装分配通道 ⇒ 仍 NO_JOURNAL");
    DS_CHECK((why & STFS_EA_DEFRAG_STALL_NO_ALLOC) == 0u,
             "装好分配通道 ⇒ NO_ALLOC 消失");

    /* ④ 两件都就绪 ⇒ 可搬 */
    ctx.journal = (void *)&ctx;
    ctx.journal_ready = 1u;
    why = stfs_ea_defrag_stall_reasons_of(&ctx);
    DS_CHECK(why == STFS_EA_DEFRAG_STALL_NONE, "日志 + 分配都就绪 ⇒ 无阻塞");

    /* ⑤ journal 与 journal_ready 必须同时成立 */
    ctx.journal_ready = 0u;
    why = stfs_ea_defrag_stall_reasons_of(&ctx);
    DS_CHECK((why & STFS_EA_DEFRAG_STALL_NO_JOURNAL) != 0u,
             "只有指针没有 ready ⇒ 仍 NO_JOURNAL");

    if (out_checks != NULL) {
        *out_checks = (int)g_checks;
    }
    if (out_fails != NULL) {
        *out_fails = (int)g_fails;
    }
    printf("== 05 整理执行面阻塞项：检查 %u 项，失败 %u ==\n", g_checks, g_fails);
    return (g_fails == 0u) ? 0 : 1;
}
