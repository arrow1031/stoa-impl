/*
 * journal_internal.h — 包 50（日志体系与恢复）的**内部头**
 * ============================================================================
 * 为什么有它（公开面收窄批，2026-11-13，Lead 裁定）：
 *   这几个符号的**库外消费者为零**（举证：`grep -rn <符号> tools windows-driver
 *   linux-driver B0-EFI只读驱动 05-API装配层` ⇒ 空），但它们的声明原先在公开头
 *   `journal.h` 里 —— 可见性高于实际需要。收窄到内部头**不改一行实现、不改签名**，
 *   只是把"谁能看见"收回到"谁真的需要"。
 *
 * 方向纪律：**内部头可以包含公开头，反过来不行**（public → internal 会形成环）。
 *   所以本头第一件事就是 `#include "journal.h"`，公开头**不**包含本头。
 *
 * 谁该包含本头：**只有包 50 自己的 .c 与包内测试**。跨包调用者一旦出现，说明该符号
 *   不是内部面 —— 那时应当把它移回公开头，而不是让别的包 include 本头。
 * ============================================================================
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_JOURNAL_INTERNAL_H
#define STFS_JOURNAL_INTERNAL_H

#include "journal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── 格式编解码（线格式的**契约**在 `stfs_journal_layout.h`，这几个是它的实现面）── */

/** 自验证通过后把前缀读成结构体（`out` 仅在 `STFS_OK` 时有效）。 */
stfs_status_t stfs_journal_head_parse(const uint8_t *head, uint32_t head_bytes,
                                      stfs_journal_head_prefix_t *out);

/** 父日志条目编码：15 B 小端（校验字节由本函数一并算出，调用方不要自己填）。 */
void stfs_journal_entry_encode(uint8_t out[STFS_JOURNAL_PARENT_ENTRY_BYTES],
                               const stfs_journal_parent_entry_t *entry);

/**
 * 父日志条目解码 + 校验。
 * `STFS_ERR_CORRUPT` = 条目校验字节不符；`STFS_ERR_INVALID_ARG` = 字段超出 v1 合法范围。
 */
stfs_status_t stfs_journal_entry_decode(const uint8_t in[STFS_JOURNAL_PARENT_ENTRY_BYTES],
                                        stfs_journal_parent_entry_t *out);

/**
 * **批量追加**：一次追加 `count` 条（`entry[0..count-1]`）。
 *
 * 语义与单条追加**逐项一致**（提交点仍是头记录那一次写 ⇒ 中断只留不可见条目），
 * 只是把**一整批**的头簇 IO 合并成 **1 次头读 + 1 次头写**——逐条追加 `N` 条
 * 需要 `N` 次头读 + `N` 次头写，且每条记录（15 B）都要付一次整簇（4 KiB）读写。
 *
 * · `out_slot[0..count-1]` 按次序回填落位槽位（`first_slot + i`），**只在整批提交成功后**才写；
 * · **要么整批落位、要么一条不落**：放不下时在**任何写之前**返回 `STFS_ERR_JOURNAL_FULL`；
 * · 溢出段按目标簇分组，同簇多条合并成一次簇写（先落盘、后提交，同单条）；
 * · `count == 0` / `entry == NULL` / `out_slot == NULL` ⇒ `STFS_ERR_INVALID_ARG`（都在动盘之前）；
 * · `ctx->stats.entry_writes` 按**提交次数**记：一次批量 = 1（与"提交点只有一处"同口径）。
 *
 * 公开面另有 `stfs_journal_entry_append()`（单条）与 `payload_link_append_chain()`（整链）：
 * 本函数是它们的共同实现面。
 */
stfs_status_t stfs_journal_entry_append_batch(stfs_journal_context_t *ctx,
                                              stfs_cluster_t log_cluster,
                                              const stfs_journal_parent_entry_t *entry,
                                              uint32_t count, uint32_t *out_slot);

