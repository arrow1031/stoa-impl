/* SPDX-License-Identifier: GPL-2.0 */
/*
 * StFS Linux 薄层 —— 裁定 2 / 裁定 4 的接线（**未编译验证**）
 *
 * 为什么单独一个文件 + `STFS_LINUX_WITH_RULINGS` 开关（默认关）：
 *   T20 正在迭代，接线会同时引入 30/50 两个包的头；混进去就分不清「T20 的红」
 *   与「接线的红」（铁律 7：一次只动一个变量）。代码先落、开关后开，各配一轮判据。
 *
 * 裁定（`STFS-COORD/05-设计裁定-2026-11-12.md`）：
 *   裁定 4（最高优先）：挂载路径必须调 `stfs_journal_replay_timed`；tools 调用不算「接上」。
 *   裁定 2：`stfs_st_smart_poll` 必须在生产路径被周期性调用（delayed_work）。
 *
 * 债务：两条都只能走包内头（50 的 `journal.h`、40 的 ctx 字段 `storage_handle`）
 *       ⇒ D1 债务从 3 个包扩到 4 个包。正确收口是 API 加两个成员
 *       （报告 §11.9 的 G11 `volume_recover` / G12 `volume_health_poll`），届时本文件整体删除。
 *
 * 本文件里**每一个**包内符号的签名都是从包根头现读的（不凭印象），逐条注明出处。
 */
#include "stfs_linux.h"   /* journal.h 由 stfs_linux_platform.h 在开关打开时引入 */

#ifdef STFS_LINUX_WITH_RULINGS

/* ── 裁定 4：断电后按簇无感知修复 ───────────────────────────────────────
 *
 * 顺序（**不能换**，每一步的「为什么」都在注释里）：
 *   volume_open
 *   → journal_ctx_bytes(cluster_size)        （尺寸由 50 给，驱动不碰 ctx 布局）
 *   → kzalloc（必须 8 字节对齐：kzalloc 保证）
 *   → journal_attach_storage_ex(jctx, bytes, &ctx->storage)   （**必须先于 open_ex**）
 *   → journal_open_ex(jctx, bytes, &opts, ...)                （opts.meta_handle = 卷句柄）
 *   → meta_journal_bind(vol, jctx, bytes)                     （40 的提交点开始走日志）
 *   → journal_replay_timed((stfs_journal_context_t *)jctx, &timing)
 *   → 失败 ⇒ **拒绝挂载**（fail-closed）
 *
 * 为什么 replay 失败必须拒绝挂载：定调原话是「意外断电恢复后直接按簇无感知修复」；
 * 修不好还挂上去，等于让用户在一棵自以为一致、实则未重放的树上写。
 */
