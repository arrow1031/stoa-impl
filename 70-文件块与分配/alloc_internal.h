/*
 * alloc_internal.h — 包 70（文件块与分配）· 批 70-F 的**包内**内部头
 *
 * 为什么要有它：有状态分配器的上下文与"每簇状态码"原语要被 `alloc_state.c`
 * （生命周期 / 查询）与 `alloc_run.c`（分配 / 归还 / 保留）共用。放进公开头会把
 * 实现细节（位图布局、计数器的存在）钉进公开 ABI —— 那是**权属越界**：
 * 公开面只承诺"不透明上下文 + 上述入口"，内部布局随时可演进（P2/P3）。
 *
 * 状态怎么表示（**2 bit / 簇**，一张表）：
 *   - 0 = 空闲（FREE）：唯一可被 `reserve` 发出的状态；
 *   - 1 = 已用·**非**本会话持有：重建期 `note_extent` 登记的盘上真相，
 *         以及 `seal` 时按坏道判据标为已用的坏簇（**永不可发出、也不可 release**）；
 *   - 2 = 本会话**已发出**（reserve）：可 `release` 归还；
 *   - 3 = 本会话**保留**（hold）：`states` 报已用、`reserve` 不发出，只能 `unhold` 撤销。
 * 为什么用"码"而不是三张位图：三个状态互斥且穷尽，码表天然保证"不可能既是保留又是空闲"
 * （两张位图就可能有"空前缀不一致"的组合），且外部存储需求减半（每簇 2 bit）。
 *
 * 纪律：无动态分配、无运行期断言（大小写敏感扫描）、不含宿主头（仅经公开头引入
 * stdint/stddef）。本包**不定义**任何几何常量：簇号、容量一律从入参来。
 */

#ifndef STFS_BLK_ALLOC_INTERNAL_H
#define STFS_BLK_ALLOC_INTERNAL_H

#include "stfs_block_alloc.h"

/* 上下文魔数：挡住"未初始化 / 指针错位 / 结构漂移"的调用（不是安全边界，是判据）。 */
#define STFS_BLK_ALLOC_MAGIC UINT32_C(0x704C4C41)  /* 'p','L','L','A' */

/* 每簇状态码（内部；对外一律折算成 `stfs_cluster_state_t`）。 */
#define STFS_BLK_CODE_FREE     0u  /* 空闲 */
#define STFS_BLK_CODE_USED     1u  /* 已用·非本会话持有（重建登记 / 坏簇） */
#define STFS_BLK_CODE_RESERVED 2u  /* 本会话已发出（可 release） */
#define STFS_BLK_CODE_HELD     3u  /* 本会话保留（可 unhold；不可 release） */

/* 每簇 2 bit ⇒ 每字节 4 簇。 */
#define STFS_BLK_ALLOC_CODES_PER_BYTE 4u

