/*
 * footprint_internal.h — 包 05（API 装配层）· **包内 SPI**（不属于公开面）
 * ============================================================================
 * 为什么要有这个头（2026-11-13，Lead 批准，与 30 的 `storage_internal.h` 同一手法）：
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
 * ★ 2026-12-14（docs/FOOTPRINT-REALLOC-HAZARD-2026-12-14.md §4.4）：只问「这段现在是
 *   不是 USED」**不安全**。冷却到期后重新分配是设计允许的（70 的
 *   test_defrag_reclaim.c:1259-1260 就这么断言），而脚印结构里**没有** epoch/令牌
 *   ⇒ 一个已经归**别人**的簇会被读成「我的归还还没落地」，照着重放就放走别人的数据。
 *
 * 于是判据从一态变三态（归属由 `stfs_ea_fp_owner_probe_t` 回答）：
 *   · USED **且** 归属 == 脚印的 `file_id` ⇒ 归还没落地 ⇒ 可重放；
 *   · USED **且** 归属 != 脚印的 `file_id` ⇒ **stale**（簇已被别人用了）⇒ 绝不重放；
 *   · 归属**未知**（含"调用方没给探针"）⇒ 保守：**不重放**，只计数。
 * 为什么"未知"也走保守：重放是「放走 / 搬走簇」这种**不可撤销**的动作，而少恢复一段的
 * 代价只是这段暂时回收不了（下一轮删除/扫描还能再来）—— 不可撤销的那一侧必须更严。
 *
 * 退化纪律（人类 2026-12-14：「脚印要保证完整性，但时间可以在紧急时牺牲」）：
 * 脚印可能**整条消失**（只留新脚印 / 只留一步 / 冷数据不留），所以
 *   · 「某段没有脚印」= **合法状态**：本组入口不报错、不重建、不猜；
 *   · 本组入口只判**留下来的那条**对不对，**不要求脚印齐全**（那会把退化层判成非法）。
 *
 * ★ 2026-12-14（第二批）：上面的三态是**回收面**（kind = 4 归还 / 5 抢占）的判据 ——
 *   判的是「这簇**本身**现在归谁」。**搬动面**（kind = 0/1）不能照抄，原因是**执行顺序**，
 *   不是口味：`defrag_impl()` 第 ② 步先要求「实测偏移**已经**指向 new_lba」
 *   （`STFS_BLK_ERR_OFFSET_MISMATCH`），第 ⑤ 步才释放旧块 ⇒ 走到释放那一刻，映射已指向
 *   新块，旧块在归属面上**没有任何主体**（状态 USED 但 owner == 0）。
 *   若在恢复清单里也要求「旧块归属 == 脚印身份」，判词必然落到 `unverified`
 *   ⇒ **已落地的搬动永远不重放 ⇒ 旧块永远泄漏**（安全，但回收不了）。
 *   ⇒ 搬动面判**新块**（同一份探针就够，不新增结构）：
 *       `new_lba` 归属 == 脚印身份  ⇒ 搬动**已落地** ⇒ 旧块可回收（发 old 段）；
 *       `old_lba` 仍归脚印身份      ⇒ 搬动**没落地** ⇒ 什么都不做（`NOT_LANDED`）；
 *       两者都不成立（至少一个**确知**是别人的）⇒ **stale**，绝不重放；
 *       两个都问不出来                ⇒ `unverified`（保守，与回收面同一条纪律）。
 *   两种 kind 过**同一道**闸门（同一个函数、同一份探针），只按 kind 换判据。
 *   一条不可让的细则：搬动已落地时，旧段里**已归别人**的簇一个都不发 ——
 *   「已经回收过、并且已经被重新分配」≠「可以再回收一次」（再放一次就是放走别人的数据）。
 */

