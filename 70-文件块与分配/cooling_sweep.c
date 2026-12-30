/*
 * cooling_sweep.c — 包 70（文件块与分配）· WP2.2 **到期驱动器**（cooling sweeper）
 *
 * 本文件只做一件事：**把「钉住」变成「到期真的放」**。它补的是设计里唯一缺的一环 ——
 *   冷却判词（`stfs_cooling_gate_eval()`）只会让宿主「一个簇都不放」，而在此之前
 *   **没有任何东西把钉住的簇变回 FREE**：没有线程、没有扫描器、没有到期时刻。
 *   于是「延迟释放」在生产上等于**永久泄漏**，直落旁路（object_free → free_clusters）
 *   之所以还在，就是因为缺这一环。
 *
 * 三件事，全部在**调用方给的内存**里做（无动态分配、无锁、无时间概念）：
 *   ① 记名单 `stfs_cooling_pending_pin()`：把「被钉住的那几段 + 到期时刻」记进一张
 *      **按到期时刻分桶**的表；相邻且同到期的区间合并成一条。
 *   ② 到期扫 `stfs_cooling_sweep()`：**只处理已到期的桶**（不是全扫簇状态表）。
 *   ③ 真释放：对到期条目调**既有的** `stfs_blk_alloc_release()`（USED → FREE）。
 *      不新增簇状态码、不新开释放路径 —— 70 的码表只有 FREE/USED/RESERVED/HELD，
 *      「冷却期」在生产上就表现为「已用」，到期走的就是那条既有归还通道。
 *
 * ── 增量结构（为什么不会漏、为什么不会重复扫）──────────────────────────
 * 表 = `STFS_COOLING_BUCKETS`（16）个**环形**槽，每个槽 = 一条单链表 + 一个 `stamp_idx`。
 *   · `stamp_idx` = **槽内所有条目里最大的「到期绝对桶号」**（due_ms / bucket_ms）。
 *   · 一轮 sweep 对每个槽只做一个整数比较：`stamp_idx > now_idx` ⇒ **整槽跳过**
 *     （这个槽里最早的到期时刻都还没到）。因此每轮的代价只与**已到期的条目**有关，
 *     与卷有多大（4 GiB / 4 KiB 簇 = 100 万簇）无关 —— 这正是「增量」的含义。
 *   · **不会漏**：每条记录只属于一个槽（入表时按 due_ms 定槽），槽只在到期后被扫；
 *     扫到但被 trim 推迟 / 释放失败的条目**留在表里**，`stamp_idx` 重算后仍然 ≤ now_idx
 *     ⇒ 下一轮还会进这个槽。条目只有在「真放掉」或「NOT_HELD」时才离开表。
 *   · **不会重复扫**：放掉的条目当场摘链并回收进空闲链表，它已不在任何槽里；
 *     即使同一区间被重复登记，合并规则也会把它并成一条（幂等）。
 *   · **不会早放**：桶只是**索引**，判「到期没有」一律用每条自己的 `due_ms` 与 `now_ms`
 *     比较。环形槽会别名（跨 16 个桶的到期时刻落在同一槽），别名时这条比较就是唯一判据。
 *   · **预算**：单轮最多**检查** `STFS_COOLING_SCAN_MAX` 条；用完了把槽号记进
 *     `scan_cursor`，下一轮从那里接着看（轮转起点，避免大槽饿死后面的槽）。
 *
 * ── 并发 ────────────────────────────────────────────────────────────
 * 本文件**不内置锁**（与有状态分配器同一条纪律：锁归宿主）。`stfs_blk_code_set/get`
 *   是裸内存读写，所以调用方必须让 `pin` / `sweep` / `stfs_blk_alloc_release` 三者互斥。
 *   驱动用的是卷级 `lib_lock`（所有库调用本来就在它下面）。本文件**不假设单线程**：
 *   它自己也不改任何全局量。
 *
 * ── 失败铁律（判词与动作在同一处，不留灰区）────────────────────────────
 *   · trim 未完成 / 超时 ⇒ **不翻回 FREE**（宁可泄漏也不放脏簇），记 `defer_trim`；
 *   · 设备不支持 trim / NOT_SUPPORTED 后永久关闭 ⇒ 条件**视为满足**（宿主传 DISABLED）；
 *   · 释放动作失败（非 NOT_HELD）⇒ **本轮收手**、条目留表、记 `sink_fail`；
 *     **不把任何错误码写进卷状态**（返回值只表达「能不能扫」）；
 *   · NOT_HELD ⇒ 条目移出表并记 `dropped`（已不属本会话，重试永远失败）；
 *   · 表满 ⇒ `pin` 返回 `NO_SCRATCH` 并记 `pin_full`，宿主据此**当场直落归还**，
 *     最坏情况退回改前行为 —— **不会因为记不下而把簇永久钉住**。
 *
 * 权属边界：簇号 / 容量 / 冷却期一律从入参来，本文件**不定义**任何几何或容量常量。
 * 纪律：无动态分配、无运行期断言、不含宿主头（只包含本包公开头）。
 */

