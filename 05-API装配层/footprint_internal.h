/*
 * footprint_internal.h — 包 05（API 装配层）· **包内 SPI**（不属于公开面）
 * ============================================================================
 * 为什么要有这个头（2026-11-13，设计批准，与 30 的 `storage_internal.h` 同一手法）：
 *   下面三件事**只有本层能实现**，但今天**没有包外调用者**：
 *     · B10 脚印的**回读端**（读 50 落地的载荷链接链 + 按簇状态表判"归还没有落地"）；
 *     · 40 渗透调度的**桥**（40 不 include 50 ⇒ 回读/留痕只能以回调交进去）。
 *   把它们留在公开头里，门禁会把它们记成 **C 内部面债务**（"公开了但只有 05 自己调"）
 *   —— 那是**账面污染**：真账应该是"包内 SPI"或"真有人调"。
 *   ⇒ 挪进本头：`header_surface.py` 只扫 `SPEC.headers`，本头**不在**其列。
 *   ⚠️ 这不是"为了变绿藏起来"：一旦宿主（A0/drv-win）的恢复路径或内核表成员真的用上，
 *     这两组入口**随之上移**进公开头，并作为跨包接线登记（那时它们有外部调用点）。
 *
 * 谁调（今天的事实，别写成"将来会用"）：
 *   · `stfs_ea_footprint_chain_read` / `_pending_scan` / `_decode` ——
 *     `test/test_footprint.c` 的恢复侧回读用例（真卷镜像：写链 → 断开重开 → 按槽回读）；
 *   · `stfs_ea_penetrate_step` —— `test/test_assembly.c` 的入口判据（错误码不吞 / 填错即拒）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_EA_FOOTPRINT_INTERNAL_H
#define STFS_EA_FOOTPRINT_INTERNAL_H

#include "stfs_api_assembly.h"
#include "stfs.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 把 50 的日志 ctx 装进桥（journal == NULL = 摘掉，合法状态）。
 *  今天调用者：`test/test_penetrate.c`（A6：装上之后回读端才能报出真实待扫簇）；
 *  宿主接上后**随回读端一起上移**进公开头。 */
stfs_status_t stfs_ea_footprint_attach(stfs_ea_footprint_ctx_t *ctx, void *journal,
                                       uint64_t log_cluster);

/* --------------------------------------------------------------------------
 * 恢复问题：「这次崩溃后，**哪些簇**的归还还没落地」
 * --------------------------------------------------------------------------
 * `pending_scan` 回答「有几条 / 哪几条记录」，但要**重放**就必须知道「是哪一段簇」。
 * 本结构把一条记录翻成一个**簇区间**（old 段），`pending` 是这段里仍然占用的簇数：
 *   · `judged == 1 && pending > 0` ⇒ 这段归还**没落地**，要按 `first_cluster` 起 `clusters` 重放；
 *   · `judged == 1 && pending == 0` ⇒ 已落地（不会被本入口报出来）；
 *   · `judged == 0` ⇒ 状态表没覆盖到 ⇒ **如实报「不知道」**（`pending` 不参与判定）。
 * 归口同回读端：只经 50 的链接槽 + 70 的状态值域，本层不重写任何归还规则。
 */
typedef struct stfs_ea_footprint_gap {
    uint32_t struct_size;      /* = sizeof(本结构) */
    uint32_t record;           /* 来自第几条链（= 该链在 `pending_scan` 结果里的下标） */
    uint64_t first_cluster;    /* 待重放区间首簇（= 记录的 old_lba） */
    uint32_t clusters;         /* 区间簇数 */
    uint32_t pending;          /* 区间里**仍然占用**的簇数（judged==1 时才是结论） */
    uint64_t seq;              /* 脚印序号（诊断 / 去重） */
    uint32_t judged;           /* 1 = 状态表覆盖了整段 */
    uint32_t reserved0;        /* 必须 0 */
} STFS_ALIGN8 stfs_ea_footprint_gap_t;