int stfs_linux_recover(struct stfs_sb_info *sbi, const stfs_volume_info_t *vinfo)
{
    stfs_journal_open_options_t jopts;
    stfs_replay_timing_t timing;
    stfs_cluster_t root_cluster = 0u;
    uint32_t payload_bytes = 0u;
    stfs_status_t rc;
    uint32_t jbytes;

    /* journal.h:533 —— 不认识的簇大小返回 0（0 = 算不出，必须当失败）。 */
    jbytes = stfs_journal_ctx_bytes(vinfo->cluster_size);
    if (jbytes == 0u) {
        pr_err(STFS_FS_NAME ": journal ctx 尺寸不可用（cluster_size=%u）\n",
               vinfo->cluster_size);
        return -EINVAL;
    }
    sbi->jctx = kzalloc(jbytes, GFP_KERNEL);   /* kzalloc 保证 8 字节对齐 */
    if (!sbi->jctx)
        return -ENOMEM;
    sbi->jctx_bytes = jbytes;

    /* journal.h:542 —— 第三参是**包 30 的上下文**；40 的 ctx 里已经有一份打开好的，
     * 直接借（`stfs_meta_context_t::storage`），不另建第二份存储上下文。 */
    rc = stfs_journal_attach_storage_ex(sbi->jctx, jbytes, &sbi->ctx->storage);
    if (rc != STFS_OK) {
        pr_err(STFS_FS_NAME ": journal attach_storage rc=%d\n", (int)rc);
        goto fail;
    }

    memset(&jopts, 0, sizeof(jopts));
    jopts.struct_size  = (uint32_t)sizeof(jopts);
    jopts.cluster_size = vinfo->cluster_size;
    /* journal.h:240-246 —— 40 的**卷句柄**（不是 storage_handle）；不给则窗口类接口拒绝。 */
    jopts.meta_handle  = sbi->vol;

    /* journal.h:556 —— 出参可 NULL；这里取回来只为日志留痕。 */
    rc = stfs_journal_open_ex(sbi->jctx, jbytes, &jopts, &root_cluster, &payload_bytes);
    if (rc != STFS_OK) {
        pr_err(STFS_FS_NAME ": journal_open rc=%d\n", (int)rc);
        goto fail;
    }

    /* ⚠️ 这里原来调 `STFS_LIB(sbi, meta_journal_bind(...))` —— **已删**（2026-11-12）：
     *   ① 主表 `stfs_api_v1_t` 里**没有** `meta_journal_bind` 这个成员（编不过）；
     *   ② 更根本的是：50 的 `stfs_journal_open_ex` 现在**自己完成 40→50 的绑定**
     *      （Lead 裁定 2026-11-12 §9：驱动删 5 处、05 不加东西、表不加成员）⇒
     *      驱动**不需要也不应该**再手动 bind。
     *   判据：open_ex 成功即已绑好 —— 立刻经 40 的 checkpoint 面写一笔必须成功；
     *         未绑会如实报 `NOT_SUPPORTED`（不猜）。
     */

    /* ── 裁定 5（几何登记）：把卷级几何登记成 50 的区域表 ──────────────
     * 位置不是随意的，两边都有硬约束：
     *   ① 必须在 `stfs_journal_open_ex` **之后** —— 几何由它解析并回填
     *      `ctx->storage.geometry`（库文档原话），早于它就还没有几何；
     *   ② 必须在 `stfs_journal_replay_timed` **之前** —— replay 按区域表逐区读，
     *      未登记就没有区域索引。
     * `zone_count = 0` ⇒ **让库按几何给默认片数**（策略收在 50：驱动既不取常数、
     *   也不去调 30 的 zone_plan）。见 `50-日志体系与恢复/journal.h` 的 `_ex` 文档。
     * 失败即拒绝挂载：**不带着未登记的日志跑** —— 与 replay 失败同一条路，不新开退出路径。
     * 形态适配面（`_ex` 收 `void *jctx_mem`）正合 D1 路 A：驱动持 `void*`，不碰 50 的 ctx 布局。 */
    rc = stfs_journal_region_set_from_geometry_ex(sbi->jctx, sbi->jctx_bytes, 0u);
    if (rc != STFS_OK) {
        pr_err(STFS_FS_NAME ": journal region_set_from_geometry rc=%d"
               "（拒绝挂载：区域表未登记）\n", (int)rc);
        goto fail;
    }
    memset(&timing, 0, sizeof(timing));
    timing.struct_size = (uint32_t)sizeof(timing);
    /* journal.h:1034 —— 计时面；`elapsed_ms` 由实现置 0（实现层无宿主时钟）。 */
    rc = stfs_journal_replay_timed((stfs_journal_context_t *)sbi->jctx, &timing);
    if (rc != STFS_OK) {
        pr_err(STFS_FS_NAME ": journal replay rc=%d（拒绝挂载：不带着未重放的树跑）\n",
               (int)rc);
        goto fail;
    }
    /* 计数如实打：entries_rejected 非 0 也照样挂，但**必须可见**（不许静默吞）。 */
    pr_info(STFS_FS_NAME ": replay OK root=%llu payload=%u seen=%u replayed=%u rejected=%u tree_ok=%u\n",
            (unsigned long long)root_cluster, payload_bytes,
            timing.entries_seen, timing.entries_replayed,
            timing.entries_rejected, timing.tree_ok);
    if (timing.tree_ok == 0u)
        pr_warn(STFS_FS_NAME ": replay tree_ok=0 —— 树未全绿，如实上报\n");

    /* ── A3：空闲渗透的回读脚手架 ────────────────────────
     * 50 的 `penetrate_progress` 要一块**调用方给的**头记录缓冲（"一次簇读"，本包不在栈上
     * 摊开一个簇）⇒ 驱动按 cluster_size 备一块，和 jctx 同寿命。
     * `log_cluster` 取 open_ex 回的 root_cluster：桥的语义是"承载留痕的日志区"，
     * 日志区根由 50 自己解析出来才是唯一真源（驱动不自己算）。
     * 分配失败**不拒绝挂载**：渗透是空闲优化，不是挂载前提；但必须**说出来**，
     * 之后每一拍会走「未接线」那一档（NOT_SUPPORTED），不会假装做了。 */
    /* 取值**已确认**（2026-11-13，lib-50-60-70 回复）：open_ex 回的 root_cluster 就是桥要的
     * 「承载留痕的日志区」—— `penetrate_note` / `progress` 的 log_cluster 直接当 head_read()
     * 的簇用（journal.h 的这两条），顶层日志区头簇就是它。
     * 将来若桥要服务**子层**：用子层自己的 log head 簇（不是顶层 root）；当前不需要。 */
    sbi->pen_log_cluster = root_cluster;
    sbi->pen_head_bytes  = vinfo->cluster_size;
    sbi->pen_head = kvmalloc(sbi->pen_head_bytes, GFP_KERNEL);
    if (!sbi->pen_head) {
        pr_warn(STFS_FS_NAME ": 渗透脚手架分配失败（%u B）—— 挂载继续，空闲渗透不会发生\n",
                sbi->pen_head_bytes);
        sbi->pen_head_bytes = 0u;
    }
    return 0;

fail:
    if (sbi->jctx) {
        stfs_journal_close_ex(sbi->jctx);   /* journal.h:562 */
        kfree(sbi->jctx);
        sbi->jctx = NULL;
        sbi->jctx_bytes = 0u;
    }
    return stfs_linux_errno(rc, "journal_recover");
}

