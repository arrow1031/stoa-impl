unsigned stfs_debug_rd_cluster_calls = 0u;
unsigned stfs_debug_rd_cluster_bytes = 0u;
unsigned stfs_debug_rd_range_calls = 0u;
unsigned stfs_debug_rd_range_bytes = 0u;
unsigned stfs_debug_rd_init_calls = 0u;
unsigned stfs_debug_rd_init_bytes = 0u;

/*
 * storage.c — 存储抽象层：设备管理、簇/字节读写、保留空间闸门、批量提交
 * ============================================================================
 * 归属：开发包 `30-存储抽象层`（对应交付物 storage.c）。
 *
 * 本文件承载四件事：
 *   1. 设备管理：打开（几何/容量/只读/写保护归一）、关闭、持久化屏障；
 *   2. 簇读写：簇 ↔ LBA 换算、簇头 CRC32C 校验、跨簇非对齐字节范围、
 *      读-改-写、**读错误触发的写修复**（本质是写操作，走两段式失败模型）；
 *   3. 批量提交：严格顺序落盘 + 与数据面 ring 对接（opcode 解码交给调用方）；
 *   4. `INV-8` 的紧急保留闸门：**分配之前**检查，不够即 NO_SPACE。
 *
 * 坏道位图在 storage_badsector.c，S.M.A.R.T. 与 NAND 探测桩在 storage_smart.c。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "storage.h"
/* 包内 SPI（批量原语 / ring / 按簇丢弃）：2026-11-13 表面收窄后只在这里声明。
 * 本文件是它们**唯一的库内调用者**（`stfs_st_batch_run_and_discard` 内部复用）。 */
#include "storage_internal.h"

/* ------------------------------------------------------------------ */
/* 内部工具                                                            */
/* ------------------------------------------------------------------ */

stfs_st_context_t *stfs_st_ctx_of(stfs_handle_t handle)
{
    stfs_st_context_t *ctx = (stfs_st_context_t *)(uintptr_t)handle;

    if (ctx == NULL) {
        return NULL;
    }
    if (ctx->magic != STFS_ST_CONTEXT_MAGIC) {
        return NULL;
    }
    if (ctx->struct_size != 0 && ctx->struct_size < sizeof(stfs_st_context_t)) {
        return NULL;
    }
    return ctx;
}

/*
 * 容量探询。**前置条件：调用方已通过入口校验绑定了设备描述符**。
 * 本函数只做 `NULL` 与回调存在性检查——描述符没有 magic 字段，**无法**区分
 * "合法描述符"与"非零垃圾指针"；真正的闸门在入口（`stfs_st_open` 对
 * `ctx->safe.device == STFS_HANDLE_INVALID` 的校验）。见 B9 隐患①。
 * 因此**不得**把它当成校验手段：调用顺序必须是"先校验句柄、再探容量"。
 */
static uint64_t st_probe_capacity(stfs_handle_t device)
{
    stfs_sp_device_t *dev = (stfs_sp_device_t *)(uintptr_t)device;
    uint64_t cap = 0;

    if (dev == NULL || dev->capacity_sectors == NULL) {
        return 0;
    }
    if (dev->capacity_sectors(dev, &cap) != STFS_OK) {
        return 0;
    }
    return cap;
}

stfs_status_t stfs_st_cluster_lba(stfs_st_context_t *ctx, stfs_cluster_t cluster,
                                  uint64_t *out_lba)
{
    uint32_t i;

    if (ctx == NULL || out_lba == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((uint64_t)cluster >= ctx->cluster_count) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0; i < ctx->segment_count; i++) {
        uint64_t base = ctx->segment_cluster_base[i];
        uint64_t count = ctx->segment_cluster_count[i];
        if ((uint64_t)cluster >= base && (uint64_t)cluster < base + count) {
            *out_lba = ctx->geometry.segments[i].start_lba +
                       ((uint64_t)cluster - base) * ctx->cluster_sectors;
            return STFS_OK;
        }
    }
    return STFS_ERR_INVALID_ARG;
}

stfs_status_t stfs_st_write_allowed(stfs_st_context_t *ctx)
{
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->read_only) {
        return STFS_ERR_READ_ONLY;
    }
    if (ctx->write_protected) {
        return STFS_ERR_DEVICE_WRITE_PROTECTED;
    }
    return STFS_OK;
}

/**
 * 终局写错误映射：**与 20 包 README §四"终局写错误映射"逐条一致**
 * （确定性错误透传，其余保守判为"可能已写了一半"）。
 *
 * 为什么在这里重写一遍而不复用：包 20 的映射函数是 `static`，不是导出面，
 * 且该包已冻结——不得为包 30 新增导出。这是一处**有意的、被测试钉住的复制**：
 * AC-30.3 断言"读错误触发的修复写失败必须返回写类错误（非读类）"，
 * 正是这条映射的可观测面；两份表若漂移，该 AC 会立刻红。
 */
static stfs_status_t st_map_write_error(stfs_status_t rc)
{
    switch (rc) {
    case STFS_ERR_TIMEOUT:
        return STFS_ERR_TIMEOUT;
    case STFS_ERR_ACCESS_DENIED:
    case STFS_ERR_READ_ONLY:
    case STFS_ERR_DEVICE_WRITE_PROTECTED:
        return STFS_ERR_DEVICE_WRITE_PROTECTED;
    case STFS_ERR_INVALID_ARG:
    case STFS_ERR_ALIGN_INVALID:
    case STFS_ERR_BUFFER_TOO_SMALL:
    case STFS_ERR_NOT_SUPPORTED:
    case STFS_ERR_CORRUPT:
        return rc;
    default:
        /* 保守：写可能已经发生了一半。不可重试（纪律一第三类）。 */
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
}

stfs_status_t stfs_st_sector_read(stfs_st_context_t *ctx, uint64_t lba,
                                  uint32_t count, uint8_t *buf)
{
    if (ctx != NULL) { ctx->io_read_calls++; ctx->io_read_bytes += (uint64_t)count * (uint64_t)STFS_ST_SECTOR_BYTES; }
    stfs_safe_sector_options_t opts;
    stfs_safe_io_result_t io;
    stfs_status_t rc;

    if (ctx == NULL || buf == NULL || count == 0) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.count = count;
    opts.lba = lba;
    opts.buf = buf;
    opts.timeout_ms = 0;        /* 0 = 用 L4 的硬性 100 ms，不是"不超时" */
    opts.allow_quick_retry = 1; /* 保留字段：必须传 1 */

    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);

    rc = ctx->safepath.sector_read(&ctx->safe, &opts, &io);
    if (rc == STFS_OK) {
        ctx->stats.sectors_read += count;
    } else {
        ctx->stats.read_errors++;
    }
    return rc;
}

stfs_status_t stfs_st_sector_write(stfs_st_context_t *ctx, uint64_t lba,
                                   uint32_t count, const uint8_t *buf,
                                   uint32_t *out_integrity_gap,
                                   uint32_t *out_quick_retry)
{
    if (ctx != NULL) { ctx->io_write_calls++; ctx->io_write_bytes += (uint64_t)count * (uint64_t)STFS_ST_SECTOR_BYTES; }
    stfs_safe_sector_options_t opts;
    stfs_safe_io_result_t io;
    stfs_status_t rc;

    if (out_integrity_gap != NULL) {
        *out_integrity_gap = 0;
    }
    if (out_quick_retry != NULL) {
        *out_quick_retry = 0;
    }
    if (ctx == NULL || buf == NULL || count == 0) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.count = count;
    opts.lba = lba;
    /* L4 的写路径不写 buf（契约如此），此处的去 const 只服务于 C 的形参类型。 */
    opts.buf = (uint8_t *)(void *)buf;
    opts.timeout_ms = 0;
    opts.allow_quick_retry = 1;

    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);

    rc = ctx->safepath.sector_write(&ctx->safe, &opts, &io);
    if (rc == STFS_OK) {
        ctx->stats.sectors_written += count;
        return STFS_OK;
    }
    /*
     * 两段式失败模型（stfs.h sector_write 返回值表是唯一权威）：
     *   - 快速重试成功 -> **写已生效**（负值表示"声明重试"，不是失败）；
     *   - 事件区满 / 追加不确定 -> 写已生效，但补充工作未登记 => 完整性缺口。
     * 防双写铁律：除"两次均失败"外，任何返回下都不得重发——本层从不重发。
     */
    if (io.quick_retry_succeeded != 0u) {
        if (out_integrity_gap != NULL) {
            *out_integrity_gap = (io.supplement_registered == 0u) ? 1u : 0u;
        }
        if (out_quick_retry != NULL) {
            *out_quick_retry = io.quick_retry_done;
        }
        ctx->stats.sectors_written += count;
        return STFS_OK;
    }
    ctx->stats.write_errors++;
    rc = st_map_write_error(rc);
    if (rc == STFS_ERR_DEVICE_WRITE_PROTECTED) {
        /* 粘住写保护事实：后续写路径无需再次撞设备（诊断用途）。 */
        ctx->write_protected = 1u;
    }
    return rc;
}