/**
 * 同上，外加**由调用方屏障覆盖**这一位（`covered != 0`）。
 *
 * 只有 40 的提交点桥（`stfs_journal_wire_meta_commit`）传 1：它是唯一"返回之后、
 * 调用方还会下发一次设备级屏障、再落自己的提交点"的路径（`cow.c:1389` 桥 →
 * `cow.c:1429` C2）。是否真的跳过屏障还要 open 标志 `STFS_JOURNAL_OPEN_CALLER_BARRIER`
 * 同时置位（见 `journal.h` 的 C1 论证）⇒ 两个条件缺一，行为与改前逐字相同。
 */
stfs_status_t stfs_journal_entry_append_batch_covered(stfs_journal_context_t *ctx,
                                                      stfs_cluster_t log_cluster,
                                                      const stfs_journal_parent_entry_t *entry,
                                                      uint32_t count, uint32_t *out_slot,
                                                      uint32_t covered);

/* ── 载荷链接（对外面是 `payload_link_append_chain` 与 `wire_meta_commit`）── */

/**
 * 追加一条**载荷链接条目**（`state` 恒 `NORMAL`、`type` 恒 `..._TYPE_PAYLOAD_LINK`）。
 *
 * 它是**非树边**：`value` 落在 `child_cluster` 槽、`tag` 落在 `length_clusters` 槽，
 * 但两个槽都不是簇号语义——遍历不会顺着它下探（`stfs_journal_entry_is_tree_edge()`）。
 *
 * · 两个槽都必须非 0（0 = "无对象"哨兵，与既有解码规则同源）⇒ 否则 `STFS_ERR_INVALID_ARG`，
 *   且**在动盘之前**（走既有批量追加的"先整批编码 + 解码校验"那一遍，规则只有一份）；
 * · 门面替调用方钉死 `state`/`type`：让上层填这两个**本包自有字段**就多一个塞错的地方；
 * · 追加是**一次提交**：`out_slot` 只在整条落位成功后回填（不存在"半条"）。
 */
stfs_status_t stfs_journal_payload_link_append(stfs_journal_context_t *ctx,
                                               stfs_cluster_t log_cluster,
                                               uint64_t value, uint32_t tag,
                                               uint32_t *out_slot);

/** 同上，`covered` 语义见 `stfs_journal_entry_append_batch_covered()`（桥路径专用）。 */
stfs_status_t stfs_journal_payload_link_append_covered(stfs_journal_context_t *ctx,
                                                       stfs_cluster_t log_cluster,
                                                       uint64_t value, uint32_t tag,
                                                       uint32_t *out_slot, uint32_t covered);

/* ── 句柄 → 上下文（`stats` / `recovery` 两个公开面的内部取址口）── */

/** 句柄 → 上下文；未 open / 已 close / 魔数不符时返回 NULL。 */
stfs_journal_context_t *stfs_journal_ctx_of(stfs_handle_t handle);

/* ==========================================================================
 * 公共入参选项的**加性尺寸下限**（2026-12-14）
 *
 * 下限 = 本层**真的读**的最后一个字段末端（offsetof + sizeof），**不是**「结构有多大」。
 * 与 05 的 `STFS_EA_*_MIN_BYTES`、40 的 `STFS_VOLUME_OPEN_OPTS_MIN_BYTES` 同一形态：
 *   · `struct_size <  下限` ⇒ 拒（本层连自己要读的字段都不全 ⇒ 一个字节都不解释）；
 *   · `struct_size >= 下限` ⇒ 收（尾部本层不解释的字段不读；**更长的新头照收**）。
 * 为什么不再写 `!= sizeof`：这些结构按 `struct_size` 承诺**加性**（`stfs.h` 的
 * "加项靠 `struct_size` 管得住、不动 ABI"），`!= sizeof` 把"调用方头比库新"直接判死
 * —— 承诺变成空话。同类缺口在 05 / 40 已修过三轮（f16122d / cdcbe9e / 4ebded7 / 82e2c9c），
 * 本包这 4 处是同一批的第四轮。**不许**改回 `!= sizeof`。
 * ========================================================================== */
#define STFS_JOURNAL_OPT_MIN_BYTES(type_, last_)                                \
    ((uint32_t)(offsetof(type_, last_) + sizeof(((type_ *)0)->last_)))

#ifdef __cplusplus
}
#endif

#endif /* STFS_JOURNAL_INTERNAL_H */