/* ── 裁定 2 的**可验性**（Lead 批准 2026-11-13）：周期可注入 ──────────
 * 为什么非要加它：周期是编译期常量时，「真实周期跑过一次」这条判据只能靠等**一整个周期**取证
 * （默认 300 s = 30 的口径；取证时用 module_param `smart_poll_ms` 调小，别改默认值）。
 * 真机判据（三步，都看 dmesg）：
 *   ① 挂载后立刻： grep -c 'SMART 不可用' == 0   （有牙：证明不是挂载时就打）。
 *   ② 等 ≥ 1 个周期： == 1                          （到期并真的 poll 了一次）。
 *   ③ 再等一个周期：仍 == 1                        （「一次到期一次 poll」，不是每次重排都打）。
 * 0 视为非法（0 jiffies 会变成忙轮询）⇒ 回落默认值。
 * static：内核普遍写法（module_param 直接取该 TU 的变量地址），也避开全局无声明。 */
static unsigned int stfs_linux_smart_poll_ms = STFS_SMART_POLL_MS;
module_param_named(smart_poll_ms, stfs_linux_smart_poll_ms, uint, 0444);
MODULE_PARM_DESC(smart_poll_ms, "SMART 采集周期（毫秒；默认按 30 的口径 300000，0 = 用默认）");

