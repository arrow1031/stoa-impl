/*
 * footprint_sink.c — 包 05（API 装配层）· B10 脚印的**落地面桥**
 * ============================================================================
 * 归口理由（为什么这一段在本层，而不在 50 或 70）：
 *   · 包 70 拥有**脚印契约**（stfs_defrag_footprint_wiring_t::sink），但它是零依赖孤岛，
 *     **不 include 50 的头**（70-文件块与分配/stfs_block_alloc.h 的头注释）；
 *   · 包 50 拥有**载荷链接格式**，但 journal.h §3c 明写「tag 的取值域与 value 的含义
 *     **归归属层**……本包只做两件事：按结构落位 / 回读两个槽」——把脚印语义塞进 50 就是
 *     把归属层的词汇偷进格式层（INV-4）；
 *   · 于是「谁把 70 的脚印翻译成 50 的链」只能由**同时认识两边的这一层**回答。
 *     05 正是那一层（本包 assembly.c 已经同时 include 70 与 50 的头）。
 *
 * 一次落到盘的脚印 = 一条载荷链接链（最多 6 个槽对，标签词汇见 stfs_api_assembly.h）：
 *   tag 1 OLD_LBA（必）/ 2 NEW_LBA（仅搬动）/ 3 SEQ（必）/ 4 KIND（kind≠0 时）
 *   / 5 FILE_ID（file_id≠0 时）/ 6 CLUSTERS（必）
 * 「0 就不落」不是省事，而是契约：50 的两个槽都不得为 0（0 = “无对象”哨兵），
 * 而在这条记录里 0 恰好就是「没有新块」（归还 / 抢占）与「没有身份」这两件事本身。
 *
 * 纪律（与 70 的 sink 契约逐条对齐）：
 *   · 返回 STFS_BLK_OK ⇒ 脚印**已登记且可见**（50 的追加是“要么整链落位、要么一条不落”，
 *     提交点仍是头记录那一次写 —— 这正是“脚印登记必须在释放之前”能成立的理由）；
 *   · 返回非 OK ⇒ 一个字节都没落地，70 据此**不释放任何簇**（fail-closed）；
 *   · journal == NULL ⇒ STFS_BLK_ERR_NOT_WIRED（未接线就是红，不静默当成功）；
 *   · 50 的错误码**不冒充** 70 的码：一律回报 STFS_BLK_ERR_SINK，原始码留在
 *     ctx->last_journal_status 里供诊断（两侧码表不同值域，直传会被误读）。
 *
 * 纪律：无宿主头、无分配、无 libc（与 assembly.c 同风格，可 freestanding 编译）。
 */
#include "stfs_api_assembly.h"
#include "footprint_internal.h"
#include "journal.h"
#include "stfs_block_alloc.h"

/* 跨包**编译期对拍**：本层是唯一同时认识三边的层，宽度漂移必须在这里红。 */
STFS_STATIC_ASSERT((uint32_t)STFS_EA_FOOTPRINT_LINK_MAX <=
                       (uint32_t)STFS_JOURNAL_PAYLOAD_LINK_MAX_ENTRIES,
                   "05 的链长上界不得超过 50 的批量上限（out_slot 数组按前者开，按后者写）");
STFS_STATIC_ASSERT(sizeof(stfs_defrag_footprint_t) == 40u,
                   "footprint 结构必须保持 40 字节（70 的公开面）");
STFS_STATIC_ASSERT(sizeof(stfs_journal_payload_link_t) == 16u,
                   "载荷链接双槽必须保持 16 字节（50 的公开面）");

/* 标签词汇：**归属层 = 本层**（journal.h §3c）。取值与 70 的测试用例同一套编号。 */
#define STFS_FP_TAG_OLD_LBA  1u
#define STFS_FP_TAG_NEW_LBA  2u
#define STFS_FP_TAG_SEQ      3u
#define STFS_FP_TAG_KIND     4u
#define STFS_FP_TAG_FILE_ID  5u
#define STFS_FP_TAG_CLUSTERS 6u
#define STFS_FP_TAG_MAX      6u

