/*
 * recover_shard.c — 开发包 50：按物理区域分片恢复（AC-50.11）
 * ============================================================================
 *
 * 设计稿 §7 把"恢复时按物理区域分片扫描"列为坏道规避的配套：某一物理区域整片
 * 损坏时，**只丢失落在该区域的日志**，而不是全盘日志。这条要求有两个实现后果：
 *
 *   1. **扫描单元是物理区域，不是逻辑文件夹**。故本文件的遍历在"链接"这一层
 *      就用 `stfs_journal_zone_of()` 判断子日志区落在哪片——**区域不可读时连
 *      它的头簇都不去读**（读了也是白读，还可能把坏道的重试代价带进来）。
 *   2. **其余区域必须逐条在册**。报告里 `kept_entry_cluster` / `kept_entry_slot`
 *      / `kept_entry_region` 是"逐条点名"的凭据；只报总数不算验过。
 *
 * 分工：外/中/内圈如何切分是**卷级几何事实**（与分区容量有关），本文件只接收
 * 调用方给的区域表与可读性标志，**不发明第二份区域划分**（`10-公共约定` §14.4）。
 *
 * 只使用 `<stddef.h>` / `<stdint.h>`，无宿主头。无动态分配，无运行期断言。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * 基础类型来源（与 fs-api-design/stfs.h 同一条纪律）：
 *   __KERNEL__ —— 本文件作为库源编进 Linux 模块（libsrc.manifest 批 6b）。
 *                kbuild 下 <stdint.h> 先给出 int64_t=long，而 <linux/types.h>
 *                随后给出 int64_t=long long ⇒ conflicting types（实测 2026-11-14）。
 *   其它       —— 用户态 / UEFI 仍用标准 freestanding 头。
 */
#if defined(__KERNEL__)
#  include <linux/types.h>
#else
#  include <stddef.h>
#  include <stdint.h>
#endif

#include "journal.h"
#include "journal_internal.h"   /* 公共入参选项的加性尺寸下限（STFS_JOURNAL_OPT_MIN_BYTES） */

/* ==========================================================================
 * 0. 固定容量区域登记表（按上下文指针索引；无动态分配）
 * ========================================================================== */

#define RS_SLOTS 4u

typedef struct rs_state {
    const stfs_journal_context_t *key;
    uint32_t in_use;
    uint32_t zone_count;
    stfs_journal_zone_t zones[STFS_JOURNAL_REGION_MAX];
    uint8_t readable[STFS_JOURNAL_REGION_MAX];
    /*
     * **输入侧**：坏簇查询探针（由调用方注入，典型实现是转发包 30 的
     * `stfs_st_cluster_is_bad()`）。NULL = 未注册 ⇒ 退回纯反应式路径。
     * 存在这里而不是上下文里：它与区域表同生命周期（都按 `ctx` 指针索引），
     * 而 `stfs_journal_context_t` 是**调用方提供**的公开结构，改它就是要动既有布局。
     */
    stfs_journal_bad_cluster_fn probe;
    void *probe_cookie;
} rs_state_t;

static rs_state_t g_rs[RS_SLOTS];

static void rs_zero(void *ptr, size_t n)
{
    uint8_t *p = (uint8_t *)ptr;
    size_t i;

    for (i = 0u; i < n; i++) {
        p[i] = 0u;
    }
}

/**
 * 该地址上此刻是否真有一个**打开着的**日志上下文。
 *
 * 与 `checkpoint.c` 的 `ck_ctx_live()` 同一判据、同一理由：区域表按 `ctx` 指针
 * 索引，而调用方普遍用栈上的 `stfs_journal_context_t`——卷 release 之后同一栈
 * 地址会被新卷复用。只比指针会让新卷"凭空"看到上一个卷的区域表，把
 * "未登记区域表"误判成"已登记"（跨用例状态泄漏）。`stfs_journal_close()` 会把
 * `magic` 清零，故"指针相同但 magic 不符"正是该作废旧登记的形态。
 */
