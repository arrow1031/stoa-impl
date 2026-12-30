/* defrag.c — 包 70 批 70-E：块级整理（AC-70.11 / AC-70.12）
 *            包 70 批 70-G：**真实接线**——偏移由调用方注入的探针实测
 *   - 先更新父日志偏移、后释放旧块（顺序 trace + 逐点中断自洽）；
 *   - 可引导卷上内核文件即使 allow_kernel_file_move == 1 也不迁移
 *     （enforce_kernel_gate 是负对照入口）。
 * 两个入口，同一份实现，差别只有一个：**"偏移已指向新块"是测出来的还是自述的**。
 *   · `stfs_defrag_block_wired()`（生产面）：调 `wiring->offset_probe` 实测父日志
 *     偏移（探针内部走包 50 的公开读接口，由宿主实现），只有实测值 == new_lba
 *     才落 OFFSET_UPDATE 并继续释放旧块；测不到 / 测到不符一律 fail-closed
 *     （NOT_WIRED / OFFSET_MISMATCH），旧块**一个簇都不放**。
 *   · `stfs_defrag_block()`（旧面 / 策略面，ABI 原样）：不实测，结果里以
 *     `offset_self_reported == 1` 显式标明"这是自述"，调用方自行判断可信度。
 *     为什么保留：包 90 / B0 的既存调用方在栈上逐字段赋值、不整块清零，
 *     把"必须实测"作为默认值会静默改变它们的语义（跨包 = 越权），
 *     而它们走的是内核闸门路径、根本不到迁移段。
 * B10 追加：第三个入口 `stfs_defrag_block_footprinted()`（**脚印面 / 生产面**）
 *   = 实测面 ＋ 一条硬顺序「**先登记脚印、后释放旧块**」。② 的语义是：
 *   整理本身**不是**覆盖者，它是脚印的**生产者**——真正的覆盖者是"后来的一次写
 *   又用上了已经释放的簇"。所以每搬一次都要留 `{旧块, 新块, 序号}` 这条链：
 *   · 脚印同时进**落地面**（注入的 sink；宿主接到包 50 的载荷链接条目上）与
 *     本包的**内存面**（定长环），两面**同进同退**；
 *   · 落地面拒绝 / 没接线 ⇒ 原样报码 / `NOT_WIRED`，旧块**一个簇都不放**；
 *   · `stop_after_offset_update` 的中断点现在落在"脚印已登记、旧块未释放"，
 *     这就是"登记先于释放"的**可复现证据**（判据是行为，不是自述）。
 * 旧的两个入口**一个字节都没变**：不登记脚印、trace 仍是 `FREE_OLD(seq=2)`。
 * B10-S4 追加：第四个入口 `stfs_defrag_block_cooled()`（**冷却面**）= 脚印面 ＋
 *   闸门「释放过的簇先冷透才可复用」。没冷透 ⇒ 旧块转 **DELAYED**（**不落**
 *   `FREE_OLD`、`old_block_released = 0`、`old_block_readable = 1`），由
 *   `stfs_delayed_release_cooled()`（**同一个** `stfs_cooling_gate_eval()`）在冷透
 *   之后才放；分配器本来就碰不了 DELAYED（`stfs_alloc_cluster_usable()`，AC-70.8），
 *   所以"没冷透不可复用"由既有规则保证，不是靠本函数自觉。
 * 纪律：无动态分配、无运行期断言、不含宿主头（仅 stdint/stddef）。
 */
#include "stfs_block_alloc.h"
#include "alloc_internal.h"   /* 包内 SPI：脚印退化的判据（complete）与逐条读数（meta_at） */

/* 两张接线参数的**加性尺寸下限** = 本层真的读的最后一个字段末端。
 *
 * 两组结构都被**逐字段读到底**：`stfs_defrag_wiring_t` 读
 * struct_size / reserved0 / offset_probe / offset_probe_cookie；
 * `stfs_defrag_footprint_wiring_t` 读 struct_size / reserved0 / sink / sink_cookie
 * ⇒ 下限都**等于**今天 sizeof（24）；加性只体现"更长照收"这一半。
 * 尾部再追加字段时这两个宏不变，旧调用方继续被接受。**不许**改回 `!= sizeof`。 */
#define STFS_DEFRAG_WIRING_MIN_BYTES                                            \
    STFS_BLK_OPT_MIN_BYTES(stfs_defrag_wiring_t, offset_probe_cookie)
#define STFS_DEFRAG_FP_WIRING_MIN_BYTES                                         \
    STFS_BLK_OPT_MIN_BYTES(stfs_defrag_footprint_wiring_t, sink_cookie)

static void result_clear(stfs_defrag_result_t *out) {
    uint32_t i;
    out->kind = STFS_VOLUME_DATA;
    out->file_id = 0;
    out->old_lba = STFS_CLUSTER_NONE;
    out->new_lba = STFS_CLUSTER_NONE;   /* 哨兵："没有这个簇"，不是簇号 0 */
    out->kernel_file = 0;
    out->migrated = 0;
    out->interrupted = 0;
    out->offset_points_to_new = 0;
    out->old_block_readable = 0;
    out->old_block_released = 0;
    out->pad[0] = 0;
    out->pad[1] = 0;
    out->offset_cluster = 0;
    out->offset_probe_calls = 0;
    out->offset_measured = 0;
    out->offset_matches_new = 0;
    out->offset_probe_failed = 0;
    out->offset_self_reported = 0;
    for (i = 0; i < (uint32_t)sizeof(out->pad2); ++i) {
        out->pad2[i] = 0;
    }
    out->trace.count = 0;
    out->trace.offset_update_seq = 0;
    out->trace.free_old_seq = 0;
    out->trace.footprint_seq = 0;
    for (i = 0; i < STFS_DEFRAG_TRACE_SLOTS; ++i) {
        out->trace.action[i] = STFS_DEFRAG_ACT_NONE;
        out->trace.seq[i] = 0;
    }
    /* B10：脚印凭据一律清零。旧的两个入口因此读到的是"没有脚印"，
     * 不会因为栈上复用结果结构而带出上一次的脚印（假凭据）。 */
    out->footprint_seq = 0;
    out->footprint_old_lba = STFS_CLUSTER_NONE;
    out->footprint_new_lba = STFS_CLUSTER_NONE;
    out->footprint_file_id = 0;
    out->footprint_sink_calls = 0;
    out->footprint_registered = 0;
    out->footprint_unwired = 0;
    out->footprint_failed = 0;
    out->footprint_identity_reported = 0;
    /* B10-S4：冷却判定凭据同样清零（走的不是冷却面时它们必须读作"没发生"）。 */
    out->cooling_checked = 0;
    out->cooling_reusable = 0;
    out->delayed_to_cool = 0;
    out->cooling_unwired = 0;
}

static void trace_push(stfs_defrag_trace_t *tr,
                       stfs_defrag_action_t a, uint64_t seq) {
    if (tr->count < STFS_DEFRAG_TRACE_SLOTS) {
        tr->action[tr->count] = a;
        tr->seq[tr->count] = seq;
        tr->count += 1u;
    }
}

/* ══════════════════════════════════════════════════════════════════════
 * B10 · 脚印的**内存面**（定长环，无动态分配）
 *
 * 「脚印链＝日志条目 ＋ 70 内存面」两者都要：日志条目（落地面转交包 50 的载荷
 * 链接条目）是**持久**凭据，给掉电后的恢复看；内存面是**本进程内**的最近链，
 * 给"现在就想顺着链走查一次"的调用方看，不必回读日志。
 * 两个面**同进同退**：落地面拒绝 ⇒ 内存面也不记（内存面不许比日志记得更多，
 * 否则恢复侧会看到一条日志里根本没有的脚印——那正是"假凭据"）。
 * 单线程口径（与包内其它内存状态一致）：不做锁。
 * ══════════════════════════════════════════════════════════════════════ */
static stfs_defrag_footprint_t g_fp_ring[STFS_DEFRAG_FOOTPRINT_SLOTS];
static uint32_t g_fp_count = 0u;  /* 在册条数（≤ SLOTS；环满后保持 SLOTS） */
static uint32_t g_fp_next  = 0u;  /* 下一个待写槽位 */
static uint64_t g_fp_total = 0u;  /* 累计**成功登记**次数（≥ g_fp_count） */
static uint64_t g_fp_seq   = 0u;  /* 已分配出去的最大脚印序号 */

