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
 * 判据：`verify/header_surface.py` 的 `*_internal.h` 不计入公开面（Lead 2026-11-13 裁定 A）。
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

/* 适配器块里的 `stfs_host_alloc_fns_t`（宿主分配通道的公开面）与主区布局里的
 * `stfs_meta_context_t`（40 的挂载上下文）。两者都只用于**布局**，不引入语义依赖。 */
#include "stfs.h"
#include "meta.h"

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

/* --------------------------------------------------------------------------
 * 挂载上下文布局的**宿主分配通道适配器**（2026-12-14 从 assembly.c 搬来）
 * --------------------------------------------------------------------------
 * 为什么在包内 SPI 头而不是某个 .c：它的**位置即 ABI**（紧跟在 40 的挂载上下文之后，
 * 两处共用同一个推导点 `stfs_ea_main_bytes()`），而写它的两个 TU 分居两个文件：
 *   · assembly.c     —— 挂载面（`ea_volume_open` 清零字段 / `ea_subject_invalidate` 读 tl_state）；
 *   · footprint_sink.c —— 归还桥（install 填回调、release_cooled 读冷却状态）。
 * 复制一份定义就是第二份真相（宽度一漂，主区/aux 区一起错位）⇒ 只此一处。 */
typedef struct ea_host_alloc_ctx {
    const stfs_host_alloc_fns_t *fns;
    /* aux（80 的 per-volume 实例）是否已 bind：0 = 未启用，1 = 已绑。
     * 为什么记在这里而不是"看指针非 NULL"：调用方可能只给了主区（aux 不启用），
     * 那时读 aux 区就是**越界读**；必须有一个显式的"有没有"位，不能靠猜。 */
    uint32_t                     tl_state;
    /* ---- WP2.1（冷却归还）：两个"只服务闸门实测面"的状态 ----------------
     * cooling_on   1 = 宿主给了 `release_cooled`（通道已装）。**开关=0 时恒 0**，
     *              于是下面那条"记上次发簇时刻"的代码一次都不执行（逐字等价的落点）。
     * last_alloc_ns 上次**成功发簇**的时刻（纳秒，来自宿主 now_ns）。
     *              冷却闸门要的是"自上次发簇以来的空置时长"——同机相对量，
     *              与 70 的判据同口径（不可跨机比较）。0 = 本会话还没发过簇。 */
    uint32_t                     cooling_on;
    uint64_t                     last_alloc_ns;
} ea_host_alloc_ctx_t;

/* 05 的**主区**字节数 = 40 的挂载上下文 + 宿主分配通道适配器（顺序即 ABI）。
 * 为什么在包内头：两个 TU 共用这一个推导点 —— assembly.c 的挂载面（清零 / 校验 / aux 定位）
 * 与 footprint_sink.c 的装载入口（`stfs_ea_host_alloc_install`）。复制一份就是第二份真相。 */
#define EA_MAIN_BYTES ((uint32_t)(sizeof(stfs_meta_context_t) + sizeof(ea_host_alloc_ctx_t)))

#ifdef __cplusplus
}
#endif

#endif /* STFS_API_ASSEMBLY_INTERNAL_H_INCLUDED */