static int rs_ctx_live(const stfs_journal_context_t *ctx)
{
    const stfs_st_context_t *st;

    if (ctx == NULL || ctx->magic != STFS_JOURNAL_CONTEXT_MAGIC ||
        ctx->state != STFS_JOURNAL_STATE_OPEN ||
        ctx->storage_handle == STFS_HANDLE_INVALID) {
        return 0;
    }
    st = (const stfs_st_context_t *)(uintptr_t)ctx->storage_handle;
    return (st->magic == STFS_ST_CONTEXT_MAGIC) ? 1 : 0;
}

static int rs_ctx_owns_slot(const stfs_journal_context_t *ctx)
{
    const stfs_st_context_t *st;

    if (ctx == NULL || ctx->magic != STFS_JOURNAL_CONTEXT_MAGIC ||
        ctx->state != STFS_JOURNAL_STATE_OPEN) {
        return 0;
    }
    if (ctx->storage_handle != (stfs_handle_t)(uintptr_t)&ctx->storage) {
        return 0;
    }
    st = (const stfs_st_context_t *)(uintptr_t)ctx->storage_handle;
    return (st->magic == STFS_ST_CONTEXT_MAGIC) ? 1 : 0;
}

static rs_state_t *rs_lookup(const stfs_journal_context_t *ctx, int create)
{
    rs_state_t *spare = NULL;
    uint32_t i;

    for (i = 0u; i < RS_SLOTS; i++) {
        if (g_rs[i].in_use != 0u && g_rs[i].key == ctx) {
            if (rs_ctx_live(ctx) != 0) {
                return &g_rs[i];
            }
            rs_zero(&g_rs[i], sizeof(g_rs[i])); /* 地址被复用：旧登记作废 */
            if (spare == NULL) {
                spare = &g_rs[i];
            }
            continue;
        }
        if (g_rs[i].in_use != 0u) {
            if (rs_ctx_owns_slot(g_rs[i].key) == 0 && spare == NULL) {
                spare = &g_rs[i]; /* 原上下文已关闭/非自有副本 ⇒ 首选回收 */
            }
        } else if (spare == NULL) {
            spare = &g_rs[i];
        }
    }
    if (create == 0) {
        return NULL;
    }
    if (spare == NULL) {
        return NULL; /* 4 槽全在用：拒绝新上下文，绝不覆盖别人的状态 */
    }
    rs_zero(spare, sizeof(*spare));
    spare->key = ctx;
    spare->in_use = 1u;
    return spare;
}

static stfs_status_t rs_ctx_usable(const stfs_journal_context_t *ctx)
{
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->magic != STFS_JOURNAL_CONTEXT_MAGIC ||
        ctx->state != STFS_JOURNAL_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->scratch == NULL ||
        ctx->scratch_bytes < STFS_JOURNAL_SCRATCH_BYTES(ctx->payload_bytes)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    return STFS_OK;
}

static uint8_t *rs_head_buf(stfs_journal_context_t *ctx)
{
    return ctx->scratch + STFS_JOURNAL_SCRATCH_HEAD_OFF;
}

/* ==========================================================================
 * 1. 区域表登记
 * ========================================================================== */

stfs_status_t stfs_journal_region_set(stfs_journal_context_t *ctx,
                                      const stfs_journal_zone_t *zones,
                                      const uint8_t *readable, uint32_t zone_count)
{
    rs_state_t *st;
    stfs_status_t rc = rs_ctx_usable(ctx);
    uint32_t i;

    if (rc != STFS_OK) {
        return rc;
    }
    if (zones == NULL || readable == NULL || zone_count == 0u ||
        zone_count > STFS_JOURNAL_REGION_MAX) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < zone_count; i++) {
        if (zones[i].clusters == 0u) {
            return STFS_ERR_INVALID_ARG; /* 空区域不是"合法的零长度片" */
        }
    }
    st = rs_lookup(ctx, 1);
    if (st == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    rs_zero(st->zones, sizeof(st->zones));
    rs_zero(st->readable, sizeof(st->readable));
    for (i = 0u; i < zone_count; i++) {
        st->zones[i] = zones[i];
        st->readable[i] = (readable[i] != 0u) ? 1u : 0u;
    }
    st->zone_count = zone_count;
    return STFS_OK;
}

/* ==========================================================================
 * 1.1 坏簇探针登记（**输入侧**；`AC-50.11` 的"提前知道"那一半）
 * ========================================================================== */