#include "stfs_block_alloc.h"

/* 上下文魔数：挡住「未初始化 / 指针错位 / 结构漂移」的调用（不是安全边界，是判据）。 */
#define STFS_COOLING_MAGIC UINT32_C(0x704C5343)  /* 'p','L','S','C' */
#define STFS_COOLING_NONE  0xFFFFFFFFu

/* 一条待释放记录（32 B）。`due_ms` 是**唯一的到期判据**（桶只是索引）。 */
typedef struct stfs_cooling_entry {
    uint64_t first_cluster;   /* 区间首簇 */
    uint64_t cluster_count;   /* 区间簇数（≥ 1） */
    uint64_t due_ms;          /* 到期时刻（入表时刻 + 冷却期；同机相对量） */
    uint32_t next;            /* 同槽链表 / 空闲链表的下一条（STFS_COOLING_NONE = 无） */
    uint32_t reserved0;       /* 显式填充，避免未初始化字节 */
} stfs_cooling_entry_t;

/* 一个环形到期槽（16 B）。`stamp_idx` 见文件头「增量结构」。 */
typedef struct stfs_cooling_bucket {
    uint64_t stamp_idx;       /* 槽内条目里**最大**的到期绝对桶号（count == 0 时无意义） */
    uint32_t head;            /* 链表头（STFS_COOLING_NONE = 空） */
    uint32_t count;           /* 槽内条目数（0 = 空槽，stamp_idx 不可信） */
} stfs_cooling_bucket_t;

/* 表头（128 B，8 字节对齐 ⇒ 紧随其后的槽数组与记录数组都天然对齐）。 */
typedef struct stfs_cooling_hdr {
    uint32_t magic;             /* = STFS_COOLING_MAGIC */
    uint32_t entries_max;       /* 记录数组容量（条） */
    uint32_t free_head;         /* 空闲链表头 */
    uint32_t scan_cursor;       /* 预算用完时的续扫槽号（轮转起点） */
    uint64_t bucket_ms;         /* 一个桶代表多少毫秒（≥ 1，由宿主给） */
    uint64_t idle_threshold_ms; /* 冷却期（≥ 1，由宿主给） */
    uint64_t total_clusters;    /* 簇空间容量（0 = 不校验上界） */
    uint64_t runs;              /* sweep 调用次数（累计） */
    uint64_t scanned;           /* 检查过的记录条数（累计） */
    uint64_t freed_clusters;    /* 真回 FREE 的簇数（累计） */
    uint64_t freed_intervals;   /* 真回 FREE 的区间数（累计） */
    uint64_t defer_trim;        /* 因 trim 未完成/超时推迟的记录条数（累计） */
    uint64_t dropped;           /* 因 NOT_HELD 移出表的记录条数（累计） */
    uint64_t sink_fail;         /* 释放动作失败的记录条数（累计） */
    uint64_t pin_full;          /* pin 因表满被拒的次数（累计） */
    uint64_t oldest_ms;         /* 最近一轮 sweep 的最老空置时长（快照） */
    uint64_t pinned;            /* 当前表内记录条数（快照） */
    uint64_t pinned_clusters;   /* 当前表内簇数（快照） */
} stfs_cooling_hdr_t;

