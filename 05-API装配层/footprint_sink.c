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
#include "meta.h"       /* 40 的挂载上下文 + alloc_walk（归属探针 / 占用率实测） */
#include "journal.h"
#include "stfs_block_alloc.h"
#include "stfs_api_assembly_internal.h"  /* 包内 SPI：挂载布局适配器 ea_host_alloc_ctx_t */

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


/* 恢复清单的实现已移到文件末尾（它要用到三态判定的内部函数，见 `stfs_ea_footprint_gaps`）。 */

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
    p->clusters_stale = 0u;
    p->clusters_unverified = 0u;
    p->complete = 0u;
    p->judged = 0u;
    p->landed = 0u;
    p->stale = 0u;
    p->ownership = (uint8_t)STFS_EA_FP_OWNERSHIP_UNJUDGED;
    p->reserved1 = 0u;
    p->reserved2 = 0u;
}

/* --------------------------------------------------------------------------
 * 归属查询：**唯一**入口（没给 / 填错 / 答不上来 ⇒ 一律"未知"）
 * --------------------------------------------------------------------------
 * 三件事都回 0 = 未知，而**绝不**回"像是我"：
 *   · `probe == NULL` —— 调用方没接线，本层不许假设"大概还是我的"；
 *   · `struct_size` 不符 —— 按错的布局解释别人的回调就是未定义行为；
 *   · 回调非 OK 或回 0 —— 40 侧答不上来（没人认领 / 多主体共享 / 枚举不完整）。
 * 为什么错误不向上浮：这是一次**判定**，不是一次操作。判不了的正确表达是
 * "不知道"（保守不重放），把它变成整条扫描的失败会让别的记录也一起丢掉。
 */
static uint32_t fp_owner_lookup(const stfs_ea_fp_owner_probe_t *probe, uint64_t cluster,
                                uint64_t *out_owner) {
    uint64_t got = 0u;

    if ((probe == NULL) || (probe->query == NULL)) {
        return 0u;
    }
    if ((probe->struct_size != (uint32_t)sizeof(*probe)) || (probe->reserved0 != 0u)) {
        return 0u;
    }
    if (probe->query(probe->cookie, (stfs_cluster_t)cluster, &got) != STFS_OK) {
        return 0u;
    }
    if (got == 0u) {
        return 0u;                    /* 0 = 未知（见 footprint_internal.h 的探针契约） */
    }
    *out_owner = got;
    return 1u;
}

/** 一段可安全重放（或可回收）的连续簇：由判据产出，由清单/统计消费。 */
typedef void (*fp_run_fn)(void *cookie, uint64_t first, uint32_t count);

/* --------------------------------------------------------------------------
 * 按 kind 分派判据（70 的 kind 值域：0/1 = 搬动面，4 = 归还，5 = 抢占）
 * --------------------------------------------------------------------------
 * 为什么必须分：defrag_impl() 第 ② 步先要求「实测偏移已经指向 new_lba」，第 ⑤ 步才释放
 * 旧块 ⇒ 走到释放那一刻，映射已指向新块，旧块在归属面上**没有任何主体**。回收面判
 * 「这簇本身归谁」是对的；搬动面若照抄，判词必然落到 unverified ⇒ 已落地的搬动永远
 * 不重放 ⇒ 旧块永远泄漏（安全，但回收不了）。搬动面改判**新块**，理由与三态见
 * footprint_internal.h 文件上方。同一份探针就够，不新增结构。
 */
static uint8_t fp_kind_is_move(uint32_t kind) {
    return (kind <= (uint32_t)STFS_FP_KIND_MOVE_BOOTABLE) ? 1u : 0u;
}

/* old 段是否被状态表完整覆盖：两种判据**共用**的前置闸门（覆盖不到 ⇒ 不判，不猜）。 */
static uint8_t fp_old_range_covered(const stfs_ea_footprint_pending_t *p,
                                    const uint8_t *states, uint64_t state_count) {
    if ((states == NULL) || (state_count == 0u)) {
        return 0u;
    }
    if ((p->clusters == 0u) || (p->old_lba == STFS_CLUSTER_NONE)) {
        return 0u;
    }
    /* 覆盖性判定写成「减」的形态，避免 old_lba + clusters 溢出把区间判成「覆盖到了」。 */
    if (p->old_lba > state_count) {
        return 0u;
    }
    if ((uint64_t)p->clusters > (state_count - p->old_lba)) {
        return 0u;
    }
    return 1u;
}

/* 搬动面的**记录级**判词（新块判据；见 fp_scan_move）。 */
typedef enum fp_move_verdict {
    FP_MOVE_UNDECIDED  = 0,  /* 判不了：状态表没覆盖 old 段（不猜） */
    FP_MOVE_LANDED     = 1,  /* new_lba 归我 ⇒ 已落地 ⇒ 旧块可回收 */
    FP_MOVE_NOT_LANDED = 2,  /* old_lba 仍归我 ⇒ 没落地 ⇒ 什么都不做 */
    FP_MOVE_STALE      = 3,  /* 至少一个**确知**是别人的 ⇒ stale，绝不重放 */
    FP_MOVE_UNKNOWN    = 4   /* 两个都问不出来 ⇒ 保守，绝不重放 */
} fp_move_verdict_t;

/* --------------------------------------------------------------------------
 * 搬动面：**新块**判据（记录级）+ 旧段里「可回收」的连续簇（段级）
 * --------------------------------------------------------------------------
 * 已落地（new_lba 归我）⇒ 旧块是垃圾 ⇒ 按簇发「USED 且未归别人」的段；
 * 没落地（old_lba 仍归我）⇒ 文件还住在旧块上 ⇒ **一条都不发**；
 * 至少一个确知是别人的 ⇒ stale；两个都问不出来 ⇒ 保守（USED 的旧簇记 unverified）。
 * 一条不可让的细则：已落地、但某个旧簇已归**别人** ⇒ 那个簇一个都不发
 * （「已经回收过、并且已经被重新分配」≠「可以再回收一次」，再放一次就是放走别人的数据）。
 * 返回记录级判词；三个计数与回收面同形（pending / stale / unverified）。
 */
static fp_move_verdict_t fp_scan_move(const stfs_ea_footprint_pending_t *p,
                                      const uint8_t *states, uint64_t state_count,
                                      const stfs_ea_fp_owner_probe_t *probe,
                                      fp_run_fn on_run, void *cookie,
                                      uint32_t *out_pending, uint32_t *out_stale,
                                      uint32_t *out_unverified) {
    uint64_t new_owner = 0u;
    uint64_t old_owner = 0u;
    uint8_t  new_known;
    uint8_t  old_known;
    uint64_t i;
    uint64_t run_first = 0u;
    uint32_t run_len = 0u;

    *out_pending = 0u;
    *out_stale = 0u;
    *out_unverified = 0u;
    if (fp_old_range_covered(p, states, state_count) == 0u) {
        return FP_MOVE_UNDECIDED;
    }
    if ((p->file_id == 0u) || (p->new_lba == STFS_CLUSTER_NONE)) {
        /* 身份未知 / 没有新块：新块判据问不出来 ⇒ 保守（USED 的旧簇全部记 unverified）。 */
        for (i = 0u; i < (uint64_t)p->clusters; ++i) {
            if (states[p->old_lba + i] == (uint8_t)STFS_EA_FP_STATE_USED) {
                *out_unverified += 1u;
            }
        }
        return FP_MOVE_UNKNOWN;
    }
    new_known = fp_owner_lookup(probe, p->new_lba, &new_owner);
    old_known = fp_owner_lookup(probe, p->old_lba, &old_owner);

    if ((new_known != 0u) && (new_owner == p->file_id)) {
        /* ① 已落地：旧块可回收。逐簇发段，别人的簇一律不发。 */
        for (i = 0u; i < (uint64_t)p->clusters; ++i) {
            uint64_t cluster = p->old_lba + i;
            uint64_t owner = 0u;
            uint8_t reclaimable = 0u;

            if (states[cluster] == (uint8_t)STFS_EA_FP_STATE_USED) {
                if ((fp_owner_lookup(probe, cluster, &owner) != 0u) &&
                    (owner != p->file_id)) {
                    *out_stale += 1u;      /* 已回收且已重新分配：再放一次就是毁数据 */
                } else {
                    *out_pending += 1u;
                    reclaimable = 1u;
                }
            }
            if (reclaimable != 0u) {
                if (run_len == 0u) {
                    run_first = cluster;
                }
                run_len += 1u;
            } else if (run_len != 0u) {
                if (on_run != NULL) {
                    on_run(cookie, run_first, run_len);
                }
                run_len = 0u;
            }
        }
        if ((run_len != 0u) && (on_run != NULL)) {
            on_run(cookie, run_first, run_len);
        }
        return FP_MOVE_LANDED;
    }
    if ((old_known != 0u) && (old_owner == p->file_id)) {
        return FP_MOVE_NOT_LANDED;          /* 文件还住在旧块上：什么都不做 */
    }
    if ((new_known != 0u) || (old_known != 0u)) {
        return FP_MOVE_STALE;               /* 至少一个确知是别人的 ⇒ stale */
    }
    for (i = 0u; i < (uint64_t)p->clusters; ++i) {
        if (states[p->old_lba + i] == (uint8_t)STFS_EA_FP_STATE_USED) {
            *out_unverified += 1u;
        }
    }
    return FP_MOVE_UNKNOWN;
}