stfs_status_t stfs_journal_bad_probe_set(stfs_journal_context_t *ctx,
                                         stfs_journal_bad_cluster_fn probe,
                                         void *cookie)
{
    rs_state_t *st;
    stfs_status_t rc = rs_ctx_usable(ctx);

    if (rc != STFS_OK) {
        return rc;
    }
    st = rs_lookup(ctx, 1);
    if (st == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    st->probe = probe;
    st->probe_cookie = cookie;
    return STFS_OK;
}

/**
 * 问一次探针："这个簇已知坏吗？"
 *
 * 返回 1 = **确实知道它坏**（调用方据此提前跳过）；返回 0 = "**查不到**"
 * （未注册探针，或探针返回非 `STFS_OK`：位图不可用 / 越界 / 句柄无效）。
 * "查不到"与"不坏"是两件事：前者退回反应式路径，后者才意味着可以放心读。
 */
static int rs_probe_known_bad(rs_state_t *st, stfs_cluster_t cluster)
{
    uint32_t bad = 0u;

    if (st->probe == NULL) {
        return 0;
    }
    if (st->probe(st->probe_cookie, cluster, &bad) != STFS_OK) {
        return 0; /* 查不到 ⇒ 不改变行为（绝不把"位图不可用"当"不坏"） */
    }
    return (bad != 0u) ? 1 : 0;
}

/* ==========================================================================
 * 1.2 区域表自洽校验 + 按几何登记（`W2`：消费包 30 的划分）
 * ========================================================================== */

stfs_status_t stfs_journal_zone_table_verify(const stfs_journal_zone_t *zones,
                                             uint32_t count)
{
    uint32_t i;
    uint64_t expect = 0u;

    if (zones == NULL || count == 0u || count > STFS_JOURNAL_REGION_MAX) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < count; i++) {
        uint64_t start = (uint64_t)zones[i].start_cluster;
        uint64_t clusters = (uint64_t)zones[i].clusters;

        if (clusters == 0u) {
            return STFS_ERR_INVALID_ARG; /* 空片不是"合法的零长度片" */
        }
        if (start != expect) {
            /* 不连续：区域表是"把数据区划分成片"，不是"随手挑几段" */
            return STFS_ERR_INVALID_ARG;
        }
        if (start > (uint64_t)UINT64_MAX - clusters) {
            return STFS_ERR_INVALID_ARG; /* 区间回绕即非法（B7：地址域已是 u64，不再有 u32 簇号天花板） */
        }
        expect = start + clusters;
    }
    return STFS_OK;
}

stfs_status_t stfs_journal_region_set_from_geometry(stfs_journal_context_t *ctx,
                                                    uint32_t zone_count)
{
    stfs_st_zone_t plan[STFS_JOURNAL_REGION_MAX];
    stfs_journal_zone_t zones[STFS_JOURNAL_REGION_MAX];
    uint32_t got = 0u;
    uint32_t i;
    uint8_t readable[STFS_JOURNAL_REGION_MAX];
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = rs_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (zone_count == 0u || zone_count > STFS_JOURNAL_REGION_MAX) {
        return STFS_ERR_INVALID_ARG;
    }
    rs_zero(plan, sizeof(plan));
    /* 划分的所有者是包 30：本包只调用，**不自己算几何**（10-公共约定 §14.4）。 */
    rc = stfs_st_zone_plan(&ctx->storage.geometry, zone_count, plan,
                           (uint32_t)STFS_JOURNAL_REGION_MAX, &got);
    if (rc != STFS_OK) {
        return rc; /* 含"段压到元数据区"⇒ INVALID_ARG：原样上抛，不夹取 */
    }
    if (got != zone_count) {
        return STFS_ERR_NOT_FOUND;
    }
    rs_zero(zones, sizeof(zones));
    for (i = 0u; i < zone_count; i++) {
        zones[i].start_cluster = plan[i].start_cluster;
        zones[i].clusters = plan[i].clusters;
        readable[i] = 1u; /* 划分只是"分片"；可读性由调用方按需改写（region_set） */
    }
    rc = stfs_journal_zone_table_verify(zones, zone_count);
    if (rc != STFS_OK) {
        return rc; /* 30 给的划分必须过本包自洽校验（不一致就在入口报错） */
    }
    return stfs_journal_region_set(ctx, zones, readable, zone_count);
}