stfs_status_t stfs_st_notify_event(stfs_st_context_t *ctx, uint32_t kind,
                                   const stfs_subject_t *subject,
                                   uint64_t offset, uint64_t length,
                                   uint32_t *out_notified)
{
    stfs_status_t rc;

    if (out_notified != NULL) {
        *out_notified = 0;
    }
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->host.event_notify == NULL) {
        /* 未提供回调：明确回报"未登记"，不假装成功（纪律三：降级必须可见）。 */
        return STFS_ERR_NOT_SUPPORTED;
    }
    rc = ctx->host.event_notify(ctx->host.cookie, kind, subject, offset, length);
    if (rc == STFS_OK) {
        ctx->stats.events_notified++;
        if (out_notified != NULL) {
            *out_notified = 1u;
        }
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* 几何                                                                */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_st_geometry_default(uint64_t partition_sectors,
                                       uint32_t cluster_size,
                                       stfs_st_geometry_t *out)
{
    uint64_t cs = (cluster_size == 0) ? (uint64_t)STFS_STORAGE_DEFAULT_CLUSTER_SIZE
                                      : (uint64_t)cluster_size;
    uint64_t cluster_sectors;
    uint64_t secondary;
    uint64_t seg_a_start;
    uint64_t seg_a_end;
    uint64_t meta_end;
    uint64_t bitmap_sectors;
    uint64_t bitmap_lba;
    uint64_t seg_b_start;
    uint64_t seg_b_end;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (!STFS_STORAGE_CLUSTER_SIZE_VALID(cs)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (partition_sectors < (uint64_t)STFS_LAYOUT_MIN_PARTITION_SECTORS) {
        /* 小于冻结布局要求的下限时，副总账会与事件区重叠——不接受。 */
        return STFS_ERR_INVALID_ARG;
    }
    if (partition_sectors > (uint64_t)UINT32_MAX * (uint64_t)STFS_STORAGE_BITMAP_COVER_SECTORS) {
        /* 分片数用 uint32 计数，超出即无意义地回绕——明确拒绝而不是静默截断。
         *
         * B7 登记：**这是拆掉 u32 簇号天花板之后，容量上的实际天花板**
         * （≈ 2^32 分片 × 每分片 STFS_STORAGE_BITMAP_COVER_SECTORS 扇区 ≈ 8 PiB）。
         * 它限制的是**派生索引（分片号）**的宽度，不是簇号宽度；按本批纪律
         * （一个批次一件事，不许混装）**本批不动**，只如实登记为下一道门槛
         * （裁定项 R3）。卷再大就必须先宽化分片索引，而不是指望簇号。 */
        return STFS_ERR_INVALID_ARG;
    }

    cluster_sectors = cs / STFS_ST_SECTOR_BYTES;
    secondary = STFS_STORAGE_SECONDARY_LBA(partition_sectors);

    seg_a_start = (uint64_t)STFS_STORAGE_DEFAULT_DATA_START_LBA;
    seg_a_end = (secondary > (uint64_t)STFS_STORAGE_DEFAULT_META_GAP_SECTORS)
                    ? secondary - (uint64_t)STFS_STORAGE_DEFAULT_META_GAP_SECTORS
                    : 0u;

    /* 副总账区 + 副引导文件表（1 扇区）之后才是"其余区域"。 */
    meta_end = secondary + (uint64_t)STFS_LAYOUT_LEDGER_SECTORS + 1u;

    bitmap_sectors = (uint64_t)STFS_STORAGE_BITMAP_SECTORS_FOR(partition_sectors);
    if (partition_sectors <= bitmap_sectors) {
        return STFS_ERR_NO_SPACE;
    }
    bitmap_lba = partition_sectors - bitmap_sectors;

    seg_b_start = meta_end + (uint64_t)STFS_STORAGE_DEFAULT_META_GAP_SECTORS;
    seg_b_end = (bitmap_lba > (uint64_t)STFS_STORAGE_DEFAULT_META_GAP_SECTORS)
                    ? bitmap_lba - (uint64_t)STFS_STORAGE_DEFAULT_META_GAP_SECTORS
                    : 0u;

    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->cluster_size = (uint32_t)cs;
    out->partition_sectors = partition_sectors;
    out->bitmap_lba = bitmap_lba;
    out->bitmap_sectors = (uint32_t)bitmap_sectors;
    out->segment_count = 0;

    if (seg_a_end > seg_a_start) {
        uint64_t secs = seg_a_end - seg_a_start;
        secs -= secs % cluster_sectors; /* 段按整簇取，余量留作对齐带 */
        if (secs > 0u) {
            out->segments[out->segment_count].start_lba = seg_a_start;
            out->segments[out->segment_count].sectors = secs;
            out->segment_count++;
        }
    }
    if (seg_b_end > seg_b_start && out->segment_count < STFS_STORAGE_MAX_SEGMENTS) {
        uint64_t secs = seg_b_end - seg_b_start;
        secs -= secs % cluster_sectors;
        if (secs > 0u) {
            out->segments[out->segment_count].start_lba = seg_b_start;
            out->segments[out->segment_count].sectors = secs;
            out->segment_count++;
        }
    }
    if (out->segment_count == 0u) {
        return STFS_ERR_NO_SPACE;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 盘面物理区域（外/中/内圈）划分 —— 本包是这条规则的唯一所有者
 * （类型与划分依据见 `stfs_storage_layout.h` §5；接口契约见 `storage.h` §2）
 * ========================================================================== */

/**
 * 该段是否**整段避开**冻结布局的元数据区。
 *
 * 这是"**区域边界不得被当成可写区域**"的机器判据：几何段一旦覆盖兼容区 / 主总账 /
 * 引导表 / 事件区 / 借用区（分区前段）或副总账（含其引导表与两侧隔离带，位于分区中部），
 * 划分就必须**拒绝**——否则"外/中/内圈"会有一片落在元数据上。
 */
static int st_segment_avoids_metadata(uint64_t start, uint64_t sectors,
                                      uint64_t partition_sectors)
{
    uint64_t end = start + sectors;
    uint64_t meta_lo_end = (uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA +
                           (uint64_t)STFS_LAYOUT_EVENT_BORROW_SECTORS +
                           (uint64_t)STFS_LAYOUT_SECONDARY_GAP_SECTORS;
    uint64_t sec;
    uint64_t sec_lo;
    uint64_t sec_hi;

    /* 数据段必须在冻结元数据（兼容区→借用区）之后。 */
    if (start < meta_lo_end) {
        return 0;
    }
    if (partition_sectors == 0u) {
        return 1; /* 未声明分区容量：副总账位置无从判定，只判"不在前段元数据里" */
    }
    sec = stfs_layout_secondary_ledger_lba(partition_sectors);
    if (sec == 0u) {
        return 1; /* 无立足区（容量过小）：几何本身会由 open 的容量检查拦下 */
    }
    sec_lo = (sec > (uint64_t)STFS_LAYOUT_SECONDARY_GAP_SECTORS)
                 ? (sec - (uint64_t)STFS_LAYOUT_SECONDARY_GAP_SECTORS)
                 : 0u;
    /* 副总账 = LEDGER_SECTORS 个扇区；其引导表紧随其后（1 扇区）；两侧各留隔离带。 */
    sec_hi = sec + (uint64_t)STFS_LAYOUT_LEDGER_SECTORS + 1u +
             (uint64_t)STFS_LAYOUT_SECONDARY_GAP_SECTORS;
    if (start < sec_hi && end > sec_lo) {
        return 0; /* 与副总账区（含引导表与隔离带）重叠 */
    }
    return 1;
}

stfs_status_t stfs_st_zone_plan(const stfs_st_geometry_t *geometry, uint32_t zone_count,
                                stfs_st_zone_t *out_zones, uint32_t capacity,
                                uint32_t *out_count)
{
    uint64_t cluster_sectors;
    uint64_t seg_clusters[STFS_STORAGE_MAX_SEGMENTS];
    uint64_t total = 0;
    uint64_t base;
    uint64_t rem;
    uint64_t cursor = 0;
    uint32_t used = 0;
    uint32_t i;

    if (geometry == NULL || out_zones == NULL || out_count == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_count = 0;
    if (geometry->segment_count == 0u ||
        geometry->segment_count > STFS_STORAGE_MAX_SEGMENTS) {
        return STFS_ERR_INVALID_ARG;
    }
    if (zone_count < STFS_STORAGE_ZONE_MIN_COUNT ||
        zone_count > STFS_STORAGE_ZONE_MAX) {
        return STFS_ERR_INVALID_ARG;
    }
    if (capacity < zone_count) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }

    {
        uint32_t cs = geometry->cluster_size;
        if (cs == 0u) {
            cs = STFS_STORAGE_DEFAULT_CLUSTER_SIZE;
        }
        if (!STFS_STORAGE_CLUSTER_SIZE_VALID(cs)) {
            return STFS_ERR_INVALID_ARG;
        }
        cluster_sectors = (uint64_t)cs / STFS_ST_SECTOR_BYTES;
    }

    for (i = 0; i < geometry->segment_count; i++) {
        uint64_t start = geometry->segments[i].start_lba;
        uint64_t sectors = geometry->segments[i].sectors;
        uint64_t clusters;
        uint32_t j;

        if (sectors == 0u) {
            continue; /* 与 st_geometry_apply 同口径：空段不参与簇空间 */
        }
        clusters = sectors / cluster_sectors;
        if (clusters == 0u) {
            continue;
        }
        if (geometry->partition_sectors != 0u) {
            if (start > geometry->partition_sectors ||
                clusters * cluster_sectors > geometry->partition_sectors - start) {
                return STFS_ERR_INVALID_ARG;
            }
        }
        if (!st_segment_avoids_metadata(start, clusters * cluster_sectors,
                                       geometry->partition_sectors)) {
            return STFS_ERR_INVALID_ARG; /* 段压到元数据区：区域边界不得被当成可写区域 */
        }
        for (j = 0u; j < used; j++) {
            uint64_t s2 = geometry->segments[j].start_lba;
            uint64_t e2 = s2 + seg_clusters[j] * cluster_sectors;
            uint64_t e1 = start + clusters * cluster_sectors;
            if (start < e2 && e1 > s2) {
                return STFS_ERR_INVALID_ARG; /* 段间重叠：簇空间会重复计数 */
            }
        }
        seg_clusters[used] = clusters;
        total += clusters;
        used += 1u;
    }
    if (used == 0u) {
        return STFS_ERR_NO_SPACE;
    }
    if (total < (uint64_t)zone_count) {
        return STFS_ERR_NO_SPACE; /* 凑不出"每区 ≥ 1 簇" */
    }

    base = total / (uint64_t)zone_count;
    rem = total % (uint64_t)zone_count;
    for (i = 0u; i < zone_count; i++) {
        uint64_t n = base + ((uint64_t)i < rem ? 1u : 0u);
        if (n == 0u) {
            return STFS_ERR_NO_SPACE;
        }
        out_zones[i].start_cluster = (stfs_cluster_t)cursor;
        out_zones[i].clusters = (uint32_t)n;
        out_zones[i].reserved0 = 0u;
        out_zones[i].reserved1 = 0u;
        cursor += n;
    }
    if (cursor != total) {
        return STFS_ERR_NO_SPACE; /* 自洽兜底：划分必须恰好覆盖整个数据区 */
    }
    *out_count = zone_count;
    return STFS_OK;
}

/**
 * 归一化并校验调用方给的几何，算出簇总数与容量。
 *
 * 几何来自外部（包 40 从总账读出），因此"先校验再使用"（10-公共约定 §9）：
 * 越界、段间重叠、与位图区重叠一律 INVALID_ARG，绝不静默接受。
 */
static stfs_status_t st_geometry_apply(stfs_st_context_t *ctx)
{
    uint32_t i;
    uint32_t j;
    uint32_t n = 0;
    uint32_t cs = ctx->geometry.cluster_size;

    if (cs == 0u) {
        cs = STFS_STORAGE_DEFAULT_CLUSTER_SIZE;
    }
    if (!STFS_STORAGE_CLUSTER_SIZE_VALID(cs)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->geometry.segment_count > STFS_STORAGE_MAX_SEGMENTS) {
        return STFS_ERR_INVALID_ARG;
    }

    ctx->cluster_sectors = (uint64_t)cs / STFS_ST_SECTOR_BYTES;
    ctx->payload_bytes = (uint64_t)cs - (uint64_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
    ctx->cluster_count = 0;
    ctx->segment_count = 0;

    for (i = 0; i < ctx->geometry.segment_count; i++) {
        uint64_t start = ctx->geometry.segments[i].start_lba;
        uint64_t sectors = ctx->geometry.segments[i].sectors;
        uint64_t clusters;

        if (sectors == 0u) {
            continue;
        }
        clusters = sectors / ctx->cluster_sectors;
        if (clusters == 0u) {
            continue;
        }
        sectors = clusters * ctx->cluster_sectors;

        if (ctx->partition_sectors != 0u) {
            if (start > ctx->partition_sectors ||
                sectors > ctx->partition_sectors - start) {
                return STFS_ERR_INVALID_ARG;
            }
        }
        if (ctx->geometry.bitmap_lba != 0u && ctx->geometry.bitmap_sectors != 0u) {
            uint64_t bm_start = ctx->geometry.bitmap_lba;
            uint64_t bm_end = bm_start + ctx->geometry.bitmap_sectors;
            if (start < bm_end && start + sectors > bm_start) {
                return STFS_ERR_INVALID_ARG;
            }
        }
        for (j = 0; j < n; j++) {
            uint64_t s2 = ctx->geometry.segments[j].start_lba;
            uint64_t e2 = s2 + ctx->geometry.segments[j].sectors;
            if (start < e2 && start + sectors > s2) {
                return STFS_ERR_INVALID_ARG;
            }
        }
        /*
         * B7：这里原本是**16 TiB 天花板**——`cluster_count + clusters > UINT32_MAX`
         * 即拒（4 KiB 簇 × 2^32 ≈ 16 TiB），原注释写"10-公共约定 §2：簇号是 uint32；
         * 更大的卷需要格式 v2"。`stfs_cluster_t` 宽化到 64 位后该天花板**拆除**：
         * 旧判据会误拒本来合法的 16 TiB 以上卷，属**陈旧限制**，不是安全网。
         *
         * 保留的只有**加法回绕**判据（下一个段基址不能绕回 0，否则两段簇号区间重叠、
         * `segment_cluster_base` 不再是单调映射）。与下方 `capacity_bytes` 的回绕判据同一风格。
         *
         * 容量上真正的天花板现在**不在簇号位宽**上，而在**位图分片索引**：见本文件
         * `storage_geometry_plan()` 开头的分片判据（分片数用 uint32 计数 ⇒ ≈8 PiB）。
         * 那属"派生索引"宽度而非簇号宽度，按本批纪律（一个批次一件事）**本批不动**，
         * 只登记为"B7 之后的下一道天花板"（包 30 FREEZE 追加节 + 报告裁定项 R3）。
         */
        if (clusters > (uint64_t)UINT64_MAX - ctx->cluster_count) {
            return STFS_ERR_NOT_SUPPORTED; /* 段簇号区间回绕 ⇒ 拒绝，绝不静默截断 */
        }

        ctx->geometry.segments[n].start_lba = start;
        ctx->geometry.segments[n].sectors = sectors;
        ctx->segment_cluster_base[n] = ctx->cluster_count;
        ctx->segment_cluster_count[n] = clusters;
        ctx->cluster_count += clusters;
        n++;
    }
    if (n == 0u) {
        return STFS_ERR_NO_SPACE;
    }
    ctx->segment_count = n;
    ctx->geometry.cluster_size = cs;

    if (ctx->cluster_count > (uint64_t)UINT64_MAX / ctx->payload_bytes) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx->capacity_bytes = ctx->cluster_count * ctx->payload_bytes;
    /* 紧急保留 5%，向上取整（万分比整数，禁浮点：10-公共约定 §2）。 */
    ctx->reserved_bytes =
        (ctx->capacity_bytes * (uint64_t)STFS_STORAGE_EMERGENCY_RESERVE_PERMYRIAD +
         (uint64_t)STFS_STORAGE_PERMYRIAD_BASE - 1u) /
        (uint64_t)STFS_STORAGE_PERMYRIAD_BASE;
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 打开 / 关闭 / 屏障                                                  */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_st_open(stfs_st_context_t *ctx, stfs_handle_t *handle_out)
{
    stfs_status_t rc;
    uint32_t cs;

    if (handle_out == NULL || ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->struct_size != 0u && ctx->struct_size < sizeof(stfs_st_context_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    ctx->struct_size = (uint32_t)sizeof(stfs_st_context_t);
    ctx->magic = 0;
    *handle_out = STFS_HANDLE_INVALID;

    /* 端序：v1 只支持小端宿主，大端明确报错而不是静默错读（与包 20 同规则）。 */
    if (!stfs_st_host_is_little_endian()) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (ctx->safe.device == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_ARG;
    }
    cs = ctx->geometry.cluster_size;
    if (cs == 0u) {
        cs = STFS_STORAGE_DEFAULT_CLUSTER_SIZE;
    }
    if (!STFS_STORAGE_CLUSTER_SIZE_VALID(cs)) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * 簇工作区：簇头不是扇区对齐的，读整簇/读-改-写都必须先把
     * [头 + 载荷] 落到一个 cluster_size 缓冲里。让本层自备就等于分配（INV-2 禁止）。
     */
    if (ctx->cluster_scratch == NULL || ctx->cluster_scratch_bytes < cs) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }

    /* L4 入口表：调用方可预填替身（测试注入），否则取包 20 的冻结入口。 */
    if (ctx->safepath.sector_read == NULL || ctx->safepath.sector_write == NULL) {
        memset(&ctx->safepath, 0, sizeof(ctx->safepath));
        rc = stfs_sp_get_safepath_v1(&ctx->safepath);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (ctx->safepath.sector_read == NULL || ctx->safepath.sector_write == NULL) {
        return STFS_ERR_INVALID_ARG;
    }

    if (ctx->partition_sectors == 0u) {
        ctx->partition_sectors = ctx->geometry.partition_sectors;
    }
    if (ctx->partition_sectors == 0u) {
        ctx->partition_sectors = st_probe_capacity(ctx->safe.device);
    }
    if (ctx->partition_sectors == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->geometry.segment_count == 0u) {
        rc = stfs_st_geometry_default(ctx->partition_sectors, cs, &ctx->geometry);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    ctx->geometry.cluster_size = cs;
    ctx->geometry.partition_sectors = ctx->partition_sectors;

    /* L4 上下文：这三个字段包 20 会逐字校验，必须与规范常量一致。 */
    ctx->safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    ctx->safe.cluster_size = cs;
    ctx->safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    ctx->safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;

    rc = st_geometry_apply(ctx);
    if (rc != STFS_OK) {
        return rc;
    }

    ctx->read_only = ((ctx->flags & STFS_ST_OPEN_READ_ONLY) != 0u) ? 1u : 0u;
    ctx->write_protected =
        ((ctx->flags & STFS_ST_OPEN_DEVICE_WRITE_PROTECTED) != 0u) ? 1u : 0u;
    ctx->commit_seq = 0;

    ctx->slot_count = (ctx->cache_slots == 0u) ? STFS_ST_BITMAP_CACHE_SLOTS
                                               : ctx->cache_slots;
    if (ctx->slot_count > STFS_ST_BITMAP_CACHE_SLOTS) {
        ctx->slot_count = STFS_ST_BITMAP_CACHE_SLOTS;
    }
    /*
     * ★ 位图缓存的**事实大小**校验（2026-11-20，设计批准；"库自证"落点）。
     *
     * 跨步由**格式常量**决定（`st_slot_mem()` 按 `STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES`），
     * 而这块内存由调用方分配 —— 此前本层只有指针与槽数，**收不到字节数**，于是"调用方算错"
     * 只能表现为**静默越界写**（Windows 驱动曾把乘积算成 0 ⇒ 申请 0 字节 ⇒ 堆溢出/verifier 报错）。
     *
     * 现在：缺口大小的**事实**进 ctx（`cache_bytes`），本层按格式常量判"够不够"。
     * 一律在**任何设备 IO 之前**拒绝（下面才走 `st_geometry_apply` / 位图载入）。
     *
     * 三种事实分开报（不合并成一个码）：
     *   · 有指针、长度 0            ⇒ `BUFFER_TOO_SMALL`（"算成 0"的形态；老 ctx 也走这条，**不当"没给"**）；
     *   · 有指针、长度不足          ⇒ `BUFFER_TOO_SMALL`；
     *   · 无指针、却有长度          ⇒ `INVALID_ARG`（两个互相矛盾的事实）。
     * 未启用位图（NO_BITMAP）时 `cache_bytes` 不参与判定（位图根本不装载）。
     */
    if ((ctx->flags & STFS_ST_OPEN_NO_BITMAP) == 0u) {
        if (ctx->cache_memory != NULL) {
            uint64_t cache_need = (uint64_t)ctx->slot_count *
                                  (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;

            if ((uint64_t)ctx->cache_bytes < cache_need) {
                return STFS_ERR_BUFFER_TOO_SMALL;   /* 含 cache_bytes == 0 的情形 */
            }
        } else if (ctx->cache_bytes != 0u) {
            return STFS_ERR_INVALID_ARG;            /* 有长度没指针：矛盾事实 */
        }
    }
    ctx->bitmap_enabled = 0;
    ctx->bitmap_rebuilt = 0;
    ctx->bitmap_needs_rescan = 0;
    ctx->shard_count = 0;
    if ((ctx->flags & STFS_ST_OPEN_NO_BITMAP) == 0u &&
        ctx->geometry.bitmap_lba != 0u &&
        ctx->geometry.bitmap_sectors >= STFS_STORAGE_BITMAP_MIN_SECTORS &&
        ctx->cache_memory != NULL && ctx->slot_count >= 1u) {
        uint64_t need;
        ctx->shard_count = STFS_STORAGE_BITMAP_SHARD_COUNT(ctx->partition_sectors);
        need = (uint64_t)STFS_STORAGE_BITMAP_HEADER_SECTORS +
               (uint64_t)ctx->shard_count * STFS_STORAGE_BITMAP_SHARD_SECTORS;
        if (need > (uint64_t)ctx->geometry.bitmap_sectors) {
            ctx->shard_count =
                (ctx->geometry.bitmap_sectors - STFS_STORAGE_BITMAP_HEADER_SECTORS) /
                STFS_STORAGE_BITMAP_SHARD_SECTORS;
        }
        if (ctx->shard_count > 0u) {
            ctx->bitmap_enabled = 1u;
            /* 位图是派生数据：损坏时重建，**不让挂载失败**（AC-30.4）。 */
            rc = stfs_st_bitmap_open(ctx);
            if (rc != STFS_OK) {
                ctx->bitmap_enabled = 0u;
                return rc;
            }
        }
    }

    /* 默认 S.M.A.R.T. 策略（宿主可用 stfs_st_smart_poll 覆盖）。 */
    ctx->policy.struct_size = (uint32_t)sizeof(stfs_st_smart_policy_t);
    ctx->policy.reallocated_threshold = STFS_ST_SMART_DEFAULT_REALLOCATED_THRESHOLD;
    ctx->policy.pending_threshold = STFS_ST_SMART_DEFAULT_PENDING_THRESHOLD;
    ctx->policy.uncorrectable_threshold = STFS_ST_SMART_DEFAULT_UNCORRECTABLE_THRESHOLD;
    ctx->policy.poll_interval_ms = STFS_ST_SMART_DEFAULT_POLL_INTERVAL_MS;
    ctx->policy.reserved0 = 0;
    ctx->smart_degraded_reported = 0;

    ctx->magic = STFS_ST_CONTEXT_MAGIC;
    *handle_out = (stfs_handle_t)(uintptr_t)ctx;

    /* AC-30.4：重建之后按需立刻重扫，把"派生数据"重新推导出来。 */
    if (ctx->bitmap_enabled != 0u && ctx->bitmap_rebuilt > 0u &&
        (ctx->flags & STFS_ST_OPEN_RESCAN_ON_REBUILD) != 0u &&
        ctx->cluster_scratch_bytes >= STFS_ST_SECTOR_BYTES) {
        stfs_st_scan_options_t scan;
        stfs_st_scan_result_t sres;
        memset(&scan, 0, sizeof(scan));
        scan.struct_size = (uint32_t)sizeof(scan);
        scan.from_lba = 0;
        scan.sectors = ctx->partition_sectors;
        scan.scratch = ctx->cluster_scratch;
        scan.scratch_len = ctx->cluster_scratch_bytes;
        memset(&sres, 0, sizeof(sres));
        sres.struct_size = (uint32_t)sizeof(sres);
        if (stfs_st_bitmap_rescan(ctx, &scan, &sres) == STFS_OK && sres.truncated == 0u) {
            /* 重扫跑完：清掉"需重扫"标记并同步头部（只读设备上同步是无操作）。 */
            ctx->bitmap_needs_rescan = 0u;
            (void)stfs_st_bitmap_sync_header(ctx);
        }
    }
    return STFS_OK;
}

stfs_status_t stfs_st_close(stfs_handle_t handle)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_status_t rc = STFS_OK;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    /*
     * 落盘脏位图分片：**失败也要完成关闭**（调用方必须能拿到「句柄已经没了」这个事实），
     * 但**不得谎报成功** —— 把 flush 的真实错误原样返回（NOT_READY / TIMEOUT /
     * DEVICE_WRITE_PROTECTED 等）。本函数**不承诺 durable**：未落盘的脏分片随上下文丢弃，
     * 盘上分片保持旧内容（接口约定见 `storage.h` 的 `stfs_st_close` 注释）。
     */
    if (ctx->read_only == 0u && ctx->write_protected == 0u && ctx->bitmap_enabled != 0u) {
        uint32_t written = 0;
        rc = stfs_st_bitmap_flush(ctx, &written);
    }
    ctx->magic = 0;
    return rc;
}

stfs_status_t stfs_st_flush(stfs_handle_t handle, uint32_t sync,
                            stfs_st_flush_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_flush_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);

    /* 只读 / 写保护：明确报错，而不是"什么都不做还返回成功"。 */
    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->bitmap_enabled != 0u) {
        rc = stfs_st_bitmap_flush(ctx, &out->shards_written);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (ctx->host.barrier != NULL) {
        /*
         * ⚠️ **括号不能省**（2026-11-12，T20 内核档实测）：Linux 内核把 `barrier` 定义成
         *   **函数式宏**（内存屏障，0 参）⇒ `ctx->host.barrier(...)` 里那个 `barrier` 后面紧跟
         *   `(`，会被展开成 `barrier` 宏 ⇒ `error: macro "barrier" passed 3 arguments, but takes just 0`。
         *   写成 `(ctx->host.barrier)(...)` 后，宏名不再紧跟 `(` ⇒ 不展开 ⇒ 用的是结构体成员。
         *   为什么不在头里改名（如 `dev_barrier`）：那是 30 的**公开结构字段**，改名等于动 ABI；
         *   而"加一层括号"零成本且不改任何契约。同类地雷还有内核的 `current`（已用 push_macro 处理）。
         */
        rc = (ctx->host.barrier)(ctx->host.cookie, sync, STFS_SAFEPATH_IO_TIMEOUT_MS);
        if (rc != STFS_OK) {
            return rc;
        }
        out->device_barrier = 1u;
    }
    /* 本次**真正写到介质**的字节数：脏分片数 × 每分片记录字节数。
     *
     * 为什么在这里算而不是在 `stfs_st_bitmap_flush` 里累加：那条路要走跨 TU 的出参
     * （它的签名是 30 的公开面，改签名要抬 MINOR），而"写了多少字节"只有 flush 的
     * 调用方要。**精确性**不靠估算：每落一个脏分片就是一条 1024 B 整记录
     * （见 `st_slot_persist` 与布局头的静态断言），失败的分片不计入 `shards_written`
     * 且整体返回错误码 —— 所以成功路径上这个乘积就是实际写入量。
     * 0 是合法事实（没有脏分片 ⇒ 没写字节），不是"没测"。 */
    out->bytes_flushed = (uint64_t)out->shards_written *
                         (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 簇读写                                                              */
/* ------------------------------------------------------------------ */

typedef enum st_load_kind {
    ST_LOAD_OK = 0,
    ST_LOAD_DEVICE_ERROR = 1, /* 设备报错（读失败） */
    ST_LOAD_CRC_FAIL = 2      /* 读到了，但簇头校验不符（数据损坏） */
} st_load_kind_t;

/**
 * 把一个簇读进簇工作区。
 *
 * 为什么"读失败"与"校验失败"必须分开（开发包 30 常见坑 1）：
 * 前者的修复动作是**重映射**（写一次触发固件），后者是**重建**
 * （重映射没有意义，内容已经错了）。混成一个码就无法决定修法。
 */
static st_load_kind_t st_load_cluster(stfs_st_context_t *ctx, stfs_cluster_t cluster,
                                      uint32_t verify, stfs_st_io_result_t *out,
                                      stfs_status_t *out_rc)
{
    uint32_t cs = (uint32_t)(ctx->cluster_sectors * STFS_ST_SECTOR_BYTES);
    uint64_t lba = 0;
    stfs_status_t rc;

    rc = stfs_st_cluster_lba(ctx, cluster, &lba);
    if (rc != STFS_OK) {
        *out_rc = rc;
        return ST_LOAD_DEVICE_ERROR;
    }
    rc = stfs_st_sector_read(ctx, lba, (uint32_t)ctx->cluster_sectors, ctx->cluster_scratch);
    if (rc != STFS_OK) {
        out->bad_lba = lba;
        out->bad_cluster = cluster;
        *out_rc = rc;
        return ST_LOAD_DEVICE_ERROR;
    }
    if (verify == STFS_VERIFY_NONE) {
        *out_rc = STFS_OK;
        return ST_LOAD_OK;
    }
    if (!stfs_st_cluster_verify(ctx->cluster_scratch, cs)) {
        out->bad_lba = lba;
        out->bad_cluster = cluster;
        out->crc_expected = stfs_st_read_u32le(ctx->cluster_scratch);
        out->crc_actual = stfs_st_cluster_crc(ctx->cluster_scratch, cs);
        ctx->stats.crc_failures++;
        *out_rc = STFS_ERR_CORRUPT;
        return ST_LOAD_CRC_FAIL;
    }
    *out_rc = STFS_OK;
    return ST_LOAD_OK;
}

static int st_buf_is_zero(const uint8_t *buf, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        if (buf[i] != 0u) {
            return 0;
        }
    }
    return 1;
}

/** 读错误触发的写修复：**这是写操作**，因而按写类错误返回（AC-30.3）。 */
static stfs_status_t st_repair_read_error(stfs_st_context_t *ctx, stfs_cluster_t cluster,
                                          stfs_st_io_result_t *out)
{
    uint64_t lba = 0;
    uint32_t gap = 0;
    uint32_t quick = 0;
    stfs_status_t rc;

    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_st_cluster_lba(ctx, cluster, &lba);
    if (rc != STFS_OK) {
        return rc;
    }
    out->repair_attempted = 1u;
    ctx->stats.repairs_attempted++;

    /*
     * 先尽力取回原内容：读错误常常是瞬时的，能读到就写回原内容（最安全）。
     * 读不到就写全 0 —— 这个写的目的**就是触发固件重映射**，而此刻该簇
     * 的内容已经不可读（这正是"读错误触发修复"的前提）。
     * 注意：不补写簇头 CRC，让这个簇保持"校验不通过"，避免把 0 伪装成有效数据。
     */
    if (stfs_st_sector_read(ctx, lba, (uint32_t)ctx->cluster_sectors,
                            ctx->cluster_scratch) != STFS_OK) {
        memset(ctx->cluster_scratch, 0,
               (size_t)(ctx->cluster_sectors * STFS_ST_SECTOR_BYTES));
    }
    rc = stfs_st_sector_write(ctx, lba, (uint32_t)ctx->cluster_sectors,
                              ctx->cluster_scratch, &gap, &quick);
    if (rc != STFS_OK) {
        return rc; /* 终局写错误：调用方必须按写处理，不得当读错误重试 */
    }
    out->quick_retry = quick;
    if (gap != 0u) {
        out->integrity_gap = 1u;
    }
    return STFS_OK;
}

static void st_note_bad(stfs_st_context_t *ctx, uint64_t lba, uint32_t count,
                        stfs_st_io_result_t *out)
{
    stfs_subject_t subject;
    uint32_t marked = 0;
    uint32_t already = 0;
    uint32_t shards = 0;
    uint32_t valid = 0;
    stfs_status_t rc;

    if (ctx->bitmap_enabled == 0u) {
        return;
    }
    memset(&subject, 0, sizeof(subject));
    rc = stfs_st_bitmap_mark(ctx, lba, count, &marked, &already, &shards, &subject, &valid);
    if (rc == STFS_OK) {
        out->bad_sector_reported = marked;
        if (valid != 0u) {
            out->affected_bitmap = subject;
            out->affected_valid = 1u;
        }
    }
}

/*
 * 写终局失败的「写入即修复」登记（设计稿 §十一.2 的第三件套）。
 *
 * 为什么必须在本层做：上层（40/70）写失败时只拿到**簇号**，而"簇 → LBA → 扇区级
 * 坏道位图"的换算权归本包（`10-公共约定` §14.4 单一实现点）。写失败本身就是最直接的
 * 介质坏道证据；不在这里登记，位图就永远只有"读出来的坏道"。
 *
 * 本层**不替调用方搬数据**（INV-4：不解释簇内容；分配与数据搬迁归包 70）：
 * 这里只做"登记 + 如实回报 `bad_cluster`/`bad_lba`"，由 70 换簇重试。
 *
 * 闸门（只在**介质类**失败上登记，避免把权限/入参错误当坏道）：
 *   · **不登记**：READ_ONLY / DEVICE_WRITE_PROTECTED（介质写不动 ≠ 介质坏）、
 *     INVALID_ARG / ALIGN_INVALID / BUFFER_TOO_SMALL / NOT_SUPPORTED（入参/能力）、
 *     CORRUPT（数据问题，不是介质定位问题）；
 *   · **登记**：TIMEOUT / INTEGRITY_UNCERTAIN（含 `st_map_write_error` 的保守映射）。
 *
 * 只对**能定位到单簇**的写路径调用：批量写失败时不知道是哪一簇，把 n 个簇一起判坏
 * 属过判 ⇒ 批量路径只回报起始 LBA，由调用方逐簇重试后再逐簇登记。
 */
static void st_note_write_failure(stfs_st_context_t *ctx, stfs_cluster_t cluster,
                                  uint64_t lba, stfs_status_t rc,
                                  stfs_st_io_result_t *out)
{
    if (ctx == NULL || out == NULL) {
        return;
    }
    if (rc != STFS_ERR_TIMEOUT && rc != STFS_ERR_INTEGRITY_UNCERTAIN) {
        return; /* 非介质类失败：不登记（见上闸门） */
    }
    /* 先把"坏在哪"如实填进结果（无论位图是否可用：调用方据此换簇）。 */
    out->bad_cluster = cluster;
    out->bad_lba = lba;
    /* 登记失败不改返回码：写错误本身必须原样上浮（不得被"登记成功"顶掉）。 */
    st_note_bad(ctx, lba, (uint32_t)ctx->cluster_sectors, out);
}

static stfs_status_t st_read_cluster_checked(stfs_st_context_t *ctx,
                                             stfs_cluster_t cluster, uint32_t verify,
                                             stfs_st_io_result_t *out);

/* R2 前向声明（未写窗口判定/消费；定义在本文件后段）。 */
static uint32_t st_cluster_is_unwritten(const stfs_st_context_t *ctx, stfs_cluster_t cluster);
static void st_unwritten_consume(stfs_st_context_t *ctx, stfs_cluster_t cluster);

/** 写一整簇或簇内一段（len < payload 时走读-改-写）。 */
static stfs_status_t st_write_cluster_span(stfs_st_context_t *ctx, stfs_cluster_t cluster,
                                           uint32_t within, uint32_t len,
                                           const uint8_t *src, stfs_st_io_result_t *out)
{
    uint32_t cs = (uint32_t)(ctx->cluster_sectors * STFS_ST_SECTOR_BYTES);
    uint64_t lba = 0;
    uint32_t gap = 0;
    uint32_t quick = 0;
    stfs_status_t rc;

    if (len == 0u || (uint64_t)within + len > ctx->payload_bytes) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_st_cluster_lba(ctx, cluster, &lba);
    if (rc != STFS_OK) {
        return rc;
    }

    if (len == (uint32_t)ctx->payload_bytes) {
        memcpy(ctx->cluster_scratch + STFS_STORAGE_CLUSTER_HEAD_BYTES, src, (size_t)len);
    } else {
        st_load_kind_t kind;
        stfs_status_t lrc = STFS_OK;

        kind = st_load_cluster(ctx, cluster, STFS_VERIFY_NONE, out, &lrc);
        if (kind == ST_LOAD_DEVICE_ERROR) {
            st_note_bad(ctx, lba, (uint32_t)ctx->cluster_sectors, out);
            return lrc;
        }
        /*
         * 读-改-写的前提是"这一簇的内容可信"：
         *   - 校验有效 → 直接改；
         *   - 全 0 簇   → 视为**未写入**（格式化态），本层借这次写把它初始化；
         *   - 其余       → 拒绝（CORRUPT）。在损坏内容上重算 CRC 会把
         *                  "损坏"静默变成"有效"，那正是要防的事。
         */
        /*
         * ★ R2：命中"未写窗口" ⇒ 该位置**已定义但未写**（P1）⇒ 逻辑内容为零，
         *   无需读盘、也不该判定为损坏（原来这里把"真实介质残留的旧数据"误判成 CORRUPT）。
         */
        if (st_cluster_is_unwritten(ctx, cluster) != 0) {
            memset(ctx->cluster_scratch + STFS_STORAGE_CLUSTER_HEAD_BYTES, 0,
                   (size_t)ctx->payload_bytes);
            memcpy(ctx->cluster_scratch + STFS_STORAGE_CLUSTER_HEAD_BYTES + within, src,
                   (size_t)len);
            stfs_st_cluster_seal(ctx->cluster_scratch, cs);
            rc = stfs_st_sector_write(ctx, lba, (uint32_t)ctx->cluster_sectors,
                                      ctx->cluster_scratch, &gap, &quick);
            if (rc != STFS_OK) {
                return rc;
            }
            st_unwritten_consume(ctx, cluster);   /* 统一在此后的公共路径也可，但此处更快返回 */
            out->clusters_touched++;
            out->quick_retry |= quick;
            if (gap != 0u) {
                out->integrity_gap = 1u;
            }
            return STFS_OK;
        }
        if (!stfs_st_cluster_verify(ctx->cluster_scratch, cs) &&
            !st_buf_is_zero(ctx->cluster_scratch, cs)) {
            out->bad_cluster = cluster;
            out->bad_lba = lba;
            out->crc_expected = stfs_st_read_u32le(ctx->cluster_scratch);
            out->crc_actual = stfs_st_cluster_crc(ctx->cluster_scratch, cs);
            return STFS_ERR_CORRUPT;
        }
        memcpy(ctx->cluster_scratch + STFS_STORAGE_CLUSTER_HEAD_BYTES + within, src,
               (size_t)len);
    }

    stfs_st_cluster_seal(ctx->cluster_scratch, cs);
    rc = stfs_st_sector_write(ctx, lba, (uint32_t)ctx->cluster_sectors,
                              ctx->cluster_scratch, &gap, &quick);
    if (rc != STFS_OK) {
        /* 写入即修复（AC-30.13）：介质类写失败 ⇒ 登记该簇为坏 + 如实回报位置。 */
        st_note_write_failure(ctx, cluster, lba, rc, out);
        return rc;
    }
    /*
     * ★ R2 修补（闸门证据：40 包负对照 `复原后读回应 OK` 实际 -6）：
     *   **所有成功写路径都必须消费"未写"标记** —— 否则标记永久残留 ⇒ 之后对该簇的**部分写**
     *   会走"以零为底"⇒ 把**应当保留**的内容清零 ⇒ CRC 失配 ⇒ CORRUPT。
     *   （整载荷快路 len == payload_bytes 也走这里 ⇒ 统一覆盖 ✓。）
     */
    st_unwritten_consume(ctx, cluster);
    out->clusters_touched++;
    out->quick_retry |= quick;
    if (gap != 0u) {
        out->integrity_gap = 1u;
    }
    return STFS_OK;
}

static stfs_status_t st_read_cluster_checked(stfs_st_context_t *ctx,
                                             stfs_cluster_t cluster, uint32_t verify,
                                             stfs_st_io_result_t *out)
{
    st_load_kind_t kind;
    stfs_status_t rc = STFS_OK;

    kind = st_load_cluster(ctx, cluster, verify, out, &rc);
    if (kind == ST_LOAD_OK) {
        return STFS_OK;
    }
    if (kind == ST_LOAD_CRC_FAIL) {
        /* 校验失败 = 内容损坏：修复动作是**重建**，不是重映射（常见坑 1）。 */
        return STFS_ERR_CORRUPT;
    }
    /* 设备读错误：默认保守登记（写下位图由本层的上报路径完成）。 */
    if (verify == STFS_VERIFY_CRC32C_AND_REPAIR) {
        /*
         * ★ 2026-11-13（设计批准收窄）：**未写簇不修**。
         *
         * 为什么：`AND_REPAIR` 的修复动作是"整簇写一次以触发固件重映射"，而它的前提是
         * **这簇应当有数据**。命中"未写窗口"（`stfs_st_mark_unwritten` 登记过、本层已有的
         * 事实）说明该簇**从未写过** ⇒ 没有内容可救；此时整簇写 0 只会：
         *   ① 制造无谓写（对从未写过的介质写一遍零）；
         *   ② 在"暂时读不到"的情况下**覆盖证据**（介质恢复也读不回来）。
         * 也不登记坏道位图：位图是**持久化**状态，为一次探针读留下永久坏道记录属过判
         * （要登记请走显式上报面 `stfs_st_bad_sector_report(MARK_ONLY)`）。
         * ⇒ 如实上浮读错误（`bad_lba`/`bad_cluster` 已由 `st_load_cluster` 填好），**零设备写**。
         *
         * 边界（不许扩大）：只对**未写簇**生效；已写簇的读错误仍按 AC-30.3 修一次；
         * 本层**不查分配状态**（分配归 70/40，30 不持分配视图）。
         */
        if (st_cluster_is_unwritten(ctx, cluster) != 0u) {
            return rc;   /* 读错误原样上浮：一次写都不做，也不置 repair_attempted */
        }
        {
            stfs_status_t rrc = st_repair_read_error(ctx, cluster, out);
            if (rrc != STFS_OK) {
                /* 修复写失败 → **写类错误**（AC-30.3 后半） */
                return rrc;
            }
            /* 写已生效：重读确认。 */
            kind = st_load_cluster(ctx, cluster, verify, out, &rc);
            if (kind == ST_LOAD_OK) {
                out->repair_succeeded = 1u;
                ctx->stats.repairs_succeeded++;
                return STFS_OK;
            }
            /* 介质恢复了，但内容回不来（我们写回过 0）→ 明确报损坏，不返回垃圾桶数据。 */
            out->repair_succeeded = 1u;
            ctx->stats.repairs_succeeded++;
            return (kind == ST_LOAD_CRC_FAIL) ? STFS_ERR_CORRUPT : rc;
        }
    }
    st_note_bad(ctx, out->bad_lba, (uint32_t)ctx->cluster_sectors, out);
    return rc;
}

/* 批量 IO 的**分段**辅助（2026-11-13 根因修复）：
 *
 * 为什么不能"映射首簇 + 一次线性 IO"：本层的数据区是**分两段**的（绕开副总账区，
 * 见 `stfs_st_geometry_default`），`stfs_st_cluster_lba()` 是**分段映射** ⇒
 * "簇号线性"**不**等于"LBA 线性"。跨段那一批若按 `lba(first)+i*cs` 去写：
 *   · 真簇没人写（读回 CRC 不过）；
 *   · 多出来的写落在**段间 gap**（紧挨副总账区）—— 既污染隔离带，n 足够大还会踩进副账；
 *   · 读方向更糟：返回 OK 却把 gap 里的旧字节**静默**当数据交给上游。
 * ⇒ 批量入口一律按段切分：`run = min(left, 该段剩余簇数)`，每段各自映射 LBA。
 *
 * 返回 0 表示**簇号不在任何段内**（越界）：调用方必须拒绝，**不许静默截断**。 */
static uint32_t st_seg_run(const stfs_st_context_t *ctx, stfs_cluster_t cluster, uint32_t left)
{
    uint64_t cur = (uint64_t)cluster;
    uint32_t i;

    if (ctx == NULL || left == 0u) {
        return 0u;
    }
    for (i = 0; i < ctx->segment_count; i++) {
        uint64_t base = ctx->segment_cluster_base[i];
        uint64_t count = ctx->segment_cluster_count[i];
        if (cur >= base && cur < base + count) {
            uint64_t avail = base + count - cur;
            return (avail < (uint64_t)left) ? (uint32_t)avail : left;
        }
    }
    return 0u;
}

/** 载荷空间字节范围读（可跨簇、可非对齐）。 */
static stfs_status_t st_read_range(stfs_st_context_t *ctx, uint64_t offset, uint32_t length,
                                   uint8_t *buf, uint32_t verify, stfs_st_io_result_t *out)
{
    uint64_t pos = offset;
    uint64_t remaining = length;
    uint64_t done = 0;

    while (remaining > 0u) {
        stfs_cluster_t cluster = (stfs_cluster_t)(pos / ctx->payload_bytes);
        uint32_t within = (uint32_t)(pos % ctx->payload_bytes);
        uint32_t chunk = (uint32_t)(ctx->payload_bytes - within);
        stfs_status_t rc;

        if ((uint64_t)chunk > remaining) {
            chunk = (uint32_t)remaining;
        }
        rc = st_read_cluster_checked(ctx, cluster, verify, out);
        if (rc != STFS_OK) {
            out->bytes_done = (uint32_t)done;
            return rc;
        }
        memcpy(buf + done,
               ctx->cluster_scratch + STFS_STORAGE_CLUSTER_HEAD_BYTES + within,
               (size_t)chunk);
        ctx->stats.cluster_reads++;
        ctx->stats.clusters_read_total++;   /* 真正的按簇计数（见 storage.h 口径注释） */
        done += chunk;
        pos += chunk;
        remaining -= chunk;
    }
    out->bytes_done = (uint32_t)done;
    return STFS_OK;
}

static stfs_status_t st_write_range(stfs_st_context_t *ctx, uint64_t offset, uint32_t length,
                                    const uint8_t *buf, stfs_st_io_result_t *out)
{
    uint64_t pos = offset;
    uint64_t remaining = length;
    uint64_t done = 0;

    while (remaining > 0u) {
        stfs_cluster_t cluster = (stfs_cluster_t)(pos / ctx->payload_bytes);
        uint32_t within = (uint32_t)(pos % ctx->payload_bytes);
        uint32_t chunk = (uint32_t)(ctx->payload_bytes - within);
        stfs_status_t rc;

        if ((uint64_t)chunk > remaining) {
            chunk = (uint32_t)remaining;
        }
        rc = st_write_cluster_span(ctx, cluster, within, chunk, buf + done, out);
        if (rc != STFS_OK) {
            out->bytes_done = (uint32_t)done;
            return rc;
        }
        ctx->stats.cluster_writes++;
        ctx->stats.clusters_written_total++;   /* 按簇（跨所有路径一致） */
        done += chunk;
        pos += chunk;
        remaining -= chunk;
    }
    out->bytes_done = (uint32_t)done;
    return STFS_OK;
}

static void st_init_io_result(stfs_st_io_result_t *out)
{
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->bad_cluster = STFS_ST_CLUSTER_NONE;
}

stfs_status_t stfs_st_read(stfs_handle_t handle, const stfs_st_io_options_t *opts,
                           stfs_st_io_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_io_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    st_init_io_result(out);
    if (opts->struct_size != 0u && opts->struct_size < sizeof(stfs_st_io_options_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (opts->buf == NULL || opts->length == 0u || opts->buf_len < opts->length) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->verify > (uint32_t)STFS_VERIFY_CRC32C_AND_REPAIR) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->offset >= ctx->capacity_bytes ||
        (uint64_t)opts->length > ctx->capacity_bytes - opts->offset) {
        return STFS_ERR_INVALID_ARG;
    }
    {
        stfs_status_t _r = st_read_range(ctx, opts->offset, opts->length, opts->buf, opts->verify, out);
        if (_r == STFS_OK) { stfs_debug_rd_range_calls++; stfs_debug_rd_range_bytes += opts->length; }
        return _r;
    }
}

stfs_status_t stfs_st_write(stfs_handle_t handle, const stfs_st_io_options_t *opts,
                            stfs_st_io_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_io_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    st_init_io_result(out);
    if (opts->struct_size != 0u && opts->struct_size < sizeof(stfs_st_io_options_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (opts->buf == NULL || opts->length == 0u || opts->buf_len < opts->length) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->purpose != STFS_ST_PURPOSE_NORMAL && opts->purpose != STFS_ST_PURPOSE_EMERGENCY) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->flags != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * INV-8 的闸门必须在**分配之前**（开发包 30 常见坑 4）：
     * 到这一步一个字节都还没写出去——不够就在此返回 NO_SPACE。
     */
    if (opts->account_bytes > 0u) {
        rc = stfs_st_space_check(handle, opts->account_bytes, opts->purpose);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (opts->offset >= ctx->capacity_bytes ||
        (uint64_t)opts->length > ctx->capacity_bytes - opts->offset) {
        return STFS_ERR_INVALID_ARG;
    }
    return st_write_range(ctx, opts->offset, opts->length, opts->buf, out);
}

/* ---------------------------------------------------------------------------
 * R2：未写窗口（P1 位置语义）
 * ------------------------------------------------------------------------- */

/** 该簇是否落在未写窗口内（未写 = 已定义但内容为零）。 */
static uint32_t st_cluster_is_unwritten(const stfs_st_context_t *ctx, stfs_cluster_t cluster)
{
    uint32_t i;

    for (i = 0u; i < ctx->unwritten_n; i++) {
        uint64_t f = ctx->unwritten[i].first;
        uint64_t c = ctx->unwritten[i].count;

        if (c != 0u && (uint64_t)cluster >= f && (uint64_t)cluster < f + c) {
            return 1u;
        }
    }
    return 0u;
}

/**
 * 写实一个未写簇后把它移出窗口（顺序写 ⇒ 只推进 first，O(1) ✓）。
 *
 * ★ R-a4：**必须遍历消费每一个覆盖该簇的条目**，不能"命中首个就 return"——
 *   窗口允许出现**重叠/重复**（见 `st_unwritten_coalesce` 的说明），只消费一个 ⇒
 *   其余条目仍判该簇"未写" ⇒ 紧随其后的**部分写**会走 `st_write_cluster_span` 的
 *   "未写 ⇒ 以零为底"分支，把**刚写出的 16 B 块头抹成零** ⇒ 读侧必然 CORRUPT。
 *   实测（仓库外只读复现）：整链重排后首段 2060 块的块头全零、载荷逐字节正确。
 */
static void st_unwritten_consume(stfs_st_context_t *ctx, stfs_cluster_t cluster)
{
    uint32_t i;

    for (i = 0u; i < ctx->unwritten_n; i++) {
        uint64_t f = ctx->unwritten[i].first;
        uint64_t c = ctx->unwritten[i].count;

        if (c == 0u || (uint64_t)cluster < f || (uint64_t)cluster >= f + c) {
            continue;
        }
        if ((uint64_t)cluster == f) {
            ctx->unwritten[i].first = f + 1u;
            ctx->unwritten[i].count = c - 1u;
        } else if ((uint64_t)cluster == f + c - 1u) {
            ctx->unwritten[i].count = c - 1u;
        } else {
            /* 中间被写实 ⇒ 拆成两段（表满则合并/退化，见 mark） */
            if (ctx->unwritten_n < (uint32_t)STFS_ST_UNWRITTEN_MAX) {
                uint32_t k;
                for (k = ctx->unwritten_n; k > i + 1u; k--) {
                    ctx->unwritten[k] = ctx->unwritten[k - 1u];
                }
                ctx->unwritten[i + 1u].first = (uint64_t)cluster + 1u;
                ctx->unwritten[i + 1u].count = f + c - ((uint64_t)cluster + 1u);
                ctx->unwritten[i].count = (uint64_t)cluster - f;
                ctx->unwritten_n++;
                /* 新右半段 [cluster+1, 终点) 不含该簇 ⇒ 跳过它，继续查其余条目 */
                i += 1u;
            } else {
                /* 表满：保守放弃该窗口（此后对该段退回"读-改-写"，不静默 ✗） */
                ctx->unwritten[i].count = 0u;
            }
        }
        /* ★ 不 return：本簇可能同时落在**多个**条目里，全部都要消费 */
    }
}

/**
 * 窗口合并（相邻 / **相交 / 重复** ⇒ 并集；让"顺序分配"只占一个条目 ⇒ 小表就够用）。
 *
 * ★ R-a4：原实现只合并**严格相邻**（`f + c == other.first`），**重复/相交的窗口会残留**
 *   （重复登记 / "按请求量记段"造成的区间叠压）。它与 `st_unwritten_consume` 旧版的
 *   "命中首个即 return"合起来，就构成那条实测缺陷："块头刚写出，随后的部分写又把它按零抹掉"。
 *   这里改为**迭代到不动点**的并集合并：条目上限 `STFS_ST_UNWRITTEN_MAX` = 64 ⇒ 开销可忽略。
 */
static void st_unwritten_coalesce(stfs_st_context_t *ctx)
{
    uint32_t i;
    uint32_t j;
    uint32_t changed = 1u;

    while (changed != 0u) {
        changed = 0u;
        for (i = 0u; i < ctx->unwritten_n; i++) {
            uint64_t fa;
            uint64_t hi_a;

            if (ctx->unwritten[i].count == 0u) {
                continue;
            }
            fa = ctx->unwritten[i].first;
            hi_a = fa + ctx->unwritten[i].count;
            for (j = i + 1u; j < ctx->unwritten_n; j++) {
                uint64_t fb = ctx->unwritten[j].first;
                uint64_t cb = ctx->unwritten[j].count;
                uint64_t hi_b;

                if (cb == 0u) {
                    continue;
                }
                hi_b = fb + cb;
                /* 完全分离才跳过；相交、重复、以及**相邻**（fb == hi_a）都并成一段 */
                if (fb > hi_a || fa > hi_b) {
                    continue;
                }
                if (fb < fa) {
                    fa = fb;
                }
                if (hi_b > hi_a) {
                    hi_a = hi_b;
                }
                ctx->unwritten[i].first = fa;
                ctx->unwritten[i].count = hi_a - fa;
                ctx->unwritten[j].count = 0u;
                changed = 1u;
            }
        }
    }
    /* 压缩空洞 */
    {
        uint32_t w = 0u;
        for (i = 0u; i < ctx->unwritten_n; i++) {
            if (ctx->unwritten[i].count != 0u) {
                ctx->unwritten[w++] = ctx->unwritten[i];
            }
        }
        ctx->unwritten_n = w;
    }
}

/*
 * **整簇一次写（R-perf，任务书 §6）**：把 [头 8B][数据 data_len] 在**本层自己的** cluster_scratch 里
 * 组成一整簇，再**一次**写出 ✓ ⇒ 每块 1 次介质 IO（对比：块头+载荷分两次 ⇒ 约 3 次 ✗）。
 * 若该簇**未写**（R2 未写窗口）⇒ 未覆盖部分视为零 ✓（无需读盘）；否则未覆盖部分必须保留 ⇒ 读-改-写 ✓。
 */
stfs_status_t stfs_st_cluster_write_headed(stfs_handle_t handle, stfs_cluster_t cluster,
                                           const uint8_t *head, uint32_t head_len,
                                           const uint8_t *data, uint32_t data_len,
                                           uint32_t purpose, stfs_st_io_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint32_t cs;
    uint64_t lba = 0;
    uint32_t gap = 0;
    uint32_t quick = 0;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    /*
     * ★ 修正（实测 -20 的来源）：`head_len == 0` 时 **不要求 head 非空** ✓
     *   —— 组合写（[块头][数据] 全在 data 里 ✓）会传 head=NULL/head_len=0 ✓；
     *   要求一个"长度为 0 却必须非空"的指针，等于让 API **指空** ✗（P4）。
     */
    if (out == NULL || data == NULL || (head_len != 0u && head == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_io_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    st_init_io_result(out);
    if (purpose != STFS_ST_PURPOSE_NORMAL && purpose != STFS_ST_PURPOSE_EMERGENCY) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((uint64_t)cluster >= ctx->cluster_count) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((uint64_t)head_len + (uint64_t)data_len >
        (uint64_t)STFS_STORAGE_CLUSTER_HEAD_BYTES + ctx->payload_bytes) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    cs = (uint32_t)(ctx->cluster_sectors * STFS_ST_SECTOR_BYTES);
    rc = stfs_st_cluster_lba(ctx, cluster, &lba);
    if (rc != STFS_OK) {
        return rc;
    }
    if (st_cluster_is_unwritten(ctx, cluster) == 0) {
        /* 已写簇：未覆盖部分必须保留 ⇒ 先读上来（读-改-写，诚实 ✓） */
        stfs_status_t lrc = STFS_OK;
        st_load_kind_t kind = st_load_cluster(ctx, cluster, STFS_VERIFY_NONE, out, &lrc);
        if (kind == ST_LOAD_DEVICE_ERROR) {
            st_note_bad(ctx, lba, (uint32_t)ctx->cluster_sectors, out);
            return lrc;
        }
        if (!stfs_st_cluster_verify(ctx->cluster_scratch, cs) &&
            !st_buf_is_zero(ctx->cluster_scratch, cs)) {
            out->bad_cluster = cluster;
            out->bad_lba = lba;
            return STFS_ERR_CORRUPT;
        }
    } else {
        memset(ctx->cluster_scratch, 0, (size_t)cs);   /* 未写 ⇒ 逻辑零（P1）✓ */
    }
    /*
     * ★ 位置修正（实测：写报 OK 但读回 rc=-6 CORRUPT）：40 层的"块头"是**载荷区的前 8 字节** ✓
     *   （30 层的簇头另在簇首、由本层 seal 管 ✓）。所以 [块头][数据] 必须落在**载荷空间**：
     *   块头 ⇒ cluster_scratch + STFS_STORAGE_CLUSTER_HEAD_BYTES，数据 ⇒ 紧随其后 ✓。
     *   原先写到 scratch+0 会覆盖簇头并把载荷整体错位 8 字节 ⇒ 校验必败 ✗。
     */
    if (head_len != 0u) {
        memcpy(ctx->cluster_scratch + STFS_STORAGE_CLUSTER_HEAD_BYTES, head, (size_t)head_len);
    }
    if (data_len != 0u) {
        memcpy(ctx->cluster_scratch + STFS_STORAGE_CLUSTER_HEAD_BYTES + (size_t)head_len,
               data, (size_t)data_len);
    }
    stfs_st_cluster_seal(ctx->cluster_scratch, cs);
    rc = stfs_st_sector_write(ctx, lba, (uint32_t)ctx->cluster_sectors,
                              ctx->cluster_scratch, &gap, &quick);
    if (rc != STFS_OK) {
        /* 写入即修复（AC-30.13）：同 st_write_cluster_span，单簇可定位。 */
        st_note_write_failure(ctx, cluster, lba, rc, out);
        return rc;
    }
    st_unwritten_consume(ctx, cluster);
    out->bytes_done = (uint32_t)(head_len + data_len);
    out->clusters_touched++;
    out->quick_retry |= quick;
    if (gap != 0u) {
        out->integrity_gap = 1u;
    }
    return STFS_OK;
}

stfs_status_t stfs_st_mark_unwritten(stfs_handle_t handle, stfs_cluster_t first,
                                     uint32_t count)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (count == 0u || (uint64_t)first + (uint64_t)count > ctx->cluster_count) {
        return STFS_ERR_INVALID_ARG;
    }
    st_unwritten_coalesce(ctx);
    if (ctx->unwritten_n >= (uint32_t)STFS_ST_UNWRITTEN_MAX) {
        /* 表满：先按需写零一次（把这段变成"已写实"），并**打印**（透明 ✓）；次数可观测 ✓ */
        /*
         * 表满：**如实上浮** NO_SPACE，并只**记账**（`ctx->unwritten_fallback_zero`，可观测 ✓）。
         * 本层不引 stdio（库内不打屏 ✓）；由宿主工具读该计数并打印 ⇒ 透明由"可观测"达成 ✓。
         */
        ctx->unwritten_fallback_zero++;
        return STFS_ERR_NO_SPACE;
    }
    ctx->unwritten[ctx->unwritten_n].first = (uint64_t)first;
    ctx->unwritten[ctx->unwritten_n].count = (uint64_t)count;
    ctx->unwritten_n++;
    return STFS_OK;
}

stfs_status_t stfs_st_cluster_init(stfs_handle_t handle, stfs_cluster_t cluster,
                                   uint32_t purpose, stfs_st_io_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint32_t cs;
    uint64_t lba = 0;
    uint32_t gap = 0;
    uint32_t quick = 0;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_io_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    st_init_io_result(out);
    if (purpose != STFS_ST_PURPOSE_NORMAL && purpose != STFS_ST_PURPOSE_EMERGENCY) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((uint64_t)cluster >= ctx->cluster_count) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    cs = (uint32_t)(ctx->cluster_sectors * STFS_ST_SECTOR_BYTES);
    rc = stfs_st_cluster_lba(ctx, cluster, &lba);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 本层**自备**缓冲（INV-2：不借用调用方/上层 scratch）。 */
    memset(ctx->cluster_scratch + STFS_STORAGE_CLUSTER_HEAD_BYTES, 0,
           (size_t)ctx->payload_bytes);
    stfs_st_cluster_seal(ctx->cluster_scratch, cs);
    rc = stfs_st_sector_write(ctx, lba, (uint32_t)ctx->cluster_sectors,
                              ctx->cluster_scratch, &gap, &quick);
    if (rc != STFS_OK) {
        /* 写入即修复（AC-30.13）：初始化写失败同样是介质坏道证据。 */
        st_note_write_failure(ctx, cluster, lba, rc, out);
        return rc;
    }
    out->bytes_done = (uint32_t)ctx->payload_bytes;
    out->clusters_touched++;
    out->quick_retry |= quick;
    if (gap != 0u) {
        out->integrity_gap = 1u;
    }
    return STFS_OK;
}

/* 原地向下压缩（dst < src 恒成立：payload < cluster）——freestanding 环境没有 memmove，
 * 这里用显式前向复制，语义明确（不做重叠假设）。 */
static void st_batch_compact_down(uint8_t *dst, const uint8_t *src, uint32_t len)
{
    uint32_t k;

    for (k = 0u; k < len; k++) {
        dst[k] = src[k];
    }
}

stfs_status_t stfs_st_read_clusters(stfs_handle_t handle, stfs_cluster_t first,
                                    uint32_t n, uint8_t *buf, uint32_t buf_len,
                                    uint32_t verify, stfs_st_io_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint32_t cs;
    uint32_t i;
    uint64_t lba = 0u;
    uint64_t need;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_io_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    st_init_io_result(out);
    if (buf == NULL || n == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (verify != (uint32_t)STFS_VERIFY_NONE && verify != (uint32_t)STFS_VERIFY_CRC32C) {
        return STFS_ERR_INVALID_ARG;      /* AND_REPAIR 需要逐簇 scratch，批量不做 */
    }
    if ((uint64_t)first >= ctx->cluster_count ||
        (uint64_t)n > ctx->cluster_count - (uint64_t)first) {
        return STFS_ERR_INVALID_ARG;
    }
    cs = (uint32_t)(ctx->cluster_sectors * STFS_ST_SECTOR_BYTES);
    need = (uint64_t)n * (uint64_t)cs;
    if (need > (uint64_t)buf_len) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    rc = stfs_st_cluster_lba(ctx, first, &lba);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 按段切分读（簇号线性 ≠ LBA 线性，见 st_seg_run 的注释）。
     * 超时/只读/io_stuck 判据仍在 `sector_read` 里，本函数不另写一套。 */
    {
        uint64_t left = (uint64_t)n;
        uint64_t cur = (uint64_t)first;
        uint64_t off = 0u;

        while (left > 0u) {
            uint32_t run = st_seg_run(ctx, (stfs_cluster_t)cur, (uint32_t)left);

            if (run == 0u) {
                out->bytes_done = (uint32_t)off;   /* fail-closed：不静默截断 */
                return STFS_ERR_INVALID_ARG;
            }
            rc = stfs_st_cluster_lba(ctx, (stfs_cluster_t)cur, &lba);
            if (rc != STFS_OK) {
                out->bytes_done = (uint32_t)off;
                return rc;
            }
            rc = stfs_st_sector_read(ctx, lba, run * (uint32_t)ctx->cluster_sectors,
                                     buf + (size_t)off);
            if (rc != STFS_OK) {
                /* 设备层失败：这一段没读进来 ⇒ 已完成的簇如实计数，不猜。 */
                out->bytes_done = (uint32_t)off;
                if (stfs_st_cluster_lba(ctx, (stfs_cluster_t)cur, &lba) == STFS_OK) {
                    out->bad_lba = lba;
                }
                out->bad_cluster = (stfs_cluster_t)cur;
                return rc;
            }
            cur += (uint64_t)run;
            off += (uint64_t)run * (uint64_t)cs;
            left -= (uint64_t)run;
        }
    }
    for (i = 0u; i < n; i++) {
        const uint8_t *raw = buf + (size_t)i * (size_t)cs;

        if (verify == (uint32_t)STFS_VERIFY_CRC32C &&
            stfs_st_cluster_verify(raw, cs) == 0) {
            /* 部分成功如实：前 i 簇先压缩回 payload 序列，再报具体坏簇。 */
            uint32_t j;

            for (j = 0u; j < i; j++) {
                st_batch_compact_down(buf + (size_t)j * (size_t)ctx->payload_bytes,
                                 buf + (size_t)j * (size_t)cs + STFS_STORAGE_CLUSTER_HEAD_BYTES,
                                 (uint32_t)ctx->payload_bytes);
            }
            out->bad_cluster = (stfs_cluster_t)((uint64_t)first + i);
            if (stfs_st_cluster_lba(ctx, (stfs_cluster_t)((uint64_t)first + i), &lba) == STFS_OK) {
                out->bad_lba = lba;
            }
            out->bytes_done = (uint32_t)((uint64_t)i * ctx->payload_bytes);
            ctx->stats.read_errors++;
            return STFS_ERR_CORRUPT;
        }
    }
    /* 原地压缩：payload 比整簇小 ⇒ 目标偏移恒小于源偏移，前向 memmove 安全。 */
    for (i = 0u; i < n; i++) {
        st_batch_compact_down(buf + (size_t)i * (size_t)ctx->payload_bytes,
                              buf + (size_t)i * (size_t)cs + STFS_STORAGE_CLUSTER_HEAD_BYTES,
                              (uint32_t)ctx->payload_bytes);
    }
    ctx->stats.cluster_reads += n;
    ctx->stats.clusters_read_total += (uint64_t)n;
    out->bytes_done = (uint32_t)((uint64_t)n * ctx->payload_bytes);
    out->clusters_touched = n;
    return STFS_OK;
}
stfs_status_t stfs_st_cluster_read(stfs_handle_t handle, stfs_cluster_t cluster,
                                   uint8_t *buf, uint32_t buf_len, uint32_t verify,
                                   stfs_st_io_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_io_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    st_init_io_result(out);
    if (buf == NULL || (uint64_t)buf_len < ctx->payload_bytes) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (verify > (uint32_t)STFS_VERIFY_CRC32C_AND_REPAIR) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((uint64_t)cluster >= ctx->cluster_count) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = st_read_cluster_checked(ctx, cluster, verify, out);
    if (rc != STFS_OK) {
        return rc;
    }
    memcpy(buf, ctx->cluster_scratch + STFS_STORAGE_CLUSTER_HEAD_BYTES,
           (size_t)ctx->payload_bytes);
    ctx->stats.cluster_reads++;
    ctx->stats.clusters_read_total++;
    out->bytes_done = (uint32_t)ctx->payload_bytes;
    return STFS_OK;
}

stfs_status_t stfs_st_write_clusters_headed(stfs_handle_t handle, stfs_cluster_t first,
                                            uint32_t n, const uint8_t *heads, uint32_t head_len,
                                            const uint8_t *datas, uint32_t data_len,
                                            uint8_t *staging, uint32_t staging_len,
                                            uint32_t purpose, stfs_st_io_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint32_t cs;
    uint32_t i;
    uint64_t lba = 0u;
    uint64_t need;
    stfs_status_t rc;

    if (ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (out == NULL) { return STFS_ERR_INVALID_ARG; }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_io_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    st_init_io_result(out);
    if (n == 0u || heads == NULL || datas == NULL || staging == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (purpose != (uint32_t)STFS_ST_PURPOSE_NORMAL && purpose != (uint32_t)STFS_ST_PURPOSE_EMERGENCY) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((uint64_t)first >= ctx->cluster_count ||
        (uint64_t)n > ctx->cluster_count - (uint64_t)first) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((uint64_t)head_len + (uint64_t)data_len > ctx->payload_bytes) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    cs = (uint32_t)(ctx->cluster_sectors * STFS_ST_SECTOR_BYTES);
    need = (uint64_t)n * (uint64_t)cs;
    if (need > (uint64_t)staging_len) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) { return rc; }
    for (i = 0u; i < n; i++) {
        uint8_t *blk = staging + (size_t)i * (size_t)cs;

        memset(blk, 0, (size_t)cs);
        memcpy(blk + STFS_STORAGE_CLUSTER_HEAD_BYTES, heads + (size_t)i * (size_t)head_len,
               (size_t)head_len);
        memcpy(blk + STFS_STORAGE_CLUSTER_HEAD_BYTES + (size_t)head_len,
               datas + (size_t)i * (size_t)data_len, (size_t)data_len);
        stfs_st_cluster_seal(blk, cs);
    }
    rc = stfs_st_cluster_lba(ctx, first, &lba);
    if (rc != STFS_OK) { return rc; }
    /* 按段切分写（簇号线性 ≠ LBA 线性，见 st_seg_run 的注释）。 */
    {
        uint32_t gap = 0u;
        uint32_t quick = 0u;
        uint64_t left = (uint64_t)n;
        uint64_t cur = (uint64_t)first;
        uint64_t off = 0u;

        while (left > 0u) {
            uint32_t run = st_seg_run(ctx, (stfs_cluster_t)cur, (uint32_t)left);

            if (run == 0u) {
                return STFS_ERR_INVALID_ARG;   /* fail-closed：不静默截断 */
            }
            rc = stfs_st_cluster_lba(ctx, (stfs_cluster_t)cur, &lba);
            if (rc != STFS_OK) {
                return rc;
            }
            rc = stfs_st_sector_write(ctx, lba, run * (uint32_t)ctx->cluster_sectors,
                                      staging + (size_t)off, &gap, &quick);
            if (rc != STFS_OK) {
                /* 批量写失败**不登记坏道**：不知道是哪一簇失败，判坏 run 个簇属过判。
                 * 只如实回报**这一段**的起点，由调用方（70）逐簇重试 —— 逐簇重试会走
                 * st_note_write_failure，届时才精确登记（AC-30.13 第三段）。 */
                out->bad_cluster = (stfs_cluster_t)cur;
                out->bad_lba = lba;
                return rc;
            }
            out->quick_retry |= quick;
            if (gap != 0u) { out->integrity_gap = 1u; }
            cur += (uint64_t)run;
            off += (uint64_t)run * (uint64_t)cs;
            left -= (uint64_t)run;
        }
    }
    for (i = 0u; i < n; i++) {
        st_unwritten_consume(ctx, (stfs_cluster_t)((uint64_t)first + i));
    }
    ctx->stats.clusters_written_total += (uint64_t)n;   /* 批量写此前不计 `cluster_writes` */
    out->bytes_done = (uint32_t)((uint64_t)n * (uint64_t)(head_len + data_len));
    out->clusters_touched = n;
    return STFS_OK;
}
stfs_status_t stfs_st_cluster_write(stfs_handle_t handle, stfs_cluster_t cluster,
                                    const uint8_t *buf, uint32_t buf_len,
                                    uint32_t purpose, stfs_st_io_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_io_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    st_init_io_result(out);
    if (buf == NULL || (uint64_t)buf_len < ctx->payload_bytes) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (purpose != STFS_ST_PURPOSE_NORMAL && purpose != STFS_ST_PURPOSE_EMERGENCY) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((uint64_t)cluster >= ctx->cluster_count) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_st_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = st_write_cluster_span(ctx, cluster, 0, (uint32_t)ctx->payload_bytes, buf, out);
    if (rc == STFS_OK) {
        ctx->stats.clusters_written_total++;   /* 单簇写此前不计 `cluster_writes` */
        out->bytes_done = (uint32_t)ctx->payload_bytes;
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* 空间与紧急保留闸门                                                  */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_st_space_query(stfs_handle_t handle, stfs_st_space_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint64_t free_bytes;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_space_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->reserve_permyriad = STFS_STORAGE_EMERGENCY_RESERVE_PERMYRIAD;
    out->capacity_bytes = ctx->capacity_bytes;
    out->reserved_bytes = ctx->reserved_bytes;
    out->used_bytes = ctx->used_bytes;
    out->emergency_used_bytes = ctx->emergency_used_bytes;

    free_bytes = (ctx->used_bytes < ctx->capacity_bytes)
                     ? ctx->capacity_bytes - ctx->used_bytes
                     : 0u;
    out->free_bytes = free_bytes;
    /*
     * 常规写入的上限 = 物理空闲 - **整个**紧急保留（INV-8：保留不被常规写入占用）。
     * 注意这里减的是保留总量而不是"未借用的部分"：已借出去的保留已经计入
     * used_bytes，再按剩余量减会把它第二次算成可用空间。
     */
    out->allocatable_free_bytes =
        (free_bytes > ctx->reserved_bytes) ? free_bytes - ctx->reserved_bytes : 0u;
    return STFS_OK;
}

stfs_status_t stfs_st_space_set_used(stfs_handle_t handle, uint64_t used_bytes,
                                     uint64_t emergency_used_bytes)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (used_bytes > ctx->capacity_bytes) {
        return STFS_ERR_INVALID_ARG;
    }
    if (emergency_used_bytes > ctx->reserved_bytes) {
        /* 借出去的保留不可能多于保留总量：这是入参错误，不是空间不足。 */
        return STFS_ERR_INVALID_ARG;
    }
    if (emergency_used_bytes > used_bytes) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx->used_bytes = used_bytes;
    ctx->emergency_used_bytes = emergency_used_bytes;
    return STFS_OK;
}

stfs_status_t stfs_st_space_check(stfs_handle_t handle, uint64_t bytes_needed,
                                  uint32_t purpose)
{
    stfs_st_space_t sp;
    uint64_t reserve_left;
    uint64_t emergency_limit;

    if (bytes_needed == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (purpose != STFS_ST_PURPOSE_NORMAL && purpose != STFS_ST_PURPOSE_EMERGENCY) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    {
        stfs_status_t rc = stfs_st_space_query(handle, &sp);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    /* 物理上限先判：任何用途都超不过"容量 - 已用"。 */
    if (bytes_needed > sp.free_bytes) {
        return STFS_ERR_NO_SPACE;
    }
    if (purpose == STFS_ST_PURPOSE_NORMAL) {
        /* INV-8：常规写入不得占用紧急保留（检查在分配之前）。 */
        return (bytes_needed <= sp.allocatable_free_bytes) ? STFS_OK : STFS_ERR_NO_SPACE;
    }
    reserve_left = (sp.reserved_bytes > sp.emergency_used_bytes)
                       ? sp.reserved_bytes - sp.emergency_used_bytes
                       : 0u;
    emergency_limit = sp.allocatable_free_bytes + reserve_left;
    if (bytes_needed > emergency_limit) {
        /* 保留已被借空，且常规余量也不够：这是"紧急保留已耗尽"，不是普通没空间。 */
        return STFS_ERR_EMERGENCY_RESERVE_CONSUMED;
    }
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 批量提交                                                            */
/* ------------------------------------------------------------------ */

static stfs_status_t st_run_op(stfs_st_context_t *ctx, const stfs_st_batch_op_t *op,
                               stfs_st_batch_result_t *out, stfs_handle_t handle)
{
    switch (op->kind) {
    case STFS_ST_OP_READ: {
        stfs_st_io_options_t io;
        stfs_st_io_result_t res;
        stfs_status_t rc;

        memset(&io, 0, sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        io.offset = op->offset;
        io.length = op->length;
        io.buf = op->buf;
        io.buf_len = op->length;
        io.verify = op->verify;
        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        rc = stfs_st_read(handle, &io, &res);
        return rc;
    }
    case STFS_ST_OP_WRITE: {
        stfs_st_io_options_t io;
        stfs_st_io_result_t res;
        stfs_status_t rc;

        memset(&io, 0, sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        io.offset = op->offset;
        io.length = op->length;
        io.buf = op->buf;
        io.buf_len = op->length;
        io.purpose = op->purpose;
        io.account_bytes = op->account_bytes;
        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        rc = stfs_st_write(handle, &io, &res);
        if (rc == STFS_OK) {
            out->writes_issued++;
        }
        return rc;
    }
    case STFS_ST_OP_FLUSH: {
        stfs_st_flush_result_t res;

        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        (void)ctx;
        return stfs_st_flush(handle, 1u, &res);
    }
    default:
        return STFS_ERR_INVALID_ARG;
    }
}

stfs_status_t stfs_st_batch_run(stfs_handle_t handle, const stfs_st_batch_op_t *ops,
                                uint32_t count, uint32_t flags,
                                stfs_st_batch_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint32_t i;
    stfs_status_t first_error = STFS_OK;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_batch_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    if (ops == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }

    for (i = 0; i < count; i++) {
        stfs_status_t rc;

        if (ops[i].struct_size != 0u &&
            ops[i].struct_size < sizeof(stfs_st_batch_op_t)) {
            rc = STFS_ERR_STRUCT_SIZE_INVALID;
        } else {
            /*
             * 严格按数组顺序执行：同一批次内**顺序落盘**，不重排。
             * （机械盘上重排会制造寻道抖动；顺序性由 AC-30.8 用设备侧
             * LBA 轨迹断言。）
             */
            rc = st_run_op(ctx, &ops[i], out, handle);
        }
        if (rc != STFS_OK) {
            out->ops_failed++;
            if (first_error == STFS_OK) {
                first_error = rc;
                out->first_error = rc;
                out->first_failed_index = i;
            }
            if ((flags & STFS_ST_BATCH_CONTINUE) == 0u) {
                break;
            }
        } else {
            out->ops_done++;
        }
    }
    if (out->ops_done > 0u) {
        ctx->commit_seq++;
        out->commit_seq = ctx->commit_seq;
        ctx->stats.batches_committed++;
    }
    return first_error;
}

/* ------------------------------------------------------------------ */
/* S2：提交后丢弃（TRIM / UNMAP）                                      */
/*                                                                     */
/* 三条不变量（见 storage.h §8b 的完整说明）：                          */
/*   ① 设备不支持 / 开关关闭 ⇒ **空操作**（零设备 I/O）；               */
/*   ② 只在 commit_seq 推进之后下发（本文件的入口顺序固定）；           */
/*   ③ 范围必须整体落在**某一个几何段**（数据区）内 ⇒ 擦不到元数据区。  */
/* ------------------------------------------------------------------ */

static stfs_sp_device_t *st_discard_device(stfs_st_context_t *ctx)
{
    return (stfs_sp_device_t *)(uintptr_t)ctx->safe.device;
}

/** 校验并清零结果结构（`struct_size` 口径与其余入口一致）。 */
static stfs_status_t st_discard_out_begin(stfs_st_discard_result_t *out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    return STFS_OK;
}

/**
 * discard 的**闸门**（本层唯一判定点）。
 *
 * @param proceed 回填 1 = 闸门放行、可以下发；0 = `out` 已是终态（空操作）。
 * @return STFS_OK / 写类闸门错误 / 句柄或结构体尺寸错误。
 */
static stfs_status_t st_discard_gate(stfs_handle_t handle, stfs_st_discard_result_t *out,
                                     stfs_sp_device_t **dev_out, int *proceed)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_sp_device_t *dev;
    stfs_status_t rc = st_discard_out_begin(out);

    if (dev_out != NULL) {
        *dev_out = NULL;
    }
    if (proceed == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *proceed = 0;
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    dev = st_discard_device(ctx);
    out->supported = stfs_sp_device_can_discard(dev) ? 1u : 0u;

    /*
     * 写类闸门（AC-30.10 逐字适用）：discard 会**真的擦掉内容**，
     * 因此在只读 / 写保护卷上必须像写入一样被挡住，而不是"反正只是优化"。
     */
    if (ctx->read_only != 0u) {
        return STFS_ERR_READ_ONLY;
    }
    if (ctx->write_protected != 0u) {
        return STFS_ERR_DEVICE_WRITE_PROTECTED;
    }
    if ((ctx->flags & STFS_ST_OPEN_NO_DISCARD) != 0u) {
        out->noop_reason = STFS_ST_DISCARD_NOOP_DISABLED;
        return STFS_OK; /* 终态：空操作 */
    }
    if (!stfs_sp_device_can_discard(dev)) {
        out->noop_reason = STFS_ST_DISCARD_NOOP_UNSUPPORTED;
        return STFS_OK; /* 终态：空操作（老 HDD 走这条，行为同未接本能力） */
    }
    *proceed = 1;
    if (dev_out != NULL) {
        *dev_out = dev;
    }
    return STFS_OK;
}

/** 下发一段（扇区对齐、簇对齐由调用方保证）；按单次上限分块。 */
static stfs_status_t st_discard_lba(stfs_st_context_t *ctx, stfs_sp_device_t *dev,
                                    uint64_t lba, uint64_t sectors,
                                    stfs_st_discard_result_t *out)
{
    while (sectors != 0u) {
        uint32_t chunk = (sectors > (uint64_t)STFS_ST_DISCARD_CHUNK_SECTORS)
                             ? STFS_ST_DISCARD_CHUNK_SECTORS
                             : (uint32_t)sectors;
        stfs_sp_discard_result_t sr;
        stfs_status_t rc;

        memset(&sr, 0, sizeof(sr));
        sr.struct_size = (uint32_t)sizeof(sr);
        rc = stfs_sp_device_discard(dev, lba, chunk, ctx->safe.io_timeout_ms, &sr);
        if (rc != STFS_OK) {
            return rc; /* 真错误（越界/超时/介质）必须可见，不吞 */
        }
        if (sr.supported == 0u) {
            /* 设备在下发时才自述不支持 ⇒ 空操作收尾；已发出的部分如实保留。 */
            out->supported = 0u;
            out->noop_reason = (out->runs == 0u) ? STFS_ST_DISCARD_NOOP_UNSUPPORTED
                                                 : STFS_ST_DISCARD_NOOP_NONE;
            return STFS_OK;
        }
        out->sectors += (uint64_t)chunk;
        out->runs++;
        lba += (uint64_t)chunk;
        sectors -= (uint64_t)chunk;
    }
    return STFS_OK;
}

int stfs_st_discard_capable(stfs_handle_t handle)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);

    if (ctx == NULL) {
        return 0;
    }
    if ((ctx->flags & STFS_ST_OPEN_NO_DISCARD) != 0u) {
        return 0;
    }
    if (ctx->read_only != 0u || ctx->write_protected != 0u) {
        return 0;
    }
    return stfs_sp_device_can_discard(st_discard_device(ctx));
}

stfs_status_t stfs_st_discard_range(stfs_handle_t handle, uint64_t lba, uint64_t sectors,
                                    stfs_st_discard_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_sp_device_t *dev = NULL;
    int proceed = 0;
    stfs_status_t rc;
    uint32_t i;
    int in_segment = 0;

    rc = st_discard_gate(handle, out, &dev, &proceed);
    if (rc != STFS_OK || proceed == 0) {
        return rc;
    }
    if (sectors == 0u || ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (lba >= ctx->partition_sectors || sectors > ctx->partition_sectors - lba) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * ③ 只允许**整体落在某一个几何段**（数据区）之内。冻结布局的元数据区
     *    （兼容区/主总账/引导表/事件区/借用区/副总账及其隔离带）位于分区中部，
     *    越过它的 discard 会真的把它们擦掉 ⇒ **拒绝，不夹取**。
     */
    for (i = 0; i < ctx->segment_count; i++) {
        uint64_t s0 = ctx->geometry.segments[i].start_lba;
        uint64_t sn = ctx->geometry.segments[i].sectors;

        if (lba >= s0 && (lba - s0) <= sn && sectors <= sn - (lba - s0)) {
            in_segment = 1;
            break;
        }
    }
    if (!in_segment) {
        return STFS_ERR_INVALID_ARG;
    }
    return st_discard_lba(ctx, dev, lba, sectors, out);
}

stfs_status_t stfs_st_discard_clusters(stfs_handle_t handle, const stfs_cluster_t *clusters,
                                       uint32_t count, stfs_st_discard_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_sp_device_t *dev = NULL;
    int proceed = 0;
    stfs_status_t rc;
    uint64_t run_lba = 0;
    uint64_t run_sectors = 0;
    uint64_t skipped = 0;
    uint64_t discarded = 0;   /* **真正成功完成**的簇数（只有 run 成功才累加，见错误路径注释） */
    uint32_t i;

    if (clusters == NULL || count == 0u) {
        /* 空入参**不是错误**：如实回报"没有待丢弃的簇"，调用方不必特判。 */
        rc = st_discard_out_begin(out);
        if (rc != STFS_OK) {
            return rc;
        }
        if (ctx != NULL) {
            out->supported = stfs_sp_device_can_discard(st_discard_device(ctx)) ? 1u : 0u;
        }
        out->noop_reason = STFS_ST_DISCARD_NOOP_EMPTY;
        return STFS_OK;
    }
    rc = st_discard_gate(handle, out, &dev, &proceed);
    if (rc != STFS_OK || proceed == 0) {
        return rc;
    }
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }

    for (i = 0; i < count; i++) {
        uint64_t lba = 0;

        if (stfs_st_cluster_lba(ctx, clusters[i], &lba) != STFS_OK) {
            skipped++; /* 越界簇：可见降级，不中断、也不静默 */
            continue;
        }
        if (run_sectors != 0u && lba == run_lba + run_sectors) {
            /* **只合并相邻且 LBA 连续**的簇：不排序、不改写调用方数组、不分配内存。
               跨几何段不会被误合（段间 LBA 天然不连续）。 */
            run_sectors += ctx->cluster_sectors;
            continue;
        }
        if (run_sectors != 0u) {
            rc = st_discard_lba(ctx, dev, run_lba, run_sectors, out);
            if (rc != STFS_OK) {
                /* 失败的那一段**既不算丢弃也不算跳过**：它是"没做成"。
                 * 硬凑 `clusters + skipped == count` 等于把失败藏进两个计数之一；
                 * 调用方若只看 `clusters` 会以为"这一段也丢了"
                 * （维护者 2026-11-12 裁定：如实性优先。原实现报 `i - skipped`，已修）。 */
                out->clusters = discarded;
                out->skipped = skipped;
                return rc;
            }
            discarded += run_sectors / ctx->cluster_sectors;
        }
        run_lba = lba;
        run_sectors = ctx->cluster_sectors;
    }
    if (run_sectors != 0u) {
        rc = st_discard_lba(ctx, dev, run_lba, run_sectors, out);
        if (rc != STFS_OK) {
            out->clusters = discarded;   /* 同上：最后一段失败也不能计入已丢弃 */
            out->skipped = skipped;
            return rc;
        }
        discarded += run_sectors / ctx->cluster_sectors;
    }
    out->clusters = discarded;
    out->skipped = skipped;
    return STFS_OK;
}

stfs_status_t stfs_st_batch_run_and_discard(stfs_handle_t handle,
                                            const stfs_st_batch_op_t *ops, uint32_t count,
                                            uint32_t flags,
                                            const stfs_cluster_t *freed_clusters,
                                            uint32_t freed_count,
                                            stfs_st_batch_result_t *out,
                                            stfs_st_discard_result_t *discard_out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    stfs_status_t rc;
    stfs_status_t drc;

    if (out == NULL || discard_out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = st_discard_out_begin(discard_out);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * 第 1~2 步：**先**逐条落盘并推进 commit_seq（`stfs_st_batch_run` 内部完成）。
     * 第 3 步（丢弃）只可能在它返回之后执行 —— 顺序由本函数体固定，
     * 调用方无从弄反。这正是"崩溃语义不变"的落点：丢弃晚于提交。
     */
    rc = stfs_st_batch_run(handle, ops, count, flags, out);
    if (ctx == NULL) {
        return rc; /* batch_run 已返回 INVALID_HANDLE */
    }
    discard_out->supported = stfs_sp_device_can_discard(st_discard_device(ctx)) ? 1u : 0u;

    if (out->ops_failed != 0u) {
        /*
         * 批内有失败 ⇒ "哪些内容真的提交了"与调用方给的"已释放簇"不再一一对应。
         * **丢错/丢早比不丢危险**，故宁可不丢（如实登记理由，不静默）。
         */
        discard_out->noop_reason = STFS_ST_DISCARD_NOOP_BATCH_FAILED;
        return rc;
    }
    if (freed_clusters == NULL || freed_count == 0u) {
        discard_out->noop_reason = STFS_ST_DISCARD_NOOP_EMPTY;
        return rc;
    }
    drc = stfs_st_discard_clusters(handle, freed_clusters, freed_count, discard_out);
    if (drc != STFS_OK) {
        discard_out->noop_reason = STFS_ST_DISCARD_NOOP_NONE;
        if (rc == STFS_OK) {
            return drc; /* 提交成功但丢弃失败：如实上浮，绝不谎报"都好了" */
        }
    }
    return rc;
}

stfs_status_t stfs_st_batch_run_ring(stfs_handle_t handle, stfs_ring_header_t *ring,
                                     uint32_t max_ops, uint32_t flags,
                                     stfs_st_slot_decode_fn decode, void *cookie,
                                     uint8_t *payload_buf, uint32_t payload_buf_len,
                                     stfs_st_batch_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint64_t seq;
    uint64_t limit;
    uint32_t ops_run = 0;
    stfs_status_t first_error = STFS_OK;
    const uint8_t *base;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ring == NULL || decode == NULL || payload_buf == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_st_batch_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    if (ring->magic != STFS_RING_MAGIC) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ring->struct_size != 0u && ring->struct_size < sizeof(stfs_ring_header_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (ring->capacity == 0u || ring->slot_size < sizeof(stfs_ring_slot_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (payload_buf_len == 0u || payload_buf_len > STFS_RING_PAYLOAD_MAX) {
        return STFS_ERR_INVALID_ARG;
    }

    base = (const uint8_t *)(const void *)ring;
    seq = ring->acked_seq + 1u;
    limit = ring->committed_seq;

    while (seq <= limit && ops_run < max_ops) {
        uint64_t index = (seq - 1u) % (uint64_t)ring->capacity;
        stfs_ring_slot_t *slot = (stfs_ring_slot_t *)(void *)(base +
            sizeof(stfs_ring_header_t) + index * (uint64_t)ring->slot_size);
        stfs_st_batch_op_t op;
        stfs_status_t rc;

        if (slot->seq != seq) {
            /* 该序号尚未发布（生产者还在途中）：本批到此为止。 */
            break;
        }
        if (slot->state != (uint32_t)STFS_SLOT_COMMITTED) {
            if (slot->state == (uint32_t)STFS_SLOT_ABORTED ||
                slot->state == (uint32_t)STFS_SLOT_ACKED) {
                /* 生产者已回退 / 已被消费：跳过。acked_seq **可跳跃**。 */
                out->slots_skipped++;
                seq++;
                continue;
            }
            /* WRITING（内容不完整，不可读）或 FREE（记账已发散）：不猜，停止。 */
            break;
        }
        if (slot->payload_len > payload_buf_len ||
            slot->payload_len > STFS_RING_PAYLOAD_MAX) {
            first_error = STFS_ERR_BUFFER_TOO_SMALL;
            out->first_error = first_error;
            break;
        }
        memcpy(payload_buf, base + sizeof(stfs_ring_header_t) +
                   index * (uint64_t)ring->slot_size + sizeof(stfs_ring_slot_t),
               (size_t)slot->payload_len);
        if (stfs_sp_crc32c(payload_buf, (size_t)slot->payload_len) != slot->crc32c) {
            /* 载荷完整性不成立：**不得执行**，也不确认（停在它之前）。 */
            out->crc_mismatch++;
            first_error = STFS_ERR_CORRUPT;
            out->first_error = first_error;
            break;
        }
        memset(&op, 0, sizeof(op));
        op.struct_size = (uint32_t)sizeof(op);
        rc = decode(cookie, slot, payload_buf, slot->payload_len, &op);
        if (rc != STFS_OK) {
            first_error = rc;
            out->first_error = rc;
            break;
        }
        rc = st_run_op(ctx, &op, out, handle);
        if (rc != STFS_OK) {
            out->ops_failed++;
            first_error = rc;
            out->first_error = rc;
            out->first_failed_index = ops_run;
            if ((flags & STFS_ST_BATCH_CONTINUE) == 0u) {
                break;
            }
        } else {
            out->ops_done++;
        }
        slot->state = (uint32_t)STFS_SLOT_ACKED;
        ring->acked_seq = seq;
        if (ring->free_slots < ring->capacity) {
            ring->free_slots++;
        }
        out->slots_acked++;
        ops_run++;
        seq++;
    }

    if (out->ops_done > 0u) {
        ctx->commit_seq++;
        out->commit_seq = ctx->commit_seq;
        ctx->stats.batches_committed++;
    }
    out->acked_seq = ring->acked_seq;
    return first_error;
}

/* ------------------------------------------------------------------ */
/* 能力探查 / NAND 冻结桩 / 统计                                       */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_st_nand_cache_probe(stfs_handle_t handle,
                                       stfs_st_nand_probe_result_t *out)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);
    uint64_t caps = 0;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u &&
        out->struct_size < sizeof(stfs_st_nand_probe_result_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    /*
     * 混合加速禁止（设计裁定 2026-11-11）：恒"不可用"，**不做任何 NAND 相关调用**。
     * 注意这不是"二期再做"——解冻前提不存在。
     * 返回 OK 而不是 NOT_SUPPORTED，是为了让调用方能读到"为什么不可用"
     * （available / frozen 两个字段），而不是只拿到一个负值。
     */
    out->available = 0u;
    out->frozen = 1u;
    (void)stfs_st_impl_caps(&caps);
    out->impl_caps = caps;
    return STFS_OK;
}

const stfs_st_stats_t *stfs_st_stats(stfs_handle_t handle)
{
    stfs_st_context_t *ctx = stfs_st_ctx_of(handle);

    if (ctx == NULL) {
        return NULL;
    }
    return &ctx->stats;
}