/* --------------------------------------------------------------------------
 * 归属探针：「这个簇**现在**归谁」（恢复侧归属校验的唯一输入）
 * --------------------------------------------------------------------------
 * 为什么是**回调**而不是本层自己查 40：与 `states` 表同一形状 —— 判据要能在不挂卷的
 * 纯逻辑里复现，而"簇→归属"的权威在 40 的账本 / 主体表（`stfs_meta_alloc_walk_ex` 的
 * owner = 主体行 `subject.a`，与脚印里的 `file_id` 是**同一个数**：dir.c 的删除面就用
 * `e.subject.a` 当身份）。本层不持有它，也**不许为此新建持久结构**（那会出现第二份真相）。
 *
 * ★ 实现纪律（每一条都会改变判定，写错方向就是放走数据）：
 *   · 必须从**既有权威数据**推导，不许落盘、不许缓存成第二份真相；
 *   · `*out_file_id == 0` ⇒ **归属未知**：没人认领 / 多个不同主体共享（快照、pack 容器）/
 *     枚举不完整（`stfs_meta_used_extent_stats_t.incomplete != 0`）/ 本层答不上来
 *     —— 一律当"不知道"，**不许猜**；
 *   · 只有「该簇**唯一**归属就是这一个主体 id」时才回非 0；
 *   · 返回非 OK ⇒ 同样按"未知"处理（判定不改向）；
 *   · 必须是**纯查询**：同一次扫描里会被问两遍（一遍出计数、一遍出可重放段），
 *     两次答案不同就等于"边判边改"，恢复清单会自相矛盾。
 */
typedef struct stfs_ea_fp_owner_probe {
    uint32_t struct_size;   /* = sizeof(本结构)；不符 ⇒ 一律按"未知"处理（不崩、不猜） */
    uint32_t reserved0;     /* 必须 0 */
    /** 查询一个簇的**当前唯一归属**：0 = 未知；非 0 = 该主体的 id（= 主体行 subject.a）。 */
    stfs_status_t (*query)(void *cookie, stfs_cluster_t cluster, uint64_t *out_file_id);
    void *cookie;
} STFS_ALIGN8 stfs_ea_fp_owner_probe_t;

/* 三态判定的归属结论（`stfs_ea_footprint_pending_t::ownership`）。 */
#define STFS_EA_FP_OWNERSHIP_UNJUDGED   0u  /* 没判：没给状态表 / 区间没覆盖 / 区间里没有 USED */
#define STFS_EA_FP_OWNERSHIP_OURS       1u  /* 每个 USED 簇都确认归脚印那个身份 ⇒ 可重放 */
#define STFS_EA_FP_OWNERSHIP_FOREIGN    2u  /* 有簇归**别人** ⇒ stale，绝不重放（优先于下一条） */
#define STFS_EA_FP_OWNERSHIP_UNVERIFIED 3u  /* 有簇归属查不出来 ⇒ 保守，绝不重放 */
#define STFS_EA_FP_OWNERSHIP_NOT_LANDED 4u  /* **搬动面专用**：旧块仍归我 ⇒ 搬动没落地 ⇒
                                            * 什么都不做（既不是可重放，也不是 stale：
                                            * 文件还好端端地住在旧块上，回收它就是毁数据） */

/* --------------------------------------------------------------------------
 * 恢复清单：**一段可安全重放的连续簇**
 * --------------------------------------------------------------------------
 * 一条脚印的 old 段可能**部分**还归自己、部分已经归别人（危害序列里 B 只拿到其中几个
 * 簇就是这种形态）。所以本结构发的是**段**（maximal run），不是"整条记录的区间"：
 *   · 一段里的每个簇都满足「USED **且** 归属 == 脚印身份」⇒ 按 `first_cluster` 起
 *     `clusters` 重放是安全的；
 *   · 归别人 / 归属未知的簇**永远不出现**在这张表里（只出现在 `stats` 的计数里）；
 *   · 一条记录可能产出**多段** ⇒ `record` 会重复（这是"同一条脚印被切成几段"，不是重复上报）。
 * `judged` 恒为 1：判不了的记录（状态表没覆盖）不进恢复清单，只进 `stats.unjudged_records`
 * —— 「没判」和「判了要重放」是两件事，混在一张表里就会有人照着后者去重放前者。
 */