/* --------------------------------------------------------------------------
 * 逐簇三态判定（old 段）：USED + 归我 ⇒ 可重放；USED + 归别人 ⇒ stale；
 * USED + 不知道 ⇒ 保守。**DELAYED 仍算落地**（它已离开占用，见头注释）。
 * --------------------------------------------------------------------------
 * 为什么还要发"段"：一条脚印的 old 段可能**部分**还归自己、部分已归别人
 * （危害序列里 B 只拿到其中几个簇就是这种形态）。按整条记录重放会把别人的簇
 * 一起放走 —— 所以**可重放的粒度必须是段**，不是记录。
 *
 * 返回 1 = 状态表覆盖了整段（judged）；0 = 判不了（此时不分类、不发段）。
 * `on_run` 为 NULL 时只出计数（回读端要的是计数，恢复清单要的是段）。
 */
static uint8_t fp_scan_ours(const stfs_ea_footprint_pending_t *p, const uint8_t *states,
                            uint64_t state_count, const stfs_ea_fp_owner_probe_t *probe,
                            fp_run_fn on_run, void *cookie,
                            uint32_t *out_pending, uint32_t *out_stale,
                            uint32_t *out_unverified) {
    uint64_t i;
    uint64_t run_first = 0u;
    uint32_t run_len = 0u;

    *out_pending = 0u;
    *out_stale = 0u;
    *out_unverified = 0u;
    if (fp_old_range_covered(p, states, state_count) == 0u) {
        return 0u;                    /* 没给状态表 / 区间没覆盖 ⇒ 不判（宁可「不知道」，不给假结论） */
    }
    for (i = 0u; i < (uint64_t)p->clusters; ++i) {
        uint64_t cluster = p->old_lba + i;
        uint64_t owner = 0u;
        uint8_t ours = 0u;

        if (states[cluster] == (uint8_t)STFS_EA_FP_STATE_USED) {
            /* 身份未知的脚印（file_id == 0）**不可能**被确认：没有可比的数 ⇒ 未知。 */
            if ((p->file_id != 0u) && (fp_owner_lookup(probe, cluster, &owner) != 0u)) {
                if (owner == p->file_id) {
                    *out_pending += 1u;
                    ours = 1u;
                } else {
                    *out_stale += 1u;      /* 已被别人用了：这条脚印 stale */
                }
            } else {
                *out_unverified += 1u;     /* 探针没给 / 答不上来 / 脚印没身份 */
            }
        }
        if (ours != 0u) {
            if (run_len == 0u) {
                run_first = cluster;
            }
            run_len += 1u;
        } else if (run_len != 0u) {
            if (on_run != NULL) {
                on_run(cookie, run_first, run_len);
            }
            run_len = 0u;
        }
    }
    if ((run_len != 0u) && (on_run != NULL)) {
        on_run(cookie, run_first, run_len);
    }
    return 1u;
}

/* 回收面（kind = 4/5）的落地判定（三态，见 footprint_internal.h 文件上方）。 */
static void fp_judge_release(stfs_ea_footprint_pending_t *p, const uint8_t *states,
                             uint64_t state_count, const stfs_ea_fp_owner_probe_t *probe) {
    p->clusters_pending = 0u;
    p->clusters_stale = 0u;
    p->clusters_unverified = 0u;
    p->judged = 0u;
    p->landed = 0u;
    p->stale = 0u;
    p->ownership = (uint8_t)STFS_EA_FP_OWNERSHIP_UNJUDGED;
    p->judged = fp_scan_ours(p, states, state_count, probe, NULL, NULL,
                             &p->clusters_pending, &p->clusters_stale,
                             &p->clusters_unverified);
    if (p->judged == 0u) {
        return;
    }
    if (p->clusters_stale != 0u) {
        p->stale = 1u;                       /* "确知是别人的"优先于"不知道" */
        p->ownership = (uint8_t)STFS_EA_FP_OWNERSHIP_FOREIGN;
    } else if (p->clusters_unverified != 0u) {
        p->ownership = (uint8_t)STFS_EA_FP_OWNERSHIP_UNVERIFIED;
    } else if (p->clusters_pending != 0u) {
        p->ownership = (uint8_t)STFS_EA_FP_OWNERSHIP_OURS;
    }
    /* landed 的含义仍是"整段一个占用都不剩"：归别人也是"还占着"，只是**不是我的工作**。
     * 读法（消费者先看 judged，再看 landed，再看 ownership）：
     *   judged == 0                       ⇒ 判不了（ownership 保持 UNJUDGED）；
     *   judged == 1 && landed == 1        ⇒ 已落地，什么都不用做；
     *   landed == 0 && pending == 0       ⇒ 有簇还占着但**不是我的**：FOREIGN ⇒ 归别人，
     *                                       UNVERIFIED ⇒ 不知道 —— 两者都绝不重放。 */
    p->landed = ((p->clusters_pending == 0u) && (p->clusters_stale == 0u) &&
                 (p->clusters_unverified == 0u)) ? 1u : 0u;
}

/* --------------------------------------------------------------------------
 * 判据分派：**唯一**入口（两种 kind 过同一道闸门，只按 kind 换判据）
 * --------------------------------------------------------------------------
 * 回收面（kind = 4/5）⇒ fp_judge_release：判「这簇本身现在归谁」；
 * 搬动面（kind = 0/1）⇒ fp_scan_move：判**新块**（已落地 / 没落地 / stale / 不知道）。
 * 两条判据的产出填**同一组**字段，消费侧先看 kind 再读字段，不需要第二套结构。
 */