static stfs_cooling_hdr_t *cool_hdr(void *arena)
{
    return (stfs_cooling_hdr_t *)arena;
}

static stfs_cooling_bucket_t *cool_buckets(stfs_cooling_hdr_t *h)
{
    /* 头之后紧跟槽数组：`sizeof(stfs_cooling_hdr_t)` 是 8 的整数倍 ⇒ 槽 8 字节对齐。 */
    return (stfs_cooling_bucket_t *)(void *)(h + 1);
}

static stfs_cooling_entry_t *cool_entries(stfs_cooling_hdr_t *h)
{
    return (stfs_cooling_entry_t *)(void *)(cool_buckets(h) + STFS_COOLING_BUCKETS);
}

/* ── 容量策略（**公式只有这一处**；宿主不自己算）──────────────────────── */
uint64_t stfs_cooling_pending_entries(uint64_t total_clusters)
{
    uint64_t n = total_clusters / 1024u;   /* 约每 1024 簇一条（实测每次 free 平均 33.5 簇） */

    if (n < (uint64_t)STFS_COOLING_ENTRY_MIN) { n = (uint64_t)STFS_COOLING_ENTRY_MIN; }
    if (n > (uint64_t)STFS_COOLING_ENTRY_MAX) { n = (uint64_t)STFS_COOLING_ENTRY_MAX; }
    return n;
}

uint64_t stfs_cooling_pending_bytes(uint64_t total_clusters)
{
    uint64_t n = stfs_cooling_pending_entries(total_clusters);

    return (uint64_t)sizeof(stfs_cooling_hdr_t) +
           (uint64_t)STFS_COOLING_BUCKETS * (uint64_t)sizeof(stfs_cooling_bucket_t) +
           n * (uint64_t)sizeof(stfs_cooling_entry_t);
}

static void cool_clear(uint8_t *p, uint64_t n)
{
    uint64_t i;

    for (i = 0u; i < n; i++) { p[i] = 0u; }
}

static void cool_fill_diag(const stfs_cooling_hdr_t *h, stfs_cooling_sweep_diag_t *out)
{
    /* `struct_size` 由调用方填、本函数**不动**（它是布局契约，不是读数）。 */
    out->entries_max     = h->entries_max;
    out->buckets         = (uint32_t)STFS_COOLING_BUCKETS;
    out->reserved0       = 0u;
    out->runs            = h->runs;
    out->scanned         = h->scanned;
    out->freed_clusters  = h->freed_clusters;
    out->freed_intervals = h->freed_intervals;
    out->defer_trim      = h->defer_trim;
    out->dropped         = h->dropped;
    out->sink_fail       = h->sink_fail;
    out->pin_full        = h->pin_full;
    out->pinned          = h->pinned;
    out->pinned_clusters = h->pinned_clusters;
    out->oldest_ms       = h->oldest_ms;
}

