/*
 * xf_internal.h — 包 60（跨文件区）的**内部头**
 * ============================================================================
 * 为什么有它（公开面收窄批，2026-11-13，Lead 裁定）：
 *   这几个符号**库外消费者为零**（举证：`grep -rn <符号> tools windows-driver
 *   linux-driver B0-EFI只读驱动 05-API装配层` ⇒ 空），声明原先在公开头
 *   `stfs_crossfile.h` 里 —— 可见性高于实际需要。收窄**不改一行实现、不改签名**。
 *
 * 方向纪律：
 *   · 内部头可以包含公开头，反过来不行（public → internal 会成环）；
 *   · **50 与 60 的内部头绝不互相包含** —— 那会让一个包看见另一个包的内部，
 *     违反依赖方向（本包不 include 50 的头，50 也不 include 本包的头）。
 *
 * 谁该包含本头：**只有包 60 自己的 .c 与包内测试**。跨包调用者一旦出现，说明该符号
 *   不是内部面 —— 那时应把它移回公开头，而不是让别的包 include 本头。
 * ============================================================================
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_XF_INTERNAL_H
#define STFS_XF_INTERNAL_H

#include "stfs_crossfile.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── 判定：单条入口（对外面是 `stfs_xf_judge_batch`）── */

/*
 * 逐条判定（AC-60.5 / AC-60.6）。
 *
 * 事实 -> 归属 映射（四种组合，缺一不可）：
 *   src=PRESENT + dst=CONFIRMED     -> owner=TARGET, effective=1, ambiguous=0   (AC-60.5 决定性用例)
 *   src=PRESENT + dst=UNCONFIRMED   -> owner=NONE,   effective=0, ambiguous=1   (AC-60.6)
 *   src=ABSENT  + dst=CONFIRMED     -> owner=TARGET, effective=1, ambiguous=0
 *   src=ABSENT  + dst=UNCONFIRMED   -> owner=NONE,   effective=0, ambiguous=0   (无主张，不进模糊地带)
 *
 * 返回 STFS_XF_OK 时 *out 已被完整填写（out->status == STFS_XF_OK）。
 * entry 或 out 为 NULL 时返回 STFS_XF_ERR_NULL，且不写 *out。
 * 状态字段取值不属枚举时返回 STFS_XF_ERR_BADSTATE，且不写 *out。
 */
int stfs_xf_judge_entry(const stfs_xf_entry_t *entry, stfs_xf_verdict_t *out);

/* ── 条目表：按 entry_id 查重（对外面是 `commit` / `commit_durable` 自带的重复判定）── */

/*
 * 按 entry_id 查找槽位下标（含已抹除条目）。
 *   - 找到返回 STFS_XF_OK 并写 *out_index；找不到返回 STFS_XF_ERR_NOTFOUND。
 *   - t 或 out_index 为 NULL 返回 STFS_XF_ERR_NULL。
 */
int stfs_xf_table_find(const stfs_xf_table_t *t, uint32_t entry_id,
                       uint32_t *out_index);

/* ── 移交：单步推进（对外面是 `stfs_xf_window_run` / `stfs_xf_handover_replay`）── */

/*
 * 推进一个关键点（对应一个可中断位置）：
 *   - 未提交时 steps_done 自增 1；当 steps_done 达到 steps_total 时**一次性提交**：
 *     committed = 1，且**全部**主体归属在同一时刻翻转为 target；
 *   - 提交点之前任何主体的归属都保持不变（全 source），不存在部分翻转；
 *   - 已提交后再次调用为幂等：steps_done 不变，返回 STFS_XF_OK。
 *   - h 为 NULL 返回 STFS_XF_ERR_NULL；out_steps_done 允许为 NULL。
 */
int stfs_xf_handover_step(stfs_xf_handover_t *h, uint32_t *out_steps_done);

/* ── 日志区：写一条待提交记录（对外面是 `stfs_xf_commit_durable`）── */

/*
 * 写一条记录到**待提交槽**（不推进 committed ⇒ 该条此刻对重放**不可见**）。
 * 校验字节由注入的 check_fn 算出，调用方不自己填。
 * `out_slot` 回填槽号（允许 NULL）。失败 ⇒ 槽内容按未提交处理，committed 不动。
 */
int stfs_xf_record_write(stfs_xf_log_t *log, const stfs_xf_record_t *rec,
                         uint8_t state, uint32_t *out_slot);

#ifdef __cplusplus
}
#endif

#endif /* STFS_XF_INTERNAL_H */