typedef struct stfs_ea_footprint_gap {
    uint32_t struct_size;      /* = sizeof(本结构) */
    uint32_t record;           /* 来自第几条链（= 该链在 `pending_scan` 结果里的下标） */
    uint64_t first_cluster;    /* 本段首簇（**只在这一段内**可重放） */
    uint32_t clusters;         /* 本段簇数（≥1） */
    uint32_t pending;          /* 本段里确认仍归脚印身份的簇数（== clusters，留作对账） */
    uint64_t seq;              /* 脚印序号（诊断 / 去重） */
    uint32_t judged;           /* 恒 1（判不了的记录不进本表，见上） */
    uint32_t kind;             /* 70 的 kind：0/1 = 搬动面，4 = 归还，5 = 抢占 */
    uint64_t new_cluster;      /* 搬动面的目标新块；回收面 = STFS_CLUSTER_NONE */
    uint32_t reserved0;        /* 必须 0 */
} STFS_ALIGN8 stfs_ea_footprint_gap_t;

/* 搬动面（kind = 0/1）的段语义 = **旧块里可以回收的簇**，判据是**新块**（见文件上方）：
 *   · 只有 new_lba 确认归脚印身份（搬动已落地）才发段；没落地 ⇒ 一条都不发；
 *   · 段内仍然逐簇排掉「已归别人」的旧簇 —— 已回收并被重新分配的簇再放一次就是毁别人的数据；
 *   · new_cluster 带上目标新块，消费侧据此知道「这是搬动面：旧块可回收、新块是它」。
 * 回收面（kind = 4/5）的段语义不变：每个簇都确认「USED 且归脚印身份」，new_cluster = NONE。 */

/* 扫面的**可观测量**（恢复清单之外的"为什么没报"）。
 * 计数之间**故意允许重叠**：同一条记录可能既发出可重放的段、又有被排除的簇
 * （危害序列里"B 只拿到一半"就是这种形态）。硬把它们做成互斥会让真相少一半。 */
typedef struct stfs_ea_footprint_gap_stats {
    uint32_t struct_size;         /* = sizeof(本结构)；调用方填 */
    uint32_t records;             /* 解成**完整**脚印的链数（诊断基数） */
    uint32_t emitted;             /* 写进 out 的**段**数（≤ out_cap） */
    uint32_t stale_records;       /* 有簇归别人 ⇒ 该记录的这部分绝不重放 */
    uint32_t unverified_records;  /* 有簇归属未知 ⇒ 该记录的这部分绝不重放 */
    uint32_t unjudged_records;    /* 状态表没覆盖 ⇒ 判不了（不进清单） */
    uint32_t landed_records;      /* 已落地（什么都不用做） */
    uint32_t stale_clusters;      /* 上面 stale 记录里"归别人"的簇总数 */
    uint32_t unverified_clusters; /* 上面 unverified 记录里"归属未知"的簇总数 */
    uint32_t not_landed_records;  /* **搬动面专用**：旧块仍归我 ⇒ 搬动没落地 ⇒ 什么都不做。
                                   * 它既不进清单、也不算 stale/unverified：这是一个**判完了的**
                                   * 结论 —— 文件还在旧块上，回收它就是毁数据。回收面恒 0。 */
} STFS_ALIGN8 stfs_ea_footprint_gap_stats_t;

/** 扫整个日志区，把**每一段可安全重放的簇**摆出来（恢复清单；顺序 = 槽序）。
 *  `*out_count` = 写出的条数（≤ out_cap）；还有更多 ⇒ `STFS_ERR_BUFFER_TOO_SMALL`
 *  （恢复驱动漏一条就会永久漏簇，**绝不静默截断**）。
 *  `probe` 可为 NULL ⇒ 一切 USED 都算"归属未知" ⇒ **清单为空**（宁可少恢复一段，
 *  也不照着不确定的信息放走别人的数据）。`out_stats` 可为 NULL（只要清单时不必给）。 */