/** kind 的合法取值域：搬动面 0/1（= 卷属性）、回收面 4（RELEASE）/ 5（PREEMPT）。 */
static uint8_t fp_kind_valid(uint32_t kind) {
    return ((kind <= 1u) || (kind == 4u) || (kind == 5u)) ? 1u : 0u;
}

stfs_status_t stfs_ea_footprint_encode(const void *fp40, void *links, uint32_t *out_count) {
    const stfs_defrag_footprint_t *fp = (const stfs_defrag_footprint_t *)fp40;
    stfs_journal_payload_link_t *lk = (stfs_journal_payload_link_t *)links;
    uint32_t n = 0u;

    if ((fp == NULL) || (links == NULL) || (out_count == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (fp_kind_valid(fp->kind) == 0u) {
        return STFS_ERR_INVALID_ARG;      /* 不认识的 kind：绝不落一条恢复侧解读不了的记录 */
    }
    /*
     * ⚠️ 簇号 0 是**合法簇号**（v1.9.x 裁定：无对象哨兵改为 STFS_CLUSTER_NONE = UINT64_MAX）。
     * 这里**不能**再用 old_lba == 0 判"没填"——卷首簇被回收时 old_lba 就是 0。
     * 序号 / 簇数是"必有"的，0 仍然说明调用方没填。
     */
    if ((fp->seq == 0u) || (fp->clusters == 0u)) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * 搬动面必须**有**新块，回收面必须**没有**新块：两者同真同假。
     * 反过来（搬动却给 0、归还却给一块）都是把“没发生的事”写成凭据 ⇒ 拒绝。
     */
    if (((fp->kind <= 1u) ? 1u : 0u) != ((fp->new_lba != STFS_CLUSTER_NONE) ? 1u : 0u)) {
        return STFS_ERR_INVALID_ARG;
    }

    lk[n].value = fp->old_lba;
    lk[n].tag = STFS_FP_TAG_OLD_LBA;
    n += 1u;
    /*
     * 只有**真有**新区块时才落 NEW_LBA。回收面给的是 STFS_CLUSTER_NONE（全 1），
     * 它满足 != 0 —— 若沿用旧判据会多落一条 NEW_LBA = UINT64_MAX 的链接，
     * 恢复侧会照着一个不存在的块走链（静默写出假凭据）。
     */
    if (fp->new_lba != STFS_CLUSTER_NONE) {
        lk[n].value = fp->new_lba;
        lk[n].tag = STFS_FP_TAG_NEW_LBA;
        n += 1u;
    }
    lk[n].value = fp->seq;
    lk[n].tag = STFS_FP_TAG_SEQ;
    n += 1u;
    if (fp->kind != 0u) {                 /* kind == 0（MOVE_DATA）与“没落”是同一件事 */
        lk[n].value = (uint64_t)fp->kind;
        lk[n].tag = STFS_FP_TAG_KIND;
        n += 1u;
    }
    if (fp->file_id != 0u) {              /* 身份未知 = 不落（70 已把该缺口登记成事实） */
        lk[n].value = fp->file_id;
        lk[n].tag = STFS_FP_TAG_FILE_ID;
        n += 1u;
    }
    lk[n].value = (uint64_t)fp->clusters;
    lk[n].tag = STFS_FP_TAG_CLUSTERS;
    n += 1u;

    *out_count = n;
    return STFS_OK;
}

stfs_status_t stfs_ea_footprint_decode(const void *links, uint32_t count,
                                       void *fp40_out, uint8_t *out_ok) {
    const stfs_journal_payload_link_t *lk = (const stfs_journal_payload_link_t *)links;
    stfs_defrag_footprint_t *fp = (stfs_defrag_footprint_t *)fp40_out;
    uint32_t i;
    uint32_t seen = 0u;
    uint32_t last_tag = 0u;
    uint8_t ok;

    if ((links == NULL) || (fp == NULL) || (out_ok == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_ok = 0u;
    if ((count == 0u) || (count > (uint32_t)STFS_EA_FOOTPRINT_LINK_MAX)) {
        return STFS_ERR_INVALID_ARG;      /* 一条链最多 6 个槽对：超界不是“更多信息” */
    }
    /* 逐字段显式清零（freestanding：不引 memset） */
    fp->seq = 0u;
    fp->old_lba = 0u;
    fp->new_lba = STFS_CLUSTER_NONE;   /* 没有新区块 = 哨兵，不是簇 0（簇 0 合法） */
    fp->file_id = 0u;
    fp->kind = 0u;
    fp->clusters = 0u;

    for (i = 0u; i < count; ++i) {
        uint32_t tag = lk[i].tag;
        uint64_t v = lk[i].value;

        if ((v == 0u) || (tag == 0u) || (tag > STFS_FP_TAG_MAX)) {
            return STFS_ERR_INVALID_ARG;  /* 零槽 / 未知标签：这条链不是本层落的 */
        }
        if ((seen & (1u << tag)) != 0u) {
            return STFS_ERR_INVALID_ARG;  /* 同一标签出现两次：谁真谁假不可判 */
        }
        if (tag <= last_tag) {
            return STFS_ERR_INVALID_ARG;  /* 链序必须严格递增（与“槽位单调递增”同口径） */
        }
        last_tag = tag;
        seen |= (1u << tag);
        if (tag == STFS_FP_TAG_OLD_LBA) {
            fp->old_lba = v;
        } else if (tag == STFS_FP_TAG_NEW_LBA) {
            fp->new_lba = v;
        } else if (tag == STFS_FP_TAG_SEQ) {
            fp->seq = v;
        } else if (tag == STFS_FP_TAG_KIND) {
            if ((v > 1u) && (v != 4u) && (v != 5u)) {
                return STFS_ERR_INVALID_ARG;   /* kind 的值域不因落盘而放宽 */
            }
            fp->kind = (uint32_t)v;
        } else if (tag == STFS_FP_TAG_FILE_ID) {
            fp->file_id = v;
        } else {
            if (v > (uint64_t)0xFFFFFFFFu) {
                return STFS_ERR_INVALID_ARG;   /* clusters 是 u32 字段：装不下就是链被改过 */
            }
            fp->clusters = (uint32_t)v;
        }
    }

    /* 一条**完整**的脚印：必有 old_lba / seq / clusters；kind 与 new_lba 必须同真同假。 */
    ok = (((seen & (1u << STFS_FP_TAG_OLD_LBA)) != 0u) &&
          ((seen & (1u << STFS_FP_TAG_SEQ)) != 0u) &&
          ((seen & (1u << STFS_FP_TAG_CLUSTERS)) != 0u) &&
          (fp->old_lba != 0u) && (fp->seq != 0u) && (fp->clusters != 0u) &&
          (((fp->kind <= 1u) ? 1u : 0u) == ((fp->new_lba != STFS_CLUSTER_NONE) ? 1u : 0u)))
             ? 1u : 0u;
    *out_ok = ok;
    return STFS_OK;
}

/* 落地面本体（stfs_defrag_footprint_sink_fn 的实现）：一次调用 = 一条链 = 一次提交。 */
static stfs_blk_status_t ea_footprint_sink(void *cookie, const stfs_defrag_footprint_t *fp) {
    stfs_ea_footprint_ctx_t *ctx = (stfs_ea_footprint_ctx_t *)cookie;
    stfs_journal_payload_link_t links[STFS_EA_FOOTPRINT_LINK_MAX];
    /*
     * ⚠️ `out_slot` 是**数组**，不是单值：50 的契约（journal.h §3c）原文
     *   「`out_slot[i] == out_slot[0] + i`」＋「**必须能放 `count` 个 `uint32_t`**
     *   （= `sizeof(uint32_t) * count` 字节）」。
     * 这里原来写的是单个 `uint32_t slot` ⇒ 50 回填 `count` 个槽位时**写穿调用方帧**
     * `(count-1) * sizeof(uint32_t)` 字节（count=5 ⇒ 16 B，正好砸掉返回地址）。
     * 现场特征是**布局摇奖**：只在 `-O1`/`-O2` 且从非 main 帧调用时崩，`-O0` 侥幸通过
     * —— 这就是 2026-11-13 被误判成"50 的 bug"的那个 AV（PURE50 复现同样是单值 `slot`）。
     * ⇒ **长度按公式给**：`STFS_EA_FOOTPRINT_LINK_MAX` 个 u32（count ≤ 6），不是"给大点"。
     * 契约本身由 `test/test_recover_chain.c` 的**哨兵用例**钉住（数组后贴哨兵，越界 1 B 即红）。
     */
    uint32_t slots[STFS_EA_FOOTPRINT_LINK_MAX];
    uint32_t count = 0u;
    stfs_status_t rc;

    if ((ctx == NULL) || (fp == NULL)) {
        return STFS_BLK_ERR_BADARG;
    }
    if ((ctx->struct_size != (uint32_t)sizeof(*ctx)) || (ctx->reserved0 != 0u)) {
        return STFS_BLK_ERR_BADARG;       /* 桥状态填错 ≠ 没接线：两个事实分开报 */
    }
    if (ctx->journal == NULL) {
        return STFS_BLK_ERR_NOT_WIRED;    /* 未接线就是红：70 据此一个簇都不放 */
    }
    rc = stfs_ea_footprint_encode(fp, links, &count);
    if (rc != STFS_OK) {
        return STFS_BLK_ERR_BADARG;       /* 记录本身非法：不落半条链 */
    }
    ctx->append_calls += 1u;
    rc = stfs_journal_payload_link_append_chain((stfs_journal_context_t *)ctx->journal,
                                                (stfs_cluster_t)ctx->log_cluster,
                                                links, count, slots);
    ctx->last_journal_status = rc;        /* 原始码留档（诊断用；不参与判定） */
    if (rc != STFS_OK) {
        return STFS_BLK_ERR_SINK;         /* 不拿 50 的码冒充 70 的码 */
    }
    return STFS_BLK_OK;
}


stfs_status_t stfs_ea_footprint_gaps(stfs_ea_footprint_ctx_t *ctx,
                                     uint8_t *head_scratch, uint32_t head_bytes,
                                     const uint8_t *states, uint64_t state_count,
                                     stfs_ea_footprint_gap_t *out, uint32_t out_cap,
                                     uint32_t *out_count) {
    stfs_journal_head_prefix_t head;
    stfs_journal_context_t    *jc;
    stfs_status_t              rc;
    uint32_t                   slot = 0u;
    uint32_t                   record = 0u;
    uint32_t                   count = 0u;
    uint8_t                    truncated = 0u;

    if ((out == NULL) || (out_count == NULL) || (head_scratch == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_count = 0u;
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((ctx->struct_size != (uint32_t)sizeof(*ctx)) || (ctx->reserved0 != 0u)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->journal == NULL) {
        return STFS_ERR_NOT_SUPPORTED;   /* 未接线：如实说「没这个能力」 */
    }
    jc = (stfs_journal_context_t *)ctx->journal;
    rc = stfs_journal_head_read(jc, (stfs_cluster_t)ctx->log_cluster, head_scratch, head_bytes,
                                &head);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 逐链走：与 scan 同一套边界规则（链在 tag 逆序处断开），但**只报没落地的段**。 */
    while (slot < head.entry_count) {
        stfs_ea_footprint_pending_t one;

        one.struct_size = (uint32_t)sizeof(one);
        rc = stfs_ea_footprint_chain_read(ctx, head_scratch, head_bytes, slot, states,
                                          state_count, &one);
        if (rc == STFS_ERR_NOT_FOUND) {
            slot += 1u;                  /* 树边 / 空槽 */
            continue;
        }
        if (rc != STFS_OK) {
            return rc;
        }
        /* 只报「解成完整脚印 且 这段归还可见地没落地 / 判不了」的链；
         * 已落地的（judged && pending == 0）不占恢复清单。 */
        if ((one.complete != 0u) &&
            ((one.judged == 0u) || (one.clusters_pending != 0u))) {
            if (count < out_cap) {
                out[count].struct_size = (uint32_t)sizeof(out[count]);
                out[count].record = record;
                out[count].first_cluster = one.old_lba;
                out[count].clusters = one.clusters;
                out[count].pending = one.clusters_pending;
                out[count].seq = one.seq;
                out[count].judged = one.judged;
                out[count].reserved0 = 0u;
                count += 1u;
            } else {
                truncated = 1u;
            }
        }
        record += 1u;
        slot = one.slot + one.links;
    }
    *out_count = count;
    return (truncated != 0u) ? STFS_ERR_BUFFER_TOO_SMALL : STFS_OK;
}

stfs_status_t stfs_ea_footprint_attach(stfs_ea_footprint_ctx_t *ctx, void *journal,
                                       uint64_t log_cluster) {
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->struct_size != (uint32_t)sizeof(*ctx) || ctx->reserved0 != 0u) {
        return STFS_ERR_INVALID_ARG;   /* 填错 ≠ 没接线 */
    }
    if (journal != NULL && log_cluster == 0u) {
        return STFS_ERR_INVALID_ARG;   /* 簇 0 是"无对象"哨兵，不是可写日志区 */
    }
    ctx->journal = journal;            /* NULL = 摘掉（合法状态，两侧各自如实报能力） */
    ctx->log_cluster = (journal != NULL) ? log_cluster : 0u;
    return STFS_OK;
}

stfs_status_t stfs_ea_footprint_wiring_init(void *wiring, uint32_t wiring_bytes,
                                            stfs_ea_footprint_ctx_t *ctx) {
    stfs_defrag_footprint_wiring_t *w;

    if ((wiring == NULL) || (ctx == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (wiring_bytes != (uint32_t)sizeof(stfs_defrag_footprint_wiring_t)) {
        return STFS_ERR_INVALID_ARG;      /* 尺寸不符 ⇒ 一字不写（调用方缓冲区保持原样） */
    }
    if (ctx->reserved0 != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    w = (stfs_defrag_footprint_wiring_t *)wiring;
    w->struct_size = (uint32_t)sizeof(*w);
    w->reserved0 = 0u;
    w->sink = ea_footprint_sink;
    w->sink_cookie = ctx;
    if (ctx->struct_size == 0u) {
        ctx->struct_size = (uint32_t)sizeof(*ctx);
    }
    return STFS_OK;
}

/* ==========================================================================
 * B10 回读端：把**盘上**的一条脚印链读回来，并回答「归还落地了吗」
 * ==========================================================================
 * 归口与写入端逐条同构（见文件头）：同时认识「50 的链接槽」与「70 的簇状态值域」
 * 的层只有本层。读路径**只**经 50 的公开面：
 *   stfs_journal_head_read()          —— 一次，取 entry_count（链要从槽 0 扫）
 *   stfs_journal_payload_link_read()  —— 逐槽，本层是它的**真实生产读取入口**
 * 绝不自己解析头记录/条目字节：那是 50 的格式（INV-4）。
 *
 * 为什么链的边界能自己判出来：50 §3c 规定链序 = 追加序 = 槽位单调递增，
 * 且 tag 在一条链内**严格递增**（解码侧同一判据）。于是"tag 不再增大"就是
 * "下一条链开始了"—— 本层据此断开，不会把下一条链的第一条吃进来。
 */

/* 状态值域对拍：本层同时认识 70 与 05 的头，宽度/取值漂移必须在这里红。 */
STFS_STATIC_ASSERT((uint32_t)STFS_CLUSTER_FREE == (uint32_t)STFS_EA_FP_STATE_FREE &&
                       (uint32_t)STFS_CLUSTER_DELAYED == (uint32_t)STFS_EA_FP_STATE_DELAYED &&
                       (uint32_t)STFS_CLUSTER_USED == (uint32_t)STFS_EA_FP_STATE_USED,
                   "70 的 stfs_cluster_state_t 必须与 05 回读端的状态值域同值");

static void fp_pending_zero(stfs_ea_footprint_pending_t *p) {
    p->slot = 0u;
    p->links = 0u;
    p->clusters_pending = 0u;
    p->seq = 0u;
    p->old_lba = STFS_CLUSTER_NONE;
    p->new_lba = STFS_CLUSTER_NONE;
    p->file_id = 0u;
    p->kind = 0u;
    p->clusters = 0u;
    p->complete = 0u;
    p->judged = 0u;
    p->landed = 0u;
    p->reserved1 = 0u;
}

/* old 段是否仍被占用：只有 USED 算"没落地"（DELAYED 已离开占用，见头注释）。 */
static void fp_judge_landing(stfs_ea_footprint_pending_t *p, const uint8_t *states,
                             uint64_t state_count) {
    uint64_t i;

    p->clusters_pending = 0u;
    p->judged = 0u;
    p->landed = 0u;
    if ((states == NULL) || (state_count == 0u)) {
        return; /* 没给状态表 ⇒ 不判（宁可"不知道"，不给假结论） */
    }
    if ((p->clusters == 0u) || (p->old_lba == STFS_CLUSTER_NONE)) {
        return;
    }
    /* 覆盖性判定写成"减"的形态，避免 old_lba + clusters 溢出把区间判成"覆盖到了"。 */
    if (p->old_lba > state_count) {
        return;
    }
    if ((uint64_t)p->clusters > (state_count - p->old_lba)) {
        return;
    }
    p->judged = 1u;
    for (i = 0u; i < (uint64_t)p->clusters; ++i) {
        if (states[p->old_lba + i] == (uint8_t)STFS_EA_FP_STATE_USED) {
            p->clusters_pending += 1u;
        }
    }
    p->landed = (p->clusters_pending == 0u) ? 1u : 0u;
}

stfs_status_t stfs_ea_footprint_chain_read(stfs_ea_footprint_ctx_t *ctx,
                                           uint8_t *head_scratch, uint32_t head_bytes,
                                           uint32_t slot,
                                           const uint8_t *states, uint64_t state_count,
                                           stfs_ea_footprint_pending_t *out) {
    stfs_journal_payload_link_t links[STFS_EA_FOOTPRINT_LINK_MAX];
    stfs_journal_head_prefix_t  head;
    stfs_defrag_footprint_t     fp;
    stfs_journal_context_t     *jc;
    stfs_status_t               rc;
    uint32_t                    n = 0u;
    uint32_t                    last_tag = 0u;
    uint32_t                    s;
    uint8_t                     ok = 0u;

    if ((out == NULL) || (head_scratch == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    fp_pending_zero(out);
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((ctx->struct_size != (uint32_t)sizeof(*ctx)) || (ctx->reserved0 != 0u)) {
        return STFS_ERR_INVALID_ARG;      /* 桥状态填错 ≠ 没接线（两个事实分开报） */
    }
    if (ctx->journal == NULL) {
        return STFS_ERR_NOT_SUPPORTED;    /* 未接线：如实说"没有这个能力" */
    }
    jc = (stfs_journal_context_t *)ctx->journal;

    rc = stfs_journal_head_read(jc, (stfs_cluster_t)ctx->log_cluster, head_scratch, head_bytes,
                                &head);
    if (rc != STFS_OK) {
        return rc;                        /* 头读不回来 ⇒ 上浮（这里不猜"大概没有链"） */
    }
    if (slot >= head.entry_count) {
        return STFS_ERR_NOT_FOUND;        /* 槽位超出已用条目 ⇒ 这个槽没有脚印 */
    }

    for (s = slot; (s < head.entry_count) && (n < (uint32_t)STFS_EA_FOOTPRINT_LINK_MAX); ++s) {
        stfs_journal_payload_link_t lk;

        rc = stfs_journal_payload_link_read(jc, (stfs_cluster_t)ctx->log_cluster, head_scratch,
                                           head_bytes, s, &lk);
        if (rc != STFS_OK) {
            break;                        /* 不是链接条目（树边）⇒ 链到此为止 */
        }
        if ((n > 0u) && (lk.tag <= last_tag)) {
            break;                        /* 下一条链开始了（tag 回到 1）⇒ 不吃它 */
        }
        links[n] = lk;
        last_tag = lk.tag;
        n += 1u;
    }
    if (n == 0u) {
        return STFS_ERR_NOT_FOUND;        /* 槽在，但不是链首 */
    }

    out->slot = slot;
    out->links = n;
    rc = stfs_ea_footprint_decode(links, n, &fp, &ok);
    if (rc != STFS_OK) {
        /* 读到了、但这条链**不是本层落的**（零槽/未知标签/逆序）：不是错误码，是事实。
         * 字段保持"未落"的初值；complete = 0 就是这个事实的表述。 */
        return STFS_OK;
    }
    if (ok == 0u) {
        return STFS_OK;                   /* 链不完整（缺必有槽）⇒ 同一句话：读不懂 */
    }
    out->seq = fp.seq;
    out->old_lba = fp.old_lba;
    out->new_lba = fp.new_lba;
    out->file_id = fp.file_id;
    out->kind = fp.kind;
    out->clusters = fp.clusters;
    out->complete = 1u;
    fp_judge_landing(out, states, state_count);
    return STFS_OK;
}

stfs_status_t stfs_ea_footprint_pending_scan(stfs_ea_footprint_ctx_t *ctx,
                                             uint8_t *head_scratch, uint32_t head_bytes,
                                             const uint8_t *states, uint64_t state_count,
                                             stfs_ea_footprint_pending_t *out, uint32_t out_cap,
                                             uint32_t *out_count) {
    stfs_journal_head_prefix_t head;
    stfs_journal_context_t    *jc;
    stfs_status_t              rc;
    uint32_t                   slot = 0u;
    uint32_t                   count = 0u;
    uint8_t                    truncated = 0u;

    if ((out == NULL) || (out_count == NULL) || (head_scratch == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_count = 0u;
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((ctx->struct_size != (uint32_t)sizeof(*ctx)) || (ctx->reserved0 != 0u)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->journal == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    jc = (stfs_journal_context_t *)ctx->journal;

    rc = stfs_journal_head_read(jc, (stfs_cluster_t)ctx->log_cluster, head_scratch, head_bytes,
                                &head);
    if (rc != STFS_OK) {
        return rc;
    }

    while (slot < head.entry_count) {
        stfs_ea_footprint_pending_t one;

        one.struct_size = (uint32_t)sizeof(one);
        rc = stfs_ea_footprint_chain_read(ctx, head_scratch, head_bytes, slot, states,
                                         state_count, &one);
        if (rc == STFS_ERR_NOT_FOUND) {
            slot += 1u;                   /* 树边 / 空槽：跳过一格，继续找链首 */
            continue;
        }
        if (rc != STFS_OK) {
            return rc;
        }
        if (count < out_cap) {
            out[count] = one;
            count += 1u;
        } else {
            truncated = 1u;               /* 容量不够也继续数：好让调用方知道"还有" */
        }
        /* 跳过本条链占掉的槽位（links >= 1，必然前进，不会死循环）。 */
        slot = one.slot + one.links;
    }

    *out_count = count;
    return (truncated != 0u) ? STFS_ERR_BUFFER_TOO_SMALL : STFS_OK;
}