/*
 * storage_badsector.c — 坏道位图（分片式）与坏道上报/重扫
 * ============================================================================
 * 归属：开发包 `30-存储抽象层`（对应交付物 storage_badsector.c）。
 *
 * 设计要点（开发包 30 关键设计点 2）：
 *   - 位图是**分区级、分片**的：一片 = 一个 `BAD_SECTOR_SHARD` 责任主体
 *     （`a` = 分片号）。一片变更只递增**该片**的世代号，只让该片的缓存失效；
 *   - 位图是**派生数据**（不是权威）：镜像带魔数与 CRC32C，损坏时重建
 *     （必要时从扫描重建），**绝不让卷挂载失败**（AC-30.4）；
 *   - 分配器只**读**位图（`stfs_st_is_bad_sector`）；**写**位图只经本文件
 *     的上报/扫描路径；
 *   - 写穿：一次变更立刻把受影响的分片落盘（坏道是低频事件，值得同步落盘）。
 *
 * 分片记录布局见 `stfs_storage_layout.h`：
 *     [头部 48 B][位数据 512 B][CRC32C 4 B][保留 460 B] = 1024 B = 2 扇区
 * 每个分片占 2 个连续扇区，整块读写——不会把"一条记录"拆到两次 I/O 里。
 * 每片带 `epoch`：只有与头部同代的分片镜像才被采信（README R-8）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "storage.h"

/* ------------------------------------------------------------------ */
/* 分片缓存（零分配：内存由调用方提供）                                 */
/* ------------------------------------------------------------------ */

static uint8_t *st_slot_mem(const stfs_st_context_t *ctx, uint32_t slot)
{
    return ctx->cache_memory + (size_t)slot * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
}

static stfs_storage_bitmap_shard_t *st_slot_shard(const stfs_st_context_t *ctx, uint32_t slot)
{
    return (stfs_storage_bitmap_shard_t *)(void *)st_slot_mem(ctx, slot);
}

static uint64_t st_shard_lba(const stfs_st_context_t *ctx, uint32_t shard)
{
    return ctx->geometry.bitmap_lba + (uint64_t)STFS_STORAGE_BITMAP_HEADER_SECTORS +
           (uint64_t)shard * (uint64_t)STFS_STORAGE_BITMAP_SHARD_SECTORS;
}

static uint32_t st_popcount_bits(const uint8_t *bits, uint32_t len)
{
    uint32_t i;
    uint32_t total = 0;

    for (i = 0; i < len; i++) {
        uint8_t b = bits[i];
        while (b != 0u) {
            total += (uint32_t)(b & 1u);
            b = (uint8_t)(b >> 1);
        }
    }
    return total;
}

static int st_slot_find(const stfs_st_context_t *ctx, uint32_t shard)
{
    uint32_t i;

    for (i = 0; i < ctx->slot_count; i++) {
        if (ctx->slot_valid[i] != 0u && ctx->slot_shard[i] == shard) {
            return (int)i;
        }
    }
    return -1;
}

/** 填好一个分片记录的"逐片自述"（魔数/自述/分片号/世代/代次/坏位数/CRC）。
 *
 * 为什么抽出来：合并写（`st_slot_persist_span`）必须先按**盘上顺序**把 n 条记录拼进
 * 一段连续缓冲，而每条记录都要有**自己**的头 —— 不能只写一段原始字节（缓存里那 n 条
 * 记录的头部可能是上一次落盘时的旧值）。抽成一个函数 ⇒ 单片写与合并写用**同一段代码**
 * 填头，两个口径不可能漂。
 */
static void st_slot_fill_record(stfs_st_context_t *ctx, uint32_t slot)
{
    stfs_storage_bitmap_shard_t *shard = st_slot_shard(ctx, slot);

    shard->magic = STFS_STORAGE_BITMAP_SHARD_MAGIC;
    shard->struct_size = STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
    shard->shard_index = ctx->slot_shard[slot];
    shard->generation = ctx->slot_gen[slot];
    shard->flags = 0;
    shard->epoch = ctx->bitmap_epoch;
    shard->bad_count = st_popcount_bits(shard->bits, STFS_STORAGE_BITMAP_BITS_BYTES);
    shard->crc32c = stfs_st_bitmap_shard_crc(shard);
}

/** 落盘一个分片槽（写穿）。只读/写保护下明确报错，不静默假装落盘。 */
static stfs_status_t st_slot_persist(stfs_st_context_t *ctx, uint32_t slot)
{
    uint32_t gap = 0;
    uint32_t quick = 0;
    stfs_status_t rc;

    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    st_slot_fill_record(ctx, slot);

    rc = stfs_st_sector_write_site(ctx, st_shard_lba(ctx, ctx->slot_shard[slot]),
                              STFS_STORAGE_BITMAP_SHARD_SECTORS,
                              st_slot_mem(ctx, slot), &gap, &quick, STFS_ST_WB_SITE_SLOT_PERSIST);
    if (rc != STFS_OK) {
        return rc;
    }
    ctx->slot_dirty[slot] = 0u;
    ctx->stats.bitmap_persists++;
    return STFS_OK;
}

/* ★2026-12-14（批化）：**相邻脏片合并成一次设备写**。
 *
 * 为什么能合：分片在盘上是**定长、按分片号连续**排的 ——
 *   `st_shard_lba() = bitmap_lba + HEADER + shard * SHARD_SECTORS`（每片固定 2 扇区、
 *   一条 1024 B 整记录，布局头有静态断言钉死）⇒ 分片号相邻的 n 片，LBA 正好首尾相接，
 *   就是一段 n × 2 扇区的**连续区**。所以"合并"在这里不是拼写盘布局，而是**少发几次写**：
 *   改前是每片一次 `st_sector_write_site`（每次 2 扇区），相邻 k 片就是 k 次往返。
 *
 * 为什么必须经暂存：缓存里的记录按**槽号**排（`st_slot_mem(ctx, slot)` 跨步是槽），
 *   而写盘必须按**分片号**排；两者只在"槽号恰好等于分片序"时一致 ⇒ 合并写必须先把
 *   n 条记录按盘上顺序拼进一段连续缓冲。暂存用**调用方的簇工作区**（`cluster_scratch`，
 *   open 已保证 ≥ cluster_size；驱动给的是库算的充分值，4 KiB 簇 ⇒ 0x22000 B ——
 *   0x21000 是 2026-12-16 下界修正之前的旧值，别再背这个数）：不新增内存、不改结构体、不分配
 *   （INV-2）。装不下就**退回逐片写**（改前行为），绝不半截写。
 *
 * 顺序纪律（不动）：本函数只减少"写几次"，调用者仍是「先落脏片、再下屏障」
 *   （`storage.c:991-1011` 的 `stfs_st_flush`）—— 合并后的那一次写**仍在那次屏障之前**。
 *
 * 前置条件（调用者保证）：`slots[]` 按分片号**升序**，且分片号**逐片 +1**（物理相邻）。
 *   不连续的片由调用者切成不同的段 ⇒ 这里不猜、也不重排。
 */