static unsigned long stfs_linux_smart_poll_jiffies(void)
{
    return msecs_to_jiffies(stfs_linux_smart_poll_ms ? stfs_linux_smart_poll_ms
                                                     : STFS_SMART_POLL_MS);
}
/* ── 裁定 2：SMART 周期采集 ────────────────────────────────────────────
 *
 * 判据要求「无回调时**可见降级**，不许静默」：`stfs_st_smart_poll` 在宿主没给
 * `host.smart_read` 时返回 OK 且 `smart_available == 0` ⇒ 必须可见。
 *
 * 2026-11-14 真机取证补：原来只在**第一次**不可用时打一行 `SMART 不可用`，
 * 之后每拍都**没有足迹** ⇒ R2 的"按周期跑起来"在 dmesg 里数不出第二拍
 * （`verify/smart_periodic_evidence.py` 要 ≥3 条带时间戳的拍点）。
 * 现改成**每拍一条** smart_poll trace；「SMART 不可用」仍然只出现一次（并进
 * 不可用那一拍的同一条，不另打一行 —— 否则同一拍会有两条同时间戳的行，
 * 间隔算成 0）。健康判据的三步不变：
 *   ① 挂载后立刻：grep -c 'SMART 不可用' == 0（不是挂载时就打）；
 *   ② 等 ≥1 个周期：== 1（到期并真的 poll 了一次）；
 *   ③ 再等一个周期：仍 == 1（降级只报一次）；而 smart_poll 行数继续增长（每拍一条）。
 */
static void stfs_linux_smart_work(struct work_struct *work)
{
    struct stfs_sb_info *sbi = container_of(to_delayed_work(work),
                                            struct stfs_sb_info, smart_work);
    stfs_st_smart_policy_t policy;
    stfs_device_health_t health;
    stfs_status_t rc;

    if (!sbi->smart_active || sbi->vol == STFS_HANDLE_INVALID)
        return;                       /* 已停：不再排下一拍（与 penetrate 同一把闸） */
    memset(&policy, 0, sizeof(policy));
    memset(&health, 0, sizeof(health));
    policy.struct_size = (uint32_t)sizeof(policy);
    health.struct_size = (uint32_t)sizeof(health);

    /* 30 的句柄在 40 的上下文里（meta.h 的 stfs_meta_context_t::storage_handle）——
     * 这是 D1 债务的一部分，收口后改为 `api->volume_health_poll(vol, &health)`。 */
    /* ⚠️ 这里原来是 `STFS_LIB(sbi, (stfs_st_smart_poll(...)))` —— **语法错**（2026-11-12）：
     *   `STFS_LIB` 会展开成 `sbi->api->call`，而 `stfs_st_smart_poll` **不是**主表成员
     *   （内核子表里那个是两参的 `smart_poll(handle, out)`）⇒ 展开成 `sbi->api->(stfs_st_smart_poll(...))`
     *   正是 `expected identifier before ( token`。
     *   本层（Linux 薄层）目前**没有水泥/装配面**（D1 债务），只能直连 30 的公开函数：
     *   `stfs_st_smart_poll(handle, policy, out)` —— policy 传 NULL 走默认策略（30 明确支持）。
     *   收口后应改为 `api->smart_poll(handle, &health)`（内核子表成员，两参）。
     */
    mutex_lock(&sbi->lib_lock);
    rc = stfs_st_smart_poll(sbi->ctx->storage_handle, NULL, &health);
    mutex_unlock(&sbi->lib_lock);
    sbi->smart_ticks++;
    if (rc != STFS_OK) {
        /* 失败也要留下拍点（否则"没跑"与"跑了但失败"在 dmesg 里不可区分）。 */
        pr_warn_ratelimited(STFS_FS_NAME ": smart_poll #%u rc=%d\n",
                            sbi->smart_ticks, (int)rc);
    } else {
        /*
         * 每拍一条 trace（R2 运行期证据的拍点）。用 pr_info：默认 300 s 一条，不是刷屏。
         * 第一拍不可用时把降级提示**并进同一条**（不另外再打一行：同一拍两条同时间戳
         * 记录会让"相邻间隔"算出 0，取证器无法区分是同一拍还是两次调度）。
         * smart_available 是 stfs.h 的公开字段，不引入内部头。
         */
        pr_info(STFS_FS_NAME ": smart_poll #%u rc=0 available=%u degraded=%u%s\n",
                sbi->smart_ticks, health.smart_available, health.degraded,
                (health.smart_available == 0u && sbi->smart_degraded_reported == 0u)
                    ? "（SMART 不可用：宿主未提供 smart_read，降级可见，非静默）"
                    : "");
        if (health.smart_available == 0u)
            sbi->smart_degraded_reported = 1u;
    }
    if (sbi->smart_active)      /* 与 penetrate 同一把闸：停止后不许自己排回来 */
        schedule_delayed_work(&sbi->smart_work, stfs_linux_smart_poll_jiffies());
}