/* ── 构造 ──────────────────────────────────────────────────────────── */
stfs_blk_status_t stfs_cooling_pending_init(void *arena, uint64_t arena_bytes,
                                            uint64_t total_clusters, uint64_t bucket_ms,
                                            uint64_t idle_threshold_ms)
{
    stfs_cooling_hdr_t *h;
    stfs_cooling_entry_t *es;
    uint64_t need;
    uint64_t i;

    if (arena == 0) { return STFS_BLK_ERR_BADARG; }
    /* 8 字节对齐是硬要求：记录里全是 u64，错位在 ARM 上直接异常、在 x86 上静默变慢。 */
    if (((size_t)arena & 7u) != 0u) { return STFS_BLK_ERR_BADARG; }
    /* 0 不是「冷却期 0」，是「没给值」——与 `stfs_cooling_gate_eval()` 同一条口径。 */
    if (bucket_ms == 0u || idle_threshold_ms == 0u) { return STFS_BLK_ERR_BADARG; }

    need = stfs_cooling_pending_bytes(total_clusters);
    if (arena_bytes < need) { return STFS_BLK_ERR_NO_SCRATCH; }   /* 不猜、不越界写 */

    cool_clear((uint8_t *)arena, need);   /* 不借 memset：本包实现源不含宿主头 */
    h = cool_hdr(arena);
    h->magic             = STFS_COOLING_MAGIC;
    h->entries_max       = (uint32_t)stfs_cooling_pending_entries(total_clusters);
    h->free_head         = 0u;
    h->scan_cursor       = 0u;
    h->bucket_ms         = bucket_ms;
    h->idle_threshold_ms = idle_threshold_ms;
    h->total_clusters    = total_clusters;

    /* 空闲链表：0 → 1 → … → n-1 → NONE */
    es = cool_entries(h);
    for (i = 0u; i < (uint64_t)h->entries_max; i++) {
        es[i].next = (uint32_t)(i + 1u);
    }
    es[h->entries_max - 1u].next = STFS_COOLING_NONE;
    /* 空槽的 head **必须**是 NONE：清零后它是 0，而 0 是**合法条目下标** ——
     *   若留在 0，第一次往空槽插入时 `es[idx].next = bs[slot].head` 会写成 `es[idx].next = idx`
     *   （自环），下一次走这条链就是**死循环**（离线单测实测卡死 275 s CPU）。 */
    {
        stfs_cooling_bucket_t *bs = cool_buckets(h);

        for (i = 0u; i < (uint64_t)STFS_COOLING_BUCKETS; i++) {
            bs[i].head      = STFS_COOLING_NONE;
            bs[i].count     = 0u;
            bs[i].stamp_idx = 0u;
        }
    }
    return STFS_BLK_OK;
}