stfs_status_t stfs_ea_footprint_gaps(stfs_ea_footprint_ctx_t *ctx,
                                     uint8_t *head_scratch, uint32_t head_bytes,
                                     const uint8_t *states, uint64_t state_count,
                                     const stfs_ea_fp_owner_probe_t *probe,
                                     stfs_ea_footprint_gap_t *out, uint32_t out_cap,
                                     uint32_t *out_count,
                                     stfs_ea_footprint_gap_stats_t *out_stats);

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
 * `state_count` does not cover the whole old range => `judged = 0` (NO GUESSING:
 * better to say "unknown" than to hand out a fake conclusion).
 *
 * ★ 2026-12-14：**"still USED" 不足以说明"仍归我"**（见文件上方三态说明）。
 * 每个 USED 簇都要再问一次 `probe`：
 *   USED + 归属 == file_id  => `clusters_pending`（可重放）
 *   USED + 归属 != file_id  => `clusters_stale` + `stale = 1`（绝不重放）
 *   USED + 归属未知/无探针   => `clusters_unverified`（保守，绝不重放）
* `landed` 只有在"整段一个 USED 都不剩"时才为 1 —— 归别人也是"还占着"，
* 但那不是**我的**工作（`landed = 0` 且 `clusters_pending = 0` 的读法见下）。
 *
 * **搬动面（kind = 0/1）的字段读法不同**（判据是**新块**，见文件上方）：
 *   new_lba 归我          => `clusters_pending` = 旧块里**可回收**的簇数（USED 且未归别人）、
 *                            `landed = 0`（旧块还没放掉，有活要干）；
 *   old_lba 归我          => `ownership = NOT_LANDED`、三个计数全 0、`landed = 0`（什么都不做）；
 *   至少一个确知是别人的  => `ownership = FOREIGN` + `stale = 1`（绝不重放）；
 *   两个都问不出来        => `ownership = UNVERIFIED`（保守，绝不重放）。
 *   搬动已落地但旧段里没有任何 USED 簇 => `landed = 1`（回收早做完了，什么都不用做）。
 *
 * Why the caller passes `states`/`probe` (instead of 05 fetching them from 40):
 * same shape as 90's two decision entries (const table + count) => the criterion
 * can be reproduced in pure logic without mounting a volume first, and the
 * recovery caller already holds this table.
 */
#define STFS_EA_FP_STATE_FREE    0u
#define STFS_EA_FP_STATE_DELAYED 1u
#define STFS_EA_FP_STATE_USED    2u

/** One footprint chain as read BACK from the journal, plus its landing verdict. */
typedef struct stfs_ea_footprint_pending {
    uint32_t struct_size;      /* must be = sizeof(本结构); filled by the caller */
    uint32_t slot;             /* chain head slot (= 50's entry index) */
    uint32_t links;            /* link entries this chain occupies (1..6) */
    uint32_t clusters_pending; /* USED **且确认仍归本脚印身份** 的簇数（= 可重放的工作量） */
    uint64_t seq;              /* absent on the chain => 0 */
    uint64_t old_lba;          /* absent => STFS_CLUSTER_NONE */
    uint64_t new_lba;          /* reclaim records carry no new block => STFS_CLUSTER_NONE */
    uint64_t file_id;          /* absent => 0 (identity unknown) */
    uint32_t kind;             /* absent => 0 */
    uint32_t clusters;         /* absent => 0 */
    uint32_t clusters_stale;   /* USED 但**归别人**的簇数（>0 ⇒ 这条脚印 stale） */
    uint32_t clusters_unverified; /* USED 但归属查不出来的簇数（保守：不重放） */
    uint8_t  complete;         /* 1 = the chain decoded into a complete footprint */
    uint8_t  judged;           /* 1 = the state table covered the old range */
    uint8_t  landed;           /* 1 = judged AND 整段一个 USED 都不剩（谁都没占） */
    uint8_t  stale;            /* 1 = 区间里至少一个簇已归别人 ⇒ 绝不进恢复清单 */
    uint8_t  ownership;        /* 三态结论，取值见 STFS_EA_FP_OWNERSHIP_* */
    uint8_t  reserved1;        /* must be 0 */
    uint16_t reserved2;        /* must be 0 */
} STFS_ALIGN8 stfs_ea_footprint_pending_t;

