/*
 * stfs_api_assembly_internal.h —— 包 05 的**包内 SPI**（不进公开面，2026-11-13）
 * ============================================================================
 * E3 整理执行面（日志区搬迁）的**推进阻塞项**位图。
 *
 * 为什么需要：`ea_defrag()` 对"需要搬日志区"的卷如实回 `STFS_ERR_NOT_SUPPORTED`；
 * 但"**为什么**搬不了"必须可判 —— 否则 `NOT_SUPPORTED` 与"这层根本没有搬迁能力"分不开，
 * 而这正是本项目反复禁止的"错误码指向错的地方"。
 *
 * 逐条对应 E3 计划 §1 的入参清单（`STFS-COORD/14-E3整理执行面计划-2026-11-13.md`）：
 *   日志上下文（50）/ 分配通道（70）—— 今天都可能缺；40 的 relocate 面**不需要**（日志区搬迁走 50）。
 *
 * 判据：`verify/header_surface.py` 的 `*_internal.h` 不计入公开面（维护者 2026-11-13 裁定 A）。
 * 使用者：`assembly.c`（`ea_defrag` 的补丁点）与 `test/test_defrag_stall.c`。
 */
#ifndef STFS_API_ASSEMBLY_INTERNAL_H_INCLUDED
#define STFS_API_ASSEMBLY_INTERNAL_H_INCLUDED

/*
 * 基础类型来源：与 fs-api-design/stfs.h 同一条纪律（只有一处分派点）。
 *   __KERNEL__ — kbuild 下 <stdint.h> 与 <linux/types.h> 的 int64_t 类型模型冲突
 *                ⇒ 必须取内核的类型，否则 stdint-gcc.h:43: conflicting types for int64_t。
 *   其它       — 用户态 / UEFI 仍用标准 freestanding 头。
 * 为什么落在这里：本头被 assembly.c 无条件包含，而 assembly.c 是编进内核模块的库源
 * （linux-driver/libsrc.manifest 批次 0）⇒ 它自己必须能在 __KERNEL__ 下编过。
 */
#if defined(__KERNEL__)
#  include <linux/types.h>
#else
#  include <stdint.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define STFS_EA_DEFRAG_STALL_NONE      0u
/** 上下文为空（坏句柄 / 未挂载）——**不猜**，直接如实报。 */
#define STFS_EA_DEFRAG_STALL_BAD_CTX   (1u << 0)
/** 宿主未绑 50 的日志上下文（`journal == NULL` 或 `journal_ready == 0`）⇒ 读不到日志区表，搬不了。 */
#define STFS_EA_DEFRAG_STALL_NO_JOURNAL (1u << 1)
/** 70 的分配通道未装（`host.alloc_clusters == NULL`）⇒ 没地方搬。 */
#define STFS_EA_DEFRAG_STALL_NO_ALLOC  (1u << 2)

/* 纯函数：只看上下文、不产生任何副作用 ⇒ 用例可直接构造上下文断言（不需要真挂载）。
 * 返回 0 = 全部前置就绪（可搬）；非 0 = 还缺哪几样，见上面的位。 */
uint32_t stfs_ea_defrag_stall_reasons_of(const struct stfs_meta_context *ctx);

#ifdef __cplusplus
}
#endif

#endif /* STFS_API_ASSEMBLY_INTERNAL_H_INCLUDED */