void stfs_linux_smart_start(struct stfs_sb_info *sbi)
{
    sbi->smart_active = 1u;
    INIT_DELAYED_WORK(&sbi->smart_work, stfs_linux_smart_work);
    schedule_delayed_work(&sbi->smart_work, stfs_linux_smart_poll_jiffies());
}

void stfs_linux_smart_stop(struct stfs_sb_info *sbi)
{
    sbi->smart_active = 0u;    /* 先关闸：否则运行中的那一拍会自己重排回来 */
    cancel_delayed_work_sync(&sbi->smart_work);
}

/* ── A3：空闲向下渗透（裁定：调起供应链上的渗透步骤）──────────────────
 * 三条硬约束（每条对应一个会红的判据）：
 *   ① **有活才动**：`pending_before == 0` ⇒ 本拍一个节点都没动，直接重排，不打日志。
 *      （为什么可以每拍都调：40 的契约写明「待渗透子树为 0 或 budget == 0 ⇒
 *      直接 OK 且**不读盘**」⇒ 这个调用本身就是廉价的“有没有活”探针，不需要另开一个计数器。）
 *   ② **失败不吞**：`STFS_ERR_NOT_SUPPORTED` = 层与层之间没接线（bridge 的 journal/head 不可用）
 *      ⇒ 单独报**一次**；其它非 OK 是真错，另一条消息。**不把两者写成同一个「跳过」**。
 *   ③ **OK 不等于清完**：`pending_after > 0` 也照样重排（下一拍继续），日志把
 *      `pending before→after` 与 `batch_id` 一起打出来 —— 真机判据就看这两个数。
 *
 * 判据（真机，与 R2 同一套前置：短周期 + dmesg）：
 *   · 有待渗透子树的卷：挂载后等 ≥ 1 拍 ⇒ 日志里 `pending N→M`（M < N）且 `batch=` 增大；
 *   · 没有待渗透的卷：一次都不出现这行（有牙）；
 *   · `penetrate_budget=0`：40 契约⇒直接 OK 且不读盘，也不进行渗透 ⇒ 另一条零成本负对照。
 */
static unsigned int stfs_linux_penetrate_ms = STFS_PENETRATE_MS;
module_param_named(penetrate_ms, stfs_linux_penetrate_ms, uint, 0444);
MODULE_PARM_DESC(penetrate_ms, "空闲渗透节奏（毫秒，默认 5000；0 = 用默认）");

static unsigned int stfs_linux_penetrate_budget = STFS_PENETRATE_BUDGET;
module_param_named(penetrate_budget, stfs_linux_penetrate_budget, uint, 0444);
MODULE_PARM_DESC(penetrate_budget, "每一跳的子树预算（默认 8；0 = 不渗透，用来做零成本负对照）");