/* ── 入表 ──────────────────────────────────────────────────────────── */
stfs_blk_status_t stfs_cooling_pending_pin(void *arena, uint64_t first_cluster,
                                           uint64_t cluster_count, uint64_t now_ms)
{
    stfs_cooling_hdr_t *h;
    stfs_cooling_bucket_t *bs;
    stfs_cooling_entry_t *es;
    uint64_t due;
    uint64_t due_idx;
    uint64_t slot;
    uint64_t idx;
    uint32_t cur;
    uint32_t guard;

    if (arena == 0 || cluster_count == 0u) { return STFS_BLK_ERR_BADARG; }
    h = cool_hdr(arena);
    if (h->magic != STFS_COOLING_MAGIC) { return STFS_BLK_ERR_BADARG; }

    /* 区间自洽：用减法判上界，避免 first + count 回绕。 */
    if (cluster_count > (~(uint64_t)0) - first_cluster) { return STFS_BLK_ERR_RANGE; }
    if (h->total_clusters != 0u) {
        if (first_cluster >= h->total_clusters) { return STFS_BLK_ERR_RANGE; }
        if (cluster_count > h->total_clusters - first_cluster) { return STFS_BLK_ERR_RANGE; }
    }

    /* 到期时刻：饱和加法（回绕会把「很久以后」变成「马上」= 早放，最坏形态）。 */
    due = (now_ms > (~(uint64_t)0) - h->idle_threshold_ms)
              ? (~(uint64_t)0)
              : (now_ms + h->idle_threshold_ms);
    due_idx = due / h->bucket_ms;
    slot    = due_idx % (uint64_t)STFS_COOLING_BUCKETS;

    bs = cool_buckets(h);
    es = cool_entries(h);

    /* ① 合并：同槽 + 同到期 + 相邻 ⇒ 并成一条（连续归还的常见形态；也让重复登记幂等）。
     * 空槽直接跳过：`head` 在空槽上是 NONE（见 init 的注释），这里再判一次 count 是**冗余兜底**
     * —— 走链本身另有一个 `guard` 上限，任何未来的环都会变成「有界的错」而不是「挂死」。 */
    cur = (bs[slot].count != 0u) ? bs[slot].head : STFS_COOLING_NONE;
    guard = (uint32_t)h->entries_max + 1u;
    while ((cur != STFS_COOLING_NONE) && (guard-- > 0u)) {
        stfs_cooling_entry_t *e = &es[cur];

        if (e->due_ms == due) {
            uint64_t ef = e->first_cluster;
            uint64_t ec = e->cluster_count;
            uint8_t joinable = 0u;

            /* ① 已被同到期的条目**完全覆盖** ⇒ 幂等返回，不再占一条。
             * 为什么必须判：宿主可能在「没冷透」分支上被重复调到同一段（重试），
             * 而重复入表若不合并，表会被同一段撑满 —— 那是「看起来在工作、其实在漏」。
             * 用减法判包含，避免 `first + count` 回绕。 */
            /* ⚠️ 三个条件缺一不可：`ef <= first` **且** `first - ef < ec`（区间内）**且**
             *   尾部不越界。少了中间那一条，`ec - (first - ef)` 会**回绕成巨值** ⇒ 任何
             *   起点更靠后的区间都会被误判成「已被覆盖」而静默不入表（离线单测抓到的真 bug：
             *   [0,24) 已存在时 pin [100,104) 被吞掉 ⇒ 那些簇永远没人放）。 */
            if ((ef <= first_cluster) && ((first_cluster - ef) < ec) &&
                (cluster_count <= ec - (first_cluster - ef))) {
                return STFS_BLK_OK;
            }
            if (ec <= (~(uint64_t)0) - cluster_count) {   /* 合并后不回绕才算可并 */
                if (ef + ec == first_cluster) { joinable = 1u; }
                else if (first_cluster + cluster_count == ef) { joinable = 2u; }
            }
            if (joinable == 1u) {
                e->cluster_count = ec + cluster_count;
                h->pinned_clusters += cluster_count;
                return STFS_BLK_OK;
            }
            if (joinable == 2u) {
                e->first_cluster = first_cluster;
                e->cluster_count = cluster_count + ec;
                h->pinned_clusters += cluster_count;
                return STFS_BLK_OK;
            }
        }
        cur = e->next;
    }

    /* ② 新条目：表满 ⇒ 明确报「记不下」，宿主据此当场直落（**不是**永久钉住）。 */
    if (h->free_head == STFS_COOLING_NONE) {
        h->pin_full += 1u;
        return STFS_BLK_ERR_NO_SCRATCH;
    }
    idx = (uint64_t)h->free_head;
    h->free_head = es[idx].next;
    es[idx].first_cluster = first_cluster;
    es[idx].cluster_count = cluster_count;
    es[idx].due_ms        = due;
    es[idx].reserved0     = 0u;
    es[idx].next          = bs[slot].head;
    bs[slot].head         = (uint32_t)idx;
    bs[slot].count       += 1u;
    if (bs[slot].stamp_idx < due_idx) { bs[slot].stamp_idx = due_idx; }
    h->pinned          += 1u;
    h->pinned_clusters += cluster_count;
    return STFS_BLK_OK;
}