static void fp_judge_landing(stfs_ea_footprint_pending_t *p, const uint8_t *states,
                             uint64_t state_count, const stfs_ea_fp_owner_probe_t *probe) {
    uint32_t pend = 0u;
    uint32_t stale = 0u;
    uint32_t unv = 0u;
    fp_move_verdict_t verdict;

    if (fp_kind_is_move(p->kind) == 0u) {
        fp_judge_release(p, states, state_count, probe);
        return;
    }
    p->clusters_pending = 0u;
    p->clusters_stale = 0u;
    p->clusters_unverified = 0u;
    p->judged = 0u;
    p->landed = 0u;
    p->stale = 0u;
    p->ownership = (uint8_t)STFS_EA_FP_OWNERSHIP_UNJUDGED;
    verdict = fp_scan_move(p, states, state_count, probe, NULL, NULL, &pend, &stale, &unv);
    p->clusters_pending = pend;
    p->clusters_stale = stale;
    p->clusters_unverified = unv;
    switch (verdict) {
    case FP_MOVE_LANDED:
        /* 搬动已落地 ⇒ 旧块可回收（pending 就是可回收的旧簇数）。
         * 旧簇里若已归**别人**（已回收并被重新分配）⇒ 这个簇绝不发 ⇒ 记录按 stale 记。 */
        p->judged = 1u;
        p->stale = (uint8_t)((stale != 0u) ? 1u : 0u);
        p->ownership = (uint8_t)((stale != 0u) ? STFS_EA_FP_OWNERSHIP_FOREIGN
                                               : STFS_EA_FP_OWNERSHIP_OURS);
        /* 旧块一个 USED 都不剩 ⇒ 回收早做完了 ⇒ landed = 1（什么都不用做）。 */
        p->landed = (uint8_t)(((pend == 0u) && (stale == 0u)) ? 1u : 0u);
        break;
    case FP_MOVE_NOT_LANDED:
        /* 旧块仍归我 ⇒ 文件还住在旧块上 ⇒ 什么都不做（回收它就是毁数据）。
         * 这是**判完了的**结论，不是「不知道」：所以有独立取值，不混进 UNVERIFIED。 */
        p->judged = 1u;
        p->ownership = (uint8_t)STFS_EA_FP_OWNERSHIP_NOT_LANDED;
        break;
    case FP_MOVE_STALE:
        p->judged = 1u;
        p->stale = 1u;
        p->ownership = (uint8_t)STFS_EA_FP_OWNERSHIP_FOREIGN;
        break;
    case FP_MOVE_UNKNOWN:
        p->judged = 1u;
        p->ownership = (uint8_t)STFS_EA_FP_OWNERSHIP_UNVERIFIED;
        break;
    default:
        break;                         /* UNDECIDED：judged 保持 0（不判，不猜） */
    }
}

stfs_status_t stfs_ea_footprint_chain_read(stfs_ea_footprint_ctx_t *ctx,
                                           uint8_t *head_scratch, uint32_t head_bytes,
                                           uint32_t slot,
                                           const uint8_t *states, uint64_t state_count,
                                           const stfs_ea_fp_owner_probe_t *probe,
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
    fp_judge_landing(out, states, state_count, probe);
    return STFS_OK;
}

stfs_status_t stfs_ea_footprint_pending_scan(stfs_ea_footprint_ctx_t *ctx,
                                             uint8_t *head_scratch, uint32_t head_bytes,
                                             const uint8_t *states, uint64_t state_count,
                                             const stfs_ea_fp_owner_probe_t *probe,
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
                                         state_count, probe, &one);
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

/* ==========================================================================
 * 恢复清单（B10 回读端 → 恢复驱动）：**只发可安全重放的段**
 * ==========================================================================
 * 与旧形态的差别（2026-12-14，见 footprint_internal.h 文件上方三态说明）：
 *   · 旧：一条记录 = 一个区间，判据只有"这段是不是 USED" ⇒ **归别人的簇也被发出去**，
 *     恢复驱动照着整段重放就把别人的数据放走了（危害报告 §4.4 的失效序列）；
 *   · 新：一条记录 → **若干段**，每段里的每个簇都确认「USED 且归脚印身份」。
 *     归别人（stale）/ 归属未知（unverified）/ 判不了（unjudged）的簇**一个都不发**，
 *     只记进 stats —— 恢复清单是"可以照着做的工单"，不是"看到的一切"。
 * 为什么"判不了"也不发：judged == 0 的记录以前会被摆进清单（消费侧得自己看 judged），
 * 而这张表的消费者是**重放驱动**：把"不知道"和"要做"混在一张表里，迟早有人照着后者
 * 去重放前者。判不了的证据在 `pending_scan`（它照旧一条不漏），清单只管工单。
 *
 * 两遍扫描的代价（诚实登记）：`chain_read` 内部已经判过一遍（出计数），这里再判一遍
 * 才能把"段"发出来（本层不分配，装不下任意长度的段表）。因此探针契约里写明
 * **必须是纯查询**；两次答案不同就等于"边判边改"，清单会自相矛盾。
 */
typedef struct fp_gap_emit {
    stfs_ea_footprint_gap_t *out;
    uint32_t                 cap;
    uint32_t                 count;
    uint32_t                 record;
    uint64_t                 seq;
    uint32_t                 kind;
    uint64_t                 new_cluster;
    uint8_t                  truncated;
} fp_gap_emit_t;

static void fp_gap_on_run(void *cookie, uint64_t first, uint32_t count) {
    fp_gap_emit_t *e = (fp_gap_emit_t *)cookie;

    if (e->count < e->cap) {
        stfs_ea_footprint_gap_t *g = &e->out[e->count];

        g->struct_size = (uint32_t)sizeof(*g);
        g->record = e->record;
        g->first_cluster = first;
        g->clusters = count;
        g->pending = count;              /* 段内每个簇都确认"USED 且归我" ⇒ 全段可重放 */
        g->seq = e->seq;
        g->judged = 1u;                  /* 判不了的记录不进本表（见上） */
        g->kind = e->kind;
        g->new_cluster = e->new_cluster;
        g->reserved0 = 0u;
        e->count += 1u;
    } else {
        e->truncated = 1u;               /* 容量不够：继续数，**绝不静默截断** */
    }
}

static void fp_gap_stats_zero(stfs_ea_footprint_gap_stats_t *s) {
    s->records = 0u;
    s->emitted = 0u;
    s->stale_records = 0u;
    s->unverified_records = 0u;
    s->unjudged_records = 0u;
    s->landed_records = 0u;
    s->stale_clusters = 0u;
    s->unverified_clusters = 0u;
    s->not_landed_records = 0u;
}