/** 扫整个日志区并把**每一段未落地的归还**摆出来（恢复清单；顺序 = 槽序）。
 *  `*out_count` = 写出的条数（≤ out_cap）；还有更多 ⇒ `STFS_ERR_BUFFER_TOO_SMALL`
 *  （恢复驱动漏一条就会永久漏簇，**绝不静默截断**）。 */
stfs_status_t stfs_ea_footprint_gaps(stfs_ea_footprint_ctx_t *ctx,
                                     uint8_t *head_scratch, uint32_t head_bytes,
                                     const uint8_t *states, uint64_t state_count,
                                     stfs_ea_footprint_gap_t *out, uint32_t out_cap,
                                     uint32_t *out_count);

/** Inverse of `stfs_ea_footprint_encode`: absent fields decode to 0; `*out_ok` is 1
 *  only when the chain was a well-formed single footprint (ordering, no gaps,
 *  no duplicate tags). */
stfs_status_t stfs_ea_footprint_decode(const void *links, uint32_t count,
                                       void *fp40_out, uint8_t *out_ok);

/* --------------------------------------------------------------------------
 * Recovery-side read-back (B10 read/write closure, 2026-11-13 ruling:
 * "consumer not built? do not wait -- build it, that is implementation design")
 * --------------------------------------------------------------------------
 * Until this batch the sink only WROTE: after a power cut no layer could answer
 * "which clusters' reclamation never landed". The read end lives HERE for exactly
 * the reason the write end does (70 owns the contract but must not include 50;
 * 50 owns the link format but must not interpret tags): only the layer that knows
 * BOTH the link slots and the cluster-state value domain can turn one chain into
 * a DECIDABLE fact.
 *
 * `states` = cluster state table, one byte per cluster, domain = 70's
 * stfs_cluster_state_t: 0 FREE / 1 DELAYED / 2 USED. DELAYED counts as LANDED:
 * the cluster already left "occupied" and sits in the delayed-reclaim pool
 * ("not yet reusable" is 70's policy, not "not returned").
 * The whole judgment needs one thing only: are the clusters of this record's
 * old range STILL USED?
 *   still USED   => the reclamation did NOT land (this record is replay work);
 *   all FREE/DELAYED => landed.
 * `state_count` does not cover the whole old range => `judged = 0` (NO GUESSING:
 * better to say "unknown" than to hand out a fake conclusion).
 *
 * Why the caller passes `states` (instead of 05 fetching it from 40): same shape
 * as 90's two decision entries (const table + count) => the criterion can be
 * reproduced in pure logic without mounting a volume first, and the recovery
 * caller already holds this table.
 */
#define STFS_EA_FP_STATE_FREE    0u
#define STFS_EA_FP_STATE_DELAYED 1u
#define STFS_EA_FP_STATE_USED    2u

/** One footprint chain as read BACK from the journal, plus its landing verdict. */
typedef struct stfs_ea_footprint_pending {
    uint32_t struct_size;      /* must be = sizeof(本结构); filled by the caller */
    uint32_t slot;             /* chain head slot (= 50's entry index) */
    uint32_t links;            /* link entries this chain occupies (1..6) */
    uint32_t clusters_pending; /* clusters of the old range STILL USED (0 = all landed) */
    uint64_t seq;              /* absent on the chain => 0 */
    uint64_t old_lba;          /* absent => STFS_CLUSTER_NONE */
    uint64_t new_lba;          /* reclaim records carry no new block => STFS_CLUSTER_NONE */
    uint64_t file_id;          /* absent => 0 (identity unknown) */
    uint32_t kind;             /* absent => 0 */
    uint32_t clusters;         /* absent => 0 */
    uint8_t  complete;         /* 1 = the chain decoded into a complete footprint */
    uint8_t  judged;           /* 1 = the state table covered the old range */
    uint8_t  landed;           /* 1 = judged AND nothing left occupied (no replay needed) */
    uint8_t  reserved1;        /* must be 0 */
} STFS_ALIGN8 stfs_ea_footprint_pending_t;

