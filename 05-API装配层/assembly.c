/*
 * assembly.c — 包 05（API 装配层）· 批 E1 切片 1：装配点 + 两支入口
 * ============================================================================
 * 对应铁则：`10-公共约定.md` §17（上边有的下边就得对的上；下边需要的上边就得有提供）。
 *
 * 本切片只落**装配点**：
 *   - `stfs_query_interface`：ABI 校验（major 必须等、minor 不得高于本库）+ 返回 `const` 表；
 *     失败时**不写 `*out`**（调用方的指针保持原值，便于定位）。
 *   - `stfs_library_info`：填 `sizeof` 后的 9 个字段；能力位**如实为 0**（能力由核心包声明，
 *     装配层不冒充）。
 *   - 装配表：唯一全局、`const`。**未装配的成员不写初始化器 ⇒ 保持 `NULL`**——这是**显式**的
 *     "未装配"，逐条登记在 `verify/api-coverage.md`，并由 `test/test_assembly.c` 断言，
 *     不许悄悄变成"可用"。
 *
 * 纪律：无宿主头、无分配、无 libc ⇒ 可 freestanding 编译（与 A0 同风格）。
 */

#include "stfs_api_assembly.h"
#include "footprint_internal.h"
#include "safepath.h"   /* 包 20 的公开面：L4 安全路径表（`stfs_sp_get_safepath_v1`） */
#include "meta.h"
#include "journal.h"
#include "stfs_block_alloc.h"
#include "stfs_translate.h"  /* 包 80 的公开面：per-volume 热缓存/世代映射（aux 区） */
#include "d0_format.h"       /* 包 40 的公开面：卷/文件/事务/快照/子卷/主体（本批接 6 条） */
#include "stfs_api_assembly_internal.h"  /* 包内 SPI：E3 整理执行面的阻塞项诊断（2026-11-13） */

/* --- E1-2c 适配器：只差一个 `out` 的 40 面 ---------------------------------
 * 三个成员的**参数与返回值类型**与 40 的实现面差一个"结果结构出参"：
 *   `volume_flush`   ← `stfs_meta_volume_flush(volume, sync, out)`
 *   `snapshot_create`← `stfs_meta_snapshot_create(..., out_id, out)`
 *   `subvol_create`  ← `stfs_meta_subvol_create(..., out_id, out)`
 * 适配层**只做转译**：`out` 结构在本层按值接收即弃（API 的对应成员不承诺这些附加字段；
 * 需要时再按 MINOR 追加到 API 的选项/结果结构，而不是这里偷偷扩语义）。
 * 零可变状态：`out` 是**局部**变量 ⇒ 本层仍无文件作用域可变对象。
 * 有牙（见 test）：坏句柄经适配器调到 40 的校验，必须返回**非** `STFS_OK`。
 */

static stfs_status_t ea_snapshot_create(stfs_handle_t volume, const char *name,
                                        stfs_subvol_id_t subvol, uint32_t writable,
                                        stfs_snapshot_id_t parent,
                                        stfs_snapshot_id_t *out_id)
{
    stfs_meta_snapshot_result_t r;
    return stfs_meta_snapshot_create(volume, name, subvol, writable, parent, out_id, &r);
}

static stfs_status_t ea_subvol_create(stfs_handle_t volume, const char *name,
                                      stfs_subvol_id_t parent,
                                      stfs_subvol_id_t *out_id)
{
    stfs_meta_subvol_result_t r;
    return stfs_meta_subvol_create(volume, name, parent, out_id, &r);
}
/* --- E2-B' 适配器：subject_* 两条（与 40 的实现面差一个参数）-------------------
 *   `subject_freeze`   ← `stfs_meta_subject_freeze(volume, subject, target)`
 *                        40 的实现**明确接受 `target == NULL`**（"冻结但不指定转换目标"），
 *                        故 API 的三参形态直接传 NULL（零语义发明）。
 *   `subject_handover` ← `stfs_meta_subject_handover(volume, subject, target, out)`
 *                        结果结构在本层按值接收即弃（与 E1-2c 同一手法）。
 * 有牙：坏句柄经适配器打到 40 的校验，必须返回非 STFS_OK（见 test）。
 */
static stfs_status_t ea_subject_freeze(stfs_handle_t volume, const stfs_subject_t *subject)
{
    return stfs_meta_subject_freeze(volume, subject, NULL);
}

/* --- E2：两条薄适配器（与 40 的实现面差一个结果结构）--------------------------
 *   `volume_flush`     ← `stfs_meta_volume_flush(volume, sync, out)`
 *   `subject_handover` ← `stfs_meta_subject_handover(volume, subject, target, out)`
 * 结果结构在本层按值接收即弃（API 对应成员不承诺这些附加字段；需要时按 MINOR 追加）。
 */
static stfs_status_t ea_volume_flush(stfs_handle_t volume, uint32_t sync)
{
    stfs_st_flush_result_t r;
    return stfs_meta_volume_flush(volume, sync, &r);
}

/*
 * `flush_ex`（v1.10.0 出参形态）：**必须逐字段搬**，不许按位直传。
 *
 * 为什么（2026-11-12 实测）：两个结构**都是 24 字节**，但 `device_barrier`
 * 一个是 `uint64_t`、一个是 `uint32_t`（30 侧另有 `reserved0` 补位）⇒
 * `SAME_SIZE` 断言会**全绿**，而按位直传会把 `device_barrier` 的 1 读成 `1 + (reserved0<<32)`。
 * 这正是"同尺寸 ≠ 同布局"那条铁则的实例。
 *
 * `bytes_flushed` 现在**有生产者**（30 的 AC-30.19 三段判据：脏片 ⇒ == shards*1024 且 shards>0；
 * 紧接再 flush ⇒ 0/0 且非错误；写穿路径之后 ⇒ 仍 0）⇒ 这里 1:1 搬，不再恒 0。
 */
static stfs_status_t ea_flush_ex(stfs_handle_t volume, uint32_t sync,
                                 stfs_flush_result_t *out)
{
    stfs_st_flush_result_t r;
    stfs_status_t rc;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != (uint32_t)sizeof(*out)) {
        /* fail-closed：调用方没给对 struct_size ⇒ 不写（宁可拒，也不按错的布局写） */
        return STFS_ERR_INVALID_ARG;
    }
    r.struct_size = (uint32_t)sizeof(r);
    rc = stfs_meta_volume_flush(volume, sync, &r);
    if (rc != STFS_OK) {
        return rc;
    }
    out->shards_written = r.shards_written;
    out->device_barrier = (uint64_t)r.device_barrier;   /* u32 → u64 零扩展 */
    out->bytes_flushed  = r.bytes_flushed;
    return STFS_OK;
}

/*
 * `volume_identify`（轻量卷识别）：**不建卷上下文**。
 *
 * 实测（2026-11-12 读 `40/ledger.c:1829-1960`）：`stfs_meta_identify_probe()` **只用两样东西** ——
 * `st->safe`（传给 20 的 `sector_read`）与 `st->partition_sectors`（填 `out->total_sectors`）。
 * 它**不碰** geometry / cluster_scratch（内部用自己的 `sec[512]` 栈缓冲）⇒
 * 本层可以只填这两样就调它，**不需要任何动态分配**（INV-2），也不需要改 API 签名。
 *
 * ⚠️ 我曾把这条判成"API 签名缺 ctx_storage"（阻塞）——**判错了**，因为没读实现的字段用法。
 * 教训：判"契约缺东西"之前，先读实现**到底用了哪些字段**。
 */