static unsigned long stfs_linux_penetrate_jiffies(void)
{
    return msecs_to_jiffies(stfs_linux_penetrate_ms ? stfs_linux_penetrate_ms
                                                    : STFS_PENETRATE_MS);
}

static void stfs_linux_penetrate_work(struct work_struct *work)
{
    struct stfs_sb_info *sbi = container_of(to_delayed_work(work),
                                            struct stfs_sb_info, penetrate_work);
    stfs_ea_penetrate_bridge_t bridge;
    stfs_meta_tree_schedule_result_t res;
    stfs_status_t rc;

    if (!sbi->pen_active || sbi->vol == STFS_HANDLE_INVALID)
        return;                       /* 卷已关：不再排下一拍（stop 会 cancel） */

    memset(&bridge, 0, sizeof(bridge));
    memset(&res, 0, sizeof(res));
    bridge.struct_size  = (uint32_t)sizeof(bridge);
    bridge.journal      = sbi->jctx;          /* NULL ⇒ 05 的桥如实答 NOT_SUPPORTED */
    bridge.log_cluster  = sbi->pen_log_cluster;
    bridge.head_scratch = sbi->pen_head;
    bridge.head_bytes   = sbi->pen_head_bytes;

    /* 和 SMART 同一把锁：两条 work 都会进库，库不声明并发安全。 */
    mutex_lock(&sbi->lib_lock);
    rc = stfs_ea_penetrate_step(sbi->vol, stfs_linux_penetrate_budget, &bridge, &res);
    mutex_unlock(&sbi->lib_lock);

    if (rc == STFS_ERR_NOT_SUPPORTED) {
        /* ①与②分开报：这不是错，也不是「跳过」，是**未接线**。只报一次。 */
        if (!sbi->pen_unwired_reported) {
            pr_warn(STFS_FS_NAME ": 空闲渗透未接线（bridge 的 journal/head_scratch 不可用）"
                    "—— 40 契约：一个节点都没动\n");
            sbi->pen_unwired_reported = 1u;
        }
    } else if (rc != STFS_OK) {
        /* 真错：原样上报，不挖成「本拍无活」。 */
        pr_warn_ratelimited(STFS_FS_NAME ": 空闲渗透 rc=%d（真错，未吞）\n", (int)rc);
    } else if (res.pending_before != 0u) {
        /* 有活：把两个数（pending / batch）打出来 —— 真机判据就看它们。 */
        pr_info_ratelimited(STFS_FS_NAME
            ": 空闲渗透 pending %u→%u batch=%llu nodes=%u clusters=%llu recorded=%u gaps=%u\n",
            res.pending_before, res.pending_after,
            (unsigned long long)res.batch_id, res.nodes_reclaimed,
            (unsigned long long)res.clusters_released,
            res.batch_recorded, res.gaps);
    }
    /* pending_before == 0：上面三个分支都不进，直接重排（一个节点都没动）。 */
    if (sbi->pen_active)
        schedule_delayed_work(&sbi->penetrate_work, stfs_linux_penetrate_jiffies());
}

void stfs_linux_penetrate_start(struct stfs_sb_info *sbi)
{
    sbi->pen_active = 1u;
    INIT_DELAYED_WORK(&sbi->penetrate_work, stfs_linux_penetrate_work);
    schedule_delayed_work(&sbi->penetrate_work, stfs_linux_penetrate_jiffies());
}

void stfs_linux_penetrate_stop(struct stfs_sb_info *sbi)
{
    sbi->pen_active = 0u;      /* 先关闸：否则运行中的那一拍会自己重排回来 */
    cancel_delayed_work_sync(&sbi->penetrate_work);
}

void stfs_linux_penetrate_release(struct stfs_sb_info *sbi)
{
    kvfree(sbi->pen_head);          /* kvfree(NULL) 安全 */
    sbi->pen_head = NULL;
    sbi->pen_head_bytes = 0u;
}

#endif /* STFS_LINUX_WITH_RULINGS */