/**
 * Read BACK **one** chain starting at `slot` (the per-slot read-back entry).
 *
 *  · reads only 50's entries (one head_read + one payload_link_read per slot)
 *    => this IS the real production reader of `stfs_journal_payload_link_read`;
 *  · `slot` is not a chain head (tree edge / empty / out of range) =>
 *    STFS_ERR_NOT_FOUND ("no footprint at this slot" is a fact, not an error);
 *  · the chain ENDS where tags stop increasing (the next chain starts at tag 1)
 *    => never swallows the following chain;
 *  · a chain that does not decode into a complete footprint => STFS_OK with
 *    complete = 0 (READ BUT NOT UNDERSTOOD: two facts, never one code).
 *
 * `head_scratch`/`head_bytes` belong to the caller (same contract as
 * `stfs_journal_head_read`): this layer never puts a cluster on the stack.
 */
stfs_status_t stfs_ea_footprint_chain_read(stfs_ea_footprint_ctx_t *ctx,
                                           uint8_t *head_scratch, uint32_t head_bytes,
                                           uint32_t slot,
                                           const uint8_t *states, uint64_t state_count,
                                           stfs_ea_footprint_pending_t *out);

/**
 * Scan the WHOLE journal area and lay every chain out => the recovery list.
 *
 * `*out_count` = chains actually written (<= out_cap). More chains than out_cap
 * => STFS_ERR_BUFFER_TOO_SMALL (never a silent truncation: a recovery driver that
 * misses records would leave clusters leaking forever).
 * Chains that decode to complete = 0 are reported too (complete says so) -- the
 * scanner does not quietly drop evidence it could not read.
 */
stfs_status_t stfs_ea_footprint_pending_scan(stfs_ea_footprint_ctx_t *ctx,
                                             uint8_t *head_scratch, uint32_t head_bytes,
                                             const uint8_t *states, uint64_t state_count,
                                             stfs_ea_footprint_pending_t *out, uint32_t out_cap,
                                             uint32_t *out_count);

/* --------------------------------------------------------------------------
 * Idle downward-penetration: 40's scheduler <-> 50's on-disk note (only this
 * layer can bridge them: 40 must not include 50 -- journal.h would not even
 * compile there -- so "read progress back / record one finished batch" can
 * only reach 40 as CALLBACKS, exactly like the existing journal_hook).
 * --------------------------------------------------------------------------
 * Discipline (each line has teeth):
 *  - unwired (journal == NULL) => the callbacks answer STFS_ERR_NOT_SUPPORTED,
 *    40 then touches not one node and returns the same code; this layer
 *    PROPAGATES it and never turns it into OK ("did nothing" is not "done");
 *  - 50's status codes pass through unchanged (no translation, no masking);
 *  - the two progress structs are mapped FIELD BY FIELD (a size assert only
 *    proves width, never field correspondence);
 *  - the head-record buffer is supplied by the caller (this layer never puts a
 *    cluster on the stack -- same contract as stfs_journal_head_read).
 */
typedef struct stfs_ea_penetrate_bridge {
    uint32_t struct_size;      /* must be = sizeof(本结构) */
    uint32_t reserved0;        /* must be 0 */
    void    *journal;          /* stfs_journal_context_t *; NULL = unwired */
    uint64_t log_cluster;      /* the journal area that carries the notes */
    uint8_t *head_scratch;     /* scratch for 50's read-back (caller-owned) */
    uint32_t head_bytes;
    uint32_t reserved1;        /* must be 0 */
} STFS_ALIGN8 stfs_ea_penetrate_bridge_t;

/* 40's type: this header stays free of meta.h (layering), so only the tag is
 * declared here; callers that hold the real struct include meta.h anyway. */
struct stfs_meta_tree_schedule_result;

/** One idle-loop hop: run 40's scheduler once with this layer's callbacks.
 *  This layer adds NO scheduling rule of its own (pending/batch/budget all live
 *  in 40). Unwired bridge => NOT_SUPPORTED propagated, zero nodes touched. */
stfs_status_t stfs_ea_penetrate_step(stfs_handle_t volume, uint32_t budget,
                                     stfs_ea_penetrate_bridge_t *bridge,
                                     struct stfs_meta_tree_schedule_result *out);


#ifdef __cplusplus
}
#endif

#endif /* STFS_EA_FOOTPRINT_INTERNAL_H */