/* 宽度闸门：本结构是 SPI 但会跨编译单元传（05 内部 + 用例）⇒ 加字段必须同时看这里。 */
STFS_STATIC_ASSERT(sizeof(stfs_ea_footprint_pending_t) == 72u,
                   "回读端 pending 结构必须是 72 字节（加字段要同时改本断言与用例）");
STFS_STATIC_ASSERT(sizeof(stfs_ea_footprint_gap_t) == 56u,
                   "恢复清单条目必须是 56 字节（加字段要同时改本断言与用例）");
STFS_STATIC_ASSERT(sizeof(stfs_ea_fp_owner_probe_t) == 24u,
                   "归属探针必须是 24 字节（struct_size 判定按它）");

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
 *  · `probe == NULL` => every USED cluster counts as "ownership unknown"
 *    (conservative: no replay) -- see the three-state contract above.
 *
 * `head_scratch`/`head_bytes` belong to the caller (same contract as
 * `stfs_journal_head_read`): this layer never puts a cluster on the stack.
 */
stfs_status_t stfs_ea_footprint_chain_read(stfs_ea_footprint_ctx_t *ctx,
                                           uint8_t *head_scratch, uint32_t head_bytes,
                                           uint32_t slot,
                                           const uint8_t *states, uint64_t state_count,
                                           const stfs_ea_fp_owner_probe_t *probe,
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
                                             const stfs_ea_fp_owner_probe_t *probe,
                                             stfs_ea_footprint_pending_t *out, uint32_t out_cap,
                                             uint32_t *out_count);

/* --------------------------------------------------------------------------
 * 「簇 → 当前归属」的**参考实现**（2026-12-14）
 * --------------------------------------------------------------------------
 * 权威数据：40 的 `stfs_meta_alloc_walk_ex`（账本 / 主体表 → 每个 extent 带
 * `subject{kind,a,b,gen}`）。**不新增任何持久结构**，每次现走一遍。
 *
 * 为什么要有一个现成的：契约光有回调形状不够 —— 宿主/恢复驱动今天就能用，
 * 而且"归属确实能从既有权威数据推出来"这件事有可执行证据（见
 * `test/test_fp_owner.c`：真挂载卷上建两个目录，按真实 owner 判 stale）。
 *
 * 代价与用法（诚实登记）：**一次查询 = 一次全卷归属遍历**（O(簇)），因为 40 没有
 * "簇 → 文件"的反向索引（有的话就是第二份真相）。所以它适合**低频**的恢复扫描
 * （每条脚印只问它自己那几个 USED 簇），不适合热路径。恢复驱动若在挂载时本来就要
 * 走一遍 `alloc_walk` 播种分配器，应当在**同一次遍历**里把 owner 收下来，
 * 用那份快照当 `query` 的实现 —— 那才是零额外 I/O 的形态。
 *
 * 多个主体共享同一个簇（快照共用旧对象 / pack 容器共用 32 簇）⇒ 回 **0 = 未知**
 * （保守：共享的簇绝不重放）。枚举不完整（`incomplete != 0`）⇒ 同样回 0。
 */
typedef struct stfs_ea_fp_owner_walk {
    stfs_ea_fp_owner_probe_t probe;   /* 填好 query/cookie ⇒ 直接交给 gaps()/chain_read() */
    stfs_handle_t             volume; /* 查询用的卷句柄（= 40 的挂载上下文） */
} STFS_ALIGN8 stfs_ea_fp_owner_walk_t;