stfs_status_t stfs_ea_footprint_gaps(stfs_ea_footprint_ctx_t *ctx,
                                     uint8_t *head_scratch, uint32_t head_bytes,
                                     const uint8_t *states, uint64_t state_count,
                                     const stfs_ea_fp_owner_probe_t *probe,
                                     stfs_ea_footprint_gap_t *out, uint32_t out_cap,
                                     uint32_t *out_count,
                                     stfs_ea_footprint_gap_stats_t *out_stats) {
    stfs_journal_head_prefix_t head;
    stfs_journal_context_t    *jc;
    stfs_status_t              rc;
    uint32_t                   slot = 0u;
    uint32_t                   record = 0u;
    fp_gap_emit_t              emit;

    if ((out == NULL) || (out_count == NULL) || (head_scratch == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_count = 0u;
    if (out_stats != NULL) {
        if (out_stats->struct_size != (uint32_t)sizeof(*out_stats)) {
            return STFS_ERR_STRUCT_SIZE_INVALID;   /* 不按错的布局写调用方内存 */
        }
        fp_gap_stats_zero(out_stats);
    }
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

    emit.out = out;
    emit.cap = out_cap;
    emit.count = 0u;
    emit.record = 0u;
    emit.seq = 0u;
    emit.kind = 0u;
    emit.new_cluster = STFS_CLUSTER_NONE;
    emit.truncated = 0u;

    /* 逐链走：与 scan 同一套边界规则（链在 tag 逆序处断开），但只发**可重放的段**。 */
    while (slot < head.entry_count) {
        stfs_ea_footprint_pending_t one;
        uint32_t pend = 0u;
        uint32_t stale = 0u;
        uint32_t unv = 0u;

        one.struct_size = (uint32_t)sizeof(one);
        rc = stfs_ea_footprint_chain_read(ctx, head_scratch, head_bytes, slot, states,
                                          state_count, probe, &one);
        if (rc == STFS_ERR_NOT_FOUND) {
            slot += 1u;                  /* 树边 / 空槽 */
            continue;
        }
        if (rc != STFS_OK) {
            return rc;
        }
        if (one.complete != 0u) {
            if (out_stats != NULL) {
                out_stats->records += 1u;
            }
            if (one.judged == 0u) {
                if (out_stats != NULL) {
                    out_stats->unjudged_records += 1u;   /* 判不了：不进清单，只计数 */
                }
            } else {
                /* 第二遍（出段）：统计与清单**来自同一次分类**，两者不会互相打架。
                 * 判据按 kind 分派（搬动面判新块、回收面判簇本身），但**出口是同一张表**：
                 * 消费侧先看 gap.kind / gap.new_cluster，再读 first_cluster / clusters。 */
                fp_move_verdict_t verdict = FP_MOVE_UNDECIDED;

                emit.record = record;
                emit.seq = one.seq;
                emit.kind = one.kind;
                emit.new_cluster = one.new_lba;
                if (fp_kind_is_move(one.kind) != 0u) {
                    verdict = fp_scan_move(&one, states, state_count, probe, fp_gap_on_run,
                                           &emit, &pend, &stale, &unv);
                } else {
                    (void)fp_scan_ours(&one, states, state_count, probe, fp_gap_on_run,
                                       &emit, &pend, &stale, &unv);
                }
                if (out_stats != NULL) {
                    /* 记录级的 stale / unverified 有两种来源：簇级（旧段里有别人的 / 查不出来）
                     * 与搬动面的记录级判词（新块已归别人 / 两个都问不出来）。两者都记，
                     * 但**同一条记录只记一次**。 */
                    uint8_t rec_stale = (uint8_t)(((stale != 0u) ||
                                                   (verdict == FP_MOVE_STALE)) ? 1u : 0u);
                    uint8_t rec_unv = (uint8_t)(((unv != 0u) ||
                                                 (verdict == FP_MOVE_UNKNOWN)) ? 1u : 0u);

                    if (rec_stale != 0u) {
                        out_stats->stale_records += 1u;
                    }
                    if (stale != 0u) {
                        out_stats->stale_clusters += stale;
                    }
                    if (rec_unv != 0u) {
                        out_stats->unverified_records += 1u;
                    }
                    if (unv != 0u) {
                        out_stats->unverified_clusters += unv;
                    }
                    if (verdict == FP_MOVE_NOT_LANDED) {
                        /* 搬动没落地：判完了的「什么都不做」，既不是可重放也不是 stale。 */
                        out_stats->not_landed_records += 1u;
                    }
                    if ((pend == 0u) && (stale == 0u) && (unv == 0u) &&
                        ((verdict == FP_MOVE_LANDED) || (verdict == FP_MOVE_UNDECIDED))) {
                        out_stats->landed_records += 1u;
                    }
                }
            }
        }
        record += 1u;
        slot = one.slot + one.links;
    }

    *out_count = emit.count;
    if (out_stats != NULL) {
        out_stats->emitted = emit.count;
    }
    return (emit.truncated != 0u) ? STFS_ERR_BUFFER_TOO_SMALL : STFS_OK;
}

/*
 * 归还桥：C5 宿主分配通道 / WP2.1 冷却归还 / P4 脚印接线（2026-12-14 从 assembly.c 搬来）
 * ============================================================================
 * 为什么整族住在本文件：这三面是**同一条桥** ——
 *   · C5 把「调用方的宿主分配回调」翻成 40 的 `mctx->host` 面；
 *   · WP2.1 把 70 的冷却闸门接进**主释放路径**（唯一同时握有实测值与 40 镜像的地方）；
 *   · P4 在这条路径的**同一个点**上登记脚印（best-effort，默认关）。
 * 脚印的落地面（sink/encode/decode/回读端）本来就在本文件 ⇒ 归还桥与它同址，
 * 「一条归还」从判词到脚印登记不再跨两个编译单元。
 *
 * 纪律（搬家时一字未改，只改了本段注释与 install 里的一个宏引用）：
 *   · 开关 `g_footprint_wire` 默认 0：**关时一个字节不写、一次函数不调**；
 *   · 本文件仍无宿主头、无分配、无 libc（与 assembly.c 同风格，可 freestanding 编译）。
 */

/* --- C5：写路径宿主分配回调通道（API v1.6.0 / MINOR）--------------------------
 * 缺口：40 的 `mctx.host` 三回调是**写路径唯一出口**，而经**公开 API** 打开卷的消费者
 * 此前无处提供它们 ⇒ 只能读、不能写。本层把 API 通道转成 40 的回调面：
 *   - `host_alloc == NULL` ⇒ 只读挂载（合法：不给分配器就没有写路径）；
 *   - 给了但**不完整**（缺 alloc/free）或 `struct_size` 不足 ⇒ `INVALID_ARG`
 *     （**fail-closed**：绝不静默降级成只读）；
 *   - 适配器存**调用方存储的尾部**（零全局、零分配；沿用"存储由调用方给"）。
 * 纪律：本层**不自建分配器**（分配器唯一所有者是包 70）。 */

static stfs_status_t ea_ha_alloc(void *cookie, uint32_t count, uint32_t purpose,
                                 stfs_cluster_t *out_cluster)
{
    ea_host_alloc_ctx_t *h = (ea_host_alloc_ctx_t *)cookie;
    const stfs_host_alloc_fns_t *f = h->fns;
    stfs_status_t rc = f->alloc_clusters(f->cookie, count, purpose, out_cluster);

    /* WP2.1：冷却闸门的**实测面**（自上次成功发簇以来的空置时长）。
     * ⚠️ 整段被 `cooling_on` 包住 ⇒ 开关=0 时**一次都不执行**，连 now_ns 都不多调
     * 一次：这是"开关=0 与改前逐字等价"在这条热路径上的落点。 */
    if (h->cooling_on != 0u && rc == STFS_OK && f->now_ns != NULL) {
        int64_t now = f->now_ns(f->cookie);

        if (now > 0) { h->last_alloc_ns = (uint64_t)now; }
    }
    return rc;
}


/* task-152 L4：**近放置**的转发（与 `ea_ha_alloc` 同形 —— 这里的 cookie 是适配器块，
 * 不是宿主 cookie；直接赋值会把 `ea_host_alloc_ctx_t *` 递给期望 `STFS_WIN_DEV *` 的回调）。 */
static stfs_status_t ea_ha_alloc_clusters_near(void *cookie, uint32_t count, uint32_t purpose,
                                               stfs_cluster_t near_cluster,
                                               uint64_t max_distance,
                                               stfs_cluster_t *out_cluster,
                                               uint8_t *out_adopted)
{
    const stfs_host_alloc_fns_t *f = ((ea_host_alloc_ctx_t *)cookie)->fns;

    return f->alloc_clusters_near(f->cookie, count, purpose, near_cluster, max_distance,
                                  out_cluster, out_adopted);
}

static stfs_status_t ea_ha_free_clusters(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    const stfs_host_alloc_fns_t *f = ((ea_host_alloc_ctx_t *)cookie)->fns;
    return f->free_clusters(f->cookie, cluster, count);
}

static int64_t ea_ha_now_ns(void *cookie)
{
    const ea_host_alloc_ctx_t *h = (const ea_host_alloc_ctx_t *)cookie;
    return (h->fns->now_ns != NULL) ? h->fns->now_ns(h->fns->cookie) : 0;
}

/** v1.23.0 ⑪-1/⑪-2：**可选**回报面的两个转发（NULL = 如实说不知道）。
 *  为什么必须有这两条：它们此前只能经 40 的 `stfs_meta_host_fns_t` 传进来 ——
 *  那要求集成层 `#include "meta.h"`，正是"驱动零包内头"的最后一笔。
 *  ⚠️ 返回值**原样透传**：`NOT_SUPPORTED` 是"不知道"，不是"全空闲/零已用"。 */
static stfs_status_t ea_ha_space_used(void *cookie, uint64_t *out_used_bytes,
                                      uint64_t *out_emergency_used_bytes)
{
    const ea_host_alloc_ctx_t *h = (const ea_host_alloc_ctx_t *)cookie;
    /* 兼容口径：旧调用方按旧 `struct_size` 自述 ⇒ 尾部两字段**不读**（等同 NULL）。 */
    if (h->fns->struct_size < (uint32_t)sizeof(stfs_host_alloc_fns_t) ||
        h->fns->space_used == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    return h->fns->space_used(h->fns->cookie, out_used_bytes, out_emergency_used_bytes);
}
static stfs_status_t ea_ha_query_states(void *cookie, uint64_t first_cluster, uint32_t count,
                                        uint8_t *out_states)
{
    const ea_host_alloc_ctx_t *h = (const ea_host_alloc_ctx_t *)cookie;
    if (h->fns->struct_size < (uint32_t)sizeof(stfs_host_alloc_fns_t) ||
        h->fns->query_states == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    return h->fns->query_states(h->fns->cookie, first_cluster, count, out_states);
}

/* ── WP2.1：冷却归还（B10 归还面接进**主路**）---------------------------------
 *
 * 为什么"比较"落在本层而不是宿主：闸门只有**一处**实现 —— 包 70 的
 *   `stfs_cooling_gate_eval()`；而内核驱动**不许直连包根符号**
 *   （`windows-driver/abi_baseline.py --expect-max 1` 是门禁口径；账上那 1 处
 *   `stfs_sp_crc32c` 是**既有**欠账 —— 旧口径 `--expect-max 0` 把它的 `extern` 原型
 *   也数成了调用点，实际是 1 调用点 + 1 声明，2026-12-14 已按实测改口径）。
 *   同时认识 40 与 70 的只有装配层 ⇒ 实测面 + 闸门比较在这里，宿主只做
 *   "执行 + 记账"。这样既没有第二份比较，也没有让驱动去 include 包内头。
 *
 * 三态（都可核）：
 *   · 未装（`host.release_cooled == NULL`，开关=0）⇒ 40 走 `free_clusters` 直落，
 *     与改前**逐字相同**；
 *   · 装了、闸门说没冷透 ⇒ 把 `cooled = 0` 交给宿主：**一个簇都不放**（钉住）；
 *   · 装了、闸门说冷透 ⇒ `cooled = 1`：宿主真归还（与 `free_clusters` 同效）。
 *
 * 阈值从哪来：40 把 `mctx->cooling_gate` 原样递过来；本层在**装载时**只把
 *   阈值填进去（下面 `stfs_ea_host_alloc_install`），实测值每次现算。
 *   ⚠️ 阈值 0 **不是**"冷却期 0"——70 的闸门会如实 `BADARG`，所以装载时必须给非零值。
 */
#define EA_COOL_IDLE_MS_DEFAULT        5000u
#define EA_COOL_USAGE_PERMILLE_DEFAULT 900u

/* ── P4（2026-12-14）：把脚印接进**生产释放路径**（best-effort，默认关）──────────
 * 归口：接线点在下面的 ea_ha_release_cooled() —— 全仓唯一同时握有
 *   cluster / count / file_id / kind / gate(40 镜像) / 实测值的地方；接这一个点
 *   同时覆盖「删除回收」（40 的 dir.c 墓碑清扫）与「pack 死包」（40 的 file.c 5-γ），
 *   40 里一行不用改（见 docs/FOOTPRINT-REALLOC-HAZARD-2026-12-14.md §3）。
 *
 * 形态：**best-effort，不是 fail-closed**。
 *   70 的 stfs_free_footprinted() 契约是「未接线 / 落地面拒绝 ⇒ 一个簇都不放」；
 *   把它当释放的**前置条件**就等于「没有脚印就不能释放」，与「脚印是奢侈品、
 *   空间紧张要压缩、极端环境可以不留」的三层退化裁定直接冲突。
 *   ⇒ 试登记 → OK 用它的判词；非 OK **不阻断**，计数后退回今天的路（自己过闸门）。
 *
 * 开关 g_footprint_wire 默认 0：**关时整段在 if 内**，一个字节不写、一次函数不调。
 * 读数（全部是「到达接线之后」的计数，关时恒 0）：
 *   FootprintWireN  到达接线的释放次数（只在开关=1 时 +1）
 *   FootprintOkN    脚印登记成功（判词用 70 回的那一份）
 *   FootprintFailN  登记失败 ⇒ **降级为无脚印释放**（继续放）+ 计数
 *   FootprintSkipN  缺信息（journal 未绑 / 根日志区为 0）⇒ 按今天的路走 + 计数
 */
static uint32_t g_footprint_wire   = 0u;   /* 开关：0 = 关（默认） */
static uint64_t g_footprint_wire_n = 0u;   /* FootprintWireN */
static uint64_t g_footprint_ok_n   = 0u;   /* FootprintOkN   */
static uint64_t g_footprint_fail_n = 0u;   /* FootprintFailN */
static uint64_t g_footprint_skip_n = 0u;   /* FootprintSkipN */
/* B10-P3（2026-12-14）：本层触发淘汰的**记账**（70 的三个读数由 wire_get 现读，
 * 不在这里缓存 —— 缓存会让"上次读到多少"变成第二份真相）。 */
static uint64_t g_footprint_evict_n    = 0u;   /* 本层触发 evict 时真丢掉的条数（累计） */
static uint64_t g_footprint_evict_bad  = 0u;   /* 读数与动作对不上的次数（0 = 一致） */

stfs_status_t stfs_ea_footprint_wire_set(uint32_t on)
{
    g_footprint_wire = (on != 0u) ? 1u : 0u;
    return STFS_OK;
}

stfs_status_t stfs_ea_footprint_wire_get(stfs_ea_footprint_wire_stats_t *out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;   /* 不按错的布局写调用方内存 */
    }
    out->on               = g_footprint_wire;
    out->footprint_wire_n = g_footprint_wire_n;
    out->footprint_ok_n   = g_footprint_ok_n;
    out->footprint_fail_n = g_footprint_fail_n;
    out->footprint_skip_n = g_footprint_skip_n;
    /* B10-P3：退化读数**现读一次**（70 的三个读数是只读的）。读不到 ⇒ 报 0 = 未知，
     * 不编一个「看起来正常」的等级 —— 诊断面最坏的一种错是把未知写成 0。 */
    if (stfs_defrag_footprint_level(&out->footprint_level) != STFS_BLK_OK) {
        out->footprint_level = 0u;
    }
    if (stfs_defrag_footprint_dropped(&out->footprint_dropped) != STFS_BLK_OK) {
        out->footprint_dropped = 0u;
    }
    if (stfs_defrag_footprint_generation(&out->footprint_generation) != STFS_BLK_OK) {
        out->footprint_generation = 0u;
    }
    out->footprint_evicted   = g_footprint_evict_n;
    out->footprint_evict_bad = g_footprint_evict_bad;
    return STFS_OK;
}

/** 由适配器块反推 40 的挂载上下文（`ea_volume_open` 把适配器写在它**之后**，
 *  两处共用 `stfs_ea_main_bytes()` 这一个推导点，不另存自指针）。 */
static stfs_meta_context_t *ea_hac_mctx(const ea_host_alloc_ctx_t *h)
{
    return (stfs_meta_context_t *)(void *)((uint8_t *)(void *)h - sizeof(stfs_meta_context_t));
}

/* P4：一次 best-effort 脚印登记（只由 ea_ha_release_cooled 调；cooled 是**进出参**）。
 *
 * 三件必须成立的事（缺任何一件都只是「按今天的路走」，绝不阻断释放）：
 *   ① 落地面在手上：40 的卷上下文有宿主绑定的 mctx->journal（驱动 stfs_win.c 绑，
 *      集成层调 stfs_meta_journal_bind 写的就是这一个字段）；根日志区簇号直接取
 *      50 的 stfs_journal_context_t.root_cluster（journal.h 的**公开只读**字段，
 *      零额外 I/O）。两样缺一 ⇒ Skip（「缺信息」不是「失败」）。
 *   ② 桥每次现建、落**栈上**：本层零全局、零分配（与 footprint_sink.c 同一手法），
 *      sink 绑到这一次调用的 ctx 上，调用结束即失效。
 *   ③ states = NULL：**一个簇状态都不写**（70 只登记脚印 + 回判词，执行归宿主）。
 *      簇归属 / 空闲位图 / 日志语义一个字都不动 —— 这一刀只接脚印。
 */
static void ea_fp_try_register(ea_host_alloc_ctx_t *h, stfs_cluster_t cluster, uint32_t count,
                               uint64_t file_id, const stfs_cooling_gate_t *g70,
                               uint32_t *cooled)
{
    stfs_meta_context_t *mctx = ea_hac_mctx(h);
    stfs_journal_context_t *jc;
    stfs_ea_footprint_ctx_t fctx;
    stfs_defrag_footprint_wiring_t fw;
    stfs_free_footprint_request_t req;
    stfs_free_footprint_result_t res;
    stfs_blk_status_t br;

    /* ① 缺信息：journal 未绑 / 根日志区是 0（0 是「无对象」哨兵，不是可写日志区） */
    jc = (mctx != NULL) ? (stfs_journal_context_t *)mctx->journal : NULL;
    if ((jc == NULL) || (jc->root_cluster == 0u)) {
        g_footprint_skip_n += 1u;      /* FootprintSkipN */
        return;
    }
    /* ② 桥：每次现建（栈上），不持有、不缓存 */
    memset(&fctx, 0, sizeof fctx);
    fctx.struct_size = (uint32_t)sizeof(fctx);
    fctx.journal = (void *)jc;
    fctx.log_cluster = (uint64_t)jc->root_cluster;
    memset(&fw, 0, sizeof fw);
    if (stfs_ea_footprint_wiring_init(&fw, (uint32_t)sizeof(fw), &fctx) != STFS_OK) {
        g_footprint_fail_n += 1u;      /* FootprintFailN：降级为无脚印释放 */
        return;
    }
    /* ③ 通道面用法：states == NULL ⇒ 本包不写任何簇状态，只登记 + 给判词 */
    memset(&req, 0, sizeof req);
    req.states = NULL;
    req.state_count = 0u;
    req.cluster = (uint64_t)cluster;
    req.clusters = (uint64_t)count;
    req.file_id = file_id;
    req.preempt = 0u;              /* 规范口径：没冷透就只进延迟释放，不越权抢占 */
    memset(&res, 0, sizeof res);
    br = stfs_free_footprinted(&req, &fw, g70, &res);
    if ((br != STFS_BLK_OK) || (res.footprint_registered == 0u)) {
        /* 登记失败 ⇒ **不阻断**：计数后退回今天的路（本层自己过闸门的判词仍在 cooled 里）。
         * 这就是 best-effort 与 70 的 fail-closed 的分界线，别把它改成 return。 */
        g_footprint_fail_n += 1u;      /* FootprintFailN */
        return;
    }
    g_footprint_ok_n += 1u;            /* FootprintOkN */
    /* OK ⇒ 用**它**的判词（70 内部调的是同一个 stfs_cooling_gate_eval，同一份入参） */
    *cooled = (res.cooling_reusable != 0u) ? 1u : 0u;
}

/* ── B10-P3（2026-12-14）：脚印退化的**压力检查点** ──────────────────────────
 * 归口：70 的退化策略写死「触发由**知道压力的一方**（集成层）在自己的检查点上显式调
 *   `evict()`，本包不自己猜阈值」。本层就是那一方：它已经算出卷占用率（千分比），
 *   也知道自己刚走过一次归还 —— 全仓唯一同时握有「实测压力 + 归还事件」的位置。
 * 分档（阈值只此一处；与 70 冷却面的默认口径同源，取 90% 起）：
 *   ≥ 980‰ ⇒ ④ 冷数据不留；≥ 950‰ ⇒ ③ 只留一步；≥ 900‰ ⇒ ② 只留新脚印。
 * 纪律（每条都会改变"牺牲多少历史"，写错方向就是丢凭据）：
 *   · **只升不降**：淘汰不可逆 —— 与 70 的 evict 同一条规矩，本层不做"恢复"；
 *   · 压力**问不到**时一步都不走：`usage_ratio_permille` 的兜底值 1000 是"按满算"
 *     的保守判词，不是实测值 —— 拿它当压力会把"不知道"变成"极端退化"；
 *   · 等级 0（默认）⇒ 一条都不动、一次 evict 都不调（与改前逐字等价）；
 *   · 失败不阻断释放：脚印是奢侈品，不是前提（与 P4 的 best-effort 同一条）。
 */
static void ea_fp_degrade_checkpoint(uint32_t usage_permille, uint32_t usage_known)
{
    uint32_t cur = 0u;
    uint32_t want;
    uint32_t gen_before = 0u;
    uint32_t gen_after = 0u;
    uint64_t dropped_before = 0u;
    uint64_t dropped_after = 0u;
    uint64_t evicted = 0u;

    if (usage_known == 0u) {
        return;
    }
    if (stfs_defrag_footprint_level(&cur) != STFS_BLK_OK) {
        return;                        /* 读不到等级 ⇒ 不改策略（不猜） */
    }

    if (usage_permille >= 980u) {
        want = 3u;
    } else if (usage_permille >= 950u) {
        want = 2u;
    } else if (usage_permille >= 900u) {
        want = 1u;
    } else {
        return;                        /* 不紧张：保持今天的行为 */
    }
    if (want <= cur) {
        return;                        /* 同级不重复压；降级不删（不可逆） */
    }
    if (stfs_defrag_footprint_dropped(&dropped_before) != STFS_BLK_OK ||
        stfs_defrag_footprint_generation(&gen_before) != STFS_BLK_OK) {
        return;                        /* 读数不可用 ⇒ 不动历史 */
    }
    if (stfs_defrag_footprint_evict(want, &evicted) != STFS_BLK_OK) {
        return;                        /* 压实失败 ⇒ 保持现状（释放照常走） */
    }
    (void)stfs_defrag_footprint_dropped(&dropped_after);
    (void)stfs_defrag_footprint_generation(&gen_after);
    g_footprint_evict_n += evicted;
    /* 两条读数必须与动作对得上（70 的 evict 契约）：
     *   · 累计淘汰数按本次条数增长；· 真丢过条目 ⇒ 代数必须推进。
     * 对不上只**记账**（`evict_bad`），不改判词 —— 释放路径不许被脚印拦住。 */
    if (((dropped_after - dropped_before) != evicted) ||
        ((evicted != 0u) && (gen_after == gen_before))) {
        g_footprint_evict_bad += 1u;
    }
}

static stfs_status_t ea_ha_release_cooled(void *cookie, stfs_cluster_t cluster, uint32_t count,
                                          uint64_t file_id, uint32_t kind,
                                          const stfs_meta_cooling_gate_t *gate,
                                          uint8_t *out_reusable)
{
    ea_host_alloc_ctx_t *h = (ea_host_alloc_ctx_t *)cookie;
    const stfs_host_alloc_fns_t *f;
    stfs_cooling_gate_t g70;
    uint8_t reusable = 0u;
    stfs_blk_status_t bs;
    stfs_meta_context_t *mctx;
    uint32_t cooled;
    uint32_t usage_known = 0u;   /* 1 = 占用率是**实测**的（B10-P3 的退化检查点只认实测值） */

    if (h == NULL || h->fns == NULL || gate == NULL || out_reusable == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    f = h->fns;
    if (h->cooling_on == 0u || f->release_cooled == NULL) {
        return STFS_ERR_NOT_SUPPORTED;   /* 未接线：不假装"已冷却"，也不放簇 */
    }
    memset(&g70, 0, sizeof g70);

    /* 实测 ①：空置时长（自上次**成功发簇**以来；同机相对量） */
    if (h->last_alloc_ns == 0u) {
        /* 本会话从未发簇 ⇒ 没有更早的实测点：按"久未使用"给（与工具同口径，
         * 不是编一个精确数字）。 */
        g70.idle_ms = UINT64_MAX / 2u;
    } else if (f->now_ns != NULL) {
        int64_t now = f->now_ns(f->cookie);

        g70.idle_ms = (now > 0 && (uint64_t)now > h->last_alloc_ns)
                          ? (((uint64_t)now - h->last_alloc_ns) / UINT64_C(1000000))
                          : 0u;
    }
    /* 实测 ②：占用率（千分比）。问不到 ⇒ 按"满"算（偏保守 ⇒ 不放，不猜成空闲）。 */
    g70.usage_ratio_permille = 1000u;
    mctx = ea_hac_mctx(h);   /* 一次推导，两处用（占用率 / P4 的 journal） */
    {
        uint64_t used = 0u, emg = 0u;
        uint64_t total_bytes = (uint64_t)mctx->storage.cluster_count *
                               (uint64_t)mctx->storage.safe.cluster_size;

        if (total_bytes != 0u && f->space_used != NULL &&
            f->struct_size >= (uint32_t)sizeof(stfs_host_alloc_fns_t) &&
            f->space_used(f->cookie, &used, &emg) == STFS_OK) {
            g70.usage_ratio_permille = (used * 1000u) / total_bytes;
            usage_known = 1u;
        }
    }
    /* 政策面：40 给什么就原样转交（本层不发明阈值、不改比较方向） */
    g70.idle_threshold_ms        = gate->idle_threshold_ms;
    g70.usage_threshold_permille = gate->usage_threshold_permille;
    g70.require_both             = gate->require_both;

    bs = stfs_cooling_gate_eval(&g70, &reusable);   /* 包 70 的**唯一**闸门 */
    if (bs != STFS_BLK_OK) {
        /* 闸门入参非法（阈值缺省等）：一个簇都不放，且**不写** *out_reusable
         * （不给一个"看起来像判定结果"的值）。 */
        return STFS_ERR_INVALID_ARG;
    }
    /* 判词交给宿主执行：cooled=1 ⇒ 真归还；cooled=0 ⇒ 钉住。宿主回填 *out_reusable。 */
    cooled = (uint32_t)((reusable != 0u) ? 1u : 0u);

    /* ── P4：best-effort 脚印登记 ──────────────────────────────────────────
     * **开关=0 ⇒ 整段不执行**：一个字节不写、一次函数不调（与改前逐字等价）。
     * 开关=1 时：登记成功 ⇒ cooled 换成 70 回的判词；登记失败 / 缺信息 ⇒ 计数后
     * **继续用上面本层算出的 cooled 释放**（best-effort：脚印是奢侈品，不是前提）。
     */
    if (g_footprint_wire != 0u) {
        g_footprint_wire_n += 1u;      /* FootprintWireN：到达接线 */
        /* B10-P3：先按**实测压力**决定要不要退化（等级 0 ⇒ 一条都不动），再登记这一条 ——
         * 顺序如此，刚登记的条目不会被这次退化顺手淘汰掉（那会变成"登记成功但看不见"）。 */
        ea_fp_degrade_checkpoint(g70.usage_ratio_permille, usage_known);
        ea_fp_try_register(h, cluster, count, file_id, &g70, &cooled);
    }
    return f->release_cooled(f->cookie, cluster, count, file_id, kind, cooled, out_reusable);
}


/* C5：通道**校验+装载**独立成可直测入口（`ea_volume_open` 与单元测试共用同一份判据，
 * 不复制逻辑）。`ctx` 是调用方给的挂载上下文（声明尺寸 `ctx_size`；适配器落其尾部）。
 * `fns == NULL` ⇒ 把 40 的 host 面清回「未接通道」（struct_size 保留）再返回 OK（只读挂载合法）；
 *   不完整/尺寸不足 ⇒ INVALID_ARG（fail-closed）。
 *   ★为什么 NULL 要清 host 面（2026-12-15 958 驱动蓝屏）：ctx_storage 跨 open 存活，驱动
 *   「可写首开失败 ⇒ 降级重开」是在同一块上第二次 open。上一次 install 留下的
 *   now_ns/cookie/alloc_clusters 若不擦，就指向调用方尾部那块已被 ea_volume_open 清零的
 *   适配器（hac->fns == NULL）⇒ 40 租约段 led_lease_now 调 host.now_ns(cookie) 进
 *   ea_ha_now_ns 解引用 NULL（[fns+0x20]）⇒ 0xC0000005 / KMODE_EXCEPTION_NOT_HANDLED。
 *   （「被拒 ⇒ 一个字节都不写」的契约不变：那条说的是 bad fns；此处是「本次就是不装」。）
 * 形参用 `void *`：本包**只 include stfs.h**，不得依赖 40 的类型（分层/进程边界约定）。 */
stfs_status_t stfs_ea_host_alloc_install(void *ctx, const stfs_host_alloc_fns_t *fns,
                                         uint32_t ctx_size)
{
    stfs_meta_context_t *mctx = (stfs_meta_context_t *)ctx;
    ea_host_alloc_ctx_t *hac;

    if (mctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx_size < EA_MAIN_BYTES) {
        return STFS_ERR_INVALID_ARG;   /* 连主区都不够：不猜、不越界写 */
    }
    if (fns == NULL) {
        /* 不给通道 ⇒ 只读挂载（合法）。但**本次不装 ⇒ 不能留上一次的指针**：
         * host 面整块清掉（含 cookie / alloc / free / now_ns / space_used / query_states /
         * release_cooled 与冷却闸门），只保留 struct_size。适配器的 fns 也一并置 NULL。
         * 不清的代价见函数头注释：40 在可写打开（opts.flags 没设 READ_ONLY）时会调
         * host.now_ns(cookie) → ea_ha_now_ns → fns==NULL → 读 [NULL+0x20] ⇒ 0xC0000005。 */
        hac = (ea_host_alloc_ctx_t *)(void *)((uint8_t *)mctx + sizeof(stfs_meta_context_t));
        memset(&mctx->host, 0, sizeof(mctx->host));
        mctx->host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
        memset(&mctx->cooling_gate, 0, sizeof(mctx->cooling_gate));
        hac->fns = NULL;
        hac->cooling_on = 0u;
        hac->last_alloc_ns = 0u;
        return STFS_OK;
    }
    /* 兼容口径（v1.23.0）：只要求到 `STFS_HOST_ALLOC_FNS_MIN_BYTES`（= offsetof(space_used)）。
     * 要求"必须给到最新尺寸"会把'加字段'变成破坏性变更 —— 旧调用方本来就只填前三个回调。 */
    if (fns->struct_size < STFS_HOST_ALLOC_FNS_MIN_BYTES ||
        fns->alloc_clusters == NULL || fns->free_clusters == NULL) {
        return STFS_ERR_INVALID_ARG;   /* fail-closed：不静默降级成只读 */
    }
    /* 校验全过才写：被拒的调用**一个字节都不写**（有判据咬这条）。
     * aux 的「有没有绑」位（tl_state）不在这里初始化 —— 由 ea_volume_open 负责清零，
     * 因为本函数的契约是「被拒 ⇒ 一个字节都不写」。 */
    hac = (ea_host_alloc_ctx_t *)(void *)((uint8_t *)mctx + sizeof(stfs_meta_context_t));
    hac->fns = fns;
    hac->tl_state = 0u;
    mctx->host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    mctx->host.cookie = hac;
    mctx->host.alloc_clusters = ea_ha_alloc;
    mctx->host.free_clusters = ea_ha_free_clusters;
    mctx->host.now_ns = ea_ha_now_ns;
    /* 尾部两个可选回报：**先清成 NULL，再按调用方自述的尺寸决定装不装**。
     * 为什么必须先清：这个函数是"把 host 块**定义**成确定的样子"，不是"打补丁"。
     * 不清的话，同一块存储上第二次 install（换一份更旧的 fns）会**继承上一次的转发指针** ——
     * 那是"看起来装了、其实指向上一份配置"的最坏形态（实测踩到，用例当场红）。
     * 装上的转发自己会判 `fns->space_used == NULL` ⇒ 如实 `NOT_SUPPORTED`（"不知道"≠"零已用"）。 */
    mctx->host.space_used   = NULL;
    mctx->host.query_states = NULL;
    /* task-152 L4：近放置 —— 同一条「先清再装」纪律（不清会继承上一次配置的转发指针）。
     * 装了它，40 的 place_hint 偏好才真的到得了分配器；不装 ⇒ 40 记「未采纳」并退回
     * alloc_clusters（分配照常成功）。 */
    mctx->host.alloc_clusters_near = NULL;
    /* WP2.1：冷却归还面 —— 与上面两个同一条"先清再装"纪律（不清的话，同一块存储上
     * 第二次 install 会继承上一次的转发指针，那是"看起来装了、其实指向上一份配置"）。 */
    mctx->host.release_cooled = NULL;
    hac->cooling_on    = 0u;
    hac->last_alloc_ns = 0u;
    if (fns->struct_size >= (uint32_t)sizeof(stfs_host_alloc_fns_t)) {
        mctx->host.space_used   = ea_ha_space_used;
        mctx->host.query_states = ea_ha_query_states;
    }
    /* 近放置：按**字段末尾**判（加字段不许变成破坏性变更），且宿主没给就不装。 */
    if (fns->struct_size >= STFS_HOST_ALLOC_FNS_NEAR_BYTES && fns->alloc_clusters_near != NULL) {
        mctx->host.alloc_clusters_near = ea_ha_alloc_clusters_near;
    }
    /* WP2.1：**宿主给了才装**（开关=0 ⇒ 驱动不填该字段 ⇒ 这里一个字节都不动 40 的
     * host 面 ⇒ 40 走 free_clusters 直落，与改前逐字相同）。
     * 判据是"到该字段末尾"而不是"等于最新 sizeof"：加字段不许变成破坏性变更。 */
    if (fns->struct_size >= STFS_HOST_ALLOC_FNS_COOLED_BYTES && fns->release_cooled != NULL) {
        /* 闸门政策（本版没有配置入口；策略/到期驱动器是 WP2.2 的事）：
         * 取保守值 —— 更容易判"没冷透" ⇒ 钉住。宁可少放，不可放错。
         * ⚠️ 两个阈值都必须非 0：70 的闸门把 0 读成"没给阈值"⇒ BADARG（不是"冷却期 0"）。 */
        mctx->cooling_gate.idle_ms                  = 0u;
        mctx->cooling_gate.idle_threshold_ms        = (uint64_t)EA_COOL_IDLE_MS_DEFAULT;
        mctx->cooling_gate.usage_ratio_permille     = 0u;
        mctx->cooling_gate.usage_threshold_permille = (uint64_t)EA_COOL_USAGE_PERMILLE_DEFAULT;
        mctx->cooling_gate.require_both             = 1u;
        memset(mctx->cooling_gate.pad, 0, sizeof mctx->cooling_gate.pad);
        mctx->host.release_cooled = ea_ha_release_cooled;
        hac->cooling_on = 1u;
    } else {
        /* 本次没接冷却面 ⇒ 上一次 install 写在 ctx 里的闸门不能留（同「不留上一次指针」口径）。 */
        memset(&mctx->cooling_gate, 0, sizeof(mctx->cooling_gate));
    }
    return STFS_OK;
}


/* ==========================================================================
 * 归属探针的参考实现（2026-12-14 从 assembly.c 搬来；行为一字未改）
 * ========================================================================== */
/* --- 恢复侧「簇 → 当前归属」的参考实现（2026-12-14）---------------------------
 * 归口：40 的账本 / 主体表是归属的**唯一权威**，而"某簇现在归谁"必须从它推导 ——
 * **不许为脚印另建一份**（那就是第二份真相，而且它一定会漂移）。
 *
 * 为什么本层能实现它：stfs_meta_alloc_walk_ex 是 40 的公开面，本层已经 include 40
 * （meta.h）；70 不 include 40，所以这个适配器只能住在本层。
 *
 * 口径（三条，都朝**保守**那一侧）：
 *   ① 目标簇被**多个不同主体**认领 ⇒ 回 0（未知）。快照与活卷共用旧对象、pack 成员
 *      共用 32 簇容器都会造成共享；"它还是我的吗"的答案不唯一 ⇒ 不重放（重放不可撤销）；
 *   ② 目标簇被**没有主体**的 extent 覆盖（保留区 / 表根 / pack 容器）⇒ 回 0；
 *   ③ 枚举**不完整**（incomplete != 0，冻结视图读不出来被跳过）⇒ 回 0：
 *      少报的簇会被误判成"没人认领"，而本判据的默认动作是"不重放"，只有"确知归我"
 *      才放行 ⇒ 少报只会让恢复变少，不会放走别人的数据。
 *
 * 代价（诚实登记，别在热路径用）：一次查询 = 一次**全卷**归属遍历（40 没有
 * "簇 → 文件"的反向索引，也不该有）。恢复扫描里每条脚印只问自己那几个 USED 簇，
 * 频率低；恢复驱动若在挂载时本来就要走一遍 alloc_walk 播种分配器，应当在**同一次
 * 遍历**里把 owner 收成快照，拿那份快照当 query 的实现 —— 那才是零额外 I/O 的形态。
 */
typedef struct ea_fp_owner_walk_ctx {
    stfs_cluster_t want;      /* 要问的那个簇 */
    uint64_t       owner;     /* 已见到的唯一非零 owner（distinct == 1 时才有效） */
    uint32_t       distinct;  /* 见到的**不同**非零 owner 个数（>= 2 ⇒ 共享 ⇒ 未知） */
    uint32_t       unowned;   /* 有 extent 覆盖该簇但 owner 为 0（保留区 / 表根 / pack） */
} ea_fp_owner_walk_ctx_t;

static stfs_status_t ea_fp_owner_walk_entry(void *cookie, stfs_cluster_t first, uint32_t count,
                                            const stfs_meta_used_extent_owner_t *owner)
{
    ea_fp_owner_walk_ctx_t *w = (ea_fp_owner_walk_ctx_t *)cookie;
    uint64_t end;

    if ((w == NULL) || (owner == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    end = (uint64_t)first + (uint64_t)count;
    if (((uint64_t)w->want < (uint64_t)first) || ((uint64_t)w->want >= end)) {
        return STFS_OK;                    /* 这段不覆盖目标簇 */
    }
    if (owner->subject.a == 0u) {
        w->unowned = 1u;                   /* 没有主体的认领：不是"某个文件" */
        return STFS_OK;
    }
    if (w->distinct == 0u) {
        w->owner = (uint64_t)owner->subject.a;
        w->distinct = 1u;
    } else if (w->owner != (uint64_t)owner->subject.a) {
        w->distinct = 2u;                  /* 共享：谁真谁假不可判 */
    }
    return STFS_OK;
}

static stfs_status_t ea_fp_owner_query(void *cookie, stfs_cluster_t cluster,
                                       uint64_t *out_file_id)
{
    stfs_ea_fp_owner_walk_t *w = (stfs_ea_fp_owner_walk_t *)cookie;
    ea_fp_owner_walk_ctx_t   got;
    stfs_meta_used_extent_stats_t st;
    uint64_t next = 0u;
    stfs_status_t rc;

    if ((w == NULL) || (out_file_id == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_file_id = 0u;                     /* 默认 = 未知；失败也不留半份结论 */
    if (stfs_meta_ctx_of(w->volume) == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    memset(&got, 0, sizeof(got));
    got.want = cluster;
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    rc = stfs_meta_alloc_walk_ex(w->volume, 0u, ea_fp_owner_walk_entry, &got, 0u, &st, &next);
    if (rc != STFS_OK) {
        return rc;                         /* 查不了 ⇒ 上浮；调用方按"未知"处理（保守） */
    }
    if ((st.incomplete != 0u) || (got.unowned != 0u) || (got.distinct != 1u)) {
        return STFS_OK;                    /* 少报 / 共享 / 没人认领 ⇒ 0 = 未知 */
    }
    *out_file_id = got.owner;
    return STFS_OK;
}

stfs_status_t stfs_ea_fp_owner_probe_init(stfs_ea_fp_owner_walk_t *w, stfs_handle_t volume)
{
    if (w == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (volume == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_HANDLE;    /* 无效句柄不是"没有归属"：两个事实分开报 */
    }
    memset(w, 0, sizeof(*w));
    w->volume = volume;
    w->probe.struct_size = (uint32_t)sizeof(w->probe);
    w->probe.reserved0 = 0u;
    w->probe.query = ea_fp_owner_query;
    w->probe.cookie = (void *)w;
    return STFS_OK;
}
