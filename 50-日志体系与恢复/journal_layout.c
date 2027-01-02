/*
 * journal_layout.c — 开发包 50：日志区头记录、父日志条目、日志树直寻
 * ============================================================================
 *
 * 本文件实现 `journal.h` 第 2~4 节与 `stfs_journal_layout.h` 的格式：
 *   · 头记录的构造 / 自验证（`AC-50.2`）；
 *   · 父日志条目的编解码与读写（`AC-50.3`）；
 *   · 日志树**直寻**（`AC-50.1`：O(层数) 次簇读，不扫描）。
 *
 * 三条实现纪律（都能在代码里指到具体位置）：
 *   1. **格式的字节布局只在本文件与 `stfs_journal_layout.h` 各写一次**，且靠
 *      `STFS_STATIC_ASSERT` 与"构造函数自验证"两条把"写出来的必须能读回来"钉死；
 *      70/90 想用边界量只调 `stfs_journal_layout.h` 的 inline，不要重算（§14.4）。
 *   2. **不解释载荷**（`INV-4` 的精神在 50 侧的同构表述）：本文件从不看条目区
 *      之后的数据区字节，也不碰 30 的簇头（簇头 CRC 由 `stfs_st_cluster_read` 负责）。
 *   3. **条目的提交点是头记录**（服务端语义见 `entry_append`）：先把条目字节写进去
 *      （内联段同一簇 / 溢出段另一簇），最后才把头记录里的 `entry_count` 与 CRC 落盘。
 *      中断只会留下一条**不可见**的条目，绝不会出现"计数说有、内容没有"。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "journal.h"
#include "journal_internal.h"   /* 公开面收窄批：格式编解码 / 批量追加 / ctx_of 的实现面 */

extern const char *stfs_debug_site;
unsigned int stfs_journal_dbg_root_lo = 0u;
unsigned int stfs_journal_dbg_spill_lo = 0u;
unsigned int stfs_journal_dbg_slot = 0u;
unsigned int stfs_journal_dbg_cidx = 0u;
unsigned int stfs_journal_dbg_entry = 0u;
unsigned int stfs_journal_dbg_cap = 0u;
unsigned int stfs_journal_dbg_inline = 0u;

/* ==========================================================================
 * 0. 内部常量与小端助手
 * ========================================================================== */

/** 头记录的最小合法字节数（前缀 + 条目区起点 + 1 条条目 + CRC 尾）。 */
#define JR_MIN_HEAD_BYTES                                                       \
    (STFS_JOURNAL_ENTRY_AREA_OFFSET + STFS_JOURNAL_PARENT_ENTRY_BYTES +         \
     STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES)

/*
 * 小端读写。
 *
 * 32 位那两个用包 30 `storage.h` 第 14 节导出的公开实现（`stfs_st_read_u32le` /
 * `stfs_st_write_u32le`）——**不重写**（§14.4）；16/64 位包 30 未导出，本包自备，
 * 且一律按字节拼装（不做类型双关，避免对齐与别名 UB，与包 30 同一手法）。
 */
static uint16_t jr_read_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void jr_write_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static uint64_t jr_read_u64le(const uint8_t *p)
{
    uint64_t lo = (uint64_t)stfs_st_read_u32le(p);
    uint64_t hi = (uint64_t)stfs_st_read_u32le(p + 4u);
    return lo | (hi << 32);
}

static void jr_write_u64le(uint8_t *p, uint64_t v)
{
    stfs_st_write_u32le(p, (uint32_t)(v & UINT64_C(0xFFFFFFFF)));
    stfs_st_write_u32le(p + 4u, (uint32_t)(v >> 32));
}

/* ==========================================================================
 * 1. 头前缀的序列化（**唯一实现点**：字段偏移一律取 offsetof，不写魔数偏移）
 * ========================================================================== */

static void jr_prefix_encode(const stfs_journal_head_prefix_t *p, uint8_t *head)
{
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, magic), p->magic);
    jr_write_u16le(head + offsetof(stfs_journal_head_prefix_t, format_version),
                   p->format_version);
    jr_write_u16le(head + offsetof(stfs_journal_head_prefix_t, prefix_bytes),
                   p->prefix_bytes);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, folder_id),
                        p->folder_id);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, parent_folder_id),
                        p->parent_folder_id);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, parent_slot),
                        p->parent_slot);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, log_clusters),
                        p->log_clusters);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, entry_area_off),
                        p->entry_area_off);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, entry_stride),
                        p->entry_stride);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, entry_capacity),
                        p->entry_capacity);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, entry_count),
                        p->entry_count);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, entry_area_clusters),
                        p->entry_area_clusters);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, data_cluster),
                        p->data_cluster);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, data_clusters),
                        p->data_clusters);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, layer), p->layer);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, flags), p->flags);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, head_bytes),
                        p->head_bytes);
    jr_write_u64le(head + offsetof(stfs_journal_head_prefix_t, generation),
                   p->generation);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, reserved1),
                        p->reserved1);
    stfs_st_write_u32le(head + offsetof(stfs_journal_head_prefix_t, reserved2),
                        p->reserved2);
}

static void jr_prefix_decode(const uint8_t *head, stfs_journal_head_prefix_t *p)
{
    p->magic = stfs_st_read_u32le(head + offsetof(stfs_journal_head_prefix_t, magic));
    p->format_version = jr_read_u16le(
        head + offsetof(stfs_journal_head_prefix_t, format_version));
    p->prefix_bytes = jr_read_u16le(
        head + offsetof(stfs_journal_head_prefix_t, prefix_bytes));
    p->folder_id = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, folder_id));
    p->parent_folder_id = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, parent_folder_id));
    p->parent_slot = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, parent_slot));
    p->log_clusters = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, log_clusters));
    p->entry_area_off = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, entry_area_off));
    p->entry_stride = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, entry_stride));
    p->entry_capacity = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, entry_capacity));
    p->entry_count = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, entry_count));
    p->entry_area_clusters = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, entry_area_clusters));
    p->data_cluster = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, data_cluster));
    p->data_clusters = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, data_clusters));
    p->layer = stfs_st_read_u32le(head + offsetof(stfs_journal_head_prefix_t, layer));
    p->flags = stfs_st_read_u32le(head + offsetof(stfs_journal_head_prefix_t, flags));
    p->head_bytes = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, head_bytes));
    p->generation = jr_read_u64le(
        head + offsetof(stfs_journal_head_prefix_t, generation));
    p->reserved1 = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, reserved1));
    p->reserved2 = stfs_st_read_u32le(
        head + offsetof(stfs_journal_head_prefix_t, reserved2));
}

/** 头记录容量字段的唯一推导（自描述字段之间不许自相矛盾）。 */
static uint32_t jr_derived_capacity(const stfs_journal_head_prefix_t *p)
{
    uint32_t inline_cap = STFS_JOURNAL_INLINE_CAPACITY(p->head_bytes, p->entry_area_off,
                                                       p->entry_stride);
    uint32_t per_cluster = STFS_JOURNAL_ENTRIES_PER_CLUSTER(p->head_bytes,
                                                            p->entry_stride);

    if (p->entry_area_clusters == 0u) {
        return 0u;
    }
    return inline_cap + (p->entry_area_clusters - 1u) * per_cluster;
}