/* ==========================================================================
 * 2. 分片恢复
 * ========================================================================== */

/** 队列里是否已有该簇（去重；容量固定，绝不分配）。 */
static int rs_seen(const stfs_cluster_t *queue, uint32_t count, stfs_cluster_t cluster)
{
    uint32_t i;

    for (i = 0u; i < count; i++) {
        if (queue[i] == cluster) {
            return 1;
        }
    }
    return 0;
}

static void rs_note_kept(stfs_region_report_t *out, stfs_cluster_t cluster, uint32_t slot,
                         uint32_t region)
{
    if (out->kept_count >= STFS_JOURNAL_REGION_ENTRY_MAX) {
        return; /* 上限即"如实回报到这个程度"，不越界写 */
    }
    out->kept_entry_cluster[out->kept_count] = cluster;
    out->kept_entry_slot[out->kept_count] = slot;
    out->kept_entry_region[out->kept_count] = region;
    out->kept_count += 1u;
}

stfs_status_t stfs_journal_recover_region(stfs_journal_context_t *ctx,
                                          uint32_t region_index,
                                          stfs_region_report_t *out)
{
    rs_state_t *st;
    stfs_cluster_t queue[STFS_JOURNAL_TREE_VISIT_MAX];
    uint32_t qh = 0u;
    uint32_t qt = 0u;
    uint32_t root_region = 0u;
    stfs_status_t rc;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = rs_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    st = rs_lookup(ctx, 0);
    if (st == NULL) {
        return STFS_ERR_INVALID_ARG; /* 未登记区域表：不猜区域划分 */
    }
    if (region_index >= st->zone_count) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->root_cluster == 0u ||
        ctx->root_cluster == (stfs_cluster_t)STFS_ST_CLUSTER_NONE) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }

    rs_zero(out, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->region_count = st->zone_count;
    out->region_index = region_index;
    out->region_readable = st->readable[region_index];
    out->kept_cap = STFS_JOURNAL_REGION_ENTRY_MAX;

    if (stfs_journal_zone_of(st->zones, st->zone_count, ctx->root_cluster,
                             &root_region) != STFS_OK) {
        return STFS_ERR_NOT_FOUND; /* 根不在任何已登记区域：分片判定无从谈起 */
    }
    if (st->readable[root_region] == 0u) {
        /* 根所在区域整片不可读：整棵树的日志都在这一片里读不到。 */
        out->nodes_lost = 1u;
        out->links_lost = 1u;
        if (root_region == region_index) {
            out->entries_lost_in_region = 1u;
        }
        if (out->lost_node_count < STFS_JOURNAL_REGION_MAX) {
            out->lost_node_cluster[out->lost_node_count] = ctx->root_cluster;
            out->lost_node_count += 1u;
        }
        return STFS_OK;
    }

    queue[0] = ctx->root_cluster;
    qt = 1u;

    while (qh < qt && qh < STFS_JOURNAL_TREE_VISIT_MAX) {
        stfs_journal_head_prefix_t p;
        uint32_t cur_region = 0u;
        uint32_t slot;
        int known_bad;

        if (stfs_journal_zone_of(st->zones, st->zone_count, queue[qh],
                                 &cur_region) != STFS_OK) {
            /* 该节点不属于任何登记区域：如实计为丢失，不猜它落在哪 */
            out->nodes_lost += 1u;
            out->links_lost += 1u;
            qh += 1u;
            continue;
        }
        /*
         * **两条发现方式，一份报告语义**（`AC-50.11` 的输入侧 = 本批新增）：
         *   ① **输入侧**：探针（`stfs_journal_bad_probe_set`）说该簇**已知坏**
         *      ⇒ **连它的头簇都不读**（提前跳过，不付坏道重试的代价）；
         *   ② **反应式**：区域表说可读，但头簇**真的读不回来**。
         *
         * 两者是**同一个物理事实**的两种发现方式 ⇒ 共用下面同一段报告代码，
         * 保证 `nodes_lost` / `links_lost` / `entries_lost_in_region` /
         * `lost_node_cluster[]` **逐项同义**（这是 `AC-50.11` 的分工底线；
         * 与"区域被声明不可读"那两段同样逐项同义）。
         * 探针"查不到"（未注册 / 返回非 `STFS_OK`）时行为**一字不变**，退回 ②。
         *
         * 为什么"真读错误"与"声明不可读"必须同义（先例，真机取证 C 单元
         * `O-50.11-1/-2`，`verify/vm_smoke.py` 的分片恢复段）：修复前"真读错误"路径
         * 只记 `nodes_lost`，`links_lost` / `entries_lost_in_region` / `lost_node_cluster[]`
         * 三项为空 ⇒ 同一个坏区域因**发现方式不同**给出信息量不同的诊断，
         * 下游按丢失簇号定位的环节成了哑的。现在这三种发现方式共用同一段报告。
         */
        known_bad = rs_probe_known_bad(st, queue[qh]);
        if (known_bad == 0) {
            rc = stfs_journal_head_read(ctx, queue[qh], rs_head_buf(ctx),
                                        ctx->payload_bytes, &p);
        } else {
            ctx->stats.bad_cluster_skips += 1u; /* "提前知道"的次数，如实计数（不静默） */
        }
        if (known_bad != 0 || rc != STFS_OK) {
            out->nodes_lost += 1u;
            out->links_lost += 1u;
            if (cur_region == region_index) {
                out->entries_lost_in_region += 1u;
            }
            if (out->lost_node_count < STFS_JOURNAL_REGION_MAX) {
                out->lost_node_cluster[out->lost_node_count] = queue[qh];
                out->lost_node_count += 1u;
            }
            qh += 1u;
            continue;
        }
        out->nodes_total += 1u;

        /*
         * 内层只读条目、**不读子头**：`rs_head_buf()` 里的父头在整个 for 循环里
         * 必须保持不动（`stfs_journal_entry_read()` 的 `head` 入参就是它）。
         * 子区是否可读靠**区域表**判断（下面那段），因此本函数从不需要子头字节
         * ——"区域不可读时不读它的头簇"这条要求在这里正好也是实现手段。
         */
        for (slot = 0u; slot < p.entry_count; slot++) {
            stfs_journal_parent_entry_t e;
            uint32_t child_region = 0u;

            rc = stfs_journal_entry_read(ctx, queue[qh], rs_head_buf(ctx),
                                         ctx->payload_bytes, slot, &e);
            if (rc != STFS_OK) {
                continue; /* 坏条目：不计入在册（也不假装它可用） */
            }
            out->entries_kept += 1u;
            rs_note_kept(out, queue[qh], slot, cur_region);

            if (e.state == STFS_JOURNAL_ENTRY_STATE_RECLAIM_PENDING) {
                continue;
            }
            if (stfs_journal_entry_is_tree_edge(e.type) == 0) {
                /*
                 * B10：载荷链接条目已被计入 `entries_kept`（它在册、可读），但它**不是
                 * 子日志区**——`child_cluster` 是**值槽**。若拿它去查区域表，就会把
                 * 一个任意值登记成 `lost_node_cluster`（"丢了一个子区"）⇒ 假红，
                 * 而且污染恢复侧要照着修的对象清单。
                 */
                continue;
            }
            if (stfs_journal_zone_of(st->zones, st->zone_count, e.child_cluster,
                                     &child_region) != STFS_OK) {
                out->nodes_lost += 1u;
                out->links_lost += 1u;
                if (out->lost_node_count < STFS_JOURNAL_REGION_MAX) {
                    out->lost_node_cluster[out->lost_node_count] = e.child_cluster;
                    out->lost_node_count += 1u;
                }
                continue;
            }
            if (st->readable[child_region] == 0u) {
                /* **不读它的头簇**：整片不可读，读了只是白付坏道代价。 */
                out->nodes_lost += 1u;
                out->links_lost += 1u;
                if (child_region == region_index) {
                    out->entries_lost_in_region += 1u;
                }
                if (out->lost_node_count < STFS_JOURNAL_REGION_MAX) {
                    out->lost_node_cluster[out->lost_node_count] = e.child_cluster;
                    out->lost_node_count += 1u;
                }
                continue;
            }
            if (rs_seen(queue, qt, e.child_cluster) != 0) {
                continue; /* 去重：同一日志区不重复下探 */
            }
            if (qt >= STFS_JOURNAL_TREE_VISIT_MAX) {
                /* 队列容量到顶：该链接下的子区进不了待访队列 ⇒ 如实计丢失并点名
                 * （不许静默 continue 少报）。 */
                out->nodes_lost += 1u;
                out->links_lost += 1u;
                if (child_region == region_index) {
                    out->entries_lost_in_region += 1u;
                }
                if (out->lost_node_count < STFS_JOURNAL_REGION_MAX) {
                    out->lost_node_cluster[out->lost_node_count] = e.child_cluster;
                    out->lost_node_count += 1u;
                }
                continue;
            }
            queue[qt] = e.child_cluster;
            qt += 1u;
        }
        qh += 1u;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 3. 抢救入口（B10 ③）：只读勘察 · 坏点跳过并点名 · 元数据优先 · 账目守恒
 *
 * 本段**不新增任何存活集与诊断逻辑**：它就是 `stfs_journal_recover_region()`
 * （`AC-50.11`）的**组合器**——逐区域调用、把同一棵树的存活账**互相印证**、
 * 把归属与账目守恒一并交出来。立场与理由见 `journal.h` §8.3。
 * ========================================================================== */

/**
 * 同一棵树的存活账**与区域号无关**（存活集是整棵日志树的，不是某一片的）⇒
 * 每片勘察给出的 `region_index` / `region_readable` / `entries_lost_in_region`
 * 天然不同，**其余每一项都必须相同**。比对只比后者——否则就是把自己的设计
 * （按区域分片的报告）当成矛盾来报警，那是假红。
 */
static int rs_account_same(const stfs_region_report_t *a, const stfs_region_report_t *b)
{
    uint32_t i;

    if (a->struct_size != b->struct_size || a->region_count != b->region_count ||
        a->nodes_total != b->nodes_total || a->nodes_lost != b->nodes_lost ||
        a->links_lost != b->links_lost || a->entries_kept != b->entries_kept ||
        a->kept_count != b->kept_count || a->kept_cap != b->kept_cap ||
        a->lost_node_count != b->lost_node_count) {
        return 0;
    }
    for (i = 0u; i < a->kept_count && i < STFS_JOURNAL_REGION_ENTRY_MAX; i++) {
        if (a->kept_entry_cluster[i] != b->kept_entry_cluster[i] ||
            a->kept_entry_slot[i] != b->kept_entry_slot[i] ||
            a->kept_entry_region[i] != b->kept_entry_region[i]) {
            return 0;
        }
    }
    for (i = 0u; i < a->lost_node_count && i < STFS_JOURNAL_REGION_MAX; i++) {
        if (a->lost_node_cluster[i] != b->lost_node_cluster[i]) {
            return 0;
        }
    }
    return 1;
}

/** 报告基线：全零 + 自述尺寸（判据的"清零"与"拒绝"两条路共用，不重复写）。 */
static void rs_rescue_clear(stfs_journal_rescue_report_t *out)
{
    rs_zero(out, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->account.struct_size = (uint32_t)sizeof(out->account);
    out->account.kept_cap = STFS_JOURNAL_REGION_ENTRY_MAX;
}

/** 如实拒绝：报告自述"被拒 + 原因"，元数据面的进度由调用方说清（不猜）。 */
static stfs_status_t rs_rescue_refuse(stfs_journal_rescue_report_t *out, uint32_t why,
                                      stfs_status_t rc, uint32_t metadata_done)
{
    out->refused = 1u;
    out->refusal = why;
    out->metadata_done = metadata_done;
    out->payload_done = 0u;
    return rc;
}

/**
 * 账目不可信 ⇒ 只把**数字**清掉（账目镜像 / 逐区域归属 / 无归属缺口）。
 * **勘察过程的事实照实保留**：勘察了几片、是否互相印证过、是否发现矛盾 ——
 * "这份账不能用"与"没勘察过"是两件事，不许混成一件。
 */
static void rs_rescue_drop_account(stfs_journal_rescue_report_t *out)
{
    rs_zero(&out->account, sizeof(out->account));
    out->account.struct_size = (uint32_t)sizeof(out->account);
    out->account.kept_cap = STFS_JOURNAL_REGION_ENTRY_MAX;
    rs_zero(out->region_lost_links, sizeof(out->region_lost_links));
    out->links_attributed = 0u;
    out->links_unattributed = 0u;
}

/* 抢救请求的**加性尺寸下限** = 本层真的读的最后一个字段末端。
 *
 * 本层读 `intent` / `planes` / `region_count`（欠一不可：意图、勘察面、区域数
 * 都是判据本体）⇒ 最远读到 `region_count` 末字节 = 16。这三个字段之后本层**没有**
 * 不读的尾巴 ⇒ 今天下限 **等于** sizeof；加性只体现"更长照收"这一半。
 * **不许**改回 `!= sizeof`。 */
#define STFS_RS_RESCUE_REQ_MIN_BYTES                                            \
    STFS_JOURNAL_OPT_MIN_BYTES(stfs_journal_rescue_request_t, region_count)

stfs_status_t stfs_journal_rescue(stfs_journal_context_t *ctx,
                                  const stfs_journal_rescue_request_t *req,
                                  stfs_journal_rescue_report_t *out)
{
    rs_state_t *st;
    stfs_region_report_t one;
    uint64_t skips0;
    uint32_t want;
    uint32_t i;
    stfs_status_t rc;

    if (out == NULL) {
        /* 唯一"交不出报告"的结局：连报告都无处写。其余任何结局报告都已填好。 */
        return STFS_ERR_INVALID_ARG;
    }
    /* 只读事实**先原样带出**：它既是拒绝写意图的依据，也是调用方的判据。 */
    rs_rescue_clear(out);
    out->read_only = (ctx != NULL && ctx->read_only != 0u) ? 1u : 0u;

    /*
     * —— 入参纪律 ——
     * 畸形请求**不得驱动一次扫描**：以下每一路都以 `metadata_done == 0` 收场，
     * 与"写意图被拒时 `metadata_done == 1`"成对，正是"元数据优先"的判据。
     * 未知的意图 / 勘察面一律 `INVALID_ARG`，**不当初值 0 静默吸收**。
     */
    if (ctx == NULL || req == NULL) {
        return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_INPUT,
                                STFS_ERR_INVALID_ARG, 0u);
    }
    if (req->struct_size < STFS_RS_RESCUE_REQ_MIN_BYTES) {
        return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_INPUT,
                                STFS_ERR_INVALID_ARG, 0u);
    }
    if (req->intent != STFS_JOURNAL_RESCUE_SURVEY &&
        req->intent != STFS_JOURNAL_RESCUE_REPAIR) {
        return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_INPUT,
                                STFS_ERR_INVALID_ARG, 0u);
    }
    if ((req->planes & STFS_JOURNAL_RESCUE_PLANE_METADATA) == 0u ||
        (req->planes &
         ~(STFS_JOURNAL_RESCUE_PLANE_METADATA | STFS_JOURNAL_RESCUE_PLANE_PAYLOAD)) != 0u) {
        /* 元数据面必置（本包就是元数据日志层）；未知勘察面不当 0 吞掉。 */
        return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_INPUT,
                                STFS_ERR_INVALID_ARG, 0u);
    }
    rc = rs_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_INPUT, rc, 0u);
    }
    st = rs_lookup(ctx, 0);
    if (st == NULL) {
        /* 未登记区域表：不发明第二份区域划分（`10-公共约定` §14.4）。 */
        return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_INPUT,
                                STFS_ERR_INVALID_ARG, 0u);
    }
    out->region_count = st->zone_count;
    want = (req->region_count == 0u) ? st->zone_count : req->region_count;
    if (want > st->zone_count) {
        return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_INPUT,
                                STFS_ERR_INVALID_ARG, 0u);
    }
    if (ctx->root_cluster == 0u ||
        ctx->root_cluster == (stfs_cluster_t)STFS_ST_CLUSTER_NONE) {
        return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_INPUT,
                                STFS_ERR_RECOVERY_REQUIRED, 0u);
    }

    /* —— 元数据面勘察（必做且先做；逐区域调用既有恢复，坏点跳过由它负责）——
     * 一次勘察的跳过次数 ≤ 队列容量 `STFS_JOURNAL_TREE_VISIT_MAX`（32）、勘片区数
     * ≤ `STFS_JOURNAL_REGION_MAX`（8）⇒ 本次增量必远小于 2^32，无截断之虞。 */
    rs_zero(&one, sizeof(one));
    skips0 = ctx->stats.bad_cluster_skips;
    for (i = 0u; i < want; i++) {
        stfs_region_report_t r;

        rc = stfs_journal_recover_region(ctx, i, &r);
        if (rc != STFS_OK) {
            /* 勘察本身失败（根不在任何已登记区域 / 工作缓冲被换小 / 上下文失效）：
             * 如实上抛**原样的码**，且不把半份账当账（数字清零）。 */
            rs_rescue_drop_account(out);
            return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_INPUT, rc, 0u);
        }
        out->regions_scanned += 1u;
        out->links_attributed += r.entries_lost_in_region;
        if (i < STFS_JOURNAL_REGION_MAX) {
            out->region_lost_links[i] = r.entries_lost_in_region;
        }
        if (i == 0u) {
            one = r;
        } else if (out->accounts_disagree == 0u && rs_account_same(&one, &r) == 0) {
            out->accounts_disagree = 1u;
        }
    }
    out->accounts_cross_checked = (out->regions_scanned >= 2u) ? 1u : 0u;
    out->bad_cluster_skips = (uint32_t)(ctx->stats.bad_cluster_skips - skips0);

    /* —— 账目互相印证 ——
     * 存活账是**整棵日志树**的（与区域号无关）⇒ 同一次勘察里每一片给出的账都该逐项
     * 相同。逐项不同 ⇒ 读到的东西不可信（勘察过程中字节变了 / 同一簇两次读回不一致），
     * 或"归属之和"超过丢失总数（多出来的丢失无区域可归）。此时这份账不能用：
     * **一个数都不外露**（账目与顶层聚合全清零），只把"印证过、且发现了矛盾"
     * 照实写出来——不挑一份当成事实，也不把矛盾粉饰成"部分可用"。 */
    if (out->accounts_disagree != 0u || out->links_attributed > one.nodes_lost) {
        rs_rescue_drop_account(out);
        out->accounts_disagree = 1u;
        return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_ACCOUNTS,
                                STFS_ERR_CORRUPT, 0u);
    }

    /* —— 顶层数字**就是**账目的镜像（同一份事实，不出第二个数字）—— */
    out->account = one;
    out->nodes_total = one.nodes_total;
    out->nodes_lost = one.nodes_lost;
    out->nodes_covered = one.nodes_total + one.nodes_lost;
    out->links_lost = one.links_lost;
    out->entries_kept = one.entries_kept;
    out->kept_rollcall = one.kept_count;
    out->lost_rollcall = one.lost_node_count;
    out->rollcall_truncated =
        (one.nodes_lost > one.lost_node_count || one.entries_kept > one.kept_count) ? 1u : 0u;
    out->links_unattributed = (one.nodes_lost >= out->links_attributed)
                                  ? (one.nodes_lost - out->links_attributed)
                                  : 0u;
    out->metadata_done = 1u;
    out->payload_done = 0u;

    /*
     * —— 写意图与载荷面：如实拒绝，但**账已经交出来了**（`metadata_done == 1`）——
     * 元数据优先的意思是：先把只读的账交出来，再拒绝写意图——拒绝的是"写"，不是"看"。
     */
    if (req->intent == STFS_JOURNAL_RESCUE_REPAIR) {
        if (ctx->read_only != 0u) {
            /* 抢救入口只读：只读卷上的写意图**一律** READ_ONLY（与既有只读口径同款）。 */
            return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_READ_ONLY,
                                    STFS_ERR_READ_ONLY, 1u);
        }
        /* 写意图在**读写**卷上也不是"只读"问题：是修复本身不在本层（不给假绿）。 */
        return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_REPAIR,
                                STFS_ERR_NOT_SUPPORTED, 1u);
    }
    if ((req->planes & STFS_JOURNAL_RESCUE_PLANE_PAYLOAD) != 0u) {
        /* 载荷语义不在本入口（用 §7.1 的接线面逐条交给归属层解释）。 */
        return rs_rescue_refuse(out, STFS_JOURNAL_RESCUE_REFUSED_PAYLOAD,
                                STFS_ERR_NOT_SUPPORTED, 1u);
    }
    return STFS_OK;
}