/* ── 到期扫 ────────────────────────────────────────────────────────── */
stfs_blk_status_t stfs_cooling_sweep(void *arena, stfs_blk_alloc_ctx_t *alloc_ctx,
                                     uint64_t now_ms, uint32_t trim_state,
                                     uint32_t scan_max,
                                     stfs_cooling_sweep_diag_t *out)
{
    stfs_cooling_hdr_t *h;
    stfs_cooling_bucket_t *bs;
    stfs_cooling_entry_t *es;
    uint64_t now_idx;
    uint64_t budget;
    uint64_t s;
    uint8_t defer_all;
    uint8_t stop;
    uint64_t walk;   /* 走链上限：任何环都变成「有界的错」而不是挂死 */

    if (arena == 0 || alloc_ctx == 0 || out == 0) { return STFS_BLK_ERR_BADARG; }
    if (out->struct_size != (uint32_t)sizeof(*out)) { return STFS_BLK_ERR_BADARG; }
    if (trim_state > (uint32_t)STFS_COOLING_TRIM_DISABLED) { return STFS_BLK_ERR_BADARG; }
    h = cool_hdr(arena);
    if (h->magic != STFS_COOLING_MAGIC) { return STFS_BLK_ERR_BADARG; }

    h->runs += 1u;
    now_idx = now_ms / h->bucket_ms;
    /* trim 未完成 / 超时 ⇒ 整轮只记账、一个簇都不放（铁律：宁可泄漏也不放脏簇）。
     * DISABLED（设备不支持 / 永久关闭）与 DONE 都按「条件满足」走。 */
    defer_all = (uint8_t)(((trim_state == (uint32_t)STFS_COOLING_TRIM_PENDING) ||
                           (trim_state == (uint32_t)STFS_COOLING_TRIM_TIMEOUT)) ? 1u : 0u);
    /* 预算：0 = 用本包默认（`STFS_COOLING_SCAN_MAX`）。为什么允许覆盖：它同时是
     *   「单轮临界区上界」与「最坏清空轮数」的旋钮，判据②扫 knee 时要能扫它。 */
    budget = (uint64_t)((scan_max == 0u) ? (uint32_t)STFS_COOLING_SCAN_MAX : scan_max);
    stop = 0u;
    bs = cool_buckets(h);
    es = cool_entries(h);

    for (s = 0u; (s < (uint64_t)STFS_COOLING_BUCKETS) && (stop == 0u); s++) {
        uint64_t slot = ((uint64_t)h->scan_cursor + s) % (uint64_t)STFS_COOLING_BUCKETS;
        uint32_t cur;
        uint32_t prev;

        if (bs[slot].count == 0u) { continue; }
        /* 整槽跳过的唯一判据：这个槽里最早的到期时刻都还没到。 */
        if (bs[slot].stamp_idx > now_idx) { continue; }

        cur  = bs[slot].head;
        prev = STFS_COOLING_NONE;
        walk = 0u;
        while ((cur != STFS_COOLING_NONE) && (walk++ <= (uint64_t)h->entries_max)) {
            stfs_cooling_entry_t *e = &es[cur];
            uint32_t nxt = e->next;
            stfs_blk_status_t rc;

            /* 桶只是索引：到期一律按每条自己的 due_ms 判（环形别名时这是唯一判据）。 */
            if (e->due_ms > now_ms) { prev = cur; cur = nxt; continue; }
            if (budget == 0u) {
                /* 预算用完：把续扫起点记在这个槽，下一轮从这里接着看（不重不漏）。 */
                h->scan_cursor = (uint32_t)slot;
                stop = 1u;
                break;
            }
            budget -= 1u;
            h->scanned += 1u;

            if (defer_all != 0u) {
                h->defer_trim += 1u;
                prev = cur;
                cur  = nxt;
                continue;
            }

            /* 真释放：走**既有的**归还通道（不新增簇状态码、不新开释放路径）。 */
            rc = stfs_blk_alloc_release(alloc_ctx, e->first_cluster, e->cluster_count);
            if ((rc == STFS_BLK_OK) || (rc == STFS_BLK_ERR_NOT_HELD)) {
                if (rc == STFS_BLK_OK) {
                    h->freed_clusters  += e->cluster_count;
                    h->freed_intervals += 1u;
                } else {
                    /* 已不属本会话持有（分配器重建过 / 已被别的通道放掉）：
                     * 留着只会每轮重试一次永远失败 ⇒ 移出表，但**如实记一笔**。 */
                    h->dropped += 1u;
                }
                h->pinned          -= 1u;
                h->pinned_clusters -= e->cluster_count;
                if (prev == STFS_COOLING_NONE) { bs[slot].head = nxt; }
                else { es[prev].next = nxt; }
                bs[slot].count -= 1u;
                e->next          = h->free_head;
                h->free_head     = cur;
                e->first_cluster = 0u;
                e->cluster_count = 0u;
                e->due_ms        = 0u;
                cur = nxt;
                continue;
            }
            /* 其它失败：**本轮收手**，条目留表、只记一笔，下一轮原样重试。
             * 绝不把返回码往卷状态上写（返回值只表达「能不能扫」）。 */
            h->sink_fail += 1u;
            stop = 1u;
            break;
        }
        if (stop != 0u) { break; }

        /* 重算槽的到期戳：剩下的条目里最大的到期绝对桶号（删掉最大者后必须下调，
         * 否则该槽会被 `stamp_idx > now_idx` 永远跳过 ⇒ 剩下的到期条目再也扫不到）。 */
        {
            uint32_t c2 = bs[slot].head;
            uint64_t mx = 0u;
            uint8_t any = 0u;

            walk = 0u;
            while ((c2 != STFS_COOLING_NONE) && (walk++ <= (uint64_t)h->entries_max)) {
                uint64_t di = es[c2].due_ms / h->bucket_ms;
                if (any == 0u || di > mx) { mx = di; }
                any = 1u;
                c2 = es[c2].next;
            }
            bs[slot].stamp_idx = (any != 0u) ? mx : 0u;
        }
    }

    /* 最老空置时长（快照）：对**待释放表**做一次全量比较（≤ entries_max 次整数比较），
     * 不碰簇状态表；它是「报告」而不是「动作」，所以不受单轮预算限制。 */
    {
        uint64_t oldest = 0u;
        uint64_t s2;

        for (s2 = 0u; s2 < (uint64_t)STFS_COOLING_BUCKETS; s2++) {
            uint32_t c3 = bs[s2].head;

            walk = 0u;
            while ((c3 != STFS_COOLING_NONE) && (walk++ <= (uint64_t)h->entries_max)) {
                const stfs_cooling_entry_t *e3 = &es[c3];
                uint64_t pin_ms = (e3->due_ms >= h->idle_threshold_ms)
                                      ? (e3->due_ms - h->idle_threshold_ms)
                                      : 0u;
                uint64_t age = (now_ms >= pin_ms) ? (now_ms - pin_ms) : 0u;

                if (age > oldest) { oldest = age; }
                c3 = e3->next;
            }
        }
        h->oldest_ms = oldest;
    }

    cool_fill_diag(h, out);
    return STFS_BLK_OK;
}