/** 头记录的整体自洽性（不含 CRC；CRC 由调用方在最后一步比对）。 */
static stfs_status_t jr_prefix_consistent(const stfs_journal_head_prefix_t *p,
                                          uint32_t head_bytes)
{
    if (p->magic != STFS_JOURNAL_HEAD_MAGIC) {
        return STFS_ERR_CORRUPT;
    }
    if (p->format_version != STFS_JOURNAL_FORMAT_VERSION) {
        return STFS_ERR_VERSION_MISMATCH;
    }
    if (p->prefix_bytes != STFS_JOURNAL_HEAD_PREFIX_BYTES) {
        return STFS_ERR_CORRUPT; /* 同一版本内前缀宽度只有一个合法值 */
    }
    if (p->entry_stride != STFS_JOURNAL_PARENT_ENTRY_BYTES) {
        /*
         * 单一格式：`entry_stride` 只允许恰等于本常量。
         * 不符 = 这段字节不是本格式的记录 ⇒ `STFS_ERR_CORRUPT`（严格单格式 · 拒即腐败）。
         * **不得**返回 `NOT_SUPPORTED`：人类裁定（2026-10-25）「旧格式不存在」，
         * 按宽度分叉即兼容层分支；本包不保留旧 13 B/9 B 镜像的判别路径
         * （`format_version` 也不因此分叉，仍是 1）。
         */
        return STFS_ERR_CORRUPT;
    }
    if (p->entry_area_off < STFS_JOURNAL_ENTRY_AREA_OFFSET ||
        p->prefix_bytes > p->entry_area_off) {
        return STFS_ERR_CORRUPT; /* 条目区不得压到头前缀上（保留间隙是尾追空间） */
    }
    if (p->head_bytes != head_bytes) {
        return STFS_ERR_CORRUPT; /* 记录自述的宽度必须等于本次读到的簇载荷宽度 */
    }
    if (p->generation == 0u) {
        return STFS_ERR_CORRUPT; /* 0 是非法世代（与主体世代号规则同一条纪律） */
    }
    if (p->layer >= STFS_JOURNAL_LAYER_COUNT) {
        return STFS_ERR_CORRUPT;
    }
    if (p->log_clusters == 0u || p->entry_area_clusters == 0u) {
        return STFS_ERR_CORRUPT;
    }
    if (p->entry_area_clusters > p->log_clusters) {
        return STFS_ERR_CORRUPT;
    }
    if (p->data_cluster < p->entry_area_clusters) {
        return STFS_ERR_CORRUPT; /* 数据区必须在条目区之后（INV-10：按簇对齐） */
    }
    if (p->data_cluster > p->log_clusters ||
        p->data_clusters > (p->log_clusters - p->data_cluster)) {
        return STFS_ERR_CORRUPT;
    }
    if (p->entry_capacity != jr_derived_capacity(p)) {
        return STFS_ERR_CORRUPT; /* 容量必须等于由边界字段推出的值，不许自说自话 */
    }
    if (p->entry_count > p->entry_capacity) {
        return STFS_ERR_CORRUPT;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 2. 头记录：构造 / 自验证 / 解析 / 读写
 * ========================================================================== */

stfs_status_t stfs_journal_head_init(uint8_t *head, uint32_t head_bytes,
                                     const stfs_journal_head_init_options_t *init)
{
    stfs_journal_head_prefix_t p;
    uint32_t entry_area_clusters;
    uint32_t data_cluster;

    if (head == NULL || init == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (init->struct_size < (uint32_t)sizeof(stfs_journal_head_init_options_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (head_bytes < JR_MIN_HEAD_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    if (init->flags != 0u) {
        return STFS_ERR_NOT_SUPPORTED; /* v1 只认 flags == 0（未知位在读取时被忽略） */
    }
    if (init->layer >= STFS_JOURNAL_LAYER_COUNT) {
        return STFS_ERR_INVALID_ARG;
    }
    if (init->log_clusters == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    entry_area_clusters = (init->entry_area_clusters == 0u) ? 1u
                                                           : init->entry_area_clusters;
    data_cluster = (init->data_cluster == 0u) ? entry_area_clusters : init->data_cluster;
    if (data_cluster < entry_area_clusters || data_cluster > init->log_clusters ||
        init->data_clusters > (init->log_clusters - data_cluster)) {
        return STFS_ERR_INVALID_ARG;
    }

    memset(head, 0, (size_t)head_bytes);
    memset(&p, 0, sizeof(p));
    p.magic = STFS_JOURNAL_HEAD_MAGIC;
    p.format_version = (uint16_t)STFS_JOURNAL_FORMAT_VERSION;
    p.prefix_bytes = (uint16_t)STFS_JOURNAL_HEAD_PREFIX_BYTES;
    p.folder_id = init->folder_id;
    p.parent_folder_id = init->parent_folder_id;
    p.parent_slot = init->parent_slot;
    p.log_clusters = init->log_clusters;
    p.head_bytes = head_bytes; /* 容量推导要先知道头记录宽度：务必早于 entry_capacity */
    p.entry_area_off = STFS_JOURNAL_ENTRY_AREA_OFFSET;
    p.entry_stride = STFS_JOURNAL_PARENT_ENTRY_BYTES;
    p.entry_area_clusters = entry_area_clusters;
    p.entry_capacity = jr_derived_capacity(&p); /* p 的边界字段已就位，容量由此推出 */
    p.entry_count = 0u;
    p.data_cluster = data_cluster;
    p.data_clusters = init->data_clusters;
    p.layer = init->layer;
    p.flags = 0u;
    p.generation = (init->generation == 0u) ? 1u : init->generation;
    p.reserved1 = 0u;
    p.reserved2 = 0u;

    if (p.entry_capacity == 0u) {
        return STFS_ERR_NOT_SUPPORTED; /* 簇太小：头簇连一条条目都放不下 */
    }
    jr_prefix_encode(&p, head);
    stfs_st_write_u32le(head + stfs_journal_head_crc_bytes(head_bytes),
                        stfs_journal_head_crc(head, head_bytes));

    /*
     * 构造完**立刻自验证**：写出来的头记录必须能被本包自己的验证器接受。
     * 这一条把"构造函数与验证器漂移"变成当场失败，而不是等到盘上读不回来。
     */
    return stfs_journal_head_verify(head, head_bytes);
}

stfs_status_t stfs_journal_head_verify(const uint8_t *head, uint32_t head_bytes)
{
    stfs_journal_head_prefix_t p;
    stfs_status_t rc;
    uint32_t stored;
    uint32_t calc;

    if (head == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (head_bytes < JR_MIN_HEAD_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    if (!stfs_st_host_is_little_endian()) {
        return STFS_ERR_NOT_SUPPORTED; /* v1 只支持小端宿主：大端明确报错，绝不静默错读 */
    }

    jr_prefix_decode(head, &p);
    rc = jr_prefix_consistent(&p, head_bytes);
    if (rc != STFS_OK) {
        return rc;
    }

    stored = stfs_st_read_u32le(head + stfs_journal_head_crc_bytes(head_bytes));
    calc = stfs_journal_head_crc(head, head_bytes);
    if (stored != calc) {
        return STFS_ERR_CORRUPT;
    }
    return STFS_OK;
}

stfs_status_t stfs_journal_head_parse(const uint8_t *head, uint32_t head_bytes,
                                      stfs_journal_head_prefix_t *out)
{
    stfs_status_t rc;

    if (head == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_journal_head_verify(head, head_bytes);
    if (rc != STFS_OK) {
        return rc;
    }
    jr_prefix_decode(head, out);
    return STFS_OK;
}

/** 上下文是否可用于 IO（含 magic 与 state 两道）。 */
static stfs_status_t jr_ctx_usable(const stfs_journal_context_t *ctx)
{
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->magic != STFS_JOURNAL_CONTEXT_MAGIC ||
        ctx->state != STFS_JOURNAL_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return STFS_OK;
}

/** 日志区起始簇是否合法（簇 0 是包 40 的"无对象"哨兵，全 1 是"无簇"哨兵）。 */
static stfs_status_t jr_cluster_ok(stfs_cluster_t cluster)
{
    if (cluster == 0u || cluster == (stfs_cluster_t)STFS_ST_CLUSTER_NONE) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}

stfs_status_t stfs_journal_head_read(stfs_journal_context_t *ctx,
                                     stfs_cluster_t log_cluster,
                                     uint8_t *head_out, uint32_t head_bytes,
                                     stfs_journal_head_prefix_t *out_prefix)
{
    stfs_st_io_result_t io;
    stfs_status_t rc;

    rc = jr_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (head_out == NULL || out_prefix == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (head_bytes != ctx->payload_bytes) {
        return STFS_ERR_INVALID_ARG; /* 头记录宽度 = 簇载荷宽度（由卷几何给出） */
    }
    rc = jr_cluster_ok(log_cluster);
    if (rc != STFS_OK) {
        return rc;
    }

    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = stfs_st_cluster_read(ctx->storage_handle, log_cluster, head_out, head_bytes,
                              STFS_VERIFY_CRC32C, &io);
    ctx->stats.head_reads += 1u; /* 读计数按"发出的读"记，与设备层计数同口径 */
    if (rc != STFS_OK) {
        return rc;
    }

    rc = stfs_journal_head_parse(head_out, head_bytes, out_prefix);
    if (rc != STFS_OK) {
        ctx->stats.head_crc_failures += 1u;
    }
    return rc;
}

/**
 * 就地改写头记录里的 `layer` / `generation`（**只动这两处字段**，其余字节原样保留）。
 *
 * 为什么需要它而不是"重新 head_init 一遍"：`head_init` 会把整段头记录清零再填，
 * 于是**内联段里已写的父日志条目会被抹掉**——改一次层就把日志树自己弄断了。
 * 这正是"层标识落实"最容易踩的坑，故把"只改两处"做成一个显式的原语：
 * 条目字节不参与解码，也就没有第二份布局解释（§14.4）。
 *
 * CRC 必须跟着重算：头记录 CRC 覆盖整个头记录（含保留间隙与未用条目槽）。
 */
stfs_status_t stfs_journal_head_patch_layer(stfs_journal_context_t *ctx,
                                            stfs_cluster_t log_cluster, uint32_t layer,
                                            uint64_t *out_generation)
{
    stfs_journal_head_prefix_t p;
    stfs_status_t rc;
    uint8_t *head;

    rc = jr_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->read_only != 0u) {
        return STFS_ERR_READ_ONLY;
    }
    if (layer >= STFS_JOURNAL_LAYER_COUNT) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->scratch == NULL ||
        ctx->scratch_bytes < STFS_JOURNAL_SCRATCH_BYTES(ctx->payload_bytes)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    head = ctx->scratch + STFS_JOURNAL_SCRATCH_HEAD_OFF;
    rc = stfs_journal_head_read(ctx, log_cluster, head, ctx->payload_bytes, &p);
    if (rc != STFS_OK) {
        return rc;
    }
    if (p.layer == layer) {
        return STFS_ERR_ALREADY_EXISTS; /* 已经是目标层：不重复改，也不白增世代 */
    }
    p.layer = layer;
    /* 数据层变了是权威性变更：世代号必须递增（10-公共约定 §6）。 */
    p.generation = (p.generation == 0u) ? 1u : (p.generation + 1u);
    jr_prefix_encode(&p, head);
    stfs_st_write_u32le(head + stfs_journal_head_crc_bytes(ctx->payload_bytes),
                        stfs_journal_head_crc(head, ctx->payload_bytes));
    rc = stfs_journal_head_write(ctx, log_cluster, head, ctx->payload_bytes);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out_generation != NULL) {
        *out_generation = p.generation;
    }
    return STFS_OK;
}

/**
 * 翻新成下一代：entry_count 归零 + generation 递增，其余几何原样保留。
 * 只在"条目已满"时真的写盘；不满时不动盘、不做无谓的世代递增（幂等）。
 */
/* 2026-12-20（PROPOSAL §9 Q1 裁定 · 高水位翻新）：用量 ≥ 75% 即允许翻新。
 *   entry_count*4 >= entry_capacity*3 时视为『高水位』：
 *   · 旧口径『只在满（count≥capacity）才翻』把翻新的时点绑在已撞墙之后；
 *   · 驱动 worker 在 75% 调 checkpoint，完成时 50 就翻新，留 25% 余量（不撞 -90）。
 *   · 低于 75% 仍**不写盘**（幂等，空/半满调用零副作用）。
 *   驱动侧同一不等式见 windows-driver/stfs_win.c 的 STFS_WIN_JRN_HW_NUM/DEN（保持同步）。 */
static uint32_t jr_roll_due(const stfs_journal_head_prefix_t *p)
{
    if (p == NULL || p->entry_capacity == 0u) { return 0u; }
    return ((uint64_t)p->entry_count * 4u >= (uint64_t)p->entry_capacity * 3u) ? 1u : 0u;
}

stfs_status_t stfs_journal_head_roll_generation(stfs_journal_context_t *ctx,
                                                stfs_cluster_t log_cluster,
                                                uint64_t *out_generation)
{
    stfs_journal_head_prefix_t p;
    stfs_status_t rc;
    uint8_t *head;

    rc = jr_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->read_only != 0u) {
        return STFS_ERR_READ_ONLY;
    }
    if ((ctx->flags & STFS_JOURNAL_OPEN_NO_ROLL_GENERATION) != 0u) {
        /* C3：关掉翻新 ⇒ 逐字回到旧行为（这里什么都不做，也不写盘）。 */
        return STFS_OK;
    }
    if (ctx->scratch == NULL ||
        ctx->scratch_bytes < STFS_JOURNAL_SCRATCH_BYTES(ctx->payload_bytes)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    head = ctx->scratch + STFS_JOURNAL_SCRATCH_HEAD_OFF;
    rc = stfs_journal_head_read(ctx, log_cluster, head, ctx->payload_bytes, &p);
    if (rc != STFS_OK) {
        return rc;
    }
    if (jr_roll_due(&p) == 0u) {
        /* 未到高水位（<75%）：不翻新（幂等）。 */
        if (out_generation != NULL) {
            *out_generation = p.generation;
        }
        return STFS_OK;
    }
    p.entry_count = 0u;
    /* 世代必须递增：条目区换了一批新条目，世代是它们的权威标识（10-公共约定 §6）。
     * ★2026-12-03：**故意不照抄 patch_layer 那行的写法**——两处逐字相同会让
     *   mutate.py 的 AC-50.5 / AC-50.7 锚点变成"不唯一"而被 SKIP（门禁实测 32/34，漏 2），
     *   等于把两条变异判据悄悄废掉。这里用等价但文本不同的写法，并顺带堵上
     *   "世代回绕到 0"（0 是非法世代）。 */
    p.generation = p.generation + 1u;
    if (p.generation == 0u) {
        p.generation = 1u;
    }
    jr_prefix_encode(&p, head);
    stfs_st_write_u32le(head + stfs_journal_head_crc_bytes(ctx->payload_bytes),
                        stfs_journal_head_crc(head, ctx->payload_bytes));
    rc = stfs_journal_head_write(ctx, log_cluster, head, ctx->payload_bytes);
    if (rc != STFS_OK) {
        return rc;
    }
    ctx->stats.generations_rolled += 1u;
    if (out_generation != NULL) {
        *out_generation = p.generation;
    }
    return STFS_OK;
}
/*
 * 头记录写 = **提交点的唯一实现点**（公开面 `stfs_journal_head_write` 与批量追加共用）。
 *
 * `covered != 0` = 本次提交点的顺序保证**由调用方的屏障承担**：只有 R-b 桥路径
 * （`stfs_journal_wire_meta_commit`）传 1，且还要 open 标志
 * `STFS_JOURNAL_OPEN_CALLER_BARRIER` 同时置位才真的跳过（C1 论证见 journal.h）。
 * 合并的是**屏障**，不是提交点：头簇照写，`entry_count` 与 CRC 照常落盘。
 */
static stfs_status_t jr_head_write_commit(stfs_journal_context_t *ctx,
                                          stfs_cluster_t log_cluster,
                                          const uint8_t *head, uint32_t head_bytes,
                                          uint32_t covered)
{
    stfs_st_io_result_t io;
    stfs_status_t rc;

    rc = jr_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->read_only != 0u) {
        return STFS_ERR_READ_ONLY;
    }
    if (head == NULL || head_bytes != ctx->payload_bytes) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = jr_cluster_ok(log_cluster);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 绝不把一份自己都验证不过的记录写下去（写坏的格式比写失败更糟）。 */
    rc = stfs_journal_head_verify(head, head_bytes);
    if (rc != STFS_OK) {
        return rc;
    }

    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);

    /*
     * B9/T2（与包 40 的提交点同口径）：日志区头记录**就是提交点** ⇒ 默认在它之前
     * 下发一次设备屏障。为什么按"要不要写提交点"判依赖、而不看"本次写没写数据"：
     * 追加失败/重试的路径会复用已经落好的溢出簇，若按它判依赖，屏障就会在"上一趟
     * 屏障失败"时被跳过，提交点反而在没有顺序保证的情况下落盘 —— 正是要堵的窗口。
     *
     * 判据只有"这次要不要写提交点" ⇒ **一次提交一次屏障**，与一次追加几条无关
     * （批量 N 条也只付 1 次）。屏障失败 ⇒ **不写提交点**：如实上抛，绝不
     * "提交了但顺序没保证"。设备无屏障原语 ⇒ `device_barrier = 0`，提交照常成功
     * 但计入 `stats.device_barrier_missing`（可见地降级，**不假装**）。
     * 关法只有一种：`STFS_JOURNAL_OPEN_NO_COMMIT_BARRIER`（显式标志）。
     */
    if (covered != 0u && (ctx->flags & STFS_JOURNAL_OPEN_CALLER_BARRIER) != 0u) {
        /*
         * **合并模式（R-b 路径）**：调用方在桥返回之后、落自己的提交点之前会下发一次
         * **设备级**屏障（40 的 C2，`cow.c:1429`；桥在 `cow.c:1389`），且它与本层
         * **同设备同回调** ⇒ 本次提交点的顺序保证由那一次承担（C1 论证见 journal.h）。
         *
         * 两个计数都**不动**：本层没下发屏障（不计 `commit_barriers`），也不是"设备
         * 没有屏障原语"（不计 `device_barrier_missing`）—— 那是**更晚的一次**。
         * 把这里记成 missing 就把"合并"谎报成"降级"，报告语义会跟着坏。
         */
    } else if ((ctx->flags & STFS_JOURNAL_OPEN_NO_COMMIT_BARRIER) == 0u) {
        stfs_st_flush_result_t barr;

        barr.struct_size = (uint32_t)sizeof(barr);
        barr.shards_written = 0u;
        barr.device_barrier = 0u;
        barr.reserved0 = 0u;
        rc = stfs_st_flush(ctx->storage_handle, 1u, &barr);
        if (rc != STFS_OK) {
            return rc;
        }
        if (barr.device_barrier != 0u) {
            ctx->stats.commit_barriers += 1u;
        } else {
            ctx->stats.device_barrier_missing += 1u;
        }
    }

    return stfs_st_cluster_write(ctx->storage_handle, log_cluster, head, head_bytes,
                                 STFS_ST_PURPOSE_NORMAL, &io);
}

stfs_status_t stfs_journal_head_write(stfs_journal_context_t *ctx,                                      stfs_cluster_t log_cluster,
                                      const uint8_t *head, uint32_t head_bytes)
{
    /* 公开面：**不**走合并 —— 调用方没有"写后补屏障"的约定（见 journal.h）。 */
    return jr_head_write_commit(ctx, log_cluster, head, head_bytes, 0u);
}

/* ==========================================================================
 * 3. 父日志条目：编码 / 解码 / 读 / 追加
 * ========================================================================== */

void stfs_journal_entry_encode(uint8_t out[STFS_JOURNAL_PARENT_ENTRY_BYTES],
                               const stfs_journal_parent_entry_t *entry)
{
    if (out == NULL || entry == NULL) {
        return;
    }
    jr_write_u64le(out + 0u, (uint64_t)entry->child_cluster);
    stfs_st_write_u32le(out + 8u, entry->length_clusters); /* B9：u16→u32（与子区 log_clusters 同宽） */
    out[12] = entry->state;
    out[13] = entry->type;
    out[14] = stfs_journal_entry_check(out); /* 校验字节永远由本函数算，调用方不许自填 */
}

stfs_status_t stfs_journal_entry_decode(const uint8_t in[STFS_JOURNAL_PARENT_ENTRY_BYTES],
                                        stfs_journal_parent_entry_t *out)
{
    stfs_cluster_t child_cluster;
    uint32_t length_clusters;

    if (in == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (in[14] != stfs_journal_entry_check(in)) {
        return STFS_ERR_CORRUPT; /* 条目校验字节不符：这条条目不可信 */
    }
    child_cluster = (stfs_cluster_t)jr_read_u64le(in + 0u);
    length_clusters = stfs_st_read_u32le(in + 8u); /* B9：u32（旧 u16 只能记低 16 位） */
    if (child_cluster == 0u || child_cluster == STFS_ST_CLUSTER_NONE) {
        return STFS_ERR_INVALID_ARG; /* 0 = 无对象哨兵；全 1 = 无簇哨兵 */
    }
    if (length_clusters == 0u) {
        return STFS_ERR_INVALID_ARG; /* 日志区至少 1 簇 */
    }
    if (in[12] > (uint8_t)STFS_JOURNAL_ENTRY_STATE_PENDING_CHANGE) {
        return STFS_ERR_INVALID_ARG;
    }
    if (!stfs_journal_entry_type_valid(in[13])) {
        return STFS_ERR_INVALID_ARG; /* 合法域恰为三值（未设置 / 普通 / 程序） */
    }
    out->child_cluster = child_cluster;
    out->length_clusters = length_clusters;
    out->state = in[12];
    out->type = in[13];
    out->check = in[14];
    return STFS_OK;
}

/**
 * 条目在盘上的位置（**规则的唯一实现点**）。
 *
 * 内联段在头记录里（`entry_area_off + slot × stride`）；
 * 溢出段的第 k 条在"日志区第 1 + k / 每簇条数 簇"的载荷里。
 */
static stfs_status_t jr_entry_locate(const stfs_journal_head_prefix_t *p,
                                     uint32_t slot, uint32_t *out_cluster_index,
                                     uint32_t *out_off)
{
    uint32_t inline_cap;
    uint32_t per_cluster;
    uint32_t k;

    if (slot >= p->entry_capacity) {
        return STFS_ERR_NOT_FOUND;
    }
    inline_cap = STFS_JOURNAL_INLINE_CAPACITY(p->head_bytes, p->entry_area_off,
                                              p->entry_stride);
    if (slot < inline_cap) {
        *out_cluster_index = 0u;
        *out_off = p->entry_area_off + slot * p->entry_stride;
        return STFS_OK;
    }
    per_cluster = STFS_JOURNAL_ENTRIES_PER_CLUSTER(p->head_bytes, p->entry_stride);
    if (per_cluster == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    k = slot - inline_cap;
    *out_cluster_index = 1u + (k / per_cluster);
    *out_off = (k % per_cluster) * p->entry_stride;
    if (*out_cluster_index >= p->entry_area_clusters) {
        return STFS_ERR_CORRUPT; /* 容量字段说有这么一条，边界字段说到不了 */
    }
    return STFS_OK;
}

/** 溢出条目簇的绝对簇号（含溢出保护）。 */
static stfs_status_t jr_spill_cluster(stfs_cluster_t log_cluster, uint32_t index,
                                      stfs_cluster_t *out)
{
    if (index == 0u) {
        return STFS_ERR_CORRUPT;
    }
    /* 全程按 stfs_cluster_t（u64）做溢出检查与加法，哨兵也是全宽的：
     * 夹到 u32 会把 > 4G 的日志区簇号截成一个完全不同的簇（写到别处/读错区）。 */
    if (log_cluster == 0u || log_cluster == STFS_ST_CLUSTER_NONE ||
        (stfs_cluster_t)index >= STFS_ST_CLUSTER_NONE - log_cluster) {
        return STFS_ERR_INVALID_ARG; /* 加和越界或撞上全宽无簇哨兵 */
    }
    *out = log_cluster + (stfs_cluster_t)index;
    return STFS_OK;
}

/** 整段载荷是否全 0（用于"从未写过"的判据）。 */
static int jr_all_zero(const uint8_t *buf, uint32_t len)
{
    uint32_t i;

    for (i = 0u; i < len; i++) {
        if (buf[i] != 0u) {
            return 0;
        }
    }
    return 1;
}

/**
 * 读一个**溢出条目簇**；"从未写过"的簇按包 30 的语义初始化。
 *
 * 包 30 的判据（`storage.h` §7 的部分簇写条目）：**整簇全 0 = 未写入**，
 * 可以借这次写初始化；非 0 且校验不符 = **损坏**，原样上报。
 * 本函数把同一条判据用在读侧，于是"分配器刚给的新簇（零载荷）"与"坏掉的簇"
 * 被分开处置——**绝不重算 CRC 把损坏洗成有效**（那正是 30 拒绝做的事）。
 */
static stfs_status_t jr_read_or_init_cluster(stfs_journal_context_t *ctx,
                                             stfs_cluster_t cluster, uint8_t *buf)
{
    stfs_st_io_result_t io;
    stfs_status_t rc;

    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = stfs_st_cluster_read(ctx->storage_handle, cluster, buf, ctx->payload_bytes,
                              STFS_VERIFY_CRC32C, &io);
    ctx->stats.entry_reads += 1u;
    if (rc == STFS_OK) {
        return STFS_OK;
    }
    /* 校验不过：再按"不看校验"读一遍，只有**全 0**才认定为"从未写过"。 */
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = stfs_st_cluster_read(ctx->storage_handle, cluster, buf, ctx->payload_bytes,
                              STFS_VERIFY_NONE, &io);
    ctx->stats.entry_reads += 1u;
    if (rc != STFS_OK) {
        return rc;
    }
    if (!jr_all_zero(buf, ctx->payload_bytes)) {
        return STFS_ERR_CORRUPT; /* 非全 0 且校验不符：损坏，不做任何"修复" */
    }
    return STFS_OK;
}

stfs_status_t stfs_journal_entry_read(stfs_journal_context_t *ctx,
                                      stfs_cluster_t log_cluster,
                                      const uint8_t *head, uint32_t head_bytes,
                                      uint32_t slot,
                                      stfs_journal_parent_entry_t *out)
{
    stfs_journal_head_prefix_t p;
    stfs_status_t rc;
    uint8_t tmp[STFS_JOURNAL_PARENT_ENTRY_BYTES];
    uint32_t cluster_index = 0u;
    uint32_t off = 0u;

    rc = jr_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (head == NULL || out == NULL || head_bytes != ctx->payload_bytes) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = jr_cluster_ok(log_cluster);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * 头记录由调用方给（通常刚由 head_read 验证过），这里仍再验一遍：本函数是公开
     * 入口，不能假定"调用方一定传的是验证过的缓冲"（长度校验同理）。
     */
    rc = stfs_journal_head_parse(head, head_bytes, &p);
    if (rc != STFS_OK) {
        ctx->stats.head_crc_failures += 1u;
        return rc;
    }
    if (slot >= p.entry_count) {
        return STFS_ERR_NOT_FOUND; /* 未用槽位不算损坏，但也不给数据 */
    }
    rc = jr_entry_locate(&p, slot, &cluster_index, &off);
    if (rc != STFS_OK) {
        return rc;
    }

    if (cluster_index == 0u) {
        /* 内联段：**零额外读**——条目就在这次调用已经拿到的头记录缓冲里。 */
        memcpy(tmp, head + off, (size_t)STFS_JOURNAL_PARENT_ENTRY_BYTES);
    } else {
        stfs_cluster_t spill = 0u;
        uint8_t *buf;

        rc = jr_spill_cluster(log_cluster, cluster_index, &spill);
        if (rc != STFS_OK) {
            return rc;
        }
        if (ctx->scratch == NULL ||
            ctx->scratch_bytes < STFS_JOURNAL_SCRATCH_BYTES(ctx->payload_bytes)) {
            return STFS_ERR_BUFFER_TOO_SMALL;
        }
        buf = ctx->scratch + STFS_JOURNAL_SCRATCH_ENTRY_OFF(ctx->payload_bytes);
        rc = jr_read_or_init_cluster(ctx, spill, buf);
        if (rc != STFS_OK) {
            return rc;
        }
        memcpy(tmp, buf + off, (size_t)STFS_JOURNAL_PARENT_ENTRY_BYTES);
    }

    rc = stfs_journal_entry_decode(tmp, out);
    if (rc != STFS_OK) {
        ctx->stats.entry_check_failures += 1u;
    }
    return rc;
}

/** 把一个溢出条目簇的载荷落盘（批量路径把同簇的多条条目合并成**一次**写）。 */
static stfs_status_t jr_flush_spill(stfs_journal_context_t *ctx, stfs_cluster_t spill,
                                    const uint8_t *buf)
{
    stfs_st_io_result_t io;

    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    return stfs_st_cluster_write(ctx->storage_handle, spill, buf, ctx->payload_bytes,
                                 STFS_ST_PURPOSE_NORMAL, &io);
}

/**
 * 批量追加 `count` 条父日志条目（**一整批 1 次头读 + 1 次头写**，与条数无关）。
 *
 * 与单条追加的语义**逐项一致**：提交点仍是"头记录那一次写"（先把条目字节写进去、
 * 最后才让 `entry_count` 与 CRC 落盘），中断只会留下**不可见**的条目；溢出段仍是
 * 先落盘、后提交。区别只有两处：
 *
 * · **要么整批落位、要么一条不落**：整批放不下时在**任何写之前**返回
 *   `STFS_ERR_JOURNAL_FULL`，调用方不需要（也无法）解释"半批"；
 * · 溢出段按**目标簇**分组（落位随槽位单调，不会回头改已落盘的簇），同一簇的多条
 *   条目合并成一次簇写 ⇒ 逐条追加 N 条要 N 次头读 + N 次头写，批量只要 1 + 1。
 *
 * 写放大口径：单条 = 2 次簇 IO / 15 B 条目 ⇒ ≈546×（只算一次簇 IO 即 273×）；
 * 批量 N 条把同一份头簇 IO 摊到 N 条上 ⇒ 放大按 N 摊薄，而**提交次数仍是 1**。
 */
stfs_status_t stfs_journal_entry_append_batch_covered(stfs_journal_context_t *ctx,
                                                      stfs_cluster_t log_cluster,
                                                      const stfs_journal_parent_entry_t *entry,
                                                      uint32_t count, uint32_t *out_slot,
                                                      uint32_t covered)
{
    stfs_journal_head_prefix_t p;
    stfs_status_t rc;
    uint8_t tmp[STFS_JOURNAL_PARENT_ENTRY_BYTES];
    uint8_t *head;
    uint8_t *buf;
    uint32_t i;
    uint32_t first_slot;
    uint32_t pending_spill = 0u;
    int pending_dirty = 0;

    rc = jr_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    stfs_debug_site = "jr-enter";
    stfs_journal_dbg_root_lo = (unsigned int)log_cluster;
    stfs_journal_dbg_slot = 0xFFFFFFFFu;
    stfs_journal_dbg_cidx = 0xFFFFFFFFu;
    stfs_journal_dbg_spill_lo = 0u;
    if (ctx->read_only != 0u) {
        return STFS_ERR_READ_ONLY;
    }
    if (entry == NULL || out_slot == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (count == 0u) {
        return STFS_ERR_INVALID_ARG; /* 空批不是"成功"：否则"什么都没做"会被记成一次提交 */
    }
    if (ctx->scratch == NULL ||
        ctx->scratch_bytes < STFS_JOURNAL_SCRATCH_BYTES(ctx->payload_bytes)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }

    /*
     * 先把整批编码 + 解码校验一遍（**零设备 IO**）：任何一条不合格都在动盘之前失败。
     * 走一遍解码，把"范围校验"这一份规则复用掉（避免追加端与读取端两套判据漂移）；
     * 解码需要结构体，故用局部副本。
     */
    for (i = 0u; i < count; i++) {
        stfs_journal_parent_entry_t check_entry;

        stfs_journal_entry_encode(tmp, entry + i);
        rc = stfs_journal_entry_decode(tmp, &check_entry);
        if (rc != STFS_OK) {
            return rc;
        }
    }

    head = ctx->scratch + STFS_JOURNAL_SCRATCH_HEAD_OFF;
    buf = ctx->scratch + STFS_JOURNAL_SCRATCH_ENTRY_OFF(ctx->payload_bytes);
    stfs_debug_site = "jr-head-read";
    rc = stfs_journal_head_read(ctx, log_cluster, head, ctx->payload_bytes, &p);
    if (rc != STFS_OK) {
        return rc;
    }
    stfs_debug_site = "jr-head-ok";
    stfs_journal_dbg_entry = (unsigned int)p.entry_count;
    stfs_journal_dbg_cap = (unsigned int)p.entry_capacity;
    stfs_journal_dbg_inline = (unsigned int)STFS_JOURNAL_INLINE_CAPACITY(p.head_bytes, p.entry_area_off, p.entry_stride);
    /*
     * 整批封顶：计数按**整批**推进（单条那一路由下面那一行管）。两处都在**任何写之前**。
     * 只在 count > 1 时生效，是为了让"单条路径的封顶判据**只此一处文字**"（INV-1 的
     * 拒绝点不允许有第二份口径）。
     */
    if (count > 1u &&
        (uint64_t)p.entry_count + (uint64_t)count > (uint64_t)p.entry_capacity) {
        return STFS_ERR_JOURNAL_FULL;
    }
    if (p.entry_count >= p.entry_capacity) {
        /* 容量在建区时就定死了：分配是包 70 的事，本包不偷偷扩容（INV-1）。 */
        return STFS_ERR_JOURNAL_FULL;
    }

    first_slot = p.entry_count;
    for (i = 0u; i < count; i++) {
        uint32_t cluster_index = 0u;
        uint32_t off = 0u;
        stfs_cluster_t spill = 0u;

        stfs_journal_entry_encode(tmp, entry + i);
        stfs_debug_site = "jr-locate";
        stfs_journal_dbg_slot = first_slot + i;
        rc = jr_entry_locate(&p, first_slot + i, &cluster_index, &off);
        if (rc != STFS_OK) {
            /* 容量与边界字段已由 head_parse 对账，这里是"绝不该发生"的兜底（不静默继续）。 */
            return rc;
        }
        stfs_journal_dbg_cidx = cluster_index;
        if (cluster_index == 0u) {
            memcpy(head + off, tmp, (size_t)STFS_JOURNAL_PARENT_ENTRY_BYTES);
            continue;
        }
        stfs_debug_site = "jr-spill";
        rc = jr_spill_cluster(log_cluster, cluster_index, &spill);
        if (rc != STFS_OK) {
            return rc;
        }
        stfs_journal_dbg_spill_lo = (unsigned int)spill;
        if (pending_dirty != 0 && spill != pending_spill) {
            /* 换簇：上一簇先落盘（落位随槽位单调 ⇒ 此后不会再回头改它）。 */
            stfs_debug_site = "jr-flushspill";
            rc = jr_flush_spill(ctx, pending_spill, buf);
            if (rc != STFS_OK) {
                return rc;
            }
            pending_dirty = 0;
        }
        if (pending_dirty == 0) {
            stfs_debug_site = "jr-readspill";
            rc = jr_read_or_init_cluster(ctx, spill, buf);
            if (rc != STFS_OK) {
                return rc;
            }
            pending_spill = spill;
            pending_dirty = 1;
        }
        memcpy(buf + off, tmp, (size_t)STFS_JOURNAL_PARENT_ENTRY_BYTES);
    }
    if (pending_dirty != 0) {
        /* 溢出簇先落盘：此刻头记录里的 entry_count 还没加，这些条目仍不可见。 */
        stfs_debug_site = "jr-flushspill";
        rc = jr_flush_spill(ctx, pending_spill, buf);
        if (rc != STFS_OK) {
            return rc;
        }
    }

    /* 提交点：头记录（含 entry_count 与整体 CRC）落盘——整批一次。 */
    p.entry_count = first_slot + count;
    jr_prefix_encode(&p, head);
    stfs_st_write_u32le(head + stfs_journal_head_crc_bytes(ctx->payload_bytes),
                        stfs_journal_head_crc(head, ctx->payload_bytes));
    /* `covered` 只决定「要不要自己先下发屏障」，头簇照写（见 jr_head_write_commit）。 */
    stfs_debug_site = "jr-head-write";
    rc = jr_head_write_commit(ctx, log_cluster, head, ctx->payload_bytes, covered);
    if (rc != STFS_OK) {
        return rc;
    }
    stfs_debug_site = "jr-done";
    ctx->stats.entry_writes += 1u;
    for (i = 0u; i < count; i++) {
        out_slot[i] = first_slot + i; /* 只有整批提交成功才回填：不存在"半批结果" */
    }
    return STFS_OK;
}

stfs_status_t stfs_journal_entry_append_batch(stfs_journal_context_t *ctx,
                                              stfs_cluster_t log_cluster,
                                              const stfs_journal_parent_entry_t *entry,
                                              uint32_t count, uint32_t *out_slot)
{
    /* 非桥路径（单条 / 整链 / 渗透留痕 / 测试）：covered = 0 ⇒ 与改前逐字相同。 */
    return stfs_journal_entry_append_batch_covered(ctx, log_cluster, entry, count,
                                                   out_slot, 0u);
}

stfs_status_t stfs_journal_entry_append(stfs_journal_context_t *ctx,
                                        stfs_cluster_t log_cluster,
                                        const stfs_journal_parent_entry_t *entry,
                                        uint32_t *out_slot)
{
    /* 单条追加 = 批量追加的退化（`count == 1`）：判断面只有一份，不许有第二份口径。 */
    return stfs_journal_entry_append_batch(ctx, log_cluster, entry, 1u, out_slot);
}

/* 提交点事实的**加性尺寸下限** = 本层真的读的最后一个字段末端。
 *
 * 本层只读 `objects_written`（0 = 无可陈述事实）与 `txn_id`（落载荷链接的两个槽）
 * ⇒ 最远读到 `txn_id` 末字节 = 16。`commit_seq` / `retired_clusters` / `reserved0`
 * 本层**一个字节都不读** ⇒ 下限 < 今天 sizeof（32）：40 的旧头（只到 `txn_id`）
 * 照收，将来再追加的更长的头也照收。这与 40/meta.h 里那句"必须等于 sizeof"
 * 正好相反 —— 那句是矛盾源，已同批改成加性口径。
 * `ctx->struct_size` 仍按**精确等长**判（那是本包自己的状态对象，由 `open` 整份初始化），
 * 两者口径不同不是笔误：跨包**入参**承诺加性，本包**状态对象**是精确自述。
 * **不许**把 `fact->struct_size` 改回 `!= sizeof`。 */
#define STFS_JL_COMMIT_FACT_MIN_BYTES                                           \
    STFS_JOURNAL_OPT_MIN_BYTES(stfs_meta_commit_fact_t, txn_id)

/*
 * R-b：40 提交点 → 本包日志的薄桥（签名即 `stfs_meta_journal_hook_t`，见 journal.h §3c 后的声明）。
 * 只做三件事：两级 `struct_size` 校验、把 40 的事实映射到**载荷链接**的两个槽、
 * 复用既有 `stfs_journal_payload_link_append` 的实现（非零校验与"动盘之前拒绝"都在那一份
 * 实现里），只是把 `covered` 置 1 —— 本函数是唯一"调用方写后还会补屏障"的路径。
 */
stfs_status_t stfs_journal_wire_meta_commit(void *journal, void *user,
                                            const stfs_meta_commit_fact_t *fact,
                                            uint32_t *out_slot)
{
    stfs_journal_context_t *ctx = (stfs_journal_context_t *)journal;
    uint32_t slot = 0xFFFFFFFFu;
    stfs_status_t rc;

    (void)user; /* 上下文已在 `journal` 里；`user` 留给将来的装配层参数，本版不用 */
    if (ctx == NULL || fact == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->struct_size != (uint32_t)sizeof(*ctx) ||
        fact->struct_size < STFS_JL_COMMIT_FACT_MIN_BYTES) {
        return STFS_ERR_INVALID_ARG; /* 版本漂移：两侧不同头 ⇒ 不猜字段偏移 */
    }
    if (out_slot != NULL) {
        *out_slot = 0xFFFFFFFFu;
    }
    /* 只动世代（未写对象）的提交**没有可陈述的事实** ⇒ 不落条目。
     * 这不是静默丢弃：日志的判据是"对象意图"，无对象即无意图。 */
    if (fact->objects_written == 0u) {
        return STFS_OK;
    }
    /* `out_slot` 是**本包追加面的必填参数**（journal.h：NULL ⇒ INVALID_ARG，动盘之前）。
     * 40 的提交点不关心槽位 ⇒ 这里用本地槽位承接，再按调用方意愿回填。 */
    /*
     * `covered = 1`：本函数**只**由 40 的提交点桥调用，而桥的唯一调用点是
     * `cow.c:1389`（阶段 C1b）—— 它返回之后、40 落自己的提交点之前，C2 会下发一次
     * **设备级**屏障（`cow.c:1429`），与本次写下的日志簇同设备同回调 ⇒ 本层不必
     * 自己再来一次（C1 论证见 journal.h）。open 标志没置位时这一位不生效。
     */
    rc = stfs_journal_payload_link_append_covered(ctx, ctx->root_cluster,
                                                  fact->txn_id, fact->objects_written,
                                                  &slot, 1u);
    if (rc == STFS_OK && out_slot != NULL) {
        *out_slot = slot;
    }
    return rc;
}

/* ==========================================================================
 * 3c. 载荷链接条目（本包只认结构：追加 + 回读两个槽，**不解释载荷**）
 * ========================================================================== */

/** 把一对值槽填进一条父条目的固定形状（`state`/`type` 由本包钉死，调用方填不了）。 */
static void jr_link_fill(stfs_journal_parent_entry_t *e, uint64_t value, uint32_t tag)
{
    e->child_cluster = (stfs_cluster_t)value;
    e->length_clusters = tag;
    e->state = (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL;
    e->type = (uint8_t)STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK;
    e->check = 0u; /* 校验字节由 stfs_journal_entry_encode() 现算，调用方不许自填 */
}

stfs_status_t stfs_journal_payload_link_append_covered(stfs_journal_context_t *ctx,
                                                       stfs_cluster_t log_cluster,
                                                       uint64_t value, uint32_t tag,
                                                       uint32_t *out_slot, uint32_t covered)
{
    stfs_journal_parent_entry_t e;

    if (out_slot == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (value == 0u || tag == 0u) {
        return STFS_ERR_INVALID_ARG; /* 两个槽都要有值：0 = "无对象"哨兵 */
    }
    jr_link_fill(&e, value, tag);
    return stfs_journal_entry_append_batch_covered(ctx, log_cluster, &e, 1u, out_slot,
                                                   covered);
}

stfs_status_t stfs_journal_payload_link_append(stfs_journal_context_t *ctx,
                                               stfs_cluster_t log_cluster,
                                               uint64_t value, uint32_t tag,
                                               uint32_t *out_slot)
{
    /* 非桥路径（渗透留痕 / 工具 / 测试）：covered = 0 ⇒ 与改前逐字相同。 */
    return stfs_journal_payload_link_append_covered(ctx, log_cluster, value, tag,
                                                    out_slot, 0u);
}

stfs_status_t stfs_journal_payload_link_append_chain(stfs_journal_context_t *ctx,
                                                     stfs_cluster_t log_cluster,
                                                     const stfs_journal_payload_link_t *links,
                                                     uint32_t count, uint32_t *out_slot)
{
    stfs_journal_parent_entry_t ents[STFS_JOURNAL_PAYLOAD_LINK_MAX_ENTRIES];
    uint32_t i;

    /*
     * 三道护栏都在**动盘之前**：条数为 0/超界、指针为空、链上任一条的某个槽为 0。
     * 栈上数组是定长常量（本包禁用动态分配，见文件头纪律），上界只防"忘传 count"。
     */
    if (links == NULL || out_slot == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (count == 0u || count > (uint32_t)STFS_JOURNAL_PAYLOAD_LINK_MAX_ENTRIES) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < count; i++) {
        if (links[i].value == 0u || links[i].tag == 0u) {
            return STFS_ERR_INVALID_ARG; /* 任何一条不合格 ⇒ 整条链纹丝不动 */
        }
        jr_link_fill(&ents[i], links[i].value, links[i].tag);
    }
    /*
     * 一次提交：整条链同时可见，或一条都不可见（中断只留不可见的溢出条目）。
     *
     * ★★ `out_slot` 是**数组**，长度**必须 = count**（回填 `out_slot[i]`）。
     *   把单个 `uint32_t` 传进来 = 让批量实现往调用方栈上多写 (count-1) 个 u32：
     *   实测 count=5 写穿 16 B，砸掉调用方**返回地址** ⇒ 只在 -O1/-O2 且从**非 main 帧**
     *   调用时崩，-O0 与「从 main 调」都侥幸通过（布局摇奖）。2026-11-13 PURE50 复现的根因。
     */
    return stfs_journal_entry_append_batch(ctx, log_cluster, ents, count, out_slot);
}

/* ══ 裁定 2026-11-12 §1 另半句：空闲向下渗透的**盘上留痕 + 可续做** ══
 *
 * 留痕复用载荷链接条目（value = 批次号、tag = 归还簇数）：一次提交点、要么可见要么不可见。
 * 续做靠**从盘上回读**：max_batch_id 就是"已经渗透到哪一批"，重启/卸载后照它 +1 接着做。
 * 为什么不能只记在内存里：`空闲时做` 的判据是"卸载重进之后还能接着做"，
 * 内存里的进度在断电那一刻就没了 —— 那就等于"没做"。
 */
stfs_status_t stfs_journal_penetrate_note(stfs_journal_context_t *ctx,
                                          stfs_cluster_t log_cluster,
                                          uint64_t batch_id, uint32_t clusters,
                                          uint32_t *out_slot)
{
    /* 两个槽的非零校验、动盘之前拒绝、单次提交 —— 全在既有实现里，本函数不复制第二份口径。 */
    return stfs_journal_payload_link_append(ctx, log_cluster, batch_id, clusters, out_slot);
}

stfs_status_t stfs_journal_penetrate_progress(stfs_journal_context_t *ctx,
                                              stfs_cluster_t log_cluster,
                                              uint8_t *head_scratch, uint32_t head_bytes,
                                              stfs_journal_penetrate_progress_t *out)
{
    stfs_journal_head_prefix_t pre;
    stfs_journal_payload_link_t link;
    uint32_t slot;
    stfs_status_t rc;

    if ((ctx == NULL) || (head_scratch == NULL) || (out == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    rc = stfs_journal_head_read(ctx, log_cluster, head_scratch, head_bytes, &pre);
    if (rc != STFS_OK) {
        return rc;
    }
    out->max_batch_id = 0u;
    out->clusters_total = 0u;
    out->notes = 0u;
    out->gaps = 0u;
    for (slot = 0u; slot < pre.entry_count; slot++) {
        rc = stfs_journal_payload_link_read(ctx, log_cluster, head_scratch, head_bytes,
                                            slot, &link);
        if (rc != STFS_OK) {
            continue;   /* 非链接条目 / 坏槽：**不当成进度**（猜它是进度 = 假凭据） */
        }
        out->notes += 1u;
        out->clusters_total += (uint64_t)link.tag;
        if ((out->max_batch_id != 0u) && (link.value > out->max_batch_id + 1u)) {
            out->gaps += 1u;   /* 断层如实计数，不假装连续 */
        }
        if (link.value > out->max_batch_id) {
            out->max_batch_id = link.value;
        }
    }
    return STFS_OK;
}

stfs_status_t stfs_journal_payload_link_read(stfs_journal_context_t *ctx,
                                             stfs_cluster_t log_cluster,
                                             const uint8_t *head, uint32_t head_bytes,
                                             uint32_t slot,
                                             stfs_journal_payload_link_t *out)
{
    stfs_journal_parent_entry_t e;
    stfs_status_t rc;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_journal_entry_read(ctx, log_cluster, head, head_bytes, slot, &e);
    if (rc != STFS_OK) {
        return rc;
    }
    if (e.type != (uint8_t)STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK) {
        return STFS_ERR_INVALID_ARG; /* 树边不是链接：不替上层猜，也不按值分派 */
    }
    out->value = (uint64_t)e.child_cluster;
    out->tag = e.length_clusters;
    return STFS_OK;
}

/* ==========================================================================
 * 4. 日志树直寻（每层一次头记录读；不扫描、不看日志规模）
 * ========================================================================== */

/** 条目状态是否允许直寻采用（"迁移中/待回收"必须走重放或重试，不能静默跟着走）。 */
static stfs_status_t jr_entry_followable(const stfs_journal_parent_entry_t *e)
{
    if (stfs_journal_entry_is_tree_edge(e->type) == 0) {
        /*
         * B10：载荷链接条目**不是树边**。直寻的契约是"这个槽位下探到一个子文件夹"，
         * 而链接条目的 `child_cluster` 是**值槽**——跟着走就是拿一个任意值当簇号去读，
         * 读到的头记录再碰巧自洽就会**张冠李戴**。这里如实报"这个槽位没有可下探的子区"。
         */
        return STFS_ERR_NOT_FOUND;
    }
    if (e->state == STFS_JOURNAL_ENTRY_STATE_MIGRATING) {
        return STFS_ERR_RECOVERY_REQUIRED; /* 迁移中：位置正在变，直寻不采用 */
    }
    if (e->state == STFS_JOURNAL_ENTRY_STATE_RECLAIM_PENDING) {
        return STFS_ERR_NOT_FOUND; /* 待回收：子树已删 */
    }
    return STFS_OK;
}

stfs_status_t stfs_journal_locate(stfs_journal_context_t *ctx,
                                  const stfs_journal_step_t *steps, uint32_t count,
                                  stfs_journal_location_t *out)
{
    stfs_journal_location_t loc;
    stfs_journal_head_prefix_t parent;
    stfs_journal_head_prefix_t child;
    stfs_status_t rc;
    uint8_t *head;
    stfs_cluster_t cur;
    uint64_t head_reads_before;
    uint64_t entry_reads_before;
    uint32_t i;

    rc = jr_ctx_usable(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out == NULL || (count != 0u && steps == NULL)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->scratch == NULL ||
        ctx->scratch_bytes < STFS_JOURNAL_SCRATCH_BYTES(ctx->payload_bytes)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    head = ctx->scratch + STFS_JOURNAL_SCRATCH_HEAD_OFF;
    head_reads_before = ctx->stats.head_reads;
    entry_reads_before = ctx->stats.entry_reads;

    /* 起点：根日志区（装载时取自总账；簇 0 与全 1 都是非法起点）。 */
    cur = ctx->root_cluster;
    rc = jr_cluster_ok(cur);
    if (rc != STFS_OK) {
        return STFS_ERR_RECOVERY_REQUIRED; /* 没有根就没有日志树：如实报"需恢复" */
    }
    rc = stfs_journal_head_read(ctx, cur, head, ctx->payload_bytes, &parent);
    if (rc != STFS_OK) {
        return rc;
    }

    for (i = 0u; i < count; i++) {
        stfs_journal_parent_entry_t e;

        /* 父头记录已在手 ⇒ 内联条目零额外读；溢出条目才 +1 次簇读。 */
        rc = stfs_journal_entry_read(ctx, cur, head, ctx->payload_bytes, steps[i].slot, &e);
        if (rc != STFS_OK) {
            return rc;
        }
        rc = jr_entry_followable(&e);
        if (rc != STFS_OK) {
            return rc;
        }

        rc = stfs_journal_head_read(ctx, e.child_cluster, head, ctx->payload_bytes, &child);
        if (rc != STFS_OK) {
            return rc;
        }
        /*
         * 结构链自校验（**无条件**执行，调用方无法关掉）：子头记录自述的父身份必须与
         * "我跟着哪条条目来的"相符，且父侧记的日志区大小必须等于子侧自述的大小。
         * 三者不符即 `CORRUPT`——这是"直寻"敢不做全树扫描的底气。
         */
        if (child.parent_folder_id != parent.folder_id) {
            ctx->stats.head_crc_failures += 1u;
            return STFS_ERR_CORRUPT;
        }
        if (child.parent_slot != steps[i].slot) {
            ctx->stats.head_crc_failures += 1u;
            return STFS_ERR_CORRUPT;
        }
        if ((uint32_t)e.length_clusters != child.log_clusters) {
            ctx->stats.head_crc_failures += 1u;
            return STFS_ERR_CORRUPT;
        }
        if (steps[i].expect_folder_id != 0u &&
            child.folder_id != steps[i].expect_folder_id) {
            return STFS_ERR_NOT_FOUND; /* 目录项指向的文件夹与日志区不是同一个 */
        }

        parent = child;
        cur = e.child_cluster;
    }

    memset(&loc, 0, sizeof(loc));
    loc.struct_size = (uint32_t)sizeof(loc);
    loc.depth = count;
    loc.folder_id = parent.folder_id;
    loc.layer = parent.layer;
    loc.log_cluster = cur;
    loc.log_clusters = parent.log_clusters;
    loc.entry_count = parent.entry_count;
    loc.head_reads = (uint32_t)(ctx->stats.head_reads - head_reads_before);
    loc.entry_reads = (uint32_t)(ctx->stats.entry_reads - entry_reads_before);
    loc.spill_levels = loc.entry_reads; /* 溢出条目读与"走过溢出的层数"一一对应 */
    loc.generation = parent.generation;

    ctx->stats.locates += 1u;
    ctx->stats.located_steps += (uint64_t)count;
    *out = loc;
    return STFS_OK;
}