static stfs_status_t st_slot_persist_span(stfs_st_context_t *ctx, const uint32_t *slots,
                                          uint32_t n, uint32_t *out_persisted)
{
    uint32_t need;
    uint32_t gap = 0;
    uint32_t quick = 0;
    uint32_t i;
    stfs_status_t rc;

    if (out_persisted != NULL) {
        *out_persisted = 0u;
    }
    if (n == 0u) {
        return STFS_OK;
    }
    if (n == 1u) {
        /* 单片：走改前那条**逐字相同**的路径（不经过暂存，行为零变化）。 */
        rc = st_slot_persist(ctx, slots[0]);
        if (rc == STFS_OK && out_persisted != NULL) {
            *out_persisted = 1u;
        }
        return rc;
    }
    need = n * (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
    if (ctx->cluster_scratch == NULL || ctx->cluster_scratch_bytes < need) {
        /* 缓冲装不下合并后的长度 ⇒ 逐片写（改前行为）。**先核对长度，再动设备**。 */
        for (i = 0; i < n; i++) {
            rc = st_slot_persist(ctx, slots[i]);
            if (rc != STFS_OK) {
                return rc;
            }
            if (out_persisted != NULL) {
                (*out_persisted)++;
            }
        }
        return STFS_OK;
    }
    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    for (i = 0; i < n; i++) {
        st_slot_fill_record(ctx, slots[i]);
        memcpy(ctx->cluster_scratch + (size_t)i * (size_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES,
               st_slot_mem(ctx, slots[i]), (size_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    }
    rc = stfs_st_sector_write_site(ctx, st_shard_lba(ctx, ctx->slot_shard[slots[0]]),
                              n * (uint32_t)STFS_STORAGE_BITMAP_SHARD_SECTORS,
                              ctx->cluster_scratch, &gap, &quick, STFS_ST_WB_SITE_SLOT_PERSIST);
    if (rc != STFS_OK) {
        /* 整段失败：**一片都不清脏**（改前逐片写时前面的片已经落盘 —— 那是错误路径上的
         * 差别，如实写在这里）。脏位留着 ⇒ 下一次 flush/close 会重写这一段。 */
        return rc;
    }
    for (i = 0; i < n; i++) {
        ctx->slot_dirty[slots[i]] = 0u;
        ctx->stats.bitmap_persists++;   /* 口径不变：**按片**计，不按写次数计 */
    }
    if (out_persisted != NULL) {
        *out_persisted = n;
    }
    return STFS_OK;
}

/**
 * 取一个缓存槽：先找空闲槽，否则按 LRU 淘汰（脏的先落盘）。
 * 缓存内存完全由调用方提供，本函数不分配任何内存。
 */
static stfs_status_t st_slot_alloc(stfs_st_context_t *ctx, uint32_t *slot_out)
{
    uint32_t i;
    uint32_t victim = 0;
    uint64_t oldest = 0;
    /*
     * 淘汰前先**快照**本次挂载的写权限：必须在 st_slot_persist 之前取，
     * 因为 persist 失败自身可能把 ctx->write_protected 粘住（设备拒绝写 →
     * L4 记住事实，见 AC-30.10 的 (C) 段）。若在失败之后才判断，就会把
     * "本次真的新登记了坏道、可是写不动"也误判成"挂载本来就不许写"，
     * 从而把真实的落盘失败吞掉——那才是真正的功能降级。
     */
    uint32_t no_write_perm =
        (ctx->read_only != 0u || ctx->write_protected != 0u) ? 1u : 0u;

    for (i = 0; i < ctx->slot_count; i++) {
        if (ctx->slot_valid[i] == 0u) {
            *slot_out = i;
            return STFS_OK;
        }
    }
    for (i = 0; i < ctx->slot_count; i++) {
        if (i == 0u || ctx->slot_age[i] < oldest) {
            oldest = ctx->slot_age[i];
            victim = i;
        }
    }
    if (ctx->slot_dirty[victim] != 0u) {
        stfs_status_t rc = st_slot_persist(ctx, victim);
        if (rc != STFS_OK) {
            /*
             * 挂载时已声明"无写权限"（只读挂载 / 宿主声明介质写保护）时，落盘
             * 被拒**不是**位图不可信的信号：本会话内不存在新登记的坏道——
             * `stfs_st_bitmap_mark` 一进门就被写权限闸门挡住（见本文件 mark 处
             * 的 AC-30.10 检查），因此这个"脏"槽只可能来自装载时按"空片"重建
             * （st_shard_load），它代表的事实恰恰是"没有已知坏道"，与"淘汰后
             * 丢掉它"完全等价。
             *
             * 若在这里直接把 rc 返回，一次普通查询就会变成"查不到任何簇是否
             * 坏"（不可判定），把"介质不许写"误报成"位图不可信"——这是 R2
             * "未知不得当好"的对偶面：**已知为无**同样不得被降级成"不可判定"。
             *
             * 故：仅在挂载已声明无写权限（快照）时照常淘汰，计数可见
             * （stats.bitmap_evict_unpersisted）并置 needs_rescan=1，让"本次
             * 事实未经持久化"对人可见、可追溯；其余（含位图已启用却真的写不动
             * 的介质错误、超时、CRC）一律原样向外传播，绝不掩盖。
             */
            if (no_write_perm != 0u) {
                ctx->stats.bitmap_evict_unpersisted++;
                ctx->bitmap_needs_rescan = 1u;
            } else {
                return rc;
            }
        }
    }
    ctx->slot_valid[victim] = 0u;
    *slot_out = victim;
    return STFS_OK;
}

/** 装载一个分片：命中缓存直接返回；否则读盘；镜像不可用则按"空片"重建。 */
static stfs_status_t st_shard_load(stfs_st_context_t *ctx, uint32_t shard,
                                   uint32_t *slot_out)
{
    stfs_storage_bitmap_shard_t *rec;
    stfs_status_t rc;
    uint32_t slot;
    int hit = st_slot_find(ctx, shard);
    int fresh = 1;

    if (hit >= 0) {
        ctx->clock++;
        ctx->slot_age[hit] = ctx->clock;
        *slot_out = (uint32_t)hit;
        return STFS_OK;
    }
    rc = st_slot_alloc(ctx, &slot);
    if (rc != STFS_OK) {
        return rc;
    }
    rec = st_slot_shard(ctx, slot);
    memset(rec, 0, (size_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);

    /*
     * 分片镜像是否可信**只看盘上事实**（魔数 + 自述 + bad_count + CRC + epoch），
     * 不看会话状态：曾经用"本次挂载重置过整区"来判断，结果位图缓存淘汰后
     * 重新装载的分片被当成空片，同一挂载内刚登记的坏道会消失（README R-8）。
     * 读失败同样按重建处理：位图是派生数据，读不到就重建（不在此失败）。
     */
    rc = stfs_st_sector_read(ctx, st_shard_lba(ctx, shard),
                             STFS_STORAGE_BITMAP_SHARD_SECTORS,
                             st_slot_mem(ctx, slot));
    if (rc == STFS_OK) {
        uint32_t bad = st_popcount_bits(rec->bits, STFS_STORAGE_BITMAP_BITS_BYTES);
        if (rec->magic == STFS_STORAGE_BITMAP_SHARD_MAGIC &&
            rec->struct_size == STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES &&
            rec->shard_index == shard &&
            rec->epoch == ctx->bitmap_epoch &&
            rec->bad_count == bad &&
            rec->crc32c == stfs_st_bitmap_shard_crc(rec)) {
            fresh = 0;
        }
    }
    if (fresh != 0) {
        memset(rec, 0, (size_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
        ctx->slot_gen[slot] = 1u; /* 世代号 0 非法：新片从 1 起 */
        ctx->slot_dirty[slot] = 1u;
        ctx->bitmap_rebuilt++;
        ctx->bitmap_needs_rescan = 1u;
        if (ctx->bitmap_reset != 0u && ctx->bitmap_rebuilt > ctx->shard_count) {
            ctx->bitmap_rebuilt = ctx->shard_count;
        }
    } else {
        ctx->slot_gen[slot] = rec->generation;
    }
    ctx->slot_shard[slot] = shard;
    ctx->slot_valid[slot] = 1u;
    ctx->clock++;
    ctx->slot_age[slot] = ctx->clock;
    *slot_out = slot;
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 头部：载入 / 重建                                                   */
/* ------------------------------------------------------------------ */

static void st_cache_invalidate_all(stfs_st_context_t *ctx)
{
    uint32_t i;

    for (i = 0; i < STFS_ST_BITMAP_CACHE_SLOTS; i++) {
        ctx->slot_valid[i] = 0u;
        ctx->slot_dirty[i] = 0u;
        ctx->slot_shard[i] = 0u;
        ctx->slot_gen[i] = 0u;
        ctx->slot_age[i] = 0u;
    }
    ctx->clock = 0;
}

/** 整区重置：镜像不可信，重建为"无已知坏道 + 需重扫"。 */
static void st_bitmap_reset_all(stfs_st_context_t *ctx)
{
    st_cache_invalidate_all(ctx);
    ctx->bitmap_reset = 1u;
    ctx->bitmap_rebuilt = ctx->shard_count;
    ctx->bitmap_needs_rescan = 1u;
    ctx->stats.bitmap_rebuilds++;
}

static void st_bitmap_fill_header(const stfs_st_context_t *ctx,
                                  stfs_storage_bitmap_header_t *h)
{
    memset(h, 0, sizeof(*h));
    h->magic = STFS_STORAGE_BITMAP_MAGIC;
    h->struct_size = (uint32_t)sizeof(*h);
    h->version = STFS_STORAGE_FORMAT_VERSION;
    h->region_lba = ctx->geometry.bitmap_lba;
    h->covered_sectors = ctx->partition_sectors;
    h->region_sectors = ctx->geometry.bitmap_sectors;
    h->shard_count = ctx->shard_count;
    h->cover_sectors = STFS_STORAGE_BITMAP_COVER_SECTORS;
    h->flags = (ctx->bitmap_needs_rescan != 0u)
                   ? (uint32_t)STFS_STORAGE_BITMAP_FLAG_NEEDS_RESCAN
                   : 0u;
    h->partition_sectors = ctx->partition_sectors;
    h->epoch = ctx->bitmap_epoch;
    h->crc32c = stfs_st_bitmap_header_crc(h);
}

static stfs_status_t st_bitmap_write_header(stfs_st_context_t *ctx)
{
    stfs_storage_bitmap_header_t h;
    uint8_t sector[STFS_ST_SECTOR_BYTES];
    uint32_t gap = 0;
    uint32_t quick = 0;
    stfs_status_t rc;

    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) {
        /* 只读/写保护：不写，也不因此让挂载失败；状态经 needs_rescan 可见。 */
        return STFS_OK;
    }
    st_bitmap_fill_header(ctx, &h);
    memset(sector, 0, sizeof(sector));
    memcpy(sector, &h, sizeof(h));
    rc = stfs_st_sector_write_site(ctx, ctx->geometry.bitmap_lba,
                              STFS_STORAGE_BITMAP_HEADER_SECTORS, sector, &gap, &quick, STFS_ST_WB_SITE_BITMAP_HEADER);
    if (rc != STFS_OK) {
        /* 派生数据写不进去不阻断挂载；needs_rescan 会如实置位。 */
        ctx->bitmap_needs_rescan = 1u;
        return STFS_OK;
    }
    ctx->stats.bitmap_persists++;
    return STFS_OK;
}

stfs_status_t stfs_st_bitmap_open(stfs_st_context_t *ctx)
{
    stfs_storage_bitmap_header_t hdr;
    uint8_t sector[STFS_ST_SECTOR_BYTES];
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->cache_memory == NULL || ctx->slot_count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 分片记录直接按结构体访问（缓存槽就是盘上记录），因此必须 8 字节对齐。 */
    if (((uintptr_t)ctx->cache_memory % 8u) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx->bitmap_reset = 0u;
    ctx->bitmap_rebuilt = 0u;
    ctx->bitmap_needs_rescan = 0u;
    ctx->bitmap_epoch = 1u; /* 兜底：只有走到"写回头部"的分支才会用到它 */
    st_cache_invalidate_all(ctx);

    memset(sector, 0, sizeof(sector));
    rc = stfs_st_sector_read(ctx, ctx->geometry.bitmap_lba,
                             STFS_STORAGE_BITMAP_HEADER_SECTORS, sector);
    if (rc != STFS_OK) {
        /* 头部读不到：整区重建，并换一代 epoch（旧分片镜像一律不被采信）。 */
        ctx->bitmap_epoch = 1u;
        st_bitmap_reset_all(ctx);
        return st_bitmap_write_header(ctx);
    }
    memcpy(&hdr, sector, sizeof(hdr));
    if (hdr.magic != STFS_STORAGE_BITMAP_MAGIC ||
        hdr.struct_size != (uint32_t)sizeof(hdr) ||
        hdr.version != STFS_STORAGE_FORMAT_VERSION ||
        hdr.epoch == 0u ||
        hdr.region_lba != ctx->geometry.bitmap_lba ||
        hdr.region_sectors != ctx->geometry.bitmap_sectors ||
        hdr.shard_count != ctx->shard_count ||
        hdr.cover_sectors != STFS_STORAGE_BITMAP_COVER_SECTORS ||
        hdr.crc32c != stfs_st_bitmap_header_crc(&hdr)) {
        /*
         * 镜像损坏 / 版本不符 / 与当前几何不符：重建（AC-30.4），**不让挂载失败**。
         *
         * 新 epoch 取"旧头部里那个字段 + 1"：这样盘上遗留的旧分片 epoch 必然不同，
         * 于是它们既不会被误采信（几何可能变了），也不必逐片写零就作废。
         * 头部被整体清零时取 1；若之后头部再被清零而分片仍是同一代，则"误采信"
         * 的描述与真相同构（同一几何、同一盘），不会造成错误标记。
         */
        uint64_t old_epoch = 0;
        uint32_t off = (uint32_t)offsetof(stfs_storage_bitmap_header_t, epoch);
        old_epoch = (uint64_t)sector[off] | ((uint64_t)sector[off + 1u] << 8) |
                    ((uint64_t)sector[off + 2u] << 16) | ((uint64_t)sector[off + 3u] << 24) |
                    ((uint64_t)sector[off + 4u] << 32) | ((uint64_t)sector[off + 5u] << 40) |
                    ((uint64_t)sector[off + 6u] << 48) | ((uint64_t)sector[off + 7u] << 56);
        ctx->bitmap_epoch = (old_epoch == 0u || old_epoch == UINT64_MAX)
                                ? 1u
                                : (old_epoch + 1u);
        st_bitmap_reset_all(ctx);
        return st_bitmap_write_header(ctx);
    }
    ctx->bitmap_epoch = hdr.epoch;
    ctx->bitmap_needs_rescan =
        ((hdr.flags & (uint32_t)STFS_STORAGE_BITMAP_FLAG_NEEDS_RESCAN) != 0u) ? 1u : 0u;
    return STFS_OK;
}

stfs_status_t stfs_st_bitmap_sync_header(stfs_st_context_t *ctx)
{
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->bitmap_enabled == 0u) {
        return STFS_OK;
    }
    return st_bitmap_write_header(ctx);
}

stfs_status_t stfs_st_bitmap_flush(stfs_st_context_t *ctx, uint32_t *out_shards_written)
{
    uint32_t order[STFS_ST_BITMAP_CACHE_SLOTS];
    uint32_t dirty_n = 0;
    uint32_t merge_max;
    uint32_t written = 0;
    uint32_t i;

    if (out_shards_written != NULL) {
        *out_shards_written = 0;
    }
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->bitmap_enabled == 0u) {
        return STFS_OK;
    }
    /*
     * ① 收集脏槽并按**分片号**升序排（插入排序，≤8 项，零分配）。
     *    为什么要排：槽号是 LRU 分配的，与分片号无关；而"物理相邻"是按**分片号**
     *    判的（分片号 +1 ⇒ LBA 首尾相接）⇒ 不排就找不出连续段。
     */
    for (i = 0; i < ctx->slot_count; i++) {
        uint32_t j;

        if (ctx->slot_valid[i] == 0u || ctx->slot_dirty[i] == 0u) {
            continue;
        }
        j = dirty_n;
        while (j > 0u && ctx->slot_shard[order[j - 1u]] > ctx->slot_shard[i]) {
            order[j] = order[j - 1u];
            j--;
        }
        order[j] = i;
        dirty_n++;
    }
    /*
     * ② 合并上限**先算出来再动手**：一段 n 片要 n × 1024 B 的连续暂存，
     *    暂存是调用方的簇工作区 ⇒ 上限 = cluster_scratch_bytes / 一条记录。
     *    装不下就把连续段切短（不是退回逐片：切短后每一段仍是一次写）。
     */
    merge_max = (ctx->cluster_scratch != NULL && ctx->cluster_scratch_bytes >=
                 (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES)
                    ? ctx->cluster_scratch_bytes / (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES
                    : 1u;
    if (merge_max == 0u) {
        merge_max = 1u;
    }
    /* ③ 逐段落盘：只有分片号**逐片 +1** 的才算同一段；断开处另起一段。 */
    i = 0;
    while (i < dirty_n) {
        uint32_t span = 1u;
        uint32_t done = 0u;
        stfs_status_t rc;

        while (i + span < dirty_n && span < merge_max &&
               ctx->slot_shard[order[i + span]] == ctx->slot_shard[order[i]] + span) {
            span++;
        }
        rc = st_slot_persist_span(ctx, &order[i], span, &done);
        if (rc != STFS_OK) {
            return rc;
        }
        written += done;
        i += span;
    }
    if (out_shards_written != NULL) {
        *out_shards_written = written;
    }
    return STFS_OK;
}

/* 「离开上一片」的收尾：世代号 +1 并写穿（一片变更只影响这一片），并把这一片的
 * 坏扇区主体写进出参。循环内切片的收尾与循环退出后的收尾原先各抄一份（各 20 行），
 * 改一处容易只落一边；收成一份，调用方只在 changed_current != 0 时调。 */
static stfs_status_t st_bad_flush_shard(stfs_st_context_t *ctx, uint32_t prev_shard,
                                         uint32_t prev_slot,
                                         uint32_t *changed_shards,
                                         stfs_subject_t *out_subject,
                                         uint32_t *out_subject_valid)
{
    stfs_subject_t subject;
    stfs_status_t rc;

    ctx->slot_gen[prev_slot]++;
    rc = st_slot_persist(ctx, prev_slot);
    if (rc != STFS_OK) {
        return rc;
    }
    (*changed_shards)++;
    memset(&subject, 0, sizeof(subject));
    subject.kind = (uint32_t)STFS_SUBJECT_BAD_SECTOR_SHARD;
    subject.a = prev_shard;
    subject.b = 0;
    subject.gen = ctx->slot_gen[prev_slot];
    if (out_subject != NULL) {
        *out_subject = subject;
    }
    if (out_subject_valid != NULL) {
        *out_subject_valid = 1u;
    }
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 置位（上报路径）                                                    */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_st_bitmap_mark(stfs_st_context_t *ctx, uint64_t lba, uint32_t count,
                                  uint32_t *out_marked, uint32_t *out_already,
                                  uint32_t *out_shards_changed,
                                  stfs_subject_t *out_subject,
                                  uint32_t *out_subject_valid)
{
    uint64_t sector;
    uint64_t end;
    uint32_t prev_shard = 0xFFFFFFFFu;
    uint32_t prev_slot = 0;
    int changed_current = 0;
    uint32_t marked = 0;
    uint32_t already = 0;
    uint32_t changed_shards = 0;
    stfs_status_t rc;

    if (out_marked != NULL) {
        *out_marked = 0;
    }
    if (out_already != NULL) {
        *out_already = 0;
    }
    if (out_shards_changed != NULL) {
        *out_shards_changed = 0;
    }
    if (out_subject_valid != NULL) {
        *out_subject_valid = 0;
    }
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->bitmap_enabled == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (count == 0u || lba >= ctx->partition_sectors ||
        (uint64_t)count > ctx->partition_sectors - lba) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 位图是持久化状态：只读/写保护设备上拒绝登记，不静默只改内存（AC-30.10）。 */
    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }

    end = lba + (uint64_t)count;
    for (sector = lba; sector < end; sector++) {
        uint32_t shard = (uint32_t)(sector / STFS_STORAGE_BITMAP_COVER_SECTORS);
        uint32_t bit = (uint32_t)(sector % STFS_STORAGE_BITMAP_COVER_SECTORS);
        uint32_t slot = 0;
        stfs_storage_bitmap_shard_t *rec;
        uint8_t mask;

        if (shard != prev_shard) {
            /* 离开上一片：世代号 +1 并写穿（一片变更只影响这一片）。 */
            if (prev_shard != 0xFFFFFFFFu && changed_current != 0) {
                rc = st_bad_flush_shard(ctx, prev_shard, prev_slot, &changed_shards,
                                        out_subject, out_subject_valid);
                if (rc != STFS_OK) {
                    return rc;
                }
            }
            rc = st_shard_load(ctx, shard, &slot);
            if (rc != STFS_OK) {
                return rc;
            }
            prev_shard = shard;
            prev_slot = slot;
            changed_current = 0;
        } else {
            slot = prev_slot;
        }
        rec = st_slot_shard(ctx, slot);
        mask = (uint8_t)(1u << (bit % 8u));
        if ((rec->bits[bit / 8u] & mask) != 0u) {
            already++;
        } else {
            rec->bits[bit / 8u] |= mask;
            marked++;
            changed_current = 1;
        }
    }
    if (prev_shard != 0xFFFFFFFFu && changed_current != 0) {
        rc = st_bad_flush_shard(ctx, prev_shard, prev_slot, &changed_shards,
                                out_subject, out_subject_valid);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (out_marked != NULL) {
        *out_marked = marked;
    }
    if (out_already != NULL) {
        *out_already = already;
    }
    if (out_shards_changed != NULL) {
        *out_shards_changed = changed_shards;
    }
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 查询                                                                */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_st_is_bad_sector(stfs_handle_t handle, uint64_t lba,
                                    uint32_t *out_bad)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint32_t shard;
    uint32_t bit;
    uint32_t slot = 0;
    stfs_status_t rc;
    const stfs_storage_bitmap_shard_t *rec;
    uint8_t mask;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out_bad == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_bad = 0;
    if (ctx->bitmap_enabled == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (lba >= ctx->partition_sectors) {
        return STFS_ERR_INVALID_ARG;
    }
    shard = (uint32_t)(lba / STFS_STORAGE_BITMAP_COVER_SECTORS);
    bit = (uint32_t)(lba % STFS_STORAGE_BITMAP_COVER_SECTORS);
    rc = st_shard_load(ctx, shard, &slot);
    if (rc != STFS_OK) {
        return rc;
    }
    rec = st_slot_shard(ctx, slot);
    mask = (uint8_t)(1u << (bit % 8u));
    *out_bad = ((rec->bits[bit / 8u] & mask) != 0u) ? 1u : 0u;
    return STFS_OK;
}

/*
 * 簇级坏道查询（`AC-50.11` 的"输入侧"）。
 *
 * 簇 → LBA 的换算**在本包完成**（`stfs_st_cluster_lba`，storage.h 第 15 节）：
 * 上层（50/70/40）按簇寻址，换算是本包的权责，调用方不得自行换算
 * （`10-公共约定` §14.4「一个规则只有一个实现点」）。
 *
 * 粒度收敛：位图是**扇区**级（1 位 = 1 个 512 B 扇区），而本入口按**簇**回答——
 * 簇内任一扇区被登记为坏，整簇即判不可用（簇是上层的最小搬运单位，局部坏扇区
 * 会让整簇的读不可靠）。
 *
 * 位图不可用时**不猜**：`NO_BITMAP` / 几何未给位图区 ⇒ `NOT_SUPPORTED`（如实回报，
 * 纪律三）；调用方一律把它当"查不到"（退回反应式路径），**不得**当"不坏"。
 */
stfs_status_t stfs_st_cluster_is_bad(stfs_handle_t handle, stfs_cluster_t cluster,
                                     uint32_t *out_bad)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint64_t lba = 0;
    uint64_t s;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out_bad == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_bad = 0;
    rc = stfs_st_cluster_lba(ctx, cluster, &lba);
    if (rc != STFS_OK) {
        return rc; /* 簇号越界 / 几何不可用 */
    }
    for (s = 0u; s < ctx->cluster_sectors; s++) {
        uint32_t bad = 0u;

        rc = stfs_st_is_bad_sector(handle, lba + s, &bad);
        if (rc != STFS_OK) {
            *out_bad = 0u;
            return rc; /* 含 NO_BITMAP / 位图未装载 ⇒ NOT_SUPPORTED：不猜 */
        }
        if (bad != 0u) {
            *out_bad = 1u;
            return STFS_OK;
        }
    }
    return STFS_OK;
}

static stfs_status_t st_shard_info_common(stfs_handle_t handle, uint32_t shard_index,
                                          stfs_st_shard_info_t *info_out,
                                          stfs_subject_t *subject_out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint32_t slot = 0;
    uint64_t from;
    uint64_t covered;
    stfs_status_t rc;
    const stfs_storage_bitmap_shard_t *rec;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->bitmap_enabled == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (shard_index >= ctx->shard_count) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = st_shard_load(ctx, shard_index, &slot);
    if (rc != STFS_OK) {
        return rc;
    }
    rec = st_slot_shard(ctx, slot);
    from = (uint64_t)shard_index * STFS_STORAGE_BITMAP_COVER_SECTORS;
    covered = ctx->partition_sectors - from;
    if (covered > STFS_STORAGE_BITMAP_COVER_SECTORS) {
        covered = STFS_STORAGE_BITMAP_COVER_SECTORS;
    }
    if (info_out != NULL) {
        memset(info_out, 0, sizeof(*info_out));
        info_out->struct_size = (uint32_t)sizeof(*info_out);
        info_out->shard_index = shard_index;
        info_out->valid = 1u;
        info_out->bad_count = rec->bad_count;
        info_out->generation = ctx->slot_gen[slot];
        info_out->covered_from_lba = from;
        info_out->covered_sectors = (uint32_t)covered;
    }
    if (subject_out != NULL) {
        memset(subject_out, 0, sizeof(*subject_out));
        subject_out->kind = (uint32_t)STFS_SUBJECT_BAD_SECTOR_SHARD;
        subject_out->a = shard_index;
        subject_out->b = 0;
        subject_out->gen = ctx->slot_gen[slot];
    }
    return STFS_OK;
}

stfs_status_t stfs_st_shard_info(stfs_handle_t handle, uint32_t shard_index,
                                 stfs_st_shard_info_t *out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_shard_info_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    return st_shard_info_common(handle, shard_index, out, NULL);
}

stfs_status_t stfs_st_shard_subject(stfs_handle_t handle, uint32_t shard_index,
                                    stfs_subject_t *out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    return st_shard_info_common(handle, shard_index, NULL, out);
}

/* ------------------------------------------------------------------ */
/* 上报（MARK_ONLY / WRITE_TO_REPAIR / MIGRATE）                        */
/* ------------------------------------------------------------------ */

static stfs_status_t st_report_repair_write(stfs_st_context_t *ctx, uint64_t lba,
                                            uint32_t count, stfs_st_report_result_t *out)
{
    uint32_t bytes = count * STFS_ST_SECTOR_BYTES;
    uint32_t gap = 0;
    uint32_t quick = 0;
    stfs_status_t rc;

    if ((uint64_t)bytes > ctx->cluster_scratch_bytes) {
        /* 修复写范围超过簇工作区：明确拒绝，不做半截写。 */
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    /* 能读到原内容就写回原内容（最安全）；读不到写全 0 —— 目的是触发固件重映射。 */
    if (stfs_st_sector_read(ctx, lba, count, ctx->cluster_scratch) != STFS_OK) {
        memset(ctx->cluster_scratch, 0, (size_t)bytes);
    }
    rc = stfs_st_sector_write_site(ctx, lba, count, ctx->cluster_scratch, &gap, &quick, STFS_ST_WB_SITE_REPAIR_WRITE);
    if (rc != STFS_OK) {
        return rc;
    }
    out->written_to_repair++;
    ctx->stats.repairs_attempted++;
    /* 写完重读确认（与读错误触发修复同一协议）。 */
    if (stfs_st_sector_read(ctx, lba, count, ctx->cluster_scratch) != STFS_OK) {
        /* 介质仍未恢复：登记已完成，此处如实返回读类错误。 */
        return STFS_ERR_CORRUPT;
    }
    ctx->stats.repairs_succeeded++;
    return STFS_OK;
}

stfs_status_t stfs_st_bad_sector_report(stfs_handle_t handle, uint64_t lba,
                                        uint32_t count, uint32_t action,
                                        stfs_st_report_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_report_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->action_status = STFS_OK;

    if (action != (uint32_t)STFS_BADSECTOR_MARK_ONLY &&
        action != (uint32_t)STFS_BADSECTOR_WRITE_TO_REPAIR &&
        action != (uint32_t)STFS_BADSECTOR_MIGRATE) {
        out->action_status = STFS_ERR_INVALID_ARG;
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_st_bitmap_mark(ctx, lba, count, &out->marked, &out->already_marked,
                             &out->shards_changed, &out->affected_shard,
                             &out->affected_valid);
    if (rc != STFS_OK) {
        /*
         * ★ 降级必须可见（AC-30.18）：早退时 `action_status` 绝不能留在"OK"。
         * 只读卷上 `WRITE_TO_REPAIR` 会在这里被写权限闸门挡住 ⇒ 调用方若只看
         * `action_status` 会读到"动作成功"，而实际**一个字节都没写**。
         * 契约：`rc != STFS_OK` ⇒ `action_status == rc`；`rc == STFS_OK` 时它才是动作结果。
         */
        out->action_status = rc;
        return rc;
    }
    ctx->stats.bad_reports++;

    if (action == (uint32_t)STFS_BADSECTOR_WRITE_TO_REPAIR) {
        rc = st_report_repair_write(ctx, lba, count, out);
        out->action_status = rc;
        if (rc != STFS_OK) {
            /* 写类错误必须原样上报：登记已完成（幂等），但介质没修好。 */
            return rc;
        }
    }
    if (action == (uint32_t)STFS_BADSECTOR_MIGRATE) {
        stfs_subject_t subject;
        uint32_t notified = 0;
        uint64_t offset = lba * (uint64_t)STFS_ST_SECTOR_BYTES;
        uint64_t length = (uint64_t)count * (uint64_t)STFS_ST_SECTOR_BYTES;

        /*
         * 迁移事件按 10-公共约定 §6 的 DEFERRED_EVENT 行表达：
         * a = 受影响位置（v1：LBA）、b = 受影响扇数。
         * 登记走宿主回调（R-2）：L4 只收高优先事件，而本事件是低优先（kind = 10）。
         */
        memset(&subject, 0, sizeof(subject));
        subject.kind = (uint32_t)STFS_SUBJECT_DEFERRED_EVENT;
        subject.a = lba;
        subject.b = count;
        rc = stfs_st_notify_event(ctx, (uint32_t)STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING,
                                  &subject, offset, length, &notified);
        out->migration_pending = 1u;
        out->event_notified = notified;
        out->action_status = rc;
        if (rc != STFS_OK && rc != STFS_ERR_NOT_SUPPORTED) {
            return rc;
        }
    }
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 扫描 / 重扫                                                         */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_st_bitmap_rescan(stfs_st_context_t *ctx,
                                    const stfs_st_scan_options_t *opts,
                                    stfs_st_scan_result_t *out)
{
    uint64_t pos;
    uint64_t remaining;
    uint32_t batch;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_scan_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    if (ctx->bitmap_enabled == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (opts->scratch == NULL || opts->scratch_len < STFS_ST_SECTOR_BYTES) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (opts->from_lba >= ctx->partition_sectors) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 扫描会登记坏道 → 需要写权限（只读设备上明确拒绝，AC-30.10）。 */
    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }

    batch = opts->scratch_len / STFS_ST_SECTOR_BYTES;
    if (batch == 0u) {
        batch = 1u;
    }
    if (batch > 64u) {
        batch = 64u; /* 与 20 包内核分块读同量级：批读失败时隔离粒度不至于太粗 */
    }
    pos = opts->from_lba;
    remaining = opts->sectors;
    if (remaining > ctx->partition_sectors - pos) {
        remaining = ctx->partition_sectors - pos;
    }

    while (remaining > 0u) {
        uint32_t n = (remaining < (uint64_t)batch) ? (uint32_t)remaining : batch;

        rc = stfs_st_sector_read(ctx, pos, n, opts->scratch);
        if (rc == STFS_OK) {
            out->scanned += n;
            pos += n;
            remaining -= n;
            continue;
        }
        out->read_errors++;
        if (n == 1u) {
            uint32_t marked = 0;
            uint32_t already = 0;
            uint32_t shards = 0;
            rc = stfs_st_bitmap_mark(ctx, pos, 1u, &marked, &already, &shards,
                                     &out->affected_shard, &out->affected_valid);
            if (rc != STFS_OK) {
                out->truncated = 1u;
                return rc;
            }
            if (marked != 0u) {
                out->newly_bad++;
            }
            if (out->first_bad_lba == 0u) {
                out->first_bad_lba = pos;
            }
            out->scanned++;
            if ((opts->flags & (uint32_t)STFS_ST_SCAN_REPAIR) != 0u) {
                stfs_st_report_result_t rep;
                memset(&rep, 0, sizeof(rep));
                rep.struct_size = (uint32_t)sizeof(rep);
                if (stfs_st_bad_sector_report(
                        (stfs_handle_t)(uintptr_t)ctx, pos, 1u,
                        (uint32_t)STFS_BADSECTOR_WRITE_TO_REPAIR, &rep) == STFS_OK) {
                    out->repaired++;
                }
            }
        } else {
            /*
             * 批读失败只说明"这一带有问题"；坏道是**扇区级**事实，
             * 因此逐扇区隔离定位（与 fsck 同一做法）。
             */
            uint32_t i;
            for (i = 0; i < n; i++) {
                uint32_t marked = 0;
                uint32_t already = 0;
                uint32_t shards = 0;
                uint64_t s = pos + i;
                rc = stfs_st_sector_read(ctx, s, 1u, opts->scratch);
                out->scanned++;
                if (rc == STFS_OK) {
                    continue;
                }
                out->read_errors++;
                rc = stfs_st_bitmap_mark(ctx, s, 1u, &marked, &already, &shards,
                                        &out->affected_shard, &out->affected_valid);
                if (rc != STFS_OK) {
                    out->truncated = 1u;
                    return rc;
                }
                if (marked != 0u) {
                    out->newly_bad++;
                }
                if (out->first_bad_lba == 0u) {
                    out->first_bad_lba = s;
                }
                if ((opts->flags & (uint32_t)STFS_ST_SCAN_REPAIR) != 0u) {
                    stfs_st_report_result_t rep;
                    memset(&rep, 0, sizeof(rep));
                    rep.struct_size = (uint32_t)sizeof(rep);
                    if (stfs_st_bad_sector_report(
                            (stfs_handle_t)(uintptr_t)ctx, s, 1u,
                            (uint32_t)STFS_BADSECTOR_WRITE_TO_REPAIR, &rep) == STFS_OK) {
                        out->repaired++;
                    }
                }
            }
        }
        pos += n;
        remaining -= n;
        if (opts->stop_after_bad != 0u && out->newly_bad > 0u) {
            out->truncated = 1u;
            break;
        }
    }
    return STFS_OK;
}

/*
 * 位图可用性快照（只读，零设备 I/O）。
 *
 * 判据刻意写成"三项全真才算可信"，而不是"任一项为真就不可信"的反面：
 * 三者都是**独立的**知识缺失来源（未启用 / 待重扫 / 脏片丢失），任一成立都足以让
 * "BAD 为空"不再是结论。把它们合成一个 `trusted` 位是为了让分配器只判一个值，
 * 同时把三个成因原样暴露（可判读，不静默）。
 */
stfs_status_t stfs_st_bitmap_status(stfs_handle_t handle, stfs_st_bitmap_status_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_bitmap_status_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->enabled = (ctx->bitmap_enabled != 0u) ? 1u : 0u;
    out->needs_rescan = (ctx->bitmap_needs_rescan != 0u) ? 1u : 0u;
    out->evict_unpersisted = ctx->stats.bitmap_evict_unpersisted;
    out->trusted = (out->enabled != 0u && out->needs_rescan == 0u &&
                    out->evict_unpersisted == 0u)
                       ? 1u
                       : 0u;
    out->shard_count = (uint64_t)ctx->shard_count;
    out->persisted = ctx->stats.bitmap_persists;
    return STFS_OK;
}

stfs_status_t stfs_st_bad_sector_scan(stfs_handle_t handle,
                                      const stfs_st_scan_options_t *opts,
                                      stfs_st_scan_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_st_bitmap_rescan(ctx, opts, out);
    if (rc == STFS_OK && out != NULL && out->truncated == 0u &&
        ctx->bitmap_needs_rescan != 0u) {
        /* 扫完一整轮：清掉"需重扫"标记并同步头部（只读设备上同步是无操作）。 */
        ctx->bitmap_needs_rescan = 0u;
        (void)stfs_st_bitmap_sync_header(ctx);
    }
    return rc;
}

/* ==========================================================================
 * 批量坏扇区 → 坏簇位图（2026-12-22，1TB 挂载根治）
 *
 * 旧路：调用方逐簇 stfs_st_cluster_is_bad → 每簇 8 个扇区 → 每扇区 st_shard_load；
 * 1TB 423 万+ 次分片查找/装入，挂载期在 MOUNT_VOLUME 里跑成小时级。
 * 新路：本入口一次顺序读完位图区的所有分片记录（每片 2 扇区、1024 B，覆盖 4096 扇区），
 * 逐片校验魔数/struct_size/shard_index/epoch/bad_count/crc32c；只对含坏位的分片把坏扇区
 * LBA 映射为 30 的卷内簇号（分段映射的唯一实现点在这里），输出每个簇 1 bit 的位图。
 * O(nshards/批) 次大块盘读；scratch 由调用方给（≥ 2048 B 才至少 2 片/批）。
 * 校验失败的分片只置 needs_rescan 并跳过（不猜成好）；调用方据 needs_rescan 决定是否仍信任位图。
 * 返回 OK + 结果标志；位图未启用 → NOT_SUPPORTED；bits 太小 → BUFFER_TOO_SMALL。
 * ========================================================================== */
stfs_status_t stfs_st_bad_cluster_bitset(stfs_handle_t handle,
                                         uint8_t *bits, uint64_t bits_bytes,
                                         uint8_t *scratch, uint32_t scratch_bytes,
                                         stfs_st_bad_cluster_bitset_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint64_t need_bits;
    uint32_t shards_per_batch;
    uint32_t shard;

    if (ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (bits == NULL || scratch == NULL) { return STFS_ERR_INVALID_ARG; }
    if (out == NULL) { return STFS_ERR_INVALID_ARG; }
    if (out->struct_size != 0u && out->struct_size < sizeof(*out)) { return STFS_ERR_STRUCT_SIZE_INVALID; }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    if (ctx->bitmap_enabled == 0u) { return STFS_ERR_NOT_SUPPORTED; }
    need_bits = (ctx->cluster_count + 7ull) / 8ull;
    out->bits_bytes = need_bits;
    if (bits_bytes < need_bits) { return STFS_ERR_BUFFER_TOO_SMALL; }
    if (scratch_bytes < 2u * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES) { return STFS_ERR_BUFFER_TOO_SMALL; }
    memset(bits, 0, (size_t)need_bits);
    shards_per_batch = scratch_bytes / STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
    if (shards_per_batch == 0u) { return STFS_ERR_BUFFER_TOO_SMALL; }
    out->shards_total = (uint32_t)ctx->shard_count;
    for (shard = 0u; shard < (uint32_t)ctx->shard_count; ) {
        uint32_t n = shards_per_batch;
        stfs_status_t rrc;
        uint32_t k;

        if (n > (uint32_t)ctx->shard_count - shard) { n = (uint32_t)ctx->shard_count - shard; }
        rrc = stfs_st_sector_read(ctx, st_shard_lba(ctx, shard),
                                  n * STFS_STORAGE_BITMAP_SHARD_SECTORS, scratch);
        if (rrc != STFS_OK) {
            out->needs_rescan = 1u;
            out->shards_bad += n;
            shard += n;
            continue;
        }
        for (k = 0u; k < n; k++) {
            uint32_t sn = shard + k;
            const stfs_storage_bitmap_shard_t *rec =
                (const stfs_storage_bitmap_shard_t *)(const void *)(scratch +
                    (size_t)k * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
            uint32_t bad = st_popcount_bits(rec->bits, STFS_STORAGE_BITMAP_BITS_BYTES);

            if (rec->magic == 0u) {
                out->shards_empty++;   /* 从未写过的空片：= 无坏（旧 st_shard_load 同义），不算校验失败 */
                continue;
            }
            if (rec->magic == STFS_STORAGE_BITMAP_SHARD_MAGIC &&
                rec->struct_size == STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES &&
                rec->shard_index == sn && rec->epoch != ctx->bitmap_epoch) {
                out->shards_stale++;   /* 旧世代记录：当前 epoch 下不可采信，按空片处理 */
                continue;
            }
            if (rec->magic != STFS_STORAGE_BITMAP_SHARD_MAGIC) {
                out->shards_garbage++;   /* 位图区未清零的旧盘数据（非本格式）；同旧语义=空片 */
                continue;
            }
            if (rec->struct_size != STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES ||
                rec->shard_index != sn ||
                rec->epoch != ctx->bitmap_epoch ||
                rec->bad_count != bad ||
                rec->crc32c != stfs_st_bitmap_shard_crc(rec)) {
                out->needs_rescan = 1u;
                out->shards_bad++;
                continue;
            }
            out->shards_ok++;
            if (bad == 0u) { continue; }
            {
                /* 每片覆盖 4096 扇区 = 512 个 4K 簇；逐 64-bit 词跳过空词。 */
                const uint64_t *w = (const uint64_t *)(const void *)rec->bits;
                uint32_t wi;

                for (wi = 0u; wi < (uint32_t)(STFS_STORAGE_BITMAP_BITS_BYTES / 8u); wi++) {
                    uint64_t v = w[wi];
                    uint32_t s;

                    if (v == 0ull) { continue; }
                    for (s = 0u; s < 64u; s++) {
                        uint64_t lba;
                        uint32_t si;
                        stfs_cluster_t cl = 0u;
                        uint8_t found = 0u;

                        if ((v & (1ull << s)) == 0ull) { continue; }
                        lba = (uint64_t)sn * (uint64_t)STFS_STORAGE_BITMAP_COVER_SECTORS +
                              (uint64_t)wi * 64ull + (uint64_t)s;
                        for (si = 0u; si < ctx->segment_count; si++) {
                            uint64_t seg_start = ctx->geometry.segments[si].start_lba;
                            uint64_t seg_secs = ctx->segment_cluster_count[si] * ctx->cluster_sectors;
                            if (lba >= seg_start && lba < seg_start + seg_secs) {
                                cl = (stfs_cluster_t)(ctx->segment_cluster_base[si] +
                                                      (lba - seg_start) / ctx->cluster_sectors);
                                found = 1u;
                                break;
                            }
                        }
                        if (found != 0u && cl < ctx->cluster_count) {
                            uint8_t mask = (uint8_t)(1u << (cl & 7u));
                            if ((bits[cl >> 3] & mask) == 0u) {
                                bits[cl >> 3] |= mask;
                                out->bad_clusters++;
                            }
                        }
                    }
                }
            }
        }
        shard += n;
    }
    return STFS_OK;
}