typedef struct stfs_blk_alloc_ctx {
    uint32_t magic;            /* = STFS_BLK_ALLOC_MAGIC（构造时写入） */
    uint32_t sealed;           /* 1 = 重建已收尾（R7 的闸门） */
    uint32_t flags;            /* STFS_BLK_ALLOC_FLAG_* （原样保存） */
    uint32_t degraded_no_bad;  /* 1 = 正以"未授权未知降级"运行（必须可见） */
    uint64_t first_cluster;    /* 可分配区首簇号（由宿主几何给出） */
    uint64_t total_clusters;   /* 可分配区簇总数 */
    uint32_t cluster_size;     /* 簇大小（字节）；本包只转发，不做几何推导 */
    uint32_t reserved0;
    uint64_t rebuild_epoch;    /* R8：调用方给的代次，只带出、不自造 */
    uint8_t *codes;            /* 每簇 2 bit 的状态码表（调用方 scratch 的前段） */
    uint32_t codes_bytes;      /* 状态码表字节数 = ceil(total/4) */
    uint32_t scratch_bytes;    /* 调用方给的 scratch 总字节数 */
    stfs_blk_bad_query_fn is_bad_cluster;  /* 可选：R2 先验否决 */
    void *bad_cookie;
    uint64_t note_extent_count;     /* 重建期记账次数 */
    uint64_t used_total;            /* 已用簇数（码 1/2/3 的计数，守恒自查的对象） */
    uint64_t held_total;            /* 其中：保留（码 3） */
    uint64_t reserved_total;        /* 本会话累计发出（诊断：也是 §8.2 候选③的"是否已用过"） */
    uint64_t released_total;        /* 本会话累计归还 */
    uint64_t bad_marked_clusters;   /* seal 时按坏道判据标为已用的簇数 */
    uint64_t bad_unknown_clusters;  /* 判据"查不到"的空闲簇数（降级留痕） */
    uint64_t reject_unknown_bad;    /* 因"未知不得当好"被拒发的候选次数 */
    uint64_t bad_skip_clusters;     /* reserve 时因坏簇被跳过的簇数（跳过也要记账） */
    uint64_t reserve_fail_no_space; /* 如实"放不下"的次数 */
    uint64_t last_hold_purpose;     /* 最近一次 hold 的用途（可读留痕） */
    uint64_t cursor;                /* next-fit 起搜点（**相对下标**，0..total-1） */
    /* ── B10 冷却判据（J2：没冷透的簇在 reserve 时不被发出）────────────────
     * 为什么用"注入判据"而不是给码表加第五个 DELAYED 码：码表是 **2 bit/簇**且四码已用满
     * （FREE/USED/RESERVED/HELD，见上方），加第五码必须改公开宏
     * `STFS_BLK_ALLOC_SCRATCH_BYTES` 的公式 —— 那会波及所有按宏分配 scratch 的调用方。
     * 注入判据则零公开结构变更：上下文是不透明的，字节数由 `stfs_blk_alloc_ctx_bytes()` 给。
     * 判据的**唯一实现点**仍是包 70 的 `stfs_cooling_gate_eval()`（stfs_block_alloc.h），
     * 本分配器只消费它的判词，不发明第二份比较。
     * 语义（与 R2 的坏道判据同规）：
     *   · 未接线（NULL）⇒ **不改变既有行为**（reserve 照旧）；"没接冷却表"这件事由
     *     `stfs_blk_alloc_cooling_diag()` 的 `out_probe_set == 0` 如实暴露，不假装已判过；
     *   · 已接线但答"查不到" ⇒ **fail-closed**（该候选不可发）：未知不得当成"不冷却"。 */
    stfs_blk_cooling_query_fn is_cooling;  /* 可选：冷却判据（B10/J2） */
    void *cooling_cookie;
    uint64_t cooling_skip_clusters;  /* reserve 时因"仍在冷却"被跳过的簇数 */
    uint64_t cooling_unknown_reject; /* 因"冷却判据查不到"被拒发的候选次数 */
} stfs_blk_alloc_ctx_t;

/* ── 状态码原语（内部；对外的状态折算只在这里做一次） ────────────────── */
static inline uint8_t stfs_blk_code_get(const stfs_blk_alloc_ctx_t *ctx, uint64_t index)
{
    uint32_t shift = (uint32_t)(index & 3u) * 2u;
    return (uint8_t)((ctx->codes[index >> 2] >> shift) & 3u);
}

static inline void stfs_blk_code_set(stfs_blk_alloc_ctx_t *ctx, uint64_t index, uint8_t code)
{
    uint32_t shift = (uint32_t)(index & 3u) * 2u;
    uint8_t mask = (uint8_t)(3u << shift);
    uint8_t byte = ctx->codes[index >> 2];
    byte = (uint8_t)((byte & (uint8_t)~mask) | (uint8_t)((code & 3u) << shift));
    ctx->codes[index >> 2] = byte;
}

/** 区间是否落在区域内的**唯一**判据（越界即拒，且不做任何部分生效）。 */
static inline uint8_t stfs_blk_range_ok(const stfs_blk_alloc_ctx_t *ctx,
                                        uint64_t first_cluster,
                                        uint64_t cluster_count)
{
    if (cluster_count == 0u) {
        return 0u;
    }
    if (first_cluster < ctx->first_cluster) {
        return 0u;
    }
    if (first_cluster - ctx->first_cluster > ctx->total_clusters) {
        return 0u;
    }
    return (cluster_count <= ctx->total_clusters - (first_cluster - ctx->first_cluster))
               ? 1u
               : 0u;
}

/* alloc.c 里的**既有**紧急保留判据（5% 保留线）。本批复用它，不复制第二套口径：
 * 常规写入不得占用紧急保留；`reserve_enabled == 0` 是"借用紧急保留"的显式入口。 */
stfs_blk_status_t stfs_alloc_reserve_check(uint64_t used_clusters,
                                           uint64_t capacity_clusters,
                                           uint64_t request_clusters,
                                           uint8_t  reserve_enabled,
                                           uint8_t *allowed_out);

#endif /* STFS_BLK_ALLOC_INTERNAL_H */