/** 把 `w` 初始化成"从 40 的 alloc-walk 现查归属"的探针（不分配、不落盘）。 */
stfs_status_t stfs_ea_fp_owner_probe_init(stfs_ea_fp_owner_walk_t *w, stfs_handle_t volume);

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



/* --------------------------------------------------------------------------
 * P4（2026-12-14）：脚印接进**生产释放路径**的开关与读数（05 包内 SPI）
 * --------------------------------------------------------------------------
 * 归口：接线点在 assembly.c 的 ea_ha_release_cooled() —— 全仓唯一同时握有
 *   cluster / count / file_id / kind / gate(40 镜像) / 实测值的地方，也是唯一同时
 *   include 40 与 70 的层（见 docs/FOOTPRINT-REALLOC-HAZARD-2026-12-14.md §3）。
 *   接这一个点同时覆盖「删除回收」（dir.c 的墓碑清扫）与「pack 死包」（file.c 的
 *   5-γ 挂点），40 里一行不用改。
 *
 * 为什么在 SPI 而不在公开头：今天的调用者只有本层（接线）与本包用例（判据）；
 *   宿主（驱动）还没有读这四个数的接口。按本文件头的规矩，一旦驱动真的读它，
 *   随之上移进 stfs_api_assembly.h 并登记跨包接线。
 *
 * 为什么开关在**本层**而不是注册表：注册表那个 Parameters\ReleaseCooled 管的是
 *   「装不装 release_cooled 通道」（第一层门）；本开关管的是「进了通道之后要不要
 *   顺手登记脚印」（第二层门）。两层都开才生效 —— 这是设计，不是重复。
 */
typedef struct stfs_ea_footprint_wire_stats {
    uint32_t struct_size;        /* = sizeof(本结构)；调用方填 */
    uint32_t on;                 /* 开关当前值（0 = 关，默认） */
    uint64_t footprint_wire_n;   /* FootprintWireN：到达接线的释放次数 */
    uint64_t footprint_ok_n;     /* FootprintOkN：脚印登记成功（判词用 70 回的那一份） */
    uint64_t footprint_fail_n;   /* FootprintFailN：登记失败 ⇒ **降级为无脚印释放**（继续放） */
    uint64_t footprint_skip_n;   /* FootprintSkipN：缺信息（journal 未绑 / 根日志区为 0） */
    /* ── B10-P3（2026-12-14）：退化的**读数面**（与 70 的三个读数同名同义）───────
     * 为什么在这里：退化等级由**本层**在归还路径上按实测占用率升级（70 的头文件把
     *   「触发」明确划给集成层），所以"现在处于哪一级、牺牲了多少历史"必须能从本层的
     *   读数面回答。`evicted` 是**本层**丢的条数（归因清楚），`dropped` 是 70 的累计
     *   总数（两个数不是一个事实，别合并）。 */
    uint32_t footprint_level;      /* 70 的退化等级（0 = 正常；读不到时也报 0） */
    uint32_t footprint_evict_bad;  /* 读数与 evict 动作对不上的次数（0 = 一致） */
    uint64_t footprint_evicted;    /* 本层触发淘汰时真丢掉的条数（累计） */
    uint64_t footprint_dropped;    /* 70 的累计整条淘汰条数（原样带出） */
    uint32_t footprint_generation; /* 70 的当前退化代数（原样带出；70 的读数就是 u32） */
    uint32_t reserved1;            /* 显式填充，恒 0 */
} STFS_ALIGN8 stfs_ea_footprint_wire_stats_t;

/** 开关（0 = 关，默认）。关时接线点**整段不执行**：一个字节不写、一次函数不调。 */
stfs_status_t stfs_ea_footprint_wire_set(uint32_t on);

/** 读数。out->struct_size 必须 = sizeof(本结构)（不按错的布局写调用方内存）。 */
stfs_status_t stfs_ea_footprint_wire_get(stfs_ea_footprint_wire_stats_t *out);


#ifdef __cplusplus
}
#endif

#endif /* STFS_EA_FOOTPRINT_INTERNAL_H */