static stfs_status_t ea_volume_identify(const void *device_desc, uint32_t device_desc_size,
                                        uint32_t timeout_ms,
                                        stfs_volume_identity_t *out)
{
    stfs_st_context_t st;
    stfs_sp_device_t *dev;
    uint64_t sectors = 0u;

    if (device_desc == NULL || out == NULL ||
        device_desc_size < (uint32_t)sizeof(stfs_sp_device_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    dev = (stfs_sp_device_t *)(uintptr_t)device_desc;
    if (dev->read_sectors == NULL) {
        return STFS_ERR_INVALID_ARG;   /* 没有读后端 ⇒ 什么也判不了（不猜） */
    }
    /* 只填 identify_probe 真正用到的两项；其余保持 0（它不读） */
    (void)memset(&st, 0, sizeof(st));
    st.struct_size    = (uint32_t)sizeof(st);
    st.safe.struct_size = (uint32_t)sizeof(st.safe);
    st.safe.device    = (stfs_handle_t)(uintptr_t)dev;
    /*
     * cluster_size 必须给一个**合法的引导值**（4096/16384/65536 之一）。
     * 原来这里写 0，注释说「identify 按扇区读，不需要簇大小」——**判错了**：
     * `safepath.c:92-96` 的 `stfs_sp_validate_ctx()` 对 cluster_size 无条件校验，
     * 0 直接 `STFS_ERR_INVALID_ARG` ⇒ sector_read 一次都没发生 ⇒ identify_probe
     * 读到全 0 魔数 ⇒ 回 OK + is_stfs=0 ⇒ mount 报 -EINVAL（2026-11-14 真机实测）。
     * 值与 `ledger.c:1827` 开卷前的引导值同一口径（总账 read 到真值后再回填）。
     */
    st.safe.cluster_size = STFS_STORAGE_DEFAULT_CLUSTER_SIZE;
    st.safe.io_timeout_ms = (timeout_ms != 0u) ? timeout_ms : STFS_SAFEPATH_IO_TIMEOUT_MS;
    st.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    if (dev->capacity_sectors != NULL &&
        dev->capacity_sectors(dev, &sectors) == STFS_OK) {
        st.partition_sectors = sectors;   /* 探测不到就留 0（identify_probe 会如实填 0，不编） */
    }
    return stfs_meta_identify_probe(&st, out);
}

/*
 * `discard`（S2 / TRIM）：API 收**扇区**范围，30 的实现也收扇区，但两个结果结构**不是同义**：
 *
 * | API | 30 | 注意 |
 * | :--- | :--- | :--- |
 * | `ranges_done` | `runs` | 直接搬 |
 * | `sectors_discarded` | `sectors` | 直接搬 |
 * | `sectors_skipped` | `skipped` | **单位不同**：30 报的是被跳过的**簇数** ⇒ 必须 × `cluster_sectors` |
 * | `unsupported` | `supported` | **极性相反**：30 的 1 = 支持，API 的 1 = 不支持 ⇒ 取反 |
 *
 * `cluster_sectors` 从 40 的上下文取（`stfs_meta_ctx_of(volume)->storage.cluster_sectors`，
 * 30 在 open 时算好）—— **不自己换算**（簇↔扇区只有 30 一个实现点）。
 */
static stfs_status_t ea_discard(stfs_handle_t volume,
                                const stfs_discard_options_t *opts,
                                stfs_discard_result_t *out)
{
    stfs_meta_context_t *ctx;
    stfs_status_t rc = STFS_OK;
    uint32_t i;

    if (opts == NULL || out == NULL || opts->ranges == NULL || opts->range_count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_INVALID_ARG;   /* fail-closed：不按错的布局写 */
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->storage_handle == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_HANDLE;   /* 不猜一个存储句柄去擦盘 */
    }
    out->ranges_done      = 0u;
    out->sectors_discarded = 0u;
    out->sectors_skipped   = 0u;
    out->unsupported       = 0u;
    for (i = 0u; i < opts->range_count; i++) {
        stfs_st_discard_result_t r;
        uint64_t skipped_sectors;

        r.struct_size = (uint32_t)sizeof(r);
        rc = stfs_st_discard_range(ctx->storage_handle,
                                   opts->ranges[i].start_lba,
                                   opts->ranges[i].sector_count, &r);
        if (rc != STFS_OK) {
            return rc;   /* 如实上浮；已做的部分留在 out 里（调用方可判"做了几段"） */
        }
        skipped_sectors = r.skipped * ctx->storage.cluster_sectors;
        out->ranges_done      += r.runs;
        out->sectors_discarded += r.sectors;
        out->sectors_skipped   += skipped_sectors;
        if (r.supported == 0u) {
            out->unsupported = 1u;   /* 极性相反：30 的 supported=1 支持 / API 的 unsupported=1 不支持 */
        }
    }
    return STFS_OK;
}

/*
 * `dir_remove_subject`（R13 按主体删除）：API 只有 3 参（`flags` 保留必须 0），
 * 40 的实现是 6 参（`recursive` / `mark_only` / 两个出参）。
 * 口径（lib-40 2026-11-12 对照表）：`flags != 0` ⇒ `INVALID_ARG`（API 现在只定义了 0）；
 * `flags == 0` ⇒ 传 `recursive=0, mark_only=0`，两个出参 NULL（驱动实测从不读 `affected`）。
 */
static stfs_status_t ea_dir_remove_subject(stfs_handle_t volume,
                                           const stfs_subject_t *subject,
                                           uint32_t flags)
{
    if (flags != 0u) {
        return STFS_ERR_INVALID_ARG;   /* 保留位非 0 ⇒ 不猜语义 */
    }
    return stfs_meta_dir_remove_subject(volume, subject, 0u, 0u, NULL, NULL);
}

/* --- alloc_walk（`STFS_OP_ALLOC_WALK` 的唯一数据源）-------------------------------
 * 缺口台账更正：`verify/api-coverage-baseline.txt` 原记两条理由，**第 ② 条已不成立**
 * （2026-11-12 现场核实）：40 早已提供 `stfs_meta_alloc_walk_ex`（带
 * `stfs_meta_used_extent_owner_t`，字段来源是主体行的 `{kind,a,b,gen}`，见 `meta.h`
 * 该结构头注释逐条列明）⇒ `owner_file/owner_folder/owner_generation` **有真生产者**。
 * 剩下**唯一真实**的语义差 = `kind`：
 *   · 40 的 `stfs_meta_used_extent_kind_t` = **对象角色**（RESERVED/TABLE_ROOT/…/PACK，0..8）
 *   · API 的 `STFS_ALLOC_KIND_*` = **簇状态**（FREE/USED/RESERVED/DELAYED/HELD/BAD）
 * 直传会把「保留区」报成 `FREE`，而本面正是 P0 闸（alloc-truth）的数据源 ⇒ 必须逐值映射，
 * **未知角色一律 fail-closed 返回错误**（绝不降级成 USED/FREE —— 那是"看起来对"的谎）。
 *
 * 分页：API 的 max_entries 限**条目数**，40 的 max_extents 限**项数**（一个主体行可带
 * 多段数据）。★ 2026-11-12 更正（此前我写错了机理，实测后改）：40 的
 * led_walk_paged_core 在 max_extents 到了之后**不会从一项中间截断**，而是**超出**
 * max_extents 最多一项的 extent 数才停（meta.h 该参数注释原文：「一页可能超出该值最多
 * 一个项的 extent 数」）。⇒ 照抄 max_extents = max_entries 的真实风险**不是漏报，而是
 * 越界写调用方数组**（页满时再多发最多一项的条数）。
 * 所以本层**不用** max_extents 分页（传 0 = 不限），改由**回调自己**按 cap 拒绝；
 * 40 在回调拒绝时把续扫点记成「本项内已发条数」（w.seen）⇒ 重来既不重复也不丢。
 * 这是 40 的既有契约，本层只是用它（**不自己编游标**）。
 * 牙：tools/api_write_probe.c 的「③ 分页等价性」（max_entries=1 连续续扫的序列必须与
 * 一次走完**逐条逐字段**相同；变异体实测过：把这里改成 max_extents 后条目数不变但页数
 * 7→8，说明 40 是「超出」而不是「截断」——这条更正就是那么发现的）。
 *
 * 聚合计数：`aggregates_valid` **全 0**、四个计数**全 0**。逐条理由：
 *   · `used` 不能由本面算：40 的 `stats.clusters` 头注释明确「**含重叠，不是去重后的已用
 *     簇数**」（快照与活卷共用旧对象、pack 成员共用 32 簇容器），设计裁定不得当
 *     `used_clusters` 用；
 *   · `free`/`delayed` 是包 70 的状态，40 不持有；
 *   · `total` 虽可由 `stfs_meta_alloc_capacity_clusters` 取，但 `aggregates_valid` 的 bit0
 *     同时覆盖 total 与 used ⇒ 半个有效不能置位，按契约「填不出的位必须置 0 且计数置 0」。
 *
 * flags：40 不逐对象暴露「内核文件」身份 ⇒ 可引导卷上**全条**置 `NOT_MOVABLE`（与 40 的
 * INV-6 同向：`stfs_meta_defrag_gate` 在该卷上强制 `allow_kernel_file_move = 0`）。这样执行
 * 侧在可引导卷上**不动任何东西**（安全侧）。`KERNEL_FILE`/`BOOTABLE_OBJECT` 保持 0，此处
 * 写明：**0 表示「本层未判定」，不表示「已确认不是内核文件」**。
 */
typedef struct ea_walk_ctx {
    stfs_alloc_entry_t *arr;
    uint32_t            cap;
    uint32_t            n;
    uint32_t            bootable;
} ea_walk_ctx_t;

/** 40 角色 → API 簇状态；返回 0 = 未知角色（调用方必须 fail-closed）。 */
static uint32_t ea_walk_kind_of(uint32_t role)
{
    switch (role) {
    case STFS_META_USED_RESERVED:       return STFS_ALLOC_KIND_RESERVED; /* ★ 绝不能落到 FREE */
    case STFS_META_USED_TABLE_ROOT:
    case STFS_META_USED_TABLE_SHARD:
    case STFS_META_USED_SUBJECT_OBJECT:
    case STFS_META_USED_SNAPSHOT_ROOT:
    case STFS_META_USED_SUBVOL_ROOT:
    case STFS_META_USED_FILE_MAP:
    case STFS_META_USED_FILE_DATA:
    case STFS_META_USED_PACK:           return STFS_ALLOC_KIND_USED;
    default:                            return 0u;                       /* 未知 ⇒ 不猜 */
    }
}

static stfs_status_t ea_walk_entry(void *cookie, stfs_cluster_t first, uint32_t count,
                                   const stfs_meta_used_extent_owner_t *owner)
{
    ea_walk_ctx_t *w = (ea_walk_ctx_t *)cookie;
    stfs_alloc_entry_t *e;
    uint32_t role;
    uint32_t kind;

    if (w == NULL || owner == NULL) {
        return STFS_ERR_INVALID_ARG;   /* ex 变体必须带 owner；没有就是不按契约来 */
    }
    if (w->n >= w->cap) {
        /* 页满：**不是错误**。40 据此把续扫点记成「本项内已发条数」，重来不重不漏。 */
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    role = owner->kind;
    kind = ea_walk_kind_of(role);
    if (kind == 0u) {
        /* 未知角色 = 两侧对该枚举的取值集合不一致（ABI 漂移）。宁可整页失败，
         * 也不报一个「看起来对」的状态 —— 本面是 P0 闸的数据源。 */
        return STFS_ERR_ABI_MISMATCH;
    }
    e = &w->arr[w->n];
    memset(e, 0, sizeof(*e));
    e->struct_size   = (uint32_t)sizeof(*e);
    e->kind          = kind;
    e->first_cluster = first;
    e->cluster_count = (uint64_t)count;
    /* owner 三字段的来源是主体行 {kind,a,b,gen}（见 meta.h 该结构头注释）：
     * FILE ⇒ a = FileId；FOLDER_LOG ⇒ a = FolderId；其余角色 a/b/gen 全 0 = 无 owner。 */
    if (owner->subject.kind == (uint32_t)STFS_SUBJECT_FILE) {
        e->owner_file = (stfs_file_id_t)owner->subject.a;
    } else if (owner->subject.kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG) {
        e->owner_folder = (stfs_folder_id_t)owner->subject.a;
    }
    e->owner_generation  = (stfs_gen_t)owner->subject.gen;
    e->owner_log_cluster = owner->owner_log_cluster;  /* 40 恒 0（日志区归 50）⇒ 如实透传 */
    if (role == (uint32_t)STFS_META_USED_PACK) {
        e->flags |= STFS_ALLOC_FLAG_PACK_SHARED;      /* 回收必须走 B10 */
    }
    if (role == (uint32_t)STFS_META_USED_TABLE_ROOT ||
        role == (uint32_t)STFS_META_USED_SNAPSHOT_ROOT ||
        role == (uint32_t)STFS_META_USED_SUBVOL_ROOT) {
        e->flags |= STFS_ALLOC_FLAG_NOT_MOVABLE;
    }
    if (w->bootable != 0u) {
        e->flags |= STFS_ALLOC_FLAG_NOT_MOVABLE;      /* 见头注释：可引导卷一律不动 */
    }
    w->n++;
    return STFS_OK;
}

static stfs_status_t ea_alloc_walk(stfs_handle_t volume,
                                   const stfs_alloc_walk_options_t *opts,
                                   stfs_alloc_walk_result_t *out)
{
    stfs_meta_context_t *ctx;
    stfs_meta_used_extent_stats_t st;
    ea_walk_ctx_t w;
    stfs_status_t rc;
    uint64_t next = 0u;

    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_INVALID_ARG;   /* fail-closed：不按错的布局写 */
    }
    if (opts->entry_size != (uint32_t)sizeof(stfs_alloc_entry_t)) {
        return STFS_ERR_INVALID_ARG;   /* 条目布局不符 ⇒ 绝不按自己的布局写调用方内存 */
    }
    if (opts->max_entries == 0u || opts->entries == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((opts->flags & ~1u) != 0u) {
        return STFS_ERR_INVALID_ARG;   /* 只定义了 bit0（只发非空闲）；其余不猜 */
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    w.arr      = (stfs_alloc_entry_t *)opts->entries;
    w.cap      = opts->max_entries;
    w.n        = 0u;
    w.bootable = ((ctx->ledger.vol_attrs & STFS_VOLATTR_BOOTABLE) != 0u) ? 1u : 0u;

    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    rc = stfs_meta_alloc_walk_ex(volume, opts->cursor, ea_walk_entry, &w,
                                 0u /* 分页由回调按 cap 做，见头注释：照抄 max_extents 会越界写 */, &st, &next);
    if (rc != STFS_OK && rc != STFS_ERR_BUFFER_TOO_SMALL) {
        return rc;                     /* 真错误如实上浮（已填条目留在数组里，调用方可判「发了几条」） */
    }
    if (rc == STFS_ERR_BUFFER_TOO_SMALL && w.n < w.cap) {
        return rc;                     /* 数组没满却报满 ⇒ 不是本层的「页满」，不掩盖 */
    }
    out->entry_count      = w.n;
    out->next_cursor      = next;
    out->incomplete       = st.incomplete;
    out->skipped_ranges   = st.skipped_ranges;
    out->aggregates_valid = 0u;        /* 见头注释：四个计数一个都不可信 ⇒ 全 0 */
    out->total_clusters   = 0u;
    out->free_clusters    = 0u;
    out->used_clusters    = 0u;
    out->delayed_clusters = 0u;
    return STFS_OK;
}

static stfs_status_t ea_subject_handover(stfs_handle_t volume, const stfs_subject_t *subject,
                                         const stfs_subject_t *target)
{
    stfs_meta_handover_result_t r;
    return stfs_meta_subject_handover(volume, subject, target, &r);
}

/* --- C5：写路径宿主分配回调通道（API v1.6.0 / MINOR）--------------------------
 * 缺口：40 的 `mctx.host` 三回调是**写路径唯一出口**，而经**公开 API** 打开卷的消费者
 * 此前无处提供它们 ⇒ 只能读、不能写。本层把 API 通道转成 40 的回调面：
 *   - `host_alloc == NULL` ⇒ 只读挂载（合法：不给分配器就没有写路径）；
 *   - 给了但**不完整**（缺 alloc/free）或 `struct_size` 不足 ⇒ `INVALID_ARG`
 *     （**fail-closed**：绝不静默降级成只读）；
 *   - 适配器存**调用方存储的尾部**（零全局、零分配；沿用"存储由调用方给"）。
 * 纪律：本层**不自建分配器**（分配器唯一所有者是包 70）。 */
typedef struct ea_host_alloc_ctx {
    const stfs_host_alloc_fns_t *fns;
    /* aux（80 的 per-volume 实例）是否已 bind：0 = 未启用，1 = 已绑。
     * 为什么记在这里而不是"看指针非 NULL"：调用方可能只给了主区（aux 不启用），
     * 那时读 aux 区就是**越界读**；必须有一个显式的"有没有"位，不能靠猜。 */
    uint32_t                     tl_state;
} ea_host_alloc_ctx_t;

/* 05 的挂载上下文布局（**顺序即 ABI**，只有这里能定义）：
 *   [0, EA_MAIN_BYTES)                    40 的挂载上下文 + 宿主分配通道适配器
 *   [EA_MAIN_BYTES, +EA_AUX_BYTES)        80 的 per-volume 实例（aux 区）
 * 为什么 aux 必须是**同一块调用方内存的相邻一段**：40 的上下文与 80 的实例生命周期
 * 必须同开同关（否则会出现"卷关了、缓存还活着"的悬垂）。相邻一段是唯一不需要额外
 * 约定的形态；分两块就要在两处之间维护指针与所有权，那是第二套语义。
 * 不满足 ⇒ aux **不启用**（如实降级，subject_invalidate 返回 NOT_SUPPORTED），
 * **不**动态分配（本包零全局、零分配）。 */
#define EA_MAIN_BYTES ((uint32_t)(sizeof(stfs_meta_context_t) + sizeof(ea_host_alloc_ctx_t)))
#define EA_AUX_BYTES  ((uint32_t)STFS_TL_VOLUME_BYTES)

static stfs_status_t ea_ha_alloc(void *cookie, uint32_t count, uint32_t purpose,
                                 stfs_cluster_t *out_cluster)
{
    const stfs_host_alloc_fns_t *f = ((ea_host_alloc_ctx_t *)cookie)->fns;
    return f->alloc_clusters(f->cookie, count, purpose, out_cluster);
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

/* --- API v1.3.0（MINOR）适配：per-volume 上下文存储 + 带卷的事务形态 -------------
 * `volume_open`：40 的挂载上下文是**调用方提供内存**的；v1.3.0 在选项结构**尾部追加**了
 * `ctx_storage`/`ctx_size` ⇒ 本层把存储转交 40，自身**零全局、零分配**（不足即拒）。
 * `txn_commit_ex`：40 的实现面多一个 `out` 结果结构 ⇒ 薄适配器（按值接收即弃）。
 * `txn_abort_ex` ：与 40 的 `stfs_meta_txn_abort` **签名逐字一致** ⇒ 直接别名（见表内）。
 */
/* C5：通道**校验+装载**独立成可直测入口（`ea_volume_open` 与单元测试共用同一份判据，
 * 不复制逻辑）。`ctx` 是调用方给的挂载上下文（声明尺寸 `ctx_size`；适配器落其尾部）。
 * `fns == NULL` ⇒ 不装载、返回 OK（只读挂载合法）；不完整/尺寸不足 ⇒ INVALID_ARG（fail-closed）。
 * 形参用 `void *`：本包**只 include stfs.h**，不得依赖 40 的类型（分层/进程边界约定）。 */
uint32_t stfs_ea_main_bytes(void)
{
    return EA_MAIN_BYTES;
}

uint32_t stfs_ea_aux_bytes(void)
{
    return EA_AUX_BYTES;
}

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
        return STFS_OK;   /* 不给通道 ⇒ 只读挂载（合法，且**不改存储**） */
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
    if (fns->struct_size >= (uint32_t)sizeof(stfs_host_alloc_fns_t)) {
        mctx->host.space_used   = ea_ha_space_used;
        mctx->host.query_states = ea_ha_query_states;
    }
    return STFS_OK;
}

/* --- aux 区（80 的 per-volume 实例）的两个回调 -------------------------------
 * 80 的 hot path 要这两个非 NULL 回调才肯 bind（「没有直读通道就不叫热路径」）。
 * 本层给的是**诚实的不可用实现**，不是「看起来能用」的桩：
 *   · module_locate：主体 → 位置。**恒 NOT_FOUND** —— 05 现在没有 90 的 program
 *     folder 表，也没有「主体 → 位置」的映射。80 会**原样透传**这个码，不会猜位置、
 *     不会填缓存。等 90 的表接上，替换点**只有这一处**。
 *   · block_read：按位置读一块元数据。location 只能由 module_locate 产出，而它恒
 *     NOT_FOUND ⇒ 这个回调**永远到不了**。所以返回 NOT_SUPPORTED，而不是编一个
 *     「看起来能读」的实现 —— 编出来的东西总有一天会被真正调用，然后给出错数据。 */
static stfs_status_t ea_tl_module_locate(void *ctx, const stfs_subject_t *subject,
                                         uint64_t *out_location)
{
    (void)ctx;
    (void)subject;
    (void)out_location;      /* 失败时不写：80 只在 STFS_OK 时读它 */
    return STFS_ERR_NOT_FOUND;
}

static stfs_status_t ea_tl_block_read(void *ctx, uint64_t location, uint8_t *out,
                                      uint32_t out_cap, uint32_t *out_len)
{
    (void)ctx;
    (void)location;
    (void)out;
    (void)out_cap;
    (void)out_len;
    return STFS_ERR_NOT_SUPPORTED;
}

static stfs_status_t ea_volume_open(const stfs_volume_open_options_t *opts,
                                    stfs_handle_t *out_volume,
                                    stfs_volume_info_t *out_info)
{
    if (opts == NULL || out_volume == NULL || out_info == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->ctx_storage == NULL || opts->ctx_size < EA_MAIN_BYTES) {
        /* 没有够大的上下文存储 ⇒ 明确拒绝（**不**退化成全局/动态分配）。
         * 门槛是 EA_MAIN_BYTES（主区 = 40 上下文 + 宿主通道适配器），不是只有 40 的尺寸：
         * 只要求 40 的尺寸会让"给了 host_alloc 但空间不够"在更深处才失败，错误码指向错的地方。 */
        return STFS_ERR_INVALID_ARG;
    }
    /* 主区里的适配器块由**本层**清零：stfs_ea_host_alloc_install 有「被拒 ⇒ 一个字节都不写」
     * 的契约（有判据咬），所以它不能负责初始化；而 aux 的 tl_state 必须是确定的 0/1，
     * 不能读调用方存储里的历史字节（那会让 subject_invalidate 随机可用）。 */
    {
        ea_host_alloc_ctx_t *hac0 = (ea_host_alloc_ctx_t *)(void *)
            ((uint8_t *)opts->ctx_storage + sizeof(stfs_meta_context_t));
        hac0->fns = NULL;
        hac0->tl_state = 0u;
    }
    {
        stfs_status_t hrc = stfs_ea_host_alloc_install((void *)opts->ctx_storage,
                                                      opts->host_alloc, opts->ctx_size);
        if (hrc != STFS_OK) {
            return hrc;   /* fail-closed：不静默降级成只读 */
        }
    }
    /* aux 区（80 的 per-volume 实例）：**给了空间就必须绑成功**（fail-closed）。
     * 没给空间 ⇒ 不启用（如实降级），subject_invalidate 会返回 NOT_SUPPORTED。 */
    if (opts->ctx_size >= (uint32_t)(EA_MAIN_BYTES + EA_AUX_BYTES)) {
        stfs_tl_volume_t *tl = (stfs_tl_volume_t *)(void *)
            ((uint8_t *)opts->ctx_storage + EA_MAIN_BYTES);
        ea_host_alloc_ctx_t *hac = (ea_host_alloc_ctx_t *)(void *)
            ((uint8_t *)opts->ctx_storage + sizeof(stfs_meta_context_t));
        stfs_status_t trc = stfs_tl_volume_bind(tl, EA_AUX_BYTES,
                                                NULL /* 卷主体先给 NULL：只接失效面 */,
                                                ea_tl_block_read, opts->ctx_storage,
                                                ea_tl_module_locate, opts->ctx_storage);
        if (trc != STFS_OK) {
            return trc;   /* 空间给了却绑不上 ⇒ 拒绝挂载，不静默降级 */
        }
        hac->tl_state = 1u;
    }
    /* ★ v1.23.0：40 的 per-volume 缓冲（**调用方给内存**）。必须在 40 的 open **之前**落进去：
     * 40 在 open 里就按 stage / obj / io 三块决定自己的能力（有没有暂存区、走不走批写），
     * 事后再给等于"挂载完才发现没有暂存区"—— 那类"配置了但没生效"是最难查的一种。 */
    if (opts->meta_mem != NULL) {
        const stfs_volume_meta_mem_t *mm = opts->meta_mem;
        stfs_meta_context_t *mctx = (stfs_meta_context_t *)(void *)opts->ctx_storage;

        if (mm->struct_size != (uint32_t)sizeof(*mm)) {
            return STFS_ERR_STRUCT_SIZE_INVALID;   /* 布局不符 ⇒ 一个字节都不写 */
        }
        /* 「指针与字节数同进同退」：给了一个没给另一个 ⇒ 拒绝，不猜调用方意图
         * （半给的缓冲比没给更危险：40 会按字节数算能力，然后写进一块不存在的地方）。 */
        if (((mm->stage == NULL) != (mm->stage_bytes == 0u)) ||
            ((mm->obj_scratch == NULL) != (mm->obj_scratch_bytes == 0u)) ||
            ((mm->io_scratch == NULL) != (mm->io_scratch_bytes == 0u))) {
            return STFS_ERR_INVALID_ARG;
        }
        mctx->stage_memory      = mm->stage;
        mctx->stage_bytes       = mm->stage_bytes;
        mctx->obj_scratch       = mm->obj_scratch;
        mctx->obj_scratch_bytes = mm->obj_scratch_bytes;
        mctx->io_scratch        = mm->io_scratch;
        mctx->io_scratch_bytes  = mm->io_scratch_bytes;
        mctx->io_batch_bytes    = mm->io_batch_bytes;
    }
    /* ★ 建表是**写盘**动作 ⇒ 必须由调用方**显式**表达（`STFS_MOUNT_INIT_TABLES`，v1.22.0）。
     *
     * 为什么不用「非只读就自动建表」：那会让「只读诊断工具改成 RW 打开看看」**意外写盘** ——
     * 把策略推断当成用户意图，是本节要消灭的那类错。
     * 为什么不让调用方自己写 40 的 ctx.flags：那正是驱动现在的做法（`d->mctx.flags |= ...`），
     * 也是内核表要开「改 flags」后门的原因 ⇒ 现在由本层做唯一的映射点。
     *
     * 自相矛盾的组合要拒绝：只读 + 建表 ⇒ INVALID_ARG（只读挂载不许写盘）。
     *
     * REV:2026-12-02-1 这一位必须**按请求置/清**，不能只 `|=`（回归修复，见下）。
     *
     * 原来（bug）：只做 `ctx->flags |= STFS_META_OPEN_INIT_TABLES`，**从不清位**；
     * 而 `ctx->flags` 是**调用方的存储**，跨 open/close 存活。于是一次"可写首开"就把
     * 建表位**永久粘在**这个 ctx 上 —— 此后任何一次"退回只读"的打开（驱动的
     * `ro2.flags = 0` 那条回退）在 40 眼里仍是"可写 + 建表"，40 的建表闸门
     * （`ledger.c`: `read_only == 0 && (ctx->flags & STFS_META_OPEN_INIT_TABLES)`）
     * 照旧触发、同一条失败原样重演 ⇒ 现场是"可写首开失败、只读回退**也**失败、
     * **整卷挂不上**（dir 报'此卷不包含可识别的文件系统'）"。
     *
     * 只动这一位：其余 `STFS_META_OPEN_*` 位是调用方直填 40 的既有面，本层不代它判。 */
    {
        stfs_meta_context_t *mctx = (stfs_meta_context_t *)(void *)opts->ctx_storage;

        if ((opts->flags & (uint64_t)STFS_MOUNT_INIT_TABLES) != 0u) {
            if ((opts->flags & (uint64_t)STFS_MOUNT_READ_ONLY) != 0u) {
                return STFS_ERR_INVALID_ARG;
            }
            mctx->flags |= (uint32_t)STFS_META_OPEN_INIT_TABLES;
        } else {
            /* 不清位的代价见上：一次可写首开会把"建表"粘到后续每一次只读回退上。 */
            mctx->flags &= ~(uint32_t)STFS_META_OPEN_INIT_TABLES;
        }
    }
    return stfs_meta_volume_open((stfs_meta_context_t *)opts->ctx_storage,
                                 opts, out_volume, out_info);
}

/* --- subject_invalidate（A 类缺口：80 侧实现已具备，缺的是接线）---------------
 * 薄转调，但有一条**必须守住**的纪律：**不许**直接调
 * stfs_tl_subject_invalidate(&vol->gen_map, ...) —— 那会绕过
 * stfs_tl_volume_apply_invalidate() 的 ready 闸门（未 bind 时 gen_map 是未初始化内存，
 * 直接进去就是读垃圾）。opts **逐字透传**，一个字段都不改：整批校验 + 整批应用是 80 的事，
 * 本层改了任何一个字段都等于第二套语义。
 *
 * 降级口径：调用方没给 aux 空间（ctx_size 小于 EA_MAIN_BYTES + EA_AUX_BYTES）⇒ 本面
 * **如实返回 NOT_SUPPORTED**，不假装成功、也不偷偷分配一块内存来「支持」它。 */
static stfs_status_t ea_subject_invalidate(stfs_handle_t volume,
                                           const stfs_subject_invalidate_options_t *opts)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    ea_host_alloc_ctx_t *hac;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (opts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 空批（subject_count == 0）**是合法的**：它表达「截至 since_seq 没有变化」，
     * 与契约「通知幂等、可丢失、可乱序、可重放」一致。本层**不**加比 80 更严的检查 ——
     * 那会变成第二套语义（2026-11-12 设计裁定，lib-80-90-d0 提出：两层原本各说一套且零覆盖）。
     * 同理 subjects 可以为 NULL（count == 0 时无元素可读）。 */
    if (opts->subject_count != 0u && opts->subjects == NULL) {
        return STFS_ERR_INVALID_ARG;   /* 说要 N 条却一个指针都不给 ⇒ 用法错误 */
    }
    hac = (ea_host_alloc_ctx_t *)(void *)((uint8_t *)ctx + sizeof(stfs_meta_context_t));
    if (hac->tl_state != 1u) {
        return STFS_ERR_NOT_SUPPORTED; /* aux 未启用 ⇒ 如实降级 */
    }
    return stfs_tl_volume_apply_invalidate(
        (stfs_tl_volume_t *)(void *)((uint8_t *)ctx + EA_MAIN_BYTES), opts);
}

static stfs_status_t ea_txn_commit_ex(stfs_handle_t volume, stfs_txn_id_t txn, uint32_t sync,
                                      stfs_seq_t *out_commit_seq, stfs_subject_t *affected,
                                      uint32_t *affected_count)
{
    stfs_meta_commit_result_t r;
    return stfs_meta_txn_commit(volume, txn, sync, out_commit_seq, affected, affected_count, &r);
}

/* --- E2：`dir_create` 适配器 ---------------------------------------------------
 * 包 40 的实现面首参是**卷句柄**，而 API 的 `dir_create` 只给**父句柄** ⇒ 适配器从父句柄恢复卷：
 *   · 父句柄是卷句柄本身 ⇒ 它就是根目录（约定 §5.11）且卷即其本身；
 *   · 否则用槽空间（§5.9）从槽里读出 `volume`（`slot_of` 允许不校验卷，故此处可行）。
 */
static stfs_status_t ea_dir_create(stfs_handle_t parent, const char *name,
                                   uint32_t program_folder_set, uint32_t program_folder,
                                   stfs_handle_t *out_handle, stfs_file_attrs_t *out_attrs)
{
    stfs_meta_handle_slot_t *slot;

    if (parent == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_ARG;
    }
    if (stfs_meta_ctx_of(parent) != NULL) {
        return stfs_meta_dir_create(parent, parent, name, program_folder_set,
                                    program_folder, out_handle, out_attrs);
    }
    slot = stfs_meta_slot_of(parent, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_dir_create(slot->volume, parent, name, program_folder_set,
                               program_folder, out_handle, out_attrs);
}

/* --- E2：`dir_enum` 适配器 ------------------------------------------------------
 * 同 `dir_create`：API 该成员**不带 volume**，故从 `opts->handle` 恢复卷句柄
 * （卷句柄本身 = 根目录；否则 `slot → volume`）。
 */
static stfs_status_t ea_dir_enum(const stfs_dir_enum_options_t *opts,
                                 stfs_dir_enum_result_t *out)
{
    stfs_meta_handle_slot_t *slot;

    if (opts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (stfs_meta_ctx_of(opts->handle) != NULL) {
        return stfs_meta_dir_enum(opts->handle, opts, out);
    }
    slot = stfs_meta_slot_of(opts->handle, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_dir_enum(slot->volume, opts, out);
}

/* --- E2：`dir_remove` 适配器（同前：API 该成员不带 volume，从 parent 恢复卷）---------- */
static stfs_status_t ea_dir_remove(stfs_handle_t parent, const char *name,
                                   uint32_t recursive, uint32_t mark_only,
                                   stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_handle_slot_t *slot;

    if (parent == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_ARG;
    }
    if (stfs_meta_ctx_of(parent) != NULL) {
        return stfs_meta_dir_remove(parent, parent, name, recursive, mark_only,
                                    affected, affected_count);
    }
    slot = stfs_meta_slot_of(parent, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_dir_remove(slot->volume, parent, name, recursive, mark_only,
                               affected, affected_count);
}

/* --- E2：`dir_rename` 适配器（API 该成员不带 volume ⇒ 从 src/dst 父句柄恢复卷）-------- */
static stfs_status_t ea_dir_rename(const stfs_rename_options_t *opts,
                                   stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_handle_slot_t *slot;

    if (opts == NULL || opts->src_name == NULL || opts->dst_name == NULL) {
        /* 名字空值守卫必须在**恢复卷句柄之前**：否则会先返回 INVALID_HANDLE，与 API 语义不符。 */
        return STFS_ERR_INVALID_ARG;
    }
    if (stfs_meta_ctx_of(opts->src_parent) != NULL) {
        return stfs_meta_dir_rename(opts->src_parent, opts, affected, affected_count);
    }
    slot = stfs_meta_slot_of(opts->src_parent, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        if (stfs_meta_ctx_of(opts->dst_parent) != NULL) {
            return stfs_meta_dir_rename(opts->dst_parent, opts, affected, affected_count);
        }
        slot = stfs_meta_slot_of(opts->dst_parent, STFS_HANDLE_INVALID);
        if (slot == NULL) {
            return STFS_ERR_INVALID_HANDLE;
        }
    }
    return stfs_meta_dir_rename(slot->volume, opts, affected, affected_count);
}

/* --- E2 §5.14：`file_get_attr` / `file_set_attr` 适配器 --------------------------
 * API 两条都不带 volume ⇒ 从**槽里的 volume** 恢复（槽在 `slot_alloc` 时就记了所属卷）。
 */
static stfs_status_t ea_file_get_attr(stfs_handle_t handle, uint32_t bypass_cache,
                                      stfs_file_attrs_t *out)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(handle, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_file_get_attr(slot->volume, handle, bypass_cache, out);
}

/* --- v1.10.0 `file_query`（按 file_id 取属性，不开句柄）：40 的实现面是
 * `stfs_meta_file_query_by_id`（多两个出参）⇒ 本层只做形态适配。
 *
 * 根（file_id == 0）：40 里**没有**"根的文件行"——根本身是 FOLDER_LOG 主体
 * {FOLDER_LOG, 0, 0}，它的属性没有盘上属性记录（属性记录挂在父目录的属性槽上）。
 * API 文档却明确"file_id == 0 ⇒ 根目录属性"，而 VFS 的 iget 靠它建根 inode ⇒
 * 这里按约定给一份**最小且诚实**的根属性：目录类、大小 0、链接 1、时间 0。
 * 为什么不返回 NOT_FOUND：那会让每一次挂载都在建根 inode 时失败（2026-11-14 实测
 * 驱动的 iget 直接跳 NULL 前，缺陷面是"表里根本没填 file_query"）。
 */
static stfs_status_t ea_file_query(stfs_handle_t volume, stfs_file_id_t file_id,
                                   stfs_file_attrs_t *out)
{
    stfs_meta_dirent_t de;
    char name[256];
    uint32_t cap;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    cap = (out->struct_size != 0u) ? out->struct_size : (uint32_t)sizeof(*out);
    if (cap < (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (file_id == 0u) {
        memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
        out->class_      = (uint32_t)STFS_FILECLASS_DIRECTORY;
        out->link_count  = 1u;
        return STFS_OK;
    }
    memset(&de, 0, sizeof(de));
    memset(name, 0, sizeof(name));
    return stfs_meta_file_query_by_id(volume, (uint64_t)file_id, NULL, &de, name,
                                      (uint32_t)sizeof(name), out);
}

static stfs_status_t ea_file_set_attr(stfs_handle_t handle,
                                      const stfs_file_attrs_patch_t *patch,
                                      stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(handle, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_file_set_attr(slot->volume, handle, patch, affected, affected_count);
}

/* --- E2 §5.14：`file_seek` 适配器（API 不带 volume ⇒ 从槽里的 volume 恢复）--------- */
static int64_t ea_file_seek(stfs_handle_t handle, int64_t offset, uint32_t whence)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(handle, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return (int64_t)STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_file_seek(slot->volume, handle, offset, whence);
}

/* --- E2：`dir_set_program_folder` 适配器（API 不带 volume ⇒ 从槽里的 volume 恢复）-- */
static stfs_status_t ea_dir_set_program_folder(stfs_handle_t handle, uint32_t is_program,
                                               uint32_t propagate, stfs_subject_t *affected,
                                               uint32_t *affected_count)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(handle, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_dir_set_program_folder(slot->volume, handle, is_program, propagate,
                                            affected, affected_count);
}

/* --- E2：`snapshot_clone` 薄适配器（40 的实现面多一个结果结构）--------------------- */
static stfs_status_t ea_snapshot_clone(stfs_handle_t volume, stfs_snapshot_id_t source,
                                       const char *target_subvol, uint32_t mode,
                                       stfs_progress_t *out)
{
    stfs_meta_clone_result_t r;
    return stfs_meta_snapshot_clone(volume, source, target_subvol, mode, out, &r);
}

/* --- E2：`file_ioctl` 适配器（API 不带 volume ⇒ 从槽里的 volume 恢复）-------------- */
static stfs_status_t ea_file_ioctl(stfs_handle_t handle, uint32_t code, const uint8_t *in_buf,
                                   uint32_t in_len, uint8_t *out_buf, uint32_t *out_len)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(handle, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_file_ioctl(slot->volume, handle, code, in_buf, in_len, out_buf, out_len);
}

/* --- E2 §5.14：`file_read` 适配器（API 不带 volume，但 opts 带 handle）------------ */
static stfs_status_t ea_file_read(const stfs_read_options_t *opts, stfs_read_result_t *out)
{
    stfs_meta_handle_slot_t *slot;
    if (opts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    slot = stfs_meta_slot_of(opts->handle, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_file_read(slot->volume, opts, out);
}

/* --- E2 §5.14：`file_truncate` 适配器（API 不带 volume ⇒ 从槽里的 volume 恢复）----- */
static stfs_status_t ea_file_truncate(stfs_handle_t handle, uint64_t size,
                                      stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(handle, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_file_truncate(slot->volume, handle, size, affected, affected_count);
}

/* --- E2 §5.14：`file_write` 适配器（API 不带 volume，但 opts 带 handle）----------- */
static stfs_status_t ea_file_write(const stfs_write_options_t *opts, stfs_write_result_t *out)
{
    stfs_meta_handle_slot_t *slot;
    if (opts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    slot = stfs_meta_slot_of(opts->handle, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_file_write(slot->volume, opts, out);
}

/* --- E2：`txn_begin` 薄适配器（40 的实现面多一个"信息出参"）------------------------
 * 事实核对：API 的 `txn_begin` **自带 volume**，与实现面同构 ⇒ 只差一个可选的 info 出参。
 */
static stfs_status_t ea_txn_begin(stfs_handle_t volume, uint32_t scope, uint64_t max_bytes,
                                  stfs_txn_id_t *out_txn)
{
    return stfs_meta_txn_begin(volume, scope, max_bytes, out_txn, NULL);
}

/* --- E4：`checkpoint`（50 的引擎 + 40 的卷作用域接线，见审计 §5.15.1）--------------------
 * 日志上下文由**调用方**通过 `stfs_meta_journal_bind()` 交给 40 的卷上下文；未绑定时本面
 * **如实报** `STFS_ERR_NOT_SUPPORTED`（不假装"已检查点"）。本档为**同步**推进：`wait == 0`
 * （要求不阻塞）也如实报 `STFS_ERR_NOT_SUPPORTED`——不发明异步引擎。
 */
static stfs_status_t ea_checkpoint(stfs_handle_t volume, const stfs_checkpoint_options_t *opts,
                                   stfs_progress_t *out)
{
    stfs_journal_context_t   *jc;
    stfs_checkpoint_report_t  rep;
    stfs_status_t             rc;
    uint32_t                  guard;

    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->struct_size != (uint32_t)sizeof(*opts) ||
        out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (opts->scope != (uint32_t)STFS_CHECKPOINT_TREE_TOP_DOWN &&
        opts->scope != (uint32_t)STFS_CHECKPOINT_TOP_LAYER_ONLY &&
        opts->scope != (uint32_t)STFS_CHECKPOINT_ALL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->wait == 0u) {
        return STFS_ERR_NOT_SUPPORTED;   /* 本档同步推进：不假装能"不阻塞"地返回 */
    }
    jc = (stfs_journal_context_t *)stfs_meta_journal_of(volume);
    if (jc == NULL) {
        return STFS_ERR_NOT_SUPPORTED;   /* 未绑定日志上下文（诚实：不是"已检查点"） */
    }

    rc = stfs_journal_checkpoint_begin(jc);
    if (rc != STFS_OK) {
        return rc;
    }
    rep.struct_size = (uint32_t)sizeof(rep);
    for (guard = 0u; guard < STFS_JOURNAL_CHECKPOINT_STEP_MAX; guard++) {
        rc = stfs_journal_checkpoint_step(jc, &rep);
        if (rc != STFS_OK) {
            return rc;
        }
        if (rep.finished != 0u) {
            break;
        }
    }

    /* 进度口径与 40 的 `fs_check` 一致（ledger.c:1784-1799）。 */
    out->opcode       = (uint32_t)STFS_OP_CHECKPOINT;
    out->basis_points = (rep.finished != 0u) ? 10000u : 0u;
    out->cancellable  = 0u;
    out->cancelled    = 0u;
    out->done_items   = (uint64_t)rep.seq + 1ull;
    out->total_items  = (uint64_t)rep.steps_total;
    out->eta_ns       = 0;
    return (rep.finished != 0u) ? STFS_OK : STFS_ERR_NOT_SUPPORTED;
}

/* ══════════════════════════════════════════════════════════════════════════════
 * E4：`reclaim` / `compact` / `defrag`（**簇状态通道**；见审计 §5.17 与 COORDINATION §8）
 * ------------------------------------------------------------------------------
 * 通道：`stfs_meta_alloc_query_states()`（40 侧，值域 0=FREE/1=DELAYED/2=USED）+ 容量换算。
 * 判定：70 的纯逻辑（`stfs_block_frag_permille` / `stfs_compact_tail_gap`）。
 * 诚实边界：无事可做 ⇒ OK（真回答）；有事可做 ⇒ NOT_SUPPORTED（执行侧需 per-subject 元数据，
 * 是数据面的下一步插入点——与 `file_read` 的"尺寸 > 0 分支"同型，不假装能做）。
 * ══════════════════════════════════════════════════════════════════════════════ */

#define EA_ARM_WINDOW 1024u
#define EA_CLUSTER_FREE_V    0u
#define EA_CLUSTER_DELAYED_V 1u
#define EA_CLUSTER_USED_V    2u

/* 编译期对拍：40 侧 `uint8_t` 值域必须与包 70 的 `stfs_cluster_state_t` **同值**
 * （40 不 include 70 的头，故只能在认识两边的本层做这条断言）。 */
STFS_STATIC_ASSERT((uint32_t)STFS_CLUSTER_FREE == EA_CLUSTER_FREE_V &&
                   (uint32_t)STFS_CLUSTER_DELAYED == EA_CLUSTER_DELAYED_V &&
                   (uint32_t)STFS_CLUSTER_USED == EA_CLUSTER_USED_V,
                   "40 侧的簇状态值域必须与包 70 的 stfs_cluster_state_t 一致");

/* 编译期对拍（B2 步骤 5-γ）：40 侧的 `stfs_meta_cooling_gate_t` 是包 70 `stfs_cooling_gate_t`
 * 的**镜像**（40 不 include 70 的头 ⇒ 这条只能落在同时认识两边的本层）。断言的是**布局**，
 * 不是语义：40 的职责只是把调用方填的那份政策**原样转交**给宿主，"冷透没冷透"的唯一实现仍在
 * 70 的 `stfs_cooling_gate_eval()`（40 不发明阈值、不做第二份解读）。任一侧改字段名/改尺寸
 * ⇒ 这里编译期就红，而不是等到运行期才发现两边读的是同一个字节的不同含义。 */
STFS_STATIC_ASSERT(sizeof(stfs_meta_cooling_gate_t) == sizeof(stfs_cooling_gate_t) &&
                   offsetof(stfs_meta_cooling_gate_t, idle_ms) ==
                       offsetof(stfs_cooling_gate_t, idle_ms) &&
                   offsetof(stfs_meta_cooling_gate_t, idle_threshold_ms) ==
                       offsetof(stfs_cooling_gate_t, idle_threshold_ms) &&
                   offsetof(stfs_meta_cooling_gate_t, usage_ratio_permille) ==
                       offsetof(stfs_cooling_gate_t, usage_ratio_permille) &&
                   offsetof(stfs_meta_cooling_gate_t, usage_threshold_permille) ==
                       offsetof(stfs_cooling_gate_t, usage_threshold_permille) &&
                   offsetof(stfs_meta_cooling_gate_t, require_both) ==
                       offsetof(stfs_cooling_gate_t, require_both),
                   "40 侧 stfs_meta_cooling_gate_t 必须与包 70 的 stfs_cooling_gate_t 同布局");

typedef struct ea_arm_stats {
    uint64_t total;           /* 卷容量（簇数） */
    uint64_t used;            /* USED 簇数 */
    uint64_t delayed;         /* DELAYED 簇数（reclaim 的输入） */
    uint64_t interior_holes;  /* 最后一个已用簇**之前**的空闲簇数（碎片度量口径） */
} ea_arm_stats_t;

static stfs_status_t ea_arm_collect(stfs_handle_t volume, ea_arm_stats_t *st)
{
    uint8_t  win[EA_ARM_WINDOW];
    uint64_t cap = 0u;
    uint64_t first;
    uint64_t last_used_plus1 = 0u;
    stfs_status_t rc;

    if (st == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_alloc_capacity_clusters(volume, &cap);
    if (rc != STFS_OK) {
        return rc;                     /* 容量未知 / 通道未装 ⇒ 原样透出（不猜） */
    }
    st->total = cap;
    st->used = 0u;
    st->delayed = 0u;
    st->interior_holes = 0u;

    /* 第一遍：总量与"最后一个已用簇"的位置 */
    for (first = 0u; first < cap; first += EA_ARM_WINDOW) {
        uint32_t n = (uint32_t)((cap - first) > EA_ARM_WINDOW ? EA_ARM_WINDOW : (cap - first));
        uint32_t i;
        rc = stfs_meta_alloc_query_states(volume, first, n, win);
        if (rc != STFS_OK) {
            return rc;
        }
        for (i = 0u; i < n; i++) {
            if (win[i] == EA_CLUSTER_USED_V) {
                st->used++;
                last_used_plus1 = first + (uint64_t)i + 1ull;
            } else if (win[i] == EA_CLUSTER_DELAYED_V) {
                st->delayed++;
            }
        }
    }

    /* 第二遍：最后一个已用簇**之前**的空闲簇数（= 70 定义的 gap_clusters 口径） */
    for (first = 0u; first < last_used_plus1; first += EA_ARM_WINDOW) {
        uint64_t remain = last_used_plus1 - first;
        uint32_t n = (uint32_t)(remain > EA_ARM_WINDOW ? EA_ARM_WINDOW : remain);
        uint32_t i;
        rc = stfs_meta_alloc_query_states(volume, first, n, win);
        if (rc != STFS_OK) {
            return rc;
        }
        for (i = 0u; i < n; i++) {
            if (win[i] != EA_CLUSTER_USED_V) {
                st->interior_holes++;
            }
        }
    }
    return STFS_OK;
}

static uint32_t ea_permille(uint64_t part, uint64_t whole)
{
    if (whole == 0u) {
        return 0u;
    }
    return (uint32_t)((part * 10000ull) / whole);
}

/* `reclaim`：waste（DELAYED 占比）低于调用方阈值 ⇒ 真回答"无事可做"（OK）；否则如实 NOT_SUPPORTED。 */
static stfs_status_t ea_reclaim(stfs_handle_t volume, const stfs_reclaim_options_t *opts,
                                stfs_progress_t *out)
{
    ea_arm_stats_t st;
    stfs_status_t rc;
    uint32_t waste;

    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->struct_size != (uint32_t)sizeof(*opts) ||
        out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (opts->waste_threshold > 10000u || opts->stale_use_threshold > 10000u) {
        return STFS_ERR_INVALID_ARG;   /* 万分比越界：不猜 */
    }
    rc = ea_arm_collect(volume, &st);
    if (rc != STFS_OK) {
        return rc;
    }
    waste = ea_permille(st.delayed, st.total);
    out->opcode       = (uint32_t)STFS_OP_RECLAIM;
    out->basis_points = (waste < opts->waste_threshold) ? 10000u : 0u;
    out->cancellable  = 0u;
    out->cancelled    = 0u;
    out->done_items   = (waste < opts->waste_threshold) ? st.total : 0ull;
    out->total_items  = st.total;
    out->eta_ns       = 0;
    return (waste < opts->waste_threshold) ? STFS_OK : STFS_ERR_NOT_SUPPORTED;
}

/* `compact`：用 70 的尾部度量把"卷尾空闲"与"内部空洞"分开；无内部空洞 ⇒ 真回答"天然紧凑"。 */
static stfs_status_t ea_compact(stfs_handle_t volume, const stfs_reclaim_options_t *opts,
                                stfs_progress_t *out)
{
    ea_arm_stats_t st;
    stfs_compact_request_t creq;
    stfs_compact_result_t  cres;
    uint8_t                raw[EA_ARM_WINDOW];
    stfs_cluster_state_t   states[EA_ARM_WINDOW];
    uint64_t cap = 0u;
    uint64_t first;
    stfs_status_t rc;
    uint64_t tail_gap = 0u;

    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->struct_size != (uint32_t)sizeof(*opts) ||
        out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    rc = ea_arm_collect(volume, &st);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_alloc_capacity_clusters(volume, &cap);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 逐窗口调用 70 的紧凑化判定：窗口内"尾部空隙"若后面还有已用簇 ⇒ 属内部碎片。
     * 这里把窗口序列的尾部空隙累加成整卷的尾部度量（供人判读与后续执行侧使用）。 */
    for (first = 0u; first < cap; first += EA_ARM_WINDOW) {
        uint64_t remain = cap - first;
        uint32_t n = (uint32_t)(remain > EA_ARM_WINDOW ? EA_ARM_WINDOW : remain);
        uint32_t i;
        rc = stfs_meta_alloc_query_states(volume, first, n, raw);
        if (rc != STFS_OK) {
            return rc;
        }
        /* 值域同值（已在装配层做编译期对拍）⇒ 逐项拷进 70 的枚举数组，不用指针强转。 */
        for (i = 0u; i < n; i++) {
            states[i] = (stfs_cluster_state_t)raw[i];
        }
        creq.states = states;
        creq.clusters = n;
        creq.pad = 0u;
        rc = stfs_compact_tail_gap(&creq, &cres);
        if (rc != STFS_BLK_OK) {
            return STFS_ERR_INVALID_ARG;
        }
        tail_gap = (cres.tail_gap_clusters == n) ? (tail_gap + n) : cres.tail_gap_clusters;
    }
    out->opcode       = (uint32_t)STFS_OP_COMPACT;
    out->basis_points = (st.interior_holes == 0u) ? 10000u : 0u;
    out->cancellable  = 0u;
    out->cancelled    = 0u;
    out->done_items   = (st.interior_holes == 0u) ? st.total : (st.total - st.interior_holes);
    out->total_items  = st.total;
    out->eta_ns       = 0;
    (void)tail_gap;
    return (st.interior_holes == 0u) ? STFS_OK : STFS_ERR_NOT_SUPPORTED;
}

/* --- E3 第一步（2026-11-13）：整理执行面的**阻塞项**诊断 --------------------
 * 纯函数、零副作用：只看 40 的卷上下文（05 已持有），回答"日志区搬迁还缺哪几样"。
 * 它**不是** API、也不是判据本身 —— 它是让 `NOT_SUPPORTED` 可判的那一半：
 *   ① 宿主没绑 50 的日志上下文 ⇒ 读不到日志区表 ⇒ 搬不了（今天最常见）；
 *   ② 70 的分配通道没装 ⇒ 没地方搬。
 * 用例 `test/test_defrag_stall.c` 直接构造上下文断言（不需要真挂载）。 */
uint32_t stfs_ea_defrag_stall_reasons_of(const struct stfs_meta_context *ctx)
{
    uint32_t why = STFS_EA_DEFRAG_STALL_NONE;

    if (ctx == NULL) {
        return STFS_EA_DEFRAG_STALL_BAD_CTX;
    }
    if (ctx->journal == NULL || ctx->journal_ready == 0u) {
        why |= STFS_EA_DEFRAG_STALL_NO_JOURNAL;
    }
    if (ctx->host.alloc_clusters == NULL) {
        why |= STFS_EA_DEFRAG_STALL_NO_ALLOC;
    }
    return why;
}

/* `defrag`：碎片率（千分比）低于阈值 ⇒ 真回答"无需整理"；否则**如实 NOT_SUPPORTED**。
 *
 * ⚠️ **为什么只判不执行（2026-11-13 裁定：整理执行面 = 独立批次 E3）**：
 * 要真的执行整理，本层缺三样东西，缺一样都不成立：
 *   ① **数据面读/写** —— `ea_tl_block_read()` 是恒 `NOT_SUPPORTED` 的诚实桩（见上方注释），
 *      本层没有"把一块数据搬到新簇"的能力；
 *   ② **日志上下文** —— `stfs_meta_journal_bind()` 本层**没有调用**（日志 ctx 由宿主绑），
 *      而实测探针必须读父条目 `child_cluster`；
 *   ③ **40 的 relocate 面** —— `meta.h` 无搬移/父条目更新入口（`object_write_prepared` 在
 *      `meta_internal.h`，是包内 SPI）⇒ 搬到新簇之后没人把父条目指向新块。
 *
 * ⇒ **不要**为了让它"看起来执行了"去调 `stfs_defrag_block_footprinted()`：
 *   探针恒失败 ⇒ `NOT_WIRED` / `OFFSET_MISMATCH` ⇒ 调用方以为"是我没接线"，
 *   而真相是"这一层根本没有搬迁能力" —— **错误码指向了错的地方**，比 `NOT_SUPPORTED` 更坏。
 * 计划与判据见 `STFS-COORD/14-E3整理执行面计划-2026-11-13.md`；
 * 边界由 `test/static_checks.py`（EA-DEFRAG-BOUNDARY）钉住：本函数体内**不许出现**那两个入口。 */
static stfs_status_t ea_defrag(stfs_handle_t volume, const stfs_defrag_options_t *opts,
                               stfs_progress_t *out)
{
    ea_arm_stats_t st;
    stfs_status_t rc;
    uint64_t frag = 0u;

    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->struct_size != (uint32_t)sizeof(*opts) ||
        out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (opts->fragment_threshold > 10000u ||
        opts->allow_large_file_move > 1u || opts->allow_kernel_file_move > 1u) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = ea_arm_collect(volume, &st);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_block_frag_permille(st.used, st.interior_holes, &frag);
    if (rc != STFS_BLK_OK) {
        return STFS_ERR_INVALID_ARG;
    }
    out->opcode       = (uint32_t)STFS_OP_DEFRAG;
    out->basis_points = (frag < (uint64_t)opts->fragment_threshold) ? 10000u : 0u;
    out->cancellable  = 0u;
    out->cancelled    = 0u;
    out->done_items   = (frag < (uint64_t)opts->fragment_threshold) ? st.total : 0ull;
    out->total_items  = st.total;
    out->eta_ns       = 0;
    /* E3 补丁点（2026-11-13）：碎片率 ≥ 阈值时这里将来要**搬一个日志区**。
     * 今天**只判不搬**，原因由 `stfs_ea_defrag_stall_reasons_of()` 回答（包内诊断，不进 API）；
     * 缺的两样是：① 宿主绑 50 的日志上下文；② 70 的分配通道（见 E3 计划 §1 入参清单）。
     * **不要**为了看起来执行了去调 `stfs_defrag_block_footprinted()` —— 探针恒失败 ⇒ `NOT_WIRED`
     * ⇒ 错误码指向"你没接线"，而真相是"这层还没有搬迁能力"（边界判据见 test/static_checks.py）。 */
    return (frag < (uint64_t)opts->fragment_threshold) ? STFS_OK : STFS_ERR_NOT_SUPPORTED;
}

/* ============================================================================
 * 空闲向下渗透：40 的调度器 ↔ 50 的留痕面（2026-11-13；**桥只有本层能搭**）
 * ----------------------------------------------------------------------------
 * 为什么必须在 05：40 **不 include 50 的头**（依赖方向 50 → 40，`40/build.py` 的
 * `includes` 里没有 50 的 `-I`）⇒ 40 里连 `#include "journal.h"` 都编不过。
 * 于是"回读盘上进度 / 记一批已完成"只能以**回调**交给 40 —— 与既有的
 * `journal_hook`（40 提交点 → 50 日志）同一手法，只是方向相反。
 *
 * 纪律（逐条有牙）：
 *   · 未接线（journal == NULL）⇒ 回调如实 `STFS_ERR_NOT_SUPPORTED`，40 据此**一个节点都不动**
 *     并把同一个码上浮；本层**原样透出**，绝不吞成 OK（"没做"不许说成"做完了"）；
 *   · 50 的错误码不冒充、不改写；
 *   · 两份进度结构**逐字段**映射（`SAME_SIZE` 只证宽度不证字段）；
 *   · 头记录缓冲由调用方给（本层不在栈上摊一个簇，与 50 的回读契约同口径）。
 * ========================================================================== */

/* 跨包布局对拍：本层同时认识 40 与 50 的头，宽度/偏移漂移必须在这里红。 */
STFS_STATIC_ASSERT(sizeof(stfs_meta_penetrate_progress_t) ==
                       sizeof(stfs_journal_penetrate_progress_t),
                   "40 的渗透进度镜像必须与 50 的盘上进度同宽");
STFS_STATIC_ASSERT(offsetof(stfs_meta_penetrate_progress_t, max_batch_id) ==
                       offsetof(stfs_journal_penetrate_progress_t, max_batch_id),
                   "max_batch_id 的偏移必须一致");
STFS_STATIC_ASSERT(offsetof(stfs_meta_penetrate_progress_t, gaps) ==
                       offsetof(stfs_journal_penetrate_progress_t, gaps),
                   "gaps 的偏移必须一致");

static stfs_status_t ea_pen_read(void *user, stfs_meta_penetrate_progress_t *out)
{
    stfs_ea_penetrate_bridge_t *b = (stfs_ea_penetrate_bridge_t *)user;
    stfs_journal_penetrate_progress_t p;
    stfs_status_t rc;

    if (b == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (b->struct_size != (uint32_t)sizeof(*b) || b->reserved0 != 0u ||
        b->reserved1 != 0u) {
        return STFS_ERR_INVALID_ARG;      /* 填错 ≠ 没接线：两个事实分开报 */
    }
    if (b->journal == NULL || b->head_scratch == NULL) {
        return STFS_ERR_NOT_SUPPORTED;    /* 未接线：如实拒，40 据此一个节点都不动 */
    }
    p.struct_size = (uint32_t)sizeof(p);
    p.max_batch_id = 0u;
    p.clusters_total = 0u;
    p.notes = 0u;
    p.gaps = 0u;
    rc = stfs_journal_penetrate_progress((stfs_journal_context_t *)b->journal,
                                        (stfs_cluster_t)b->log_cluster, b->head_scratch,
                                        b->head_bytes, &p);
    if (rc != STFS_OK) {
        return rc;                        /* 回读失败 ⇒ 原样上浮（40 不许拿它定批次号） */
    }
    /* 逐字段映射（不 memcpy：两份结构是两个契约，宽度相同不代表字段对位）。 */
    out->struct_size    = (uint32_t)sizeof(*out);
    out->max_batch_id   = p.max_batch_id;
    out->clusters_total = p.clusters_total;
    out->notes          = p.notes;
    out->gaps           = p.gaps;
    return STFS_OK;
}

static stfs_status_t ea_pen_note(void *user, uint64_t batch_id, uint32_t clusters)
{
    stfs_ea_penetrate_bridge_t *b = (stfs_ea_penetrate_bridge_t *)user;
    uint32_t slot = 0u;

    if (b == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (b->struct_size != (uint32_t)sizeof(*b) || b->reserved0 != 0u ||
        b->reserved1 != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (b->journal == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    return stfs_journal_penetrate_note((stfs_journal_context_t *)b->journal,
                                       (stfs_cluster_t)b->log_cluster, batch_id, clusters,
                                       &slot);
}

stfs_status_t stfs_ea_penetrate_step(stfs_handle_t volume, uint32_t budget,
                                     stfs_ea_penetrate_bridge_t *bridge,
                                     struct stfs_meta_tree_schedule_result *out)
{
    stfs_meta_tree_schedule_result_t sr;
    stfs_status_t rc;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (bridge != NULL &&
        (bridge->struct_size != (uint32_t)sizeof(*bridge) || bridge->reserved0 != 0u ||
         bridge->reserved1 != 0u)) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 先清零：40 在**卷句柄无效**时返回前**不写出参**（dir.c:3305-3307），
     * 而下面 `*out = sr` 会把它整份拷给调用方 ⇒ 不清零就是把栈上垃圾当结论。
     * 实测判据：出参 struct_size 已置好、pending_before/batch_id 仍为 0（"失败不留半份结论"）。 */
    memset(&sr, 0, sizeof(sr));
    sr.struct_size = (uint32_t)sizeof(sr);
    rc = stfs_meta_tree_penetrate_schedule(volume, budget, ea_pen_read, ea_pen_note,
                                           (void *)bridge, &sr);
    *out = sr;   /* 同一个类型（不是跨结构体映射），仍逐字段拷：交给编译器保宽度 */
    return rc;   /* 不吞：NOT_SUPPORTED / 留痕失败都原样上浮 */
}

/* ============================================================================
 * 切片 E6：内核子表生产者 `ea_kernel_table()`（`stfs_api_v1_t::kernel` 成员）
 * ----------------------------------------------------------------------------
 * 取表口径（`stfs.h` §13b）：**经主表尾部的 `kernel()` 成员**（与 `safepath()` 同形），
 * 不是独立导出符号 ⇒ 本层**不新增全局**：表由调用方给存储，本函数往里填。
 *
 * 逐成员核对口径（`verify/KERNEL-TABLE-PLAN.md`）：签名逐字一致 ⇒ 直接别名；
 * 差一点 ⇒ `static` 薄适配器 + 注释写清差什么。
 * **27 个成员 = 5 条别名 + 22 条适配器**（v1.21.0 追加 `smart_poll`，表 224 → 232 字节）。
 *
 * ⚠️ 适配器里的**结构指针转换**不是"看起来像"：每一处都对应
 * `05-API装配层/test/test_kernel_types.c` 的一条 `SAME_SIZE` / `SAME_OFF` /
 * `SAME_FIELD_SIZE` 断言。**断言红 ⇒ 这些转换就是 UB**；断言绿 ⇒ 两侧逐字节同布局。
 * 这就是"一个规则只有一个实现点"在"类型抄写"上的机械保证：抄写头漂了，测试先红，
 * 而不是等内核在野地里按错偏移读。
 * ========================================================================== */

/* ── ① 句柄槽 4 条（驱动侧 22 站点）------------------------------------------
 * 契约把槽做成**不透明 `void *`**（驱动实测零处解引用槽字段），而 40 的实现面用具体
 * 类型 `stfs_meta_handle_slot_t *` ⇒ 四条都只转指针，**不做别的**。
 * `slots_attach` 曾经差**返回值**（契约 `void *` vs 40 的 `void`）；API v1.20.0 已把契约侧
 * 改成 `void` —— "永远非 NULL"的返回值会让人写出恒真判断，且**没有任何编译期判据会红**
 * （与"`bytes_flushed` 恒 0"同族：会骗人的接口）。⇒ 现在这条也只剩"转指针"一件事。
 */
static void ea_k_slots_attach(void *ctx, void *slots, uint32_t capacity)
{
    stfs_meta_slots_attach((stfs_meta_context_t *)ctx,
                           (stfs_meta_handle_slot_t *)slots, capacity);
}

static void *ea_k_slot_of(stfs_handle_t handle, stfs_handle_t volume)
{
    return (void *)stfs_meta_slot_of(handle, volume);
}

static void *ea_k_slot_alloc(stfs_handle_t volume, uint32_t kind,
                             const stfs_subject_t *subject, stfs_cluster_t cluster)
{
    return (void *)stfs_meta_slot_alloc(volume, kind, subject, cluster);
}

static void ea_k_slot_free(void *slot)
{
    stfs_meta_slot_free((stfs_meta_handle_slot_t *)slot);
}

/* ── ② 分配器 11 条（14 站点）----------------------------------------------
 * 两处差异，逐条都是"换拼写"而不是"换语义"：
 *   1. `ctx` 在契约侧是 `void *`（尺寸由 `blk_alloc_ctx_bytes` 给，驱动只取址、从不读字段）
 *      ⇒ 转成 70 的不透明 `stfs_blk_alloc_ctx_t *`（**不完整类型**：转换合法且不可能被解引用）；
 *   2. 返回类型 `stfs_blk_status_t` ↔ `stfs_kernel_blk_status_t`：18 个值**逐值相同**
 *      （抄写头的 `SAME_SIZE` 钉尺寸，重叠的 8 个另有 `SAME_VAL` 逐值断言，其余已逐条现读比对）
 *      ⇒ 只做**值转换**，不做映射 —— 映射会静默丢掉 `NOT_HELD` 这类"信号型"返回码，
 *      而那正是驱动 `WinAllocFree` 改走授权通道（hold→unhold）的唯一入口。
 */
static uint64_t ea_k_blk_alloc_ctx_bytes(const stfs_kernel_blk_alloc_options_t *opt)
{
    return stfs_blk_alloc_ctx_bytes((const stfs_blk_alloc_options_t *)(const void *)opt);
}

static stfs_kernel_blk_status_t ea_k_blk_alloc_init(void *ctx,
                                                    const stfs_kernel_blk_alloc_options_t *opt)
{
    return (stfs_kernel_blk_status_t)stfs_blk_alloc_init(
        (stfs_blk_alloc_ctx_t *)ctx, (const stfs_blk_alloc_options_t *)(const void *)opt);
}

static stfs_kernel_blk_status_t ea_k_blk_alloc_note_extent(void *ctx, uint64_t first_cluster,
                                                           uint64_t cluster_count)
{
    return (stfs_kernel_blk_status_t)stfs_blk_alloc_note_extent(
        (stfs_blk_alloc_ctx_t *)ctx, first_cluster, cluster_count);
}

static stfs_kernel_blk_status_t ea_k_blk_alloc_seal(void *ctx)
{
    return (stfs_kernel_blk_status_t)stfs_blk_alloc_seal((stfs_blk_alloc_ctx_t *)ctx);
}

static stfs_kernel_blk_status_t ea_k_blk_alloc_reserve(void *ctx, uint64_t cluster_count,
                                                       uint32_t purpose,
                                                       uint64_t *out_first_cluster)
{
    return (stfs_kernel_blk_status_t)stfs_blk_alloc_reserve(
        (stfs_blk_alloc_ctx_t *)ctx, cluster_count, purpose, out_first_cluster);
}

static stfs_kernel_blk_status_t ea_k_blk_alloc_release(void *ctx, uint64_t first_cluster,
                                                       uint64_t cluster_count)
{
    return (stfs_kernel_blk_status_t)stfs_blk_alloc_release(
        (stfs_blk_alloc_ctx_t *)ctx, first_cluster, cluster_count);
}

static stfs_kernel_blk_status_t ea_k_blk_alloc_states(const void *ctx, uint64_t first_cluster,
                                                      uint32_t count,
                                                      stfs_kernel_cluster_state_t *out_states)
{
    return (stfs_kernel_blk_status_t)stfs_blk_alloc_states(
        (const stfs_blk_alloc_ctx_t *)ctx, first_cluster, count,
        (stfs_cluster_state_t *)(void *)out_states);
}

static stfs_kernel_blk_status_t ea_k_blk_alloc_space(const void *ctx,
                                                     uint64_t *out_used_clusters,
                                                     uint64_t *out_total_clusters)
{
    return (stfs_kernel_blk_status_t)stfs_blk_alloc_space(
        (const stfs_blk_alloc_ctx_t *)ctx, out_used_clusters, out_total_clusters);
}

static stfs_kernel_blk_status_t ea_k_blk_alloc_diag(const void *ctx,
                                                    stfs_kernel_blk_alloc_diag_t *out)
{
    return (stfs_kernel_blk_status_t)stfs_blk_alloc_diag(
        (const stfs_blk_alloc_ctx_t *)ctx, (stfs_blk_alloc_diag_t *)(void *)out);
}

static stfs_kernel_blk_status_t ea_k_blk_alloc_hold(void *ctx, uint64_t first_cluster,
                                                    uint64_t cluster_count, uint32_t purpose)
{
    return (stfs_kernel_blk_status_t)stfs_blk_alloc_hold(
        (stfs_blk_alloc_ctx_t *)ctx, first_cluster, cluster_count, purpose);
}

static stfs_kernel_blk_status_t ea_k_blk_alloc_unhold(void *ctx, uint64_t first_cluster,
                                                      uint64_t cluster_count)
{
    return (stfs_kernel_blk_status_t)stfs_blk_alloc_unhold(
        (stfs_blk_alloc_ctx_t *)ctx, first_cluster, cluster_count);
}

/* ── ③ 存储几何 / ④ 路径解析（各差一个"结果结构"的出参类型）------------------
 * 出参整块按位交出：两侧结构逐字节同布局（`SAME_SIZE` + `STFS_KERNEL_MAX_SEGMENTS ==
 * STFS_STORAGE_MAX_SEGMENTS` 两条断言），故直接**把调用方的指针交给实现侧写**，
 * 不中转、不拷贝 —— 拷贝会把"写越界"这类缺陷在这里掩盖掉。
 */
static stfs_status_t ea_k_geometry_default(uint64_t partition_sectors, uint32_t cluster_size,
                                           stfs_kernel_st_geometry_t *out)
{
    return stfs_st_geometry_default(partition_sectors, cluster_size,
                                    (stfs_st_geometry_t *)(void *)out);
}

static stfs_status_t ea_k_path_resolve(stfs_handle_t volume, stfs_handle_t base,
                                       const char *path,
                                       stfs_kernel_path_resolve_result_t *out)
{
    return stfs_meta_path_resolve(volume, base, path,
                                  (stfs_path_resolve_result_t *)(void *)out);
}

/* ── ⑤ 日志 7 条里的 3 条（另 3 条签名逐字一致 ⇒ 别名；第 7 条是真展开 ⑥）-----
 * `head_init` / `open_ex` / `head_read_ex` 各差一个"选项/出参"结构（布局镜像 ⇒ 只转指针）。
 */
static stfs_status_t ea_k_journal_head_init(uint8_t *head, uint32_t head_bytes,
                                            const stfs_kernel_journal_head_init_options_t *init)
{
    return stfs_journal_head_init(
        head, head_bytes, (const stfs_journal_head_init_options_t *)(const void *)init);
}

static stfs_status_t ea_k_journal_open_ex(void *jctx_mem, uint32_t jctx_bytes,
                                          const stfs_kernel_journal_open_options_t *opts,
                                          stfs_cluster_t *out_root_cluster,
                                          uint32_t *out_payload_bytes)
{
    return stfs_journal_open_ex(
        jctx_mem, jctx_bytes, (const stfs_journal_open_options_t *)(const void *)opts,
        out_root_cluster, out_payload_bytes);
}

static stfs_status_t ea_k_journal_head_read_ex(void *jctx_mem, stfs_cluster_t log_cluster,
                                               uint8_t *head_out, uint32_t head_bytes,
                                               stfs_kernel_journal_head_prefix_t *out_prefix)
{
    return stfs_journal_head_read_ex(jctx_mem, log_cluster, head_out, head_bytes,
                                     (stfs_journal_head_prefix_t *)(void *)out_prefix);
}

/* ── ⑥ 把 30 的**存储配置**展开成 `stfs_st_context_t`（本表唯一真展开）---------
 *
 * 为什么必须在装配层展开：`stfs_st_context_t` 把"调用方配置"与"open 填充"混在同一个
 * 结构里，整体搬进内核就等于把 30 的完整布局变成内核契约（正是 `stfs_kernel_types.h`
 * 要避免的事）。而展开逻辑只有**同时看得见 30 与内核两侧类型**的层有资格写。
 *
 * 逐字段映射的**唯一权威** = `05-API装配层/test/test_kernel_types.c` 的
 * `stfs_kernel_config_map_compat()`（两侧同名成员类型漂移时那个 TU 直接编不过）。
 * 下面的顺序与它逐行对应；要改**先改那边再改这里**。
 *
 * 三个 `struct_size` 由适配器自填（与"驱动直接填 `ctx`"得到的结果一致）：
 * `ctx` / `ctx.geometry` / `ctx.host`。
 */
static stfs_status_t ea_k_expand_st_config(const stfs_kernel_st_config_t *st_cfg,
                                        stfs_st_context_t *out_ctx)
{
    stfs_st_context_t ctx;

    if (st_cfg == NULL || out_ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* `struct_size` 是"抄写头与本版是不是同一份布局"的**唯一凭据**：不等即拒，
     * 绝不"按本版解释"—— 那份内存是内核按**它的**头填的，错读一个字段就等于把
     * 野指针当 `cluster_scratch` 交下去。 */
    if (st_cfg->struct_size != (uint32_t)sizeof(stfs_kernel_st_config_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    /* 清零：open 填充段（`magic` / `cluster_count` / `capacity_bytes` / `commit_seq` / …）
     * 必须为 0，否则 `stfs_st_open` 会把它们当成"调用方预置的值"。
     * `memset` 来自 `safepath.h` 的**唯一分派点**（内核档取 <linux/string.h>，
     * 托管档取 <string.h>，自由档自声明）—— 本层不另开第二个判断。 */
    memset(&ctx, 0, sizeof ctx);

    /* —— 调用方配置（逐字段；顺序 = 映射权威的逐行顺序）—— */
    ctx.safe.device           = st_cfg->device;
    ctx.flags                 = st_cfg->flags;
    ctx.safe.cluster_size     = st_cfg->cluster_size;
    ctx.safe.io_timeout_ms    = st_cfg->io_timeout_ms;
    ctx.safe.max_depth        = st_cfg->max_depth;
    ctx.partition_sectors     = st_cfg->partition_sectors;
    ctx.cache_slots           = st_cfg->cache_slots;
    /* ★ 2026-11-20：缓存块的**事实大小**必须传下去 —— 30 用它按格式常量判"够不够"
     * （不足 ⇒ `BUFFER_TOO_SMALL`）。少了这一行，`stfs_st_open` 收到的 `cache_bytes`
     * 恒 0 ⇒ 有 cache_memory 时**必被拒**（这就是"老调用方传 0 会被拒"的落点）。 */
    ctx.cache_bytes           = st_cfg->cache_bytes;
    ctx.cache_memory          = st_cfg->cache_memory;
    ctx.cluster_scratch       = st_cfg->cluster_scratch;
    ctx.cluster_scratch_bytes = st_cfg->cluster_scratch_bytes;

    /* —— `geometry`：整块按位拷（纯 POD、无函数指针；布局由 `SAME_SIZE` +
     *    逐字段 `SAME_OFF` 钉死）。逐字段抄会变成第二份映射表，抄写头将来
     *    新增字段时它会**静默漏掉**那个字段。 */
    memcpy(&ctx.geometry, &st_cfg->geometry, sizeof ctx.geometry);
    ctx.geometry.struct_size = (uint32_t)sizeof(ctx.geometry);
    ctx.struct_size          = (uint32_t)sizeof(ctx);

    /* —— `host`：**逐字段**而不是整块拷，只因为 `smart_read` 是本表唯一一处
     *    "两侧函数类型不同"的地方，必须在这里显式处理并把依据写下来。 */
    ctx.host.struct_size = (uint32_t)sizeof(ctx.host);
    ctx.host.reserved0   = st_cfg->host.reserved0;
    ctx.host.cookie      = st_cfg->host.cookie;
    /* ⚠️ **显式 cast**：内核侧形参是 `stfs_kernel_st_smart_attr_t *`，30 侧是
     * `stfs_st_smart_attr_t *` —— **两个不同的 struct 指针类型在 C 里永不兼容**
     * （哪怕逐字节同布局），所以这里只能 cast，赋值判据在这里恒红、用不上。
     * 这个 cast 的**唯一安全性来源**是 `test_kernel_types.c` 的三条断言：
     *   `SAME_SIZE(stfs_kernel_st_smart_attr_t, stfs_st_smart_attr_t)`
     *   `SAME_OFF(... , raw)` + `SAME_FIELD_SIZE(... , id / sem / raw)`
     * **断言红 ⇒ 这个 cast 就是 UB**。测试里那段注释（"smart_read 不能用赋值判据"）
     * 说的是同一个结论，两处必须一起读。
     * 经 `(void *)` 两步转，是为了绕开 gcc `-Wextra` 的 `-Wcast-function-type`
     * （它对"不兼容函数类型直接互转"告警，而本包 `-Werror` 会把它变成失败）。 */
    ctx.host.smart_read   = (stfs_st_smart_read_fn)(void *)st_cfg->host.smart_read;
    /* `barrier` / `event_notify`：形参全是整数 + `stfs_subject_t`（公开面）⇒ 两侧
     * **赋值兼容**（`test_kernel_types.c` 用 `kt_barrier` / `kt_notify` 的赋值断言钉死）⇒ 直接赋值。 */
    ctx.host.barrier      = st_cfg->host.barrier;
    ctx.host.event_notify = st_cfg->host.event_notify;
    ctx.host.reserved1    = st_cfg->host.reserved1;

    *out_ctx = ctx;
    return STFS_OK;
}

/** ⑥ 的调用方之一：50 的日志块。**只差"装到哪"** —— 展开本身仍是上面那一份。 */
static stfs_status_t ea_k_journal_attach_storage_ex(void *jctx_mem, uint32_t jctx_bytes,
                                                   const stfs_kernel_st_config_t *st_cfg)
{
    stfs_st_context_t ctx;
    stfs_status_t rc = ea_k_expand_st_config(st_cfg, &ctx);

    if (rc != STFS_OK) {
        return rc;
    }
    /* 交给 50：它先清零上下文段，再把 `ctx` 整块拷走（`ctx->storage = *storage`）。 */
    return stfs_journal_attach_storage_ex(jctx_mem, jctx_bytes, &ctx);
}

/** ⑥ 的另一个调用方（v1.23.0 ⑩-1）：40 的**卷挂载上下文**。
 *
 * 为什么必须共用 `ea_k_expand_st_config`：驱动原先手写 24 处 `d->mctx.storage.x = …`，
 * 若这里再写一份展开，就等于**第二份映射表** —— 加一个字段时它会静默漏掉。
 * 判据：`test_kernel_types.c` 的映射断言 + 30 的 open 回读。
 *
 * `ctx` 是调用方给 `volume_open` 的 `ctx_storage`（首字段是 40 的挂载上下文，
 * 由 `ea_volume_open` 保证尺寸；本函数只做"把 30 的配置放进去"）。 */
static stfs_status_t ea_k_volume_attach_storage(void *ctx,
                                               const stfs_kernel_st_config_t *st_cfg)
{
    stfs_st_context_t sc;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = ea_k_expand_st_config(st_cfg, &sc);
    if (rc != STFS_OK) {
        return rc;   /* 布局不符/选项非法 ⇒ 一个字节都不写 */
    }
    /* 40 的挂载上下文里 `storage` 是**值内嵌**的 ⇒ 整块拷进去（不是取址）。
     * 这也是驱动那 24 处写法的唯一替代点。 */
    ((stfs_meta_context_t *)ctx)->storage = sc;
    return STFS_OK;
}

/* ── ⑧ 存储面（2/3）：S.M.A.R.T. 周期采样（v1.21.0，裁定 2 的接线口）---------
 * 契约**只有两参、没有 policy**：驱动永远传 NULL（实测 `stfs_win.c` 那处调用），
 * 而把 30 的 `stfs_st_smart_policy_t` 搬进契约 = 又把一个 30 类型变成 ABI
 * —— 正是这张表要避免的事。将来真需要 policy 再加 `smart_poll_ex`（只增不减）。
 *
 * 30 的实现面是 `stfs_st_smart_poll(handle, policy, out)` ⇒ 中间那参传 **NULL**，
 * **零 cast**：`handle` 两边都是 `stfs_handle_t`，`out` 两边都是 **API 自己的**
 * `stfs_device_health_t`（`storage.h` 的该入口本来就是公开类型）。
 *
 * 语义要点（别在适配器里"帮它判断"）：**无 S.M.A.R.T. 的宿主返回 OK 且
 * `smart_available == 0`** —— "没有传感器"不是错误；只有 `handle` 无效/越界才报错。
 */
/* ── ⑪ 日志重放（v1.24.0，B5 的最后一笔）------------------------------------
 * 为什么是**cast 透传**而不是逐字段抄（照抄 head_prefix 那条既有做法）：
 * 逐字段抄的话，05 里任何一个字段名写错就是**静默 0**（`JrnSeen=0` 这种值不会让挂载失败，
 * 只会让现场诊断骗人）；cast 形态下字段错了会在 `test_kernel_types.c` 的
 * `SAME_SIZE/SAME_OFF/SAME_FIELD_SIZE` 断言上当场炸。⇒ 正确性来自断言，不来自人工比对。
 *
 * `jctx_bytes` **必须原样透传**（不在本层重算）：那块内存是调用方按
 * `journal_ctx_bytes(cluster_size)` 分配的，只有调用方知道它多大；本层若自己重算
 * 就得先知道"这个卷的 cluster_size"，而这个入口拿不到卷句柄。
 * 尺寸由分配它的人给 —— 与 `journal_open_ex` 完全同形。 */
static stfs_status_t ea_k_journal_replay(void *jctx_mem, uint32_t jctx_bytes,
                                         stfs_kernel_journal_replay_diag_t *out)
{
    if (out == NULL || out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_INVALID_ARG;   /* fail-closed：不按错的布局写 */
    }
    return stfs_journal_replay_ex(jctx_mem, jctx_bytes, (stfs_replay_timing_t *)(void *)out);
}

/** v1.25.0 · 几何登记（AC-50.11 的接线口）：只做形态适配，不复制几何逻辑。
 *  `zone_count == 0` ⇒ 库按几何给默认片数（策略收在 50）；几何取自 ctx 自己，不多收参数。 */
static stfs_status_t ea_k_journal_region_set_from_geometry(void *jctx_mem, uint32_t jctx_bytes,
                                                           uint32_t zone_count)
{
    return stfs_journal_region_set_from_geometry_ex(jctx_mem, jctx_bytes, zone_count);
}

static stfs_status_t ea_k_smart_poll(stfs_handle_t handle, stfs_device_health_t *out)
{
    return stfs_st_smart_poll(handle, NULL, out);
}

/* ── 生产者：把 27 个成员填进**调用方**的表 ---------------------------------- */
/* --- v1.22.0 内核表 ⑨ 的四个适配器 -----------------------------------------
 * 全部只吃/只吐「不透明句柄 + stfs_kernel_types.h 的镜像类型」⇒ 不把包内布局带进 ABI。 */

/** ⑨-1 CRC32C：20 的唯一实现。**不许**在这里自己写一份哈希（第二份实现会漂）。 */
static uint32_t ea_kernel_crc32c(const void *data, uint32_t len)
{
    return stfs_sp_crc32c((const uint8_t *)data, (size_t)len);
}

/** ⑨-2 卷状态：**每次现读**（不是挂载时拷值）—— 这正是它存在的理由。
 *  判据：用「拷值」实现它 ⇒ RO→RW 重开后读到旧 flags ⇒ 必须红。 */
static stfs_status_t ea_kernel_volume_state(stfs_handle_t volume,
                                            stfs_kernel_volume_state_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL || out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_INVALID_ARG;   /* fail-closed：不按错的布局写 */
    }
    out->flags     = (uint32_t)ctx->storage.flags;
    out->read_only = ((ctx->storage.flags & (uint32_t)STFS_ST_OPEN_READ_ONLY) != 0u) ? 1u : 0u;
    out->txn_id    = (uint64_t)ctx->ledger.txn_id;
    /* v1.23.0：簇总数也现读（挂载期一次，之后不变）。**不许**由驱动用 sectors 自己算 ——
     * 那会把"簇 = 扇区 / (簇大小/512)"这条几何规则抄到内核侧（§14.4 一个规则一个实现点）。 */
    out->cluster_count = (uint64_t)ctx->storage.cluster_count;
    /* 存储层句柄：由 40 在 volume_open 内部建出（30 的 open 在它里面），之后不变。
     * 表里 smart_poll / cluster_is_bad 吃的就是它 —— 驱动不该为此去读 40 的上下文。 */
    out->storage_handle = ctx->storage_handle;
    return STFS_OK;
}

/** ⑨-3 改卷旗标：**白名单只有 READ_ONLY 一位**。
 *  为什么这么窄：这是内核特权操作，放开的位越多，后门面越大。
 *  建表位**不在这里** —— 它是挂载选项 STFS_MOUNT_INIT_TABLES（写盘动作必须显式表达意图）。 */
static stfs_status_t ea_kernel_volume_set_flags(stfs_handle_t volume, uint32_t set,
                                                uint32_t clear)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    const uint32_t allow = (uint32_t)STFS_ST_OPEN_READ_ONLY;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (((set | clear) & ~allow) != 0u) {
        return STFS_ERR_INVALID_ARG;   /* 白名单外的位：不认识的东西不猜 */
    }
    ctx->storage.flags = (ctx->storage.flags | (set & allow)) & ~(clear & allow);
    return STFS_OK;
}

/** ⑨-4 总账解析：把「4 个不变量的镜像」展开成 20 的上下文，转调 20 的唯一实现。
 *  为什么必须有它：驱动调 20 的 ledger_parse 就要 include safepath.h（吃 stfs_safe_context_t*）。 */
static stfs_status_t ea_kernel_ledger_parse(const stfs_kernel_device_desc_t *dev,
                                            stfs_kernel_ledger_t *out)
{
    stfs_safepath_v1_t sp;
    stfs_safe_context_t sc;
    stfs_safe_ledger_result_t lr;
    stfs_status_t rc;

    if (dev == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (dev->struct_size != (uint32_t)sizeof(*dev) ||
        out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_INVALID_ARG;   /* fail-closed：不按错的布局读/写 */
    }
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    rc = stfs_sp_get_safepath_v1(&sp);
    if (rc != STFS_OK) {
        return rc;
    }
    if (sp.ledger_parse == NULL) {
        return STFS_ERR_NOT_SUPPORTED; /* 没接线就是红，不假装解析过 */
    }
    memset(&sc, 0, sizeof(sc));
    sc.struct_size   = (uint32_t)sizeof(sc);
    sc.device        = dev->device;
    sc.cluster_size  = dev->cluster_size;
    sc.io_timeout_ms = dev->io_timeout_ms;
    sc.max_depth     = dev->max_depth;
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    rc = sp.ledger_parse(&sc, &lr);
    if (rc != STFS_OK) {
        return rc;   /* 解析不出合法总账 ⇒ 这不是我们的卷；不填假值 */
    }
    out->cluster_size = (uint64_t)lr.cluster_size;
    out->txn_id       = (uint64_t)lr.txn_id;
    return STFS_OK;
}

/* --- v1.23.0 内核表 ⑩ 的六个适配器 -----------------------------------------
 * 目标：让驱动**不再 include 任何包内头**（`safepath.h` / `storage.h` / `meta.h` /
 * `journal.h` / `stfs_block_alloc.h`）。每个适配器对应一组可数引用，注释里写明是哪组。 */

/** ⑩-2 槽池字节数：`capacity × sizeof(槽)`。**尺寸的推导点仍在 40**（`sizeof` 就在这里求）。
 *  返回 0 = 不支持（capacity == 0）或溢出 —— 两种都让调用方"分配 0 字节"，
 *  而 40 的 `slots_attach(ctx, NULL, 0)` 语义正是"本卷不支持打开对象"（如实降级）。
 *  为什么不用 `size_t`：契约侧宽度必须确定（32/64 位下 ABI 不能变）。 */
static uint64_t ea_k_slots_bytes(uint32_t capacity)
{
    if (capacity == 0u) {
        return 0u;   /* 0 个槽 = 不支持打开对象（40 的 slots_attach(NULL,0) 语义） */
    }
    /* 不做溢出检查：u32 容量 × 128 B 的上界约 5.5e11，装进 u64 恒不溢出。
     * 写一个恒假的溢出分支，等于给"我考虑过"发一张免死金牌 —— 那不是判据。 */
    return (uint64_t)capacity * (uint64_t)sizeof(stfs_meta_handle_slot_t);
}

/** ⑩-3 40 的 per-volume 缓冲尺寸：两个都是**带参宏** ⇒ 走函数（不进 `consts`）。
 *  `cluster_size` 由调用方给（它本来就知道自己要开多大的簇）；payload = 簇 − 簇头。 */
static stfs_status_t ea_k_meta_mem_plan(uint32_t cluster_size,
                                       stfs_kernel_meta_mem_sizes_t *out)
{
    uint32_t payload;

    if (out == NULL || out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_INVALID_ARG;   /* fail-closed：不按错的布局写 */
    }
    if (cluster_size <= (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    payload = cluster_size - (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
    /*
     * ★ 上界校验（维护者 2026-11-20，审计发现）：两个宏是 **u32 算术**，无上界时会在超大簇上**回绕**。
     *   实例（可复算）：
     *     stage     = align8(STAGE_CLUSTERS·payload) + WORK_BYTES（不含回绕时）
     *                 ⇒ payload = 13,421,568（cs = 13,421,576）时 640·payload + 131072 = 2^33
     *                    ⇒ 回绕成 **0** —— 违反“尺寸永不为 0”的契约；
     *     obj_sratch = OBJECT_MAX_CLUSTERS·payload
     *                 ⇒ payload = 33,554,432（cs = 33,554,440）时恰为 2^32 ⇒ 回绕成 **0**。
     *   为什么在库这边拒、而不是靠驱动 fail-closed：库声明的契约就得由库自己守住，
     *   否则“库给值、驱动照用”的缺陷只会以别层的崩溃形式暴露（维护者 2026-11-20 的要求）。
     *   用宏算边界，不写字面量（否则又是一份会漂的常量）。
     */
    if (payload > (uint32_t)((UINT32_MAX - (uint32_t)STFS_META_WORK_BYTES) /
                             (uint32_t)STFS_META_STAGE_CLUSTERS)) {
        return STFS_ERR_INVALID_ARG;   /* 暂存区尺寸会回绕 */
    }
    if (payload > (uint32_t)(UINT32_MAX / (uint32_t)STFS_META_OBJECT_MAX_CLUSTERS)) {
        return STFS_ERR_INVALID_ARG;   /* 读缓冲尺寸会回绕 */
    }
    out->stage_bytes       = (uint32_t)STFS_META_STAGE_BYTES(payload);
    out->obj_scratch_bytes = (uint32_t)STFS_META_OBJ_SCRATCH_BYTES(payload);
    return STFS_OK;
}

/** ⑩-4 真值常量：**逐字段引用各包的宏**。
 *
 * ⚠️ 这个函数里**不许出现任何字面量数字**（0 除外）：它存在的意义是"把值搬过来"，
 * 一旦在这里重新定义一个值，就是第二份常量 —— 而这里最方便写数字，也最容易漂。
 * `test_kernel_types.c` 的 `consts` 用例逐字段与包宏对照（改了包宏而没改这里 ⇒ 那个用例红）。 */
static stfs_status_t ea_k_consts(stfs_kernel_consts_t *out)
{
    if (out == NULL || out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_INVALID_ARG;   /* fail-closed：不按错的布局写 */
    }
    out->st_open_read_only                = (uint32_t)STFS_ST_OPEN_READ_ONLY;
    out->st_bitmap_cache_slots            = (uint32_t)STFS_ST_BITMAP_CACHE_SLOTS;
    out->storage_default_cluster_size     = (uint32_t)STFS_STORAGE_DEFAULT_CLUSTER_SIZE;
    out->storage_cluster_head_bytes       = (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;
    out->storage_bitmap_shard_record_bytes = (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
    out->meta_slot_dir                    = (uint32_t)STFS_META_SLOT_DIR;
    out->journal_scratch_head_off         = (uint32_t)STFS_JOURNAL_SCRATCH_HEAD_OFF;
    out->journal_layer_top                = (uint32_t)STFS_JOURNAL_LAYER_TOP;
    out->safepath_io_timeout_ms           = (uint32_t)STFS_SAFEPATH_IO_TIMEOUT_MS;
    out->safepath_max_depth               = (uint32_t)STFS_SAFEPATH_MAX_DEPTH;
    out->sp_device_magic                  = (uint32_t)STFS_SP_DEVICE_MAGIC;
    out->blk_alloc_purpose_reclaim        = (uint32_t)STFS_BLK_ALLOC_PURPOSE_RECLAIM;
    out->blk_alloc_purpose_normal         = (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL;
    out->blk_alloc_purpose_emergency      = (uint32_t)STFS_BLK_ALLOC_PURPOSE_EMERGENCY;
    out->blk_alloc_flag_allow_unknown_bad = (uint32_t)STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD;
    return STFS_OK;
}

/** ⑩-5 70 的 scratch 公式：**只转调 70 的宏**，不在这里重新推导 ceil(n/4)。 */
static uint64_t ea_k_blk_alloc_scratch_bytes(uint64_t total_clusters)
{
    return (uint64_t)STFS_BLK_ALLOC_SCRATCH_BYTES(total_clusters);
}

/** ⑩-6 50 的 scratch 公式：同上（`2 × payload` 的推导点在 50）。 */
static uint32_t ea_k_journal_scratch_bytes(uint32_t payload_bytes)
{
    return (uint32_t)STFS_JOURNAL_SCRATCH_BYTES(payload_bytes);
}

static stfs_status_t ea_kernel_table(stfs_kernel_v1_t *out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    out->struct_size = (uint32_t)sizeof(stfs_kernel_v1_t);
    out->abi_major   = (uint32_t)STFS_ABI_MAJOR;
    out->abi_minor   = (uint32_t)STFS_ABI_MINOR;
    out->reserved0   = 0u;

    /* ① 句柄槽 4（适配器：槽在契约侧是不透明 `void *`） */
    out->slots_attach = ea_k_slots_attach;
    out->slot_of      = ea_k_slot_of;
    out->slot_alloc   = ea_k_slot_alloc;
    out->slot_free    = ea_k_slot_free;

    /* ② meta 助手 1/2（**别名**：`uint32_t (const char *, const char *)` 逐字一致） */
    out->name_fold_eq = stfs_meta_name_fold_eq;

    /* ③ 存储面 1/3：坏簇查询（**别名**：签名逐字一致） */
    out->cluster_is_bad = stfs_st_cluster_is_bad;

    /* ④ 分配器 11（适配器：`ctx` 不透明 + 状态枚举换拼写） */
    out->blk_alloc_ctx_bytes   = ea_k_blk_alloc_ctx_bytes;
    out->blk_alloc_init        = ea_k_blk_alloc_init;
    out->blk_alloc_note_extent = ea_k_blk_alloc_note_extent;
    out->blk_alloc_seal        = ea_k_blk_alloc_seal;
    out->blk_alloc_reserve     = ea_k_blk_alloc_reserve;
    out->blk_alloc_release     = ea_k_blk_alloc_release;
    out->blk_alloc_states      = ea_k_blk_alloc_states;
    out->blk_alloc_space       = ea_k_blk_alloc_space;
    out->blk_alloc_diag        = ea_k_blk_alloc_diag;
    out->blk_alloc_hold        = ea_k_blk_alloc_hold;
    out->blk_alloc_unhold      = ea_k_blk_alloc_unhold;

    /* ⑤ 存储面 2/3：引导默认几何（适配器：出参结构类型） */
    out->geometry_default = ea_k_geometry_default;

    /* ⑥ meta 助手 2/2：路径解析（适配器：出参结构类型） */
    out->path_resolve = ea_k_path_resolve;

    /* ⑦ 日志 7：3 条别名 + 3 条适配器 + 1 条真展开（见 ⑥） */
    out->journal_head_init         = ea_k_journal_head_init;   /* 适配器：选项结构 */
    out->journal_ctx_bytes         = stfs_journal_ctx_bytes;   /* **别名** */
    out->journal_open_ex           = ea_k_journal_open_ex;     /* 适配器：选项结构 */
    out->journal_close_ex          = stfs_journal_close_ex;    /* **别名** */
    out->journal_head_write_ex     = stfs_journal_head_write_ex; /* **别名** */
    out->journal_head_read_ex      = ea_k_journal_head_read_ex;  /* 适配器：出参结构 */
    out->journal_attach_storage_ex = ea_k_journal_attach_storage_ex; /* 唯一真展开 */

    /* ⑧ 存储面 2/3：S.M.A.R.T. 周期采样（v1.21.0）—— 适配器：契约无 policy，
     *    30 的实现面中间那参传 NULL（零 cast，见上方块注释） */
    out->smart_poll = ea_k_smart_poll;

    /* ⑨ v1.22.0：让「驱动零包内头」可达的 4 个（27 → 31）
     * 纪律：这 4 个**不是**别名就是薄适配器，且签名里没有任何包内类型
     * ⇒ 驱动 include 本头的镜像类型即可，不必 include meta.h/safepath.h。 */
    out->crc32c           = ea_kernel_crc32c;
    out->volume_state     = ea_kernel_volume_state;
    out->volume_set_flags = ea_kernel_volume_set_flags;
    out->ledger_parse     = ea_kernel_ledger_parse;

    /* ⑩ v1.23.0：把「驱动包内 include」逐组归零的 6 个（31 → 37）
     * 每个都只吃/只吐镜像类型或整数 ⇒ 驱动 include 本头即可，不必再 include 五个包内头。 */
    out->volume_attach_storage     = ea_k_volume_attach_storage;      /* storage.h 那组 */
    out->slots_bytes               = ea_k_slots_bytes;                /* meta.h 的 15 处 */
    out->meta_mem_plan             = ea_k_meta_mem_plan;              /* meta.h 的 6 处公式 */
    out->consts                    = ea_k_consts;                     /* 15 个真值（5 个包） */
    out->blk_alloc_scratch_bytes   = ea_k_blk_alloc_scratch_bytes;    /* 70 的公式 */
    out->journal_scratch_bytes     = ea_k_journal_scratch_bytes;      /* 50 的公式 */
    out->journal_replay            = ea_k_journal_replay;             /* ⑪ 日志重放（B5 的最后一笔） */
    /* v1.25.0：几何登记（按区降级能力的接线口）。38 → 39 成员、320 → 328 B。 */
    out->journal_region_set_from_geometry_ex = ea_k_journal_region_set_from_geometry;

    return STFS_OK;
}

/* 唯一全局：`const` 装配表。切片推进时**只增不减**地补初始化器。 */
static const stfs_api_v1_t g_api = {
    .struct_size = (uint32_t)sizeof(stfs_api_v1_t),
    .abi_major   = (uint32_t)STFS_ABI_MAJOR,
    .abi_minor   = (uint32_t)STFS_ABI_MINOR,
    .reserved0   = 0u,
    /* 切片 1 已装配的唯一成员：库信息入口（签名与表的 `info` 成员逐字一致）。 */
    .info        = stfs_library_info,
    /* --- 切片 2a（E1-2a）：`safepath` ---------------------------------------
     * 归属包 20（L4 安全路径面的**唯一所有者**）；签名与表的 `safepath` 成员**逐字一致**
     * ⇒ 直接别名赋值，**零适配、零重写**（§14.2：调用方只调用不重写）。
     * 链接闭包自洽：`20/safepath.c` 只 include `safepath.h` + `stfs_disk_layout.h`
     * + `<stddef.h>`（见 `build.py` 的 `link_only` 说明）。 */
    .safepath    = stfs_sp_get_safepath_v1,
    /* --- 切片 2b（E1-2b）：包 40 的 6 条**逐字一致**面 ⇒ 同样是直接别名 ---------
     * 选型判据（可复用）：这 6 条的参数与返回值类型与 40 的实现面**完全一致** ⇒ 零适配。
     * 反之 `volume_open`（40 需要 `ctx` 首参）与 `volume_flush`/`snapshot_create`/
     * `subvol_create`（40 多一个 `out` 结构）**需要适配器** ⇒ 留给 E1-2c。
     * 链接闭包：40 的 6 源 + `30/storage*.c`(4) + `20/safepath*.c`(2)，
     * 与 40 自己 SPEC 的 `link_only` 口径**逐条一致**（见 build.py）。 */
    .volume_close      = stfs_meta_volume_close,
    .snapshot_destroy  = stfs_meta_snapshot_destroy,
    .snapshot_list     = stfs_meta_snapshot_list,
    .snapshot_clone    = ea_snapshot_clone,
    .subvol_destroy    = stfs_meta_subvol_destroy,
    .subvol_list       = stfs_meta_subvol_list,
    /* E1-2c：薄适配器 —— 只差一个 `out`（见文件上方块注释） */
    .snapshot_create   = ea_snapshot_create,
    .subvol_create     = ea_subvol_create,
    /* E2-A：卷作用域包装面（40 侧新增，见审计 §5.7 裁定一）—— 与 API 成员签名逐字一致 */
    .device_health     = stfs_meta_device_health,
    .bad_sector_report = stfs_meta_bad_sector_report,
    /* E2-B'：subject_query / subject_gen_map 两条**逐字一致** ⇒ 直接别名；
     *          subject_freeze / subject_handover 两条差一个参数 ⇒ 薄适配器（见文件上方） */
    /* E2：fs_check（40 侧卷作用域实现，签名与 API 成员逐字一致） */
    /* E2 补取证解锁：volume_query 直接别名；volume_flush / subject_handover 薄适配器 */
    .volume_query      = stfs_meta_volume_query,
    .volume_flush      = ea_volume_flush,
    .flush_ex          = ea_flush_ex,
    .discard           = ea_discard,
    /* alloc_walk：40 的角色→API 簇状态逐值映射 + 回调自持分页（见文件上方头注释） */
    .alloc_walk        = ea_alloc_walk,
    /* extent_query：40 的 stfs_meta_file_extent_query 与 API 成员**逐字一致** ⇒ 直接别名。
     * 分页游标是**字节偏移**（只由 40 解释，消费方只能原样回传）；页边界不切段。
     * 装不下（> 256 段）⇒ BUFFER_TOO_SMALL 且 entry_count = 0、next_offset = 起始偏移
     * （不给半份、不假装走完）。 */
    .extent_query      = stfs_meta_file_extent_query,
    /* subject_invalidate：80 侧实现已具备，05 薄转调（aux 区未启用 ⇒ NOT_SUPPORTED） */
    .subject_invalidate = ea_subject_invalidate,
    .volume_identify   = ea_volume_identify,
    .subject_handover  = ea_subject_handover,
    /* API v1.3.0：volume_open（调用方给 ctx 存储）+ 带卷的事务形态 */
    .dir_create        = ea_dir_create,
    .dir_enum          = ea_dir_enum,
    .dir_remove        = ea_dir_remove,
    .dir_rename        = ea_dir_rename,
    /* API v1.3.0 之后：dir_link 与 40 的实现面签名逐字一致 ⇒ 直接别名 */
    .dir_link          = stfs_meta_dir_link,
    /* R13 按主体删除：API 3 参 / 40 6 参 ⇒ 薄适配器（flags 保留必须 0） */
    .dir_remove_subject = ea_dir_remove_subject,
    /* API v1.14.0：dir_close（对称 `file_close`，只释放目录槽、**不改盘**）。
     * 签名 `stfs_status_t (stfs_handle_t volume, stfs_handle_t dir)` 与 40 的实现面
     * `stfs_meta_dir_close` **逐字一致** ⇒ 直接别名，零适配。
     * 归属：40（对象句柄空间的槽管理是 40 的唯一所有者）。 */
    .dir_close         = stfs_meta_dir_close,
    /* E2 §5.14：文件面两条与 40 的实现面签名逐字一致 ⇒ 直接别名 */
    .file_open         = stfs_meta_file_open,
    .file_close        = stfs_meta_file_close,
    .file_get_attr     = ea_file_get_attr,
    .file_query        = ea_file_query,   /* v1.10.0：驱动 iget 的按 id 取属性 */
    .file_set_attr     = ea_file_set_attr,
    .file_seek         = ea_file_seek,
    .file_ioctl        = ea_file_ioctl,
    .file_read         = ea_file_read,
    .file_truncate     = ea_file_truncate,
    .file_write        = ea_file_write,
    .dir_set_program_folder = ea_dir_set_program_folder,
    .volume_open       = ea_volume_open,
    .txn_commit_ex     = ea_txn_commit_ex,
    .txn_begin         = ea_txn_begin,
    .txn_abort_ex      = stfs_meta_txn_abort,
    .fs_check          = stfs_meta_fs_check,
    .checkpoint        = ea_checkpoint,
    .volume_format     = d0_volume_format,
    .defrag           = ea_defrag,
    .compact          = ea_compact,
    .reclaim          = ea_reclaim,
    /* E2：progress_query 与 40 的实现面签名逐字一致 ⇒ 直接别名 */
    .progress_query    = stfs_meta_progress_query,
    /* E2 §5.15：事件两面与 40 的实现面签名逐字一致 ⇒ 直接别名 */
    .event_drain       = stfs_meta_event_drain,
    .event_ack         = stfs_meta_event_ack,
    .subject_query     = stfs_meta_subject_query,
    .subject_gen_map   = stfs_meta_subject_gen_map,
    .subject_freeze    = ea_subject_freeze,
    /* --- 切片 E6：内核子表（`stfs.h` §13b，与 `safepath()` 同形）--------------
     * 表**不由本层持有**：`ea_kernel_table()` 把 27 个成员填进调用方的表
     * （与 `stfs_sp_get_safepath_v1()` 同源纪律：存储交还调用方、零新增全局）。
     * 逐成员接线依据见文件上方「切片 E6」块注释与 `verify/KERNEL-TABLE-PLAN.md`。 */
    .kernel            = ea_kernel_table,
};

stfs_status_t stfs_ea_cap_report(uint64_t *out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 能力位由**核心实现面**申报（本层不发明能力）：直接取包 40 的申报。
     * 40 的实现里 `STFS_CAP_NAND_CACHE` 恒为 0（二期冻结），故这里不会凭空多出能力位。 */
    return stfs_meta_impl_caps(out);
}

const stfs_api_v1_t *stfs_ea_table(void)
{
    return &g_api;
}

stfs_status_t stfs_library_info(stfs_library_info_t *out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    out->struct_size       = (uint32_t)sizeof(stfs_library_info_t);
    out->abi_major         = (uint16_t)STFS_ABI_MAJOR;
    out->abi_minor         = (uint16_t)STFS_ABI_MINOR;
    /* 能力位**如实**：取核心实现面（包 40）的申报；本层不发明能力。
     * 取不到时按 0 报（宁可少报，不可多报）。 */
    {
        uint64_t caps = 0ull;
        if (stfs_ea_cap_report(&caps) != STFS_OK) {
            caps = 0ull;
        }
        out->impl_caps = caps;
    }
    /* `supports_batch`：数据面（80 的 ring）尚未接线 ⇒ 如实 0。 */
    out->supports_batch    = 0u;
    /* `supports_safepath`：E1-2a 已把 L4 安全路径表接进来 ⇒ **事实为 1**。 */
    out->supports_safepath = 1u;
    out->api_version       = STFS_API_VERSION;
    out->vendor            = STFS_EA_VENDOR;
    out->build             = STFS_EA_BUILD;
    /* volume_ctx_bytes：如实报实现侧要求的上下文下限（2026-11-11 实测缺口）。
     *
     * 头文件声明了本字段，但实现从不写 ⇒ 调用方读到 0 ⇒ 按注释「0 = 该实现
     * 不需要调用方提供上下文」理解 ⇒ 不分配 ctx_storage ⇒ ea_volume_open 回
     * STFS_ERR_INVALID_ARG(-20) ⇒ 第三方只经公开 API 永远打不开卷，且错误码
     * 指向「参数不对」而非「缺上下文」。
     * 这与「死键」同族：契约有字段、实现从不写，而 0 的语义恰好是假话。 */
    out->volume_ctx_bytes  = EA_MAIN_BYTES;   /* 主区 = 40 上下文 + 宿主通道适配器 */
    /* aux_ctx_bytes：80 的 per-volume 实例（热缓存/世代映射）。**填公式不填死数**。
     * 0 的语义是「该层不启用」—— 之前一直不写这个字段，那个 0 恰好是**诚实的**
     * （05 确实没实现 aux 层）；现在实现了，就必须如实报出来。 */
    out->aux_ctx_bytes     = EA_AUX_BYTES;
    return STFS_OK;
}

stfs_status_t stfs_query_interface(uint16_t abi_major, uint16_t abi_minor,
                                   const stfs_api_v1_t **out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (abi_major != (uint16_t)STFS_ABI_MAJOR) {
        return STFS_ERR_ABI_MISMATCH;
    }
    /* minor 必须**精确匹配**（`stfs.h` §15：v1.8.0 起不再接受"更小的 minor"）。
     *
     * 这里原来写的是 `abi_minor > STFS_ABI_MINOR`（只拒"更高的"），于是**更小的 minor
     * 照样拿到表** —— 而契约当初改成精确匹配的理由是真实的：v1.5.0 把 `stfs_cluster_t`
     * 由 u32 宽化，并**调整过 `stfs_safe_ledger_result_t` 的字段次序**，那是非加性变更
     * 却只走了 MINOR。`struct_size` 机制只保护"尾部追加"，**保护不了字段次序变化**。
     * ⇒ 接受旧 minor 就是让旧调用方按旧布局读新表：静默错读，没有任何判据会红。
     *
     * 为什么"只拒更高"能活这么久：`test/test_assembly.c` 只测了 minor+1、没测 minor-1
     * —— 判据存在，但问的是另一半问题。现已在测试里补上 minor-1 的负对照。 */
    if (abi_minor != (uint16_t)STFS_ABI_MINOR) {
        return STFS_ERR_ABI_MISMATCH;
    }
    *out = &g_api;
    return STFS_OK;
}