/* B10-P3：退化侧状态。**并行**于脚印记录本身（记录仍是 40 B 的冻结格式，见头文件
 * "为什么不在 40 B 的脚印记录尾部加字段"）：代数按槽记、淘汰与等级按包记。 */
static uint32_t g_fp_gen[STFS_DEFRAG_FOOTPRINT_SLOTS]; /* 每条登记时所在的退化代数 */
static uint64_t g_fp_dropped = 0u;                     /* 累计**整条**淘汰条数 */
static uint32_t g_fp_level = (uint32_t)STFS_FP_LEVEL_NORMAL; /* 当前等级（0 = 今天行为） */
static uint32_t g_fp_generation = 0u;  /* 当前代数（升级或真丢过条目时 +1） */

static void fp_ring_push(const stfs_defrag_footprint_t *fp) {
    g_fp_ring[g_fp_next] = *fp;
    g_fp_gen[g_fp_next] = g_fp_generation;   /* 这条脚印登记在哪个退化代数 */
    g_fp_next = (g_fp_next + 1u) % (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS;
    if (g_fp_count < (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS) {
        g_fp_count += 1u;
    }
    g_fp_total += 1u;
}

stfs_blk_status_t stfs_defrag_footprint_count(uint64_t *out) {
    if (out == 0) return STFS_BLK_ERR_BADARG;
    *out = (uint64_t)g_fp_count;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_defrag_footprint_total(uint64_t *out) {
    if (out == 0) return STFS_BLK_ERR_BADARG;
    *out = g_fp_total;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_defrag_footprint_at(uint64_t index, stfs_defrag_footprint_t *out) {
    uint32_t oldest;
    if (out == 0) return STFS_BLK_ERR_BADARG;
    if (index >= (uint64_t)g_fp_count) {
        return STFS_BLK_ERR_NO_FOOTPRINT;   /* 越界 ⇒ 明确报"没有"，不返回空条目 */
    }
    oldest = (g_fp_next + (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS - g_fp_count) %
             (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS;
    *out = g_fp_ring[(oldest + (uint32_t)index) % (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS];
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_defrag_footprint_latest_for(uint64_t file_id,
                                                   stfs_defrag_footprint_t *out) {
    uint32_t k;
    if (out == 0) return STFS_BLK_ERR_BADARG;
    /* file_id == 0 是"身份未知"：按身份查这种脚印**不成立**（不是"没找到"）。
     * 身份未知的脚印只能按序号走查（`stfs_defrag_footprint_at()`）。 */
    if (file_id == 0u) return STFS_BLK_ERR_BADARG;
    for (k = 0u; k < g_fp_count; ++k) {
        /* 从最新往回：下标 g_fp_count - 1 - k */
        stfs_defrag_footprint_t got;
        if (stfs_defrag_footprint_at((uint64_t)(g_fp_count - 1u - k), &got) != STFS_BLK_OK) {
            continue;
        }
        if (got.file_id == file_id) {
            *out = got;
            return STFS_BLK_OK;
        }
    }
    return STFS_BLK_ERR_NO_FOOTPRINT;   /* 在册范围里确实没有该身份的脚印 */
}

void stfs_defrag_footprint_reset(void) {
    uint32_t i;
    for (i = 0u; i < (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS; ++i) {
        g_fp_ring[i].seq = 0u;
        g_fp_ring[i].old_lba = 0u;
        g_fp_ring[i].new_lba = 0u;
        g_fp_ring[i].file_id = 0u;
        g_fp_ring[i].kind = 0u;
        g_fp_ring[i].clusters = 0u;
        g_fp_gen[i] = 0u;
    }
    g_fp_count = 0u;
    g_fp_next = 0u;
    g_fp_total = 0u;
    g_fp_seq = 0u;
    g_fp_dropped = 0u;
    g_fp_level = (uint32_t)STFS_FP_LEVEL_NORMAL;
    g_fp_generation = 0u;
}

/* ══════════════════════════════════════════════════════════════════════
 * B10-P3 · **退化策略**（实现）：淘汰单位是整条，幸存条目逐字节不变
 *
 * 与头文件的设计段一一对应，这里只补三条实现约束：
 *   · 淘汰只做**整条复制 / 整条丢弃**，绝不逐字段改写成"看着像半条"的东西；
 *   · 压缩后环**从物理 0 开始密排**（逻辑序 = 物理序，最旧在 0）：`_at()` 的既有折算
 *     公式在密排下依然成立（oldest == 0），push 仍按 `_next` 前进；
 *   · 无动态分配：压缩用 16 条定长栈上临时区（640 B + 64 B）。**不用原地旋转压缩**——
 *     环回绕时"写 dst / 读 src"会互相踩（oldest != 0 时 dst 可能落在未来要读的槽上），
 *     定长临时区把这件事变成显然正确的。
 * ══════════════════════════════════════════════════════════════════════ */

/* 热：最近 HOT_WINDOW 次登记内被碰过（最新序号在窗口内），或在册条数 ≥ 2。
 * 两个条件都是**逻辑序号**口径（本包没有时钟，见头文件）。 */
static uint8_t fp_is_hot(uint64_t latest_seq, uint32_t moves) {
    uint64_t threshold = 0u;
    if (moves >= 2u) {
        return 1u;   /* 在环窗口内被搬过不止一次 = 正在被反复搬动 */
    }
    if (g_fp_seq > (uint64_t)STFS_DEFRAG_FOOTPRINT_HOT_WINDOW) {
        threshold = g_fp_seq - (uint64_t)STFS_DEFRAG_FOOTPRINT_HOT_WINDOW;
    }
    return (uint8_t)((latest_seq > threshold) ? 1u : 0u);
}

stfs_blk_status_t stfs_defrag_footprint_evict(uint32_t level, uint64_t *evicted) {
    stfs_defrag_footprint_t kept_buf[STFS_DEFRAG_FOOTPRINT_SLOTS];
    uint32_t kept_gen[STFS_DEFRAG_FOOTPRINT_SLOTS];
    uint32_t count = g_fp_count;
    uint32_t oldest;
    uint32_t kept = 0u;
    uint32_t i;
    uint64_t dropped = 0u;

    if (evicted == 0) {
        return STFS_BLK_ERR_BADARG;
    }
    *evicted = 0u;
    if (level > (uint32_t)STFS_FP_LEVEL_MAX) {
        return STFS_BLK_ERR_BADARG;   /* 不猜"更高的等级" */
    }
    if (level == (uint32_t)STFS_FP_LEVEL_NORMAL) {
        /* ① 正常：**一条都不动**（今天的行为逐字不变），只把模式设回去。 */
        g_fp_level = level;
        return STFS_BLK_OK;
    }
    if (level < g_fp_level) {
        /* 降级：淘汰不可逆 ⇒ **不再删任何一条**（把"恢复"变成二次破坏是不可接受的）。 */
        g_fp_level = level;
        return STFS_BLK_OK;
    }
    oldest = (g_fp_next + (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS - count) %
             (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS;
    /* 保留判定对**淘汰前**的状态一次算完：不边丢边算，规则就不依赖丢弃顺序。 */
    for (i = 0u; i < count; ++i) {
        uint32_t src = (oldest + i) % (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS;
        const stfs_defrag_footprint_t *cur = &g_fp_ring[src];
        uint8_t keep;
        if (level == (uint32_t)STFS_FP_LEVEL_RECENT) {
            /* ② 只留新脚印：最新 KEEP_NEW 条留下，更旧的从最旧的开始整条丢。 */
            keep = (uint8_t)(((count - i) <= (uint32_t)STFS_DEFRAG_FOOTPRINT_KEEP_NEW)
                             ? 1u : 0u);
        } else {
            /* ③ 只留一步 / ④ 冷不留：逐条读数走 `_meta_at()` —— 它和这里判的是**同一件事**
             * （该身份的最近一条、在册几条、冷不冷）。在淘汰路径上再算一遍就是第二份真相，
             * 两处一旦漂移，保留集合会随调用顺序变。 */
            stfs_defrag_footprint_meta_t meta;
            stfs_blk_status_t mrc;

            mrc = stfs_defrag_footprint_meta_at((uint64_t)i, &meta);
            if (mrc != STFS_BLK_OK) {
                /* 读不出来 ⇒ **不保留**（宁可少记一条，也不留一条说不清来历的）。 */
                keep = 0u;
            } else {
                /* ③ 每个身份只留最近一条（链身丢、链头留）。 */
                keep = (uint8_t)((cur->seq == meta.last_touch_seq) ? 1u : 0u);
                /* ④ 在 ③ 之上再丢掉冷身份的全部条目。 */
                if ((keep != 0u) && (level == (uint32_t)STFS_FP_LEVEL_HOT_ONLY)) {
                    keep = (uint8_t)((meta.tier == (uint32_t)STFS_FP_TIER_HOT) ? 1u : 0u);
                }
            }
        }
        if (keep != 0u) {
            kept_buf[kept] = *cur;          /* **整条**复制：字段一个不改 */
            kept_gen[kept] = g_fp_gen[src];
            kept += 1u;
        } else {
            dropped += 1u;
        }
    }
    *evicted = dropped;
    if ((dropped != 0u) || (level > g_fp_level)) {
        g_fp_generation += 1u;   /* 升级或真切掉历史 ⇒ 进入新的一代 */
    }
    g_fp_level = level;
    if (dropped == 0u) {
        return STFS_BLK_OK;      /* 空转：**布局一字不动**（不许改变今天的行为） */
    }
    g_fp_dropped += dropped;
    for (i = 0u; i < kept; ++i) {
        g_fp_ring[i] = kept_buf[i];
        g_fp_gen[i] = kept_gen[i];
    }
    for (i = kept; i < count; ++i) {
        /* 腾空的槽显式清零：在册范围外不许留"看着像脚印"的旧字节。 */
        g_fp_ring[i].seq = 0u;
        g_fp_ring[i].old_lba = 0u;
        g_fp_ring[i].new_lba = 0u;
        g_fp_ring[i].file_id = 0u;
        g_fp_ring[i].kind = 0u;
        g_fp_ring[i].clusters = 0u;
        g_fp_gen[i] = 0u;
    }
    g_fp_count = kept;
    g_fp_next = kept % (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_defrag_footprint_level(uint32_t *out) {
    if (out == 0) return STFS_BLK_ERR_BADARG;
    *out = g_fp_level;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_defrag_footprint_dropped(uint64_t *out) {
    if (out == 0) return STFS_BLK_ERR_BADARG;
    *out = g_fp_dropped;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_defrag_footprint_generation(uint32_t *out) {
    if (out == 0) return STFS_BLK_ERR_BADARG;
    *out = g_fp_generation;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_defrag_footprint_meta_at(uint64_t index,
                                                stfs_defrag_footprint_meta_t *out) {
    uint32_t oldest;
    uint32_t phys;
    uint32_t i;
    uint32_t moves = 0u;
    uint64_t latest = 0u;

    if (out == 0) return STFS_BLK_ERR_BADARG;
    if (index >= (uint64_t)g_fp_count) {
        return STFS_BLK_ERR_NO_FOOTPRINT;   /* 与 `_at()` 同规：没有就说没有 */
    }
    oldest = (g_fp_next + (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS - g_fp_count) %
             (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS;
    phys = (oldest + (uint32_t)index) % (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS;
    for (i = 0u; i < g_fp_count; ++i) {
        uint32_t p = (oldest + i) % (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS;
        if (g_fp_ring[p].file_id == g_fp_ring[phys].file_id) {
            moves += 1u;
            if (g_fp_ring[p].seq > latest) {
                latest = g_fp_ring[p].seq;
            }
        }
    }
    out->seq = g_fp_ring[phys].seq;
    out->last_touch_seq = latest;
    out->generation = g_fp_gen[phys];
    out->moves = moves;
    out->tier = (uint32_t)((fp_is_hot(latest, moves) != 0u) ? STFS_FP_TIER_HOT
                                                           : STFS_FP_TIER_COLD);
    out->pad = 0u;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_defrag_footprint_complete(const stfs_defrag_footprint_t *fp,
                                                 uint8_t *ok) {
    if ((fp == 0) || (ok == 0)) return STFS_BLK_ERR_BADARG;
    *ok = 0u;
    /* 与 05 的编码器同一条"能不能落盘"判据（那边静态断言了 40 B 宽度），
     * 另加一条生产侧不变量：旧块必须是**真簇号**（哨兵不是块）。 */
    if (fp->seq == 0u) return STFS_BLK_OK;
    if (fp->clusters == 0u) return STFS_BLK_OK;
    if (fp->old_lba == STFS_CLUSTER_NONE) return STFS_BLK_OK;
    if (fp->kind <= (uint32_t)STFS_FP_KIND_MOVE_BOOTABLE) {
        if (fp->new_lba == STFS_CLUSTER_NONE) return STFS_BLK_OK;   /* 搬动面必须有新块 */
    } else if ((fp->kind == (uint32_t)STFS_FP_KIND_RELEASE) ||
               (fp->kind == (uint32_t)STFS_FP_KIND_PREEMPT)) {
        if (fp->new_lba != STFS_CLUSTER_NONE) return STFS_BLK_OK;   /* 归还面必须没有新块 */
    } else {
        return STFS_BLK_OK;   /* 不认识的 kind：恢复侧解读不了 ⇒ 不算完整 */
    }
    *ok = 1u;
    return STFS_BLK_OK;
}

/**
 * 登记一条搬动脚印：**先落地面、后内存面**，两面同进同退。
 *
 * 返回 OK ⇒ 脚印**已经**在落地面可见（且已在内存面里）；返回非 OK ⇒ 原样透传，
 * 内存面**不记**，调用方（`defrag_impl`）据此**不释放旧块**（fail-closed）。
 * 落地面看不见的脚印不算脚印——这是"不许默默省掉"在这条路径上的落地。
 */
/**
 * 把一条脚印真正**登记**下来：**先落地面、后内存面**，两面同进同退。
 *
 * `fp` 的 `seq` 由本函数分配（调用方填的一律被覆盖——序号归本包，调用方不改）；
 * 成功 ⇒ `*fp` 回填成**从公开内存面读回来的那一份**（交出去的是"真看得见的"，
 * 不是"我以为写进去的"）；失败 ⇒ 落地面的码**原样透传** / 读不回报 `NO_FOOTPRINT`，
 * 内存面**不记**（内存面不许比日志记得更多）。
 *
 * 搬动面（`fp_register`）与回收面（`stfs_free_footprinted`）共用**这一个**登记点：
 * 两面写的是同一条序列、同一个 sink 契约，差别只在"有没有新块"（`new_lba`）。
 */
static stfs_blk_status_t fp_commit(const stfs_defrag_footprint_wiring_t *fp_wiring,
                                   stfs_defrag_footprint_t *fp,
                                   uint64_t *out_sink_calls) {
    stfs_defrag_footprint_t want;
    stfs_defrag_footprint_t back;
    uint64_t back_count = 0u;
    uint64_t back_total = 0u;
    stfs_blk_status_t rb;

    fp->seq = g_fp_seq + 1u;                /* 序号由本包分配，调用方不改 */
    want = *fp;
    if (out_sink_calls != 0) {
        *out_sink_calls = 1u;
    }
    rb = fp_wiring->sink(fp_wiring->sink_cookie, fp);
    if (rb != STFS_BLK_OK) {
        /* 落地面拒绝了 ⇒ 一个簇都不动；返回码**原样透传**（不改写成通用错误），
         * 否则宿主分不清"落地面自己失败了"与"包 70 出了问题"。 */
        return rb;
    }

    g_fp_seq = fp->seq;
    fp_ring_push(fp);

    /*
     * —— 内存面**回读校验**（B10 终局闸门：本包内存面的生产消费点）——
     * "登记成功"的含义是落地面与内存面**都**看得见。上面只是写了环；这里从**公开内存面**
     * 把刚登记的这条**读回来**再核一遍，三件事一起看：
     *   · `total`（累计成功登记次数）与 `count`（在册条数）都 ≥ 1 —— 真的进册了；
     *   · 最新一条**就是它**：有身份按身份查（`_latest_for`），身份未知按序号查末位
     *     （`file_id == 0` 时按身份查不成立，那是 `BADARG`，不是"找不到"）；
     *   · 读回的 `{seq, old_lba, new_lba, file_id}` 与刚要登记的**逐字段相同**。
     * 任一不成立 ⇒ 结局与"落地面拒绝"同规：**一个簇都不动**。
     * 内存面看不见的脚印不算脚印 —— 与"落地面看不见的脚印不算脚印"是同一条纪律。
     */
    rb = stfs_defrag_footprint_total(&back_total);
    if (rb != STFS_BLK_OK) {
        return rb;
    }
    rb = stfs_defrag_footprint_count(&back_count);
    if (rb != STFS_BLK_OK) {
        return rb;
    }
    if (want.file_id != 0u) {
        rb = stfs_defrag_footprint_latest_for(want.file_id, &back);
    } else if (back_count == 0u) {
        rb = STFS_BLK_ERR_NO_FOOTPRINT;   /* 环里一条都没有 = 上面那次 push 没生效 */
    } else {
        rb = stfs_defrag_footprint_at(back_count - 1u, &back);
    }
    if (rb != STFS_BLK_OK) {
        return rb;
    }
    if ((back_count < 1u) || (back_total < 1u) ||
        (back.seq != want.seq) || (back.old_lba != want.old_lba) ||
        (back.new_lba != want.new_lba) || (back.file_id != want.file_id)) {
        /* 本包自己的环与自己的返回值不一致 = 内存面被外力改过：明确报"没有"。 */
        return STFS_BLK_ERR_NO_FOOTPRINT;
    }
    /*
     * ③ 结构自洽（B10-P3，2026-12-14）：回读到的这一条还必须**完整**。
     * `complete()` 是「整条留或整条丢」的判据，也是 05 编码器同一条「能不能落盘」的判据。
     * 内存面能读回一条恢复侧解读不了的记录 ⇒ **不算登记成功**（与「落地面拒绝」同规）：
     * 留半条比不留更坏 —— 恢复侧会照着一个不存在的块走链。
     */
    {
        uint8_t complete = 0u;
        rb = stfs_defrag_footprint_complete(&back, &complete);
        if ((rb != STFS_BLK_OK) || (complete != 1u)) {
            return (rb != STFS_BLK_OK) ? rb : STFS_BLK_ERR_NO_FOOTPRINT;
        }
    }
    *fp = back;
    return STFS_BLK_OK;
}

/**
 * 登记一条**搬动**脚印（旧块 → 新块）：这一面在 B10 脚印批就有，行为一字未动，
 * 只是把"登记"这件事委托给 `fp_commit()`（回收面用的是**同一个**登记点）。
 */
static stfs_blk_status_t fp_register(const stfs_defrag_footprint_wiring_t *fp_wiring,
                                     const stfs_defrag_request_t *req,
                                     stfs_defrag_result_t *out) {
    stfs_defrag_footprint_t fp;
    stfs_blk_status_t rc;

    fp.seq = 0u;
    fp.old_lba = req->old_lba;
    fp.new_lba = req->new_lba;
    fp.file_id = req->file_id;              /* 身份**原样**带出：0 就是 0，不编 */
    fp.kind = (uint32_t)req->kind;
    fp.clusters = (uint32_t)req->old_block_clusters;

    rc = fp_commit(fp_wiring, &fp, &out->footprint_sink_calls);
    if (rc != STFS_BLK_OK) {
        out->footprint_failed = 1u;
        return rc;
    }
    out->footprint_seq = fp.seq;
    out->footprint_old_lba = fp.old_lba;
    out->footprint_new_lba = fp.new_lba;
    out->footprint_file_id = fp.file_id;
    out->footprint_registered = 1u;
    out->footprint_identity_reported = (fp.file_id != 0u) ? 1u : 0u;
    return STFS_BLK_OK;
}

/**
 * 实测父日志偏移：调一次探针，把"测到了 / 测到哪儿 / 是否成功"三件事落到 `out`。
 * 返回 1 表示**实测成立**（探针返回 OK 且 measured == 1），0 表示测不到。
 * 测不到时 `out->offset_probe_failed` 置 1（探针在但答不上来），
 * 探针缺失时它保持 0（区别"没接线"与"接线了但读不到"，两个事实都可见）。
 */
static uint8_t measure_offset(const stfs_defrag_wiring_t *wiring,
                              const stfs_defrag_request_t *req,
                              stfs_defrag_result_t *out, uint64_t *out_offset) {
    uint64_t got = 0u;
    uint8_t measured = 0u;
    stfs_blk_status_t rc;

    if (wiring->offset_probe == 0) {
        return 0u;              /* 未注入探针 = 未接线；probe_calls 保持 0 */
    }
    out->offset_probe_calls = 1u;
    rc = wiring->offset_probe(wiring->offset_probe_cookie, req->file_id,
                              req->old_lba, req->new_lba, &got, &measured);
    if ((rc != STFS_BLK_OK) || (measured != 1u)) {
        out->offset_probe_failed = 1u;
        return 0u;
    }
    out->offset_measured = 1u;
    out->offset_cluster = got;
    *out_offset = got;
    return 1u;
}

/* 包内私有：把 `defrag_impl` 的三个可选项打成一包传（实测 / 脚印 / 冷却）。
 * 这样做是为了**每个入口只认自己那一面**：旧入口三个都关、脚印面只开到脚印、
 * 冷却面必须把冷却打开且闸门非空（否则 NOT_WIRED）。 */
typedef struct defrag_faces {
    uint8_t                                require_measured;
    uint8_t                                require_footprint;
    uint8_t                                require_cooling;
    uint8_t                                pad;
    const stfs_defrag_wiring_t            *wiring;
    const stfs_defrag_footprint_wiring_t  *fp_wiring;
    const stfs_cooling_gate_t             *gate;
} defrag_faces_t;

/* 共同实现。require_measured == 1 时走实测面；否则走旧面（自述 + 显式标记）。
 * require_footprint == 1（B10 脚印面）时，实测之后**必须**先登记脚印再释放旧块。
 * require_cooling == 1（B10-S4 冷却面）时，释放这一步由 `stfs_cooling_gate_eval()`
 * 决定：冷透 ⇒ FREE；没冷透 ⇒ DELAYED（不落 FREE_OLD、账记为"没释放"）。 */
static stfs_blk_status_t defrag_impl(const stfs_defrag_request_t *req,
                                     const defrag_faces_t *faces,
                                     stfs_defrag_result_t *out) {
    uint64_t i;
    uint64_t actual = 0u;
    uint64_t free_seq = 0u;
    uint8_t reusable = 0u;
    stfs_blk_status_t rc;

    if ((req == 0) || (faces == 0) || (out == 0)) return STFS_BLK_ERR_BADARG;
    if (req->old_block_clusters == 0) return STFS_BLK_ERR_BADARG;
    if ((req->kind != STFS_VOLUME_DATA) && (req->kind != STFS_VOLUME_BOOTABLE))
        return STFS_BLK_ERR_BADARG;
    if ((req->is_kernel_file > 1u) || (req->allow_kernel_file_move > 1u) ||
        (req->enforce_kernel_gate > 1u) || (req->stop_after_offset_update > 1u))
        return STFS_BLK_ERR_BADARG;
    /* 脚印里的 `clusters` 是 uint32：装不下就红，**绝不悄悄截断**
     * （截断 = 恢复侧照着一个比实际短的块去走链，是静默损坏）。 */
    if (faces->require_footprint && (req->old_block_clusters > (uint64_t)0xFFFFFFFFu))
        return STFS_BLK_ERR_BADARG;

    /* 接线参数本身填错 = 调用方误用，与"没接线"分开报（BADARG ≠ NOT_WIRED）。
     * 先于一切状态改动判定，保证失败时 out 一个字节都没被写。 */
    if (faces->require_measured && (faces->wiring != 0)) {
        if ((faces->wiring->struct_size < STFS_DEFRAG_WIRING_MIN_BYTES) ||
            (faces->wiring->reserved0 != 0u)) {
            return STFS_BLK_ERR_BADARG;
        }
    }
    if (faces->require_footprint && (faces->fp_wiring != 0)) {
        if ((faces->fp_wiring->struct_size < STFS_DEFRAG_FP_WIRING_MIN_BYTES) ||
            (faces->fp_wiring->reserved0 != 0u)) {
            return STFS_BLK_ERR_BADARG;
        }
    }
    /* B10-S4：闸门入参先**只判合法性**（阈值缺省、require_both 越界、指针空），
     * 判定结果此时不用——真正的判定结果在释放那一步才说话。位置刻意在
     * `result_clear` **之前**：闸门填错时 out 一字未写，不可能留下
     * "脚印已登记却因为闸门非法而没释放"的中间态。
     * 闸门为空的场合**不走这里**：那是"没接线"，由下面 `result_clear` 之后的
     * `cooling_unwired` 分支报 `NOT_WIRED`（两者分开报，与 BADARG ≠ NOT_WIRED 同规）。 */
    if (faces->require_cooling && (faces->gate != 0)) {
        rc = stfs_cooling_gate_eval(faces->gate, &reusable);
        if (rc != STFS_BLK_OK) {
            return rc;
        }
    }

    result_clear(out);
    out->kind = req->kind;
    out->file_id = req->file_id;
    out->kernel_file = req->is_kernel_file;

    /* 脚印面**未接线就是红**：判定在一切分级之前（含内核闸门之前）。
     * 理由：这一面的语义是"每次搬动都必须留脚印"，调用方连落地面都没给，
     * 就是误用——与请求内容无关，因此不管这次会不会真的迁移，都要红。
     * （与 `stfs_defrag_block_wired()` 的接线判定放在迁移段不同：那一面
     *  "不迁移就不需要偏移"，旧调用方走的正是闸门路径，故按需才判。） */
    if (faces->require_footprint && ((faces->fp_wiring == 0) || (faces->fp_wiring->sink == 0))) {
        out->footprint_unwired = 1u;
        return STFS_BLK_ERR_NOT_WIRED;
    }
    /* B10-S4：冷却面**未接线也是红**（同一个规矩）。闸门为空时连一次判定都
     * 做不了，"没冷透"和"冷透"都无从谈起——不许默认放行。 */
    if (faces->require_cooling && (faces->gate == 0)) {
        out->cooling_unwired = 1u;
        return STFS_BLK_ERR_NOT_WIRED;
    }

    /* 内核文件闸门：可引导卷 + 内核文件 + 闸门开启 ⇒ 绝不迁移。
     * allow_kernel_file_move 即使为 1 也不放行（这也是负对照的入口）。
     * 闸门在探针之前：**不迁移就不需要偏移**，故此路径不受"未接线"影响
     * （包 90 / B0 的既存调用方走的正是这条路径，因此旧面 ABI 不必动）。 */
    if (req->is_kernel_file && (req->kind == STFS_VOLUME_BOOTABLE) &&
        req->enforce_kernel_gate) {
        out->old_lba = req->old_lba;
        out->new_lba = req->old_lba;
        out->migrated = 0;
        out->offset_points_to_new = 0;
        out->old_block_readable = 1;
        out->old_block_released = 0;
        return STFS_BLK_OK;
    }

    /* 迁移路径：先把意图如实带出（此时**尚未**动任何东西）。 */
    out->old_lba = req->old_lba;
    out->new_lba = req->new_lba;
    out->migrated = 0;
    out->old_block_readable = 1;   /* 还没释放，旧块当然仍可读 */
    out->old_block_released = 0;

    if (faces->require_measured) {
        /* 第 ①步：**实测**父日志偏移当前指向哪里。
         * 测不到（没接线 / 探针读不到）⇒ NOT_WIRED：不声称顺序、不落 trace、
         * 不释放旧块。`measure_offset()` 里那个 `offset_probe == 0` 分支**是活代码**：
         * 上面只挡 `wiring == NULL`，"接线结构在、探针不在"由它挡。 */
        if (faces->wiring == 0) {
            return STFS_BLK_ERR_NOT_WIRED;
        }
        if (measure_offset(faces->wiring, req, out, &actual) == 0u) {
            return STFS_BLK_ERR_NOT_WIRED;
        }
        /* 第 ②步：实测值必须真的等于目标新块，否则释放旧块就会留悬空引用。 */
        if (actual != req->new_lba) {
            out->offset_matches_new = 0u;
            out->offset_points_to_new = 0u;
            return STFS_BLK_ERR_OFFSET_MISMATCH;
        }
        out->offset_matches_new = 1u;
    } else {
        /* 旧面：没有实测凭据，如实标明"这是自述"。 */
        out->offset_self_reported = 1u;
    }

    out->offset_points_to_new = 1u;
    out->migrated = 1u;

    trace_push(&out->trace, STFS_DEFRAG_ACT_OFFSET_UPDATE, 1u);
    out->trace.offset_update_seq = 1u;

    /* 第 ③步（B10）：**先登记脚印**。位置是刻意的：
     *   · 在实测通过之后 —— 不迁移就没有脚印，绝不留"其实没搬却留了脚印"的假凭据；
     *   · 在释放旧块之前 —— 放掉旧块而没留脚印，链就断在这里（静默损坏）；
     *   · 在逐点中断**之前** —— 于是注入的中断正好停在"脚印已登记、旧块未释放"，
     *     这正是"登记先于释放"这条硬顺序的**可复现证据**（不是自述）。
     * 落地面拒绝 ⇒ 原样透传其码、`footprint_failed = 1`、旧块一个簇都不放。 */
    if (faces->require_footprint) {
        rc = fp_register(faces->fp_wiring, req, out);
        if (rc != STFS_BLK_OK) {
            return rc;
        }
        trace_push(&out->trace, STFS_DEFRAG_ACT_FOOTPRINT, 2u);
        out->trace.footprint_seq = 2u;
    }

    if (req->stop_after_offset_update) {
        out->interrupted = 1u;
        return STFS_BLK_OK;
    }

    /* B10-S4：冷却闸门在**释放动作之前**说话，而且说的是同一件事（`reusable`）：
     * 函数开头已经用 `stfs_cooling_gate_eval()`（与普通释放路径**同一个函数**）
     * 判过一次，这里只取结果。没冷透 ⇒ 旧块转 **DELAYED**：
     *   · **不落 `FREE_OLD`**：释放没完成就不许在 trace 上记账成完成；
     *   · `old_block_released = 0`、`old_block_readable = 1`：旧块还在，仍可读
     *     （`stfs_defrag_state_consistent()` 的自洽性因此照旧成立，无悬空引用）；
     *   · `delayed_to_cool = 1`：如实标记"这些簇在等冷却"，由
     *     `stfs_delayed_release_cooled()`（同一个闸门）在冷透之后才放；
     *   · 分配器**天然**不会碰 DELAYED（`stfs_alloc_cluster_usable()`，AC-70.8），
     *     所以"没冷透就不可复用"不靠本函数自觉，而由既有规则保证。 */
    if (faces->require_cooling) {
        out->cooling_checked = 1u;
        if (reusable == 0u) {
            out->delayed_to_cool = 1u;
            if (req->old_block_states != 0) {
                for (i = 0; i < req->old_block_clusters; ++i) {
                    req->old_block_states[i] = STFS_CLUSTER_DELAYED;
                }
            }
            return STFS_BLK_OK;
        }
        out->cooling_reusable = 1u;   /* 冷透：下面按常规释放（转 FREE） */
    }

    /* 丢掉旧块这一笔的序号：旧的两个入口仍是 2（旧断言一字不动），
     * 脚印面因为中间插了一笔脚印，故是 3 —— `offset_update_seq(1) <
     * footprint_seq(2) < free_old_seq(3)`，先后关系在同一条 trace 上直接可读。 */
    free_seq = faces->require_footprint ? 3u : 2u;
    trace_push(&out->trace, STFS_DEFRAG_ACT_FREE_OLD, free_seq);
    out->trace.free_old_seq = free_seq;
    out->old_block_released = 1u;
    out->old_block_readable = 0u;

    if (req->old_block_states != 0) {
        for (i = 0; i < req->old_block_clusters; ++i) {
            req->old_block_states[i] = STFS_CLUSTER_FREE;
        }
    }
    return STFS_BLK_OK;
}

/* 三个入口各自装配自己那一面：旧面三个都关，脚印面开到脚印，冷却面开到冷却。
 * 一律**显式给全**（不依赖零初始化），免得将来加入口时漏字段。 */
static void faces_none(defrag_faces_t *faces) {
    faces->require_measured = 0u;
    faces->require_footprint = 0u;
    faces->require_cooling = 0u;
    faces->pad = 0u;
    faces->wiring = 0;
    faces->fp_wiring = 0;
    faces->gate = 0;
}

stfs_blk_status_t stfs_defrag_block(const stfs_defrag_request_t *req,
                                    stfs_defrag_result_t *out) {
    defrag_faces_t faces;
    faces_none(&faces);
    return defrag_impl(req, &faces, out);
}

stfs_blk_status_t stfs_defrag_block_wired(const stfs_defrag_request_t *req,
                                          const stfs_defrag_wiring_t *wiring,
                                          stfs_defrag_result_t *out) {
    defrag_faces_t faces;
    faces_none(&faces);
    faces.require_measured = 1u;
    faces.wiring = wiring;
    return defrag_impl(req, &faces, out);
}

stfs_blk_status_t stfs_defrag_block_footprinted(const stfs_defrag_request_t *req,
                                                const stfs_defrag_wiring_t *wiring,
                                                const stfs_defrag_footprint_wiring_t *fp_wiring,
                                                stfs_defrag_result_t *out) {
    defrag_faces_t faces;
    /* 脚印面 = 实测面 + 脚印：偏移仍必须**实测**成立，本面不提供"自述"捷径。 */
    faces_none(&faces);
    faces.require_measured = 1u;
    faces.require_footprint = 1u;
    faces.wiring = wiring;
    faces.fp_wiring = fp_wiring;
    return defrag_impl(req, &faces, out);
}

stfs_blk_status_t stfs_defrag_block_cooled(const stfs_defrag_request_t *req,
                                           const stfs_defrag_wiring_t *wiring,
                                           const stfs_defrag_footprint_wiring_t *fp_wiring,
                                           const stfs_cooling_gate_t *gate,
                                           stfs_defrag_result_t *out) {
    defrag_faces_t faces;
    /* 冷却面 = 实测面 + 脚印 + 闸门：搬动必须先留脚印（旧 → 新可追），释放
     * 必须由闸门说了算。闸门为空 ⇒ NOT_WIRED（见 `defrag_impl`）。 */
    faces_none(&faces);
    faces.require_measured = 1u;
    faces.require_footprint = 1u;
    faces.require_cooling = 1u;
    faces.wiring = wiring;
    faces.fp_wiring = fp_wiring;
    faces.gate = gate;
    return defrag_impl(req, &faces, out);
}

/* ══════════════════════════════════════════════════════════════════════
 * B10-R · **回收面**（删除 / 回收 / 压力抢占）
 *
 * 与搬动面的关系：**同一个**脚印登记点（`fp_commit()`）、**同一条**序号序列、
 * **同一个** sink 契约。差别只有一处：本面没有"新块"，于是 `new_lba == STFS_CLUSTER_NONE`
 * （= "无对象"哨兵，**全 1 而不是 0**：簇号 0 是合法簇号，人类 2026-11-11 裁定 G70-11），
 * `kind` 说原因（RELEASE / PREEMPT）。
 *
 * 为什么回收必须走这里：`40-元数据引擎/dir.c` 的清扫在落墓碑后直落
 * `host.free_clusters`，没有脚印也没有冷却 —— 那正是设计点名的"绕过 B10 的旁路"。
 * 把回收接到本入口之后，"删了就真能回收"与"旧块可回溯"是**同一件事**：
 * 脚印在释放之前登记，恢复侧顺着 `{old_lba, seq}` 就能查"这块曾被谁拥有"。
 *
 * 顺序（每一步都在失败时**不留下半份效果**）：
 *   ① 入参与接线先判（BADARG / NOT_WIRED 两件事分开报）；
 *   ② 区间与状态表整段预校验（RANGE / STATE），一个字节都不改；
 *   ③ 闸门判词（唯一实现点），入参非法 ⇒ BADARG，状态表与 out 都一字未写；
 *   ④ **登记脚印**（先落地面、后内存面，两面同进同退）——失败 ⇒ 一个簇都不动；
 *   ⑤ 只有到这一步才写状态表：冷透 ⇒ FREE；没冷透且未授权抢占 ⇒ DELAYED；
 *      没冷透但授权抢占 ⇒ FREE（**脚印照记**，kind = PREEMPT）。
 * ══════════════════════════════════════════════════════════════════════ */
static void free_result_clear(stfs_free_footprint_result_t *out) {
    uint32_t i;

    out->footprint_seq = 0u;
    out->old_lba = STFS_CLUSTER_NONE;   /* 哨兵：簇 0 是合法簇号，不能拿 0 表示"没有" */
    out->file_id = 0u;
    out->released_clusters = 0u;
    out->delayed_clusters = 0u;
    out->footprint_sink_calls = 0u;
    out->kind = (uint32_t)STFS_FP_KIND_RELEASE;
    out->footprint_registered = 0u;
    out->footprint_unwired = 0u;
    out->footprint_failed = 0u;
    out->footprint_identity_reported = 0u;
    out->cooling_checked = 0u;
    out->cooling_reusable = 0u;
    out->preempted = 0u;
    out->cooling_unwired = 0u;
    out->state_written = 0u;
    for (i = 0u; i < (uint32_t)sizeof(out->pad); ++i) {
        out->pad[i] = 0u;
    }
}

stfs_blk_status_t stfs_free_footprinted(const stfs_free_footprint_request_t *req,
                                        const stfs_defrag_footprint_wiring_t *fp_wiring,
                                        const stfs_cooling_gate_t *gate,
                                        stfs_free_footprint_result_t *out) {
    stfs_defrag_footprint_t fp;
    uint64_t i;
    uint64_t end;
    uint64_t sink_calls = 0u;
    uint8_t reusable = 0u;
    stfs_blk_status_t rc;

    if ((req == 0) || (out == 0)) {
        return STFS_BLK_ERR_BADARG;
    }
    /* 接线参数本身填错 = 调用方误用，与"没接线"分开报（BADARG ≠ NOT_WIRED）。
     * 先于一切状态改动判定，保证失败时 out 一个字节都没被写。 */
    if (fp_wiring != 0) {
        if ((fp_wiring->struct_size < STFS_DEFRAG_FP_WIRING_MIN_BYTES) ||
            (fp_wiring->reserved0 != 0u)) {
            return STFS_BLK_ERR_BADARG;
        }
    }
    if (req->preempt > 1u) {
        return STFS_BLK_ERR_BADARG;    /* 布尔入参只认 0 / 1，不猜 */
    }
    /* 簇数 0 是"放 0 个不算成功" ⇒ 拒。
     *
     * **簇号 0 不再拒**（人类 2026-11-11 裁定 G70-11）：簇号 0 是合法簇号，生产分配器的
     * 可分配区首簇就是 0（tools/stfs_use.c:1175）。旧写法把它当"无对象"，后果是卷首簇
     * 一旦分配出去就**永远无法通过回收面释放**（入口直接 BADARG），而且那条特例分支
     * 正是最容易在别的入口漏掉的地方。"无对象"的哨兵改为 STFS_CLUSTER_NONE（全 1）。 */
    if (req->clusters == 0u) {
        return STFS_BLK_ERR_BADARG;
    }
    /* 脚印里的 `clusters` 是 uint32：装不下就红，**绝不悄悄截断**
     * （截断 = 恢复侧照着一个比实际短的块去走链，是静默损坏）。 */
    if (req->clusters > (uint64_t)0xFFFFFFFFu) {
        return STFS_BLK_ERR_BADARG;
    }
    /* 区间越界 / 状态不合规：**在任何效果之前**整段判完（不截断、不部分生效）。 */
    if (req->states != 0) {
        if (req->cluster >= req->state_count) {
            return STFS_BLK_ERR_RANGE;
        }
        if (req->clusters > req->state_count - req->cluster) {
            return STFS_BLK_ERR_RANGE;
        }
        end = req->cluster + req->clusters;    /* 上式已保证不回绕 */
        for (i = req->cluster; i < end; i++) {
            /* 只认"已用"或"延迟释放"：回收一个**空闲**簇就是把别人的块放走
             * （最坏的一种静默损坏）⇒ 整段拒绝，一个簇都不动。 */
            if ((req->states[i] != STFS_CLUSTER_USED) &&
                (req->states[i] != STFS_CLUSTER_DELAYED)) {
                return STFS_BLK_ERR_STATE;
            }
        }
    }

    /* 两个面**未接线就是红**（与脚印面 / 冷却面同一个规矩）：调用方连落地面或闸门都
     * 没给，就是误用 —— 不管这次会不会真的释放，都要红，且一个簇都不动。 */
    if ((fp_wiring == 0) || (fp_wiring->sink == 0)) {
        free_result_clear(out);
        out->footprint_unwired = 1u;
        return STFS_BLK_ERR_NOT_WIRED;
    }
    if (gate == 0) {
        free_result_clear(out);
        out->cooling_unwired = 1u;
        return STFS_BLK_ERR_NOT_WIRED;
    }

    /* 闸门判词：**唯一实现点**（与两条既有释放路径同一个函数）。入参非法（阈值缺省等）
     * ⇒ BADARG 原样上浮，此时 out 一字未写、状态表一字未改 —— 0 不是"冷却期 0"。 */
    rc = stfs_cooling_gate_eval(gate, &reusable);
    if (rc != STFS_BLK_OK) {
        return rc;
    }

    free_result_clear(out);
    out->old_lba = req->cluster;
    out->file_id = req->file_id;
    out->cooling_checked = 1u;
    out->cooling_reusable = (reusable != 0u) ? 1u : 0u;

    /* 脚印的原因由**真判词**决定，不由"调用方授权了抢占"决定：
     * 冷透了才放的，记 RELEASE（不许记成抢占 —— 那是把没发生的事写成证据）；
     * 没冷透却按压力取舍收回可用池的，才记 PREEMPT。 */
    out->kind = ((reusable == 0u) && (req->preempt != 0u))
                    ? (uint32_t)STFS_FP_KIND_PREEMPT
                    : (uint32_t)STFS_FP_KIND_RELEASE;

    fp.seq = 0u;
    fp.old_lba = req->cluster;
    fp.new_lba = STFS_CLUSTER_NONE;     /* 没有新块：归还，不是搬动（哨兵全 1，不是 0 —— 簇 0 合法） */
    fp.file_id = req->file_id;
    fp.kind = out->kind;
    fp.clusters = (uint32_t)req->clusters;

    /* 第 ④ 步：**先登记脚印**，成功后才有资格动状态表。 */
    rc = fp_commit(fp_wiring, &fp, &sink_calls);
    out->footprint_sink_calls = sink_calls;
    if (rc != STFS_BLK_OK) {
        out->footprint_failed = 1u;
        return rc;
    }
    out->footprint_seq = fp.seq;
    out->old_lba = fp.old_lba;
    out->file_id = fp.file_id;
    out->footprint_registered = 1u;
    out->footprint_identity_reported = (fp.file_id != 0u) ? 1u : 0u;

    /* 第 ⑤ 步：判词落到状态表上。状态表缺失 ⇒ 一个状态都不写（`state_written == 0`），
     * 由调用方按 `cooling_reusable` / `preempted` 执行 —— 本函数不谎称"已放"。 */
    if (req->states != 0) {
        end = req->cluster + req->clusters;
        if (reusable != 0u) {
            for (i = req->cluster; i < end; i++) {
                req->states[i] = STFS_CLUSTER_FREE;
            }
            out->released_clusters = req->clusters;
        } else if (req->preempt != 0u) {
            /* 压力取舍：可存性优先 —— 越过冷却窗口收回可用池，**脚印已经先记下**。 */
            for (i = req->cluster; i < end; i++) {
                req->states[i] = STFS_CLUSTER_FREE;
            }
            out->released_clusters = req->clusters;
            out->preempted = 1u;
        } else {
            /* 没冷透：只进延迟释放（不可被新写入占用）。这不是失败 —— 冷透后再放。 */
            for (i = req->cluster; i < end; i++) {
                req->states[i] = STFS_CLUSTER_DELAYED;
            }
            out->delayed_clusters = req->clusters;
        }
        out->state_written = 1u;
    } else if ((reusable == 0u) && (req->preempt != 0u)) {
        out->preempted = 1u;           /* 判词是"抢占"，执行归调用方（状态表没给） */
    }
    return STFS_BLK_OK;
}

/* ══════════════════════════════════════════════════════════════════════
 * 裁定 2026-11-12 §1 · **整块蒸发**（文件夹整树回收）的留痕通道
 *
 * 顺序（每一步失败都**不留下半份效果**）：
 *   ① 入参 / 接线 / 每段几何先判（BADARG / RANGE / STATE / OVERLAP）；
 *   ② 段与段**重叠** ⇒ OVERLAP（同一批簇放走两次 = 两个权威）；
 *   ③ 闸门判词（唯一实现点）；
 *   ④ **环容量先判**（count + extent_count > SLOTS ⇒ FP_FULL）：先判才敢整批登记，
 *      因为环满时"登记了再回滚"会**丢掉被覆盖的最旧一条** —— 回滚就不是无损的了；
 *   ⑤ 整批登记脚印（每段一条，seq 连续）；任一条失败 ⇒ **快照回滚**，一个簇都不动；
 *   ⑥ 只有到这一步才写状态表（整批判词一致）。
 *
 * 为什么区间必须是"一次蒸发"的身份：单条脚印只有一对 {old_lba, clusters}，
 * 装不下 N 段；"统一的一个文件"落在**同一 seq 区间 + 同一 file_id** 上。
 * 区间不完整 ⇒ 恢复侧整段丢弃（半份历史比没有历史更坏）。
 * ══════════════════════════════════════════════════════════════════════ */

typedef struct fp_ring_snapshot {
    uint32_t count;
    uint32_t next;
    uint64_t total;
    uint64_t seq;
    uint32_t gen[STFS_DEFRAG_FOOTPRINT_SLOTS];   /* B10-P3：代数随条目一起回滚 */
} fp_ring_snapshot_t;

static void fp_ring_save(fp_ring_snapshot_t *s) {
    uint32_t i;
    s->count = g_fp_count;
    s->next  = g_fp_next;
    s->total = g_fp_total;
    s->seq   = g_fp_seq;
    for (i = 0u; i < (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS; ++i) {
        s->gen[i] = g_fp_gen[i];
    }
}

static void fp_ring_restore(const fp_ring_snapshot_t *s) {
    uint32_t i;
    g_fp_count = s->count;
    g_fp_next  = s->next;
    g_fp_total = s->total;
    g_fp_seq   = s->seq;
    for (i = 0u; i < (uint32_t)STFS_DEFRAG_FOOTPRINT_SLOTS; ++i) {
        g_fp_gen[i] = s->gen[i];
    }
}

static void evap_result_clear(stfs_evaporate_result_t *out) {
    uint32_t i;

    out->footprint_first_seq = 0u;
    out->footprint_last_seq = 0u;
    out->extents_registered = 0u;
    out->clusters_total = 0u;
    out->released_clusters = 0u;
    out->delayed_clusters = 0u;
    out->footprint_sink_calls = 0u;
    out->file_id = 0u;
    out->kind = (uint32_t)STFS_FP_KIND_RELEASE;
    out->footprint_registered = 0u;
    out->footprint_range_complete = 0u;
    out->footprint_unwired = 0u;
    out->footprint_failed = 0u;
    out->footprint_identity_reported = 0u;
    out->cooling_checked = 0u;
    out->cooling_reusable = 0u;
    out->preempted = 0u;
    out->cooling_unwired = 0u;
    out->state_written = 0u;
    for (i = 0u; i < (uint32_t)sizeof(out->pad); ++i) {
        out->pad[i] = 0u;
    }
}

stfs_blk_status_t stfs_evaporate_footprinted(const stfs_evaporate_request_t *req,
                                             const stfs_defrag_footprint_wiring_t *fp_wiring,
                                             const stfs_cooling_gate_t *gate,
                                             stfs_evaporate_result_t *out) {
    stfs_defrag_footprint_t fp;
    fp_ring_snapshot_t snap;
    uint64_t sink_calls = 0u;
    uint64_t calls = 0u;
    uint64_t total = 0u;
    uint8_t reusable = 0u;
    uint32_t i;
    uint32_t j;
    stfs_blk_status_t rc;

    if ((req == 0) || (out == 0)) {
        return STFS_BLK_ERR_BADARG;
    }
    if (fp_wiring != 0) {
        if ((fp_wiring->struct_size < STFS_DEFRAG_FP_WIRING_MIN_BYTES) ||
            (fp_wiring->reserved0 != 0u)) {
            return STFS_BLK_ERR_BADARG;
        }
    }
    if (req->preempt > 1u) {
        return STFS_BLK_ERR_BADARG;
    }
    if ((req->extents == 0) || (req->extent_count == 0u) ||
        (req->extent_count > (uint32_t)STFS_EVAPORATE_EXTENT_MAX)) {
        return STFS_BLK_ERR_BADARG;
    }
    /* 每段几何先判：簇数 0 不是"蒸发了 0 个"（那是误用），簇号 0 是**合法**簇号。 */
    for (i = 0u; i < req->extent_count; ++i) {
        const stfs_evaporate_extent_t *e = &req->extents[i];
        if (e->clusters == 0u) {
            return STFS_BLK_ERR_BADARG;
        }
        if (e->clusters > (uint64_t)0xFFFFFFFFu) {
            return STFS_BLK_ERR_BADARG;   /* 脚印里的 clusters 是 u32：装不下就红，绝不截断 */
        }
        if (e->cluster > (~((uint64_t)0) - e->clusters)) {
            return STFS_BLK_ERR_RANGE;    /* 首簇 + 簇数回绕 */
        }
        if (req->states != 0) {
            if (e->cluster >= req->state_count) {
                return STFS_BLK_ERR_RANGE;
            }
            if (e->clusters > req->state_count - e->cluster) {
                return STFS_BLK_ERR_RANGE;
            }
        }
        total += e->clusters;
    }
    /* 段间重叠：同一批簇被放走两次 = 两个权威 ⇒ 整批拒绝（不静默合并）。 */
    for (i = 0u; i < req->extent_count; ++i) {
        for (j = i + 1u; j < req->extent_count; ++j) {
            uint64_t a0 = req->extents[i].cluster;
            uint64_t a1 = a0 + req->extents[i].clusters;
            uint64_t b0 = req->extents[j].cluster;
            uint64_t b1 = b0 + req->extents[j].clusters;
            if ((a0 < b1) && (b0 < a1)) {
                return STFS_BLK_ERR_OVERLAP;
            }
        }
    }
    /* 段里的簇只认"已用"或"延迟释放"：放走一个**空闲**簇就是把别人的块放走。 */
    if (req->states != 0) {
        for (i = 0u; i < req->extent_count; ++i) {
            uint64_t k;
            uint64_t end = req->extents[i].cluster + req->extents[i].clusters;
            for (k = req->extents[i].cluster; k < end; ++k) {
                if ((req->states[k] != STFS_CLUSTER_USED) &&
                    (req->states[k] != STFS_CLUSTER_DELAYED)) {
                    return STFS_BLK_ERR_STATE;
                }
            }
        }
    }

    /* 两个面**未接线就是红**（与单段回收面同一个规矩）。 */
    if ((fp_wiring == 0) || (fp_wiring->sink == 0)) {
        evap_result_clear(out);
        out->footprint_unwired = 1u;
        return STFS_BLK_ERR_NOT_WIRED;
    }
    if (gate == 0) {
        evap_result_clear(out);
        out->cooling_unwired = 1u;
        return STFS_BLK_ERR_NOT_WIRED;
    }

    rc = stfs_cooling_gate_eval(gate, &reusable);
    if (rc != STFS_BLK_OK) {
        return rc;   /* 入参非法 ⇒ out 一字未写、状态表一字未改（0 不是"冷却期 0"） */
    }

    /* 环容量先判：整批装不下就整批拒绝，且**在登记之前**判 —— 环满时"先记再回滚"
     * 会丢掉被覆盖的最旧一条，回滚就不是无损的了。 */
    if ((uint64_t)g_fp_count + (uint64_t)req->extent_count >
        (uint64_t)STFS_DEFRAG_FOOTPRINT_SLOTS) {
        evap_result_clear(out);
        out->clusters_total = total;
        out->file_id = req->file_id;
        out->footprint_identity_reported = (req->file_id != 0u) ? 1u : 0u;
        return STFS_BLK_ERR_FP_FULL;
    }

    evap_result_clear(out);
    out->clusters_total = total;
    out->file_id = req->file_id;
    out->footprint_identity_reported = (req->file_id != 0u) ? 1u : 0u;
    out->cooling_checked = 1u;
    out->cooling_reusable = (reusable != 0u) ? 1u : 0u;
    out->kind = ((reusable == 0u) && (req->preempt != 0u))
                    ? (uint32_t)STFS_FP_KIND_PREEMPT
                    : (uint32_t)STFS_FP_KIND_RELEASE;

    /* 整批登记：每段一条，seq 连续（区间 = 同一次蒸发的身份）。 */
    fp_ring_save(&snap);
    for (i = 0u; i < req->extent_count; ++i) {
        fp.seq = 0u;
        fp.old_lba = req->extents[i].cluster;
        fp.new_lba = STFS_CLUSTER_NONE;   /* 归还：没有新块（哨兵全 1，簇 0 合法） */
        fp.file_id = req->file_id;
        fp.kind = out->kind;
        fp.clusters = (uint32_t)req->extents[i].clusters;
        rc = fp_commit(fp_wiring, &fp, &calls);
        sink_calls += calls;
        if (rc != STFS_BLK_OK) {
            /* 落地面 / 内存面任一拒绝 ⇒ 整批作废：环回到调用前，状态表一个字节都不动。
             * **报告也必须整批作废**：已经记进去的前几段要一起清零 —— 否则结果里
             * `extents_registered == 1` 会让宿主以为"记了一段"，而那段已被回滚掉。 */
            fp_ring_restore(&snap);
            out->footprint_sink_calls = sink_calls;
            out->footprint_failed = 1u;
            out->extents_registered = 0u;
            out->footprint_first_seq = 0u;
            out->footprint_last_seq = 0u;
            out->footprint_range_complete = 0u;
            return rc;
        }
        if (i == 0u) {
            out->footprint_first_seq = fp.seq;
        }
        out->footprint_last_seq = fp.seq;
        out->extents_registered += 1u;
    }
    out->footprint_sink_calls = sink_calls;
    out->footprint_registered = 1u;
    out->footprint_range_complete = 1u;   /* 全成才有资格说"区间完整" */

    /* 判词落到状态表上（整批一致）。状态表缺失 ⇒ 一个状态都不写，由调用方执行。 */
    if (req->states != 0) {
        for (i = 0u; i < req->extent_count; ++i) {
            uint64_t k;
            uint64_t end = req->extents[i].cluster + req->extents[i].clusters;
            for (k = req->extents[i].cluster; k < end; ++k) {
                if (reusable != 0u) {
                    req->states[k] = STFS_CLUSTER_FREE;
                } else if (req->preempt != 0u) {
                    req->states[k] = STFS_CLUSTER_FREE;   /* 压力取舍：脚印已先记 */
                } else {
                    req->states[k] = STFS_CLUSTER_DELAYED;
                }
            }
        }
        if (reusable != 0u) {
            out->released_clusters = total;
        } else if (req->preempt != 0u) {
            out->released_clusters = total;
            out->preempted = 1u;
        } else {
            out->delayed_clusters = total;
        }
        out->state_written = 1u;
    } else if ((reusable == 0u) && (req->preempt != 0u)) {
        out->preempted = 1u;
    }
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_defrag_trace_order_ok(const stfs_defrag_trace_t *trace,
                                             uint8_t *ok_out) {
    if ((trace == 0) || (ok_out == 0)) return STFS_BLK_ERR_BADARG;
    *ok_out = 0u;
    if (trace->count == 0) return STFS_BLK_ERR_BADARG;
    if ((trace->offset_update_seq == 0) || (trace->free_old_seq == 0))
        return STFS_BLK_OK;
    *ok_out = (trace->offset_update_seq < trace->free_old_seq) ? 1u : 0u;
    return STFS_BLK_OK;
}

stfs_blk_status_t stfs_defrag_state_consistent(const stfs_defrag_result_t *res,
                                               uint8_t *ok_out) {
    if ((res == 0) || (ok_out == 0)) return STFS_BLK_ERR_BADARG;
    *ok_out = 0u;
    if (!res->old_block_released) {
        *ok_out = res->old_block_readable ? 1u : 0u;
        return STFS_BLK_OK;
    }
    *ok_out = res->offset_points_to_new ? 1u : 0u;
    return STFS_BLK_OK;
}