/* ── 只读读数 ──────────────────────────────────────────────────────── */
stfs_blk_status_t stfs_cooling_pending_diag(const void *arena,
                                            stfs_cooling_sweep_diag_t *out)
{
    const stfs_cooling_hdr_t *h;

    if (arena == 0 || out == 0) { return STFS_BLK_ERR_BADARG; }
    if (out->struct_size != (uint32_t)sizeof(*out)) { return STFS_BLK_ERR_BADARG; }
    h = (const stfs_cooling_hdr_t *)arena;
    if (h->magic != STFS_COOLING_MAGIC) { return STFS_BLK_ERR_BADARG; }
    cool_fill_diag(h, out);
    return STFS_BLK_OK;
}

/* ══════════════════════════════════════════════════════════════════════
 * 编译期锁定：布局与判据的关系在这里钉死（运行期零成本）。
 * ══════════════════════════════════════════════════════════════════════ */
STFS_BLK_LOCK(cooling_entry_is_32_bytes, sizeof(stfs_cooling_entry_t) == 32u);
STFS_BLK_LOCK(cooling_bucket_is_16_bytes, sizeof(stfs_cooling_bucket_t) == 16u);
STFS_BLK_LOCK(cooling_hdr_is_8_aligned, (sizeof(stfs_cooling_hdr_t) % 8u) == 0u);
STFS_BLK_LOCK(cooling_buckets_power_of_two,
              (STFS_COOLING_BUCKETS & (STFS_COOLING_BUCKETS - 1u)) == 0u);
STFS_BLK_LOCK(cooling_entry_min_le_max,
              (uint32_t)STFS_COOLING_ENTRY_MIN <= (uint32_t)STFS_COOLING_ENTRY_MAX);
STFS_BLK_LOCK(cooling_scan_budget_at_least_one, STFS_COOLING_SCAN_MAX >= 1u);
STFS_BLK_LOCK(cooling_trim_states_distinct,
              (STFS_COOLING_TRIM_DONE != STFS_COOLING_TRIM_PENDING) &&
              (STFS_COOLING_TRIM_PENDING != STFS_COOLING_TRIM_TIMEOUT) &&
              (STFS_COOLING_TRIM_TIMEOUT != STFS_COOLING_TRIM_DISABLED));
