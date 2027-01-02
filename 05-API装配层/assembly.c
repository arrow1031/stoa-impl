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
 *   - 装配表：唯一全局、`const`。**未实现的成员一律指向"如实 NOT_SUPPORTED 的桩"**（issue #15，
 *     2026-12-09）：`NULL` 表位会被持表调用方踩成 0xC0000005，而 `-4` 是契约里的一等公民。
 *     "表里非 NULL" **不等于**"已实现"：状态仍以 `verify/api-coverage.md` 为准（未具备/延后），
 *     并由 `test/test_assembly.c` 逐条调用取证（2026-12-09 起 18 行 rc 必须全是 -4；
 *     另 2 行 `txn_commit`/`txn_abort` 已接真适配器，取证改成"反查失败 ⇒ -23 / 真事务 ⇒ 40 的码"）。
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
#include "d0_selfdesc.h"     /* 首扇区归类 d0_selfdesc_vbr_class（内核子表 ⑮，2026-12-16） */
#include "d0_format_marker.h" /* 半格式化意图记录 + 补全计划（内核子表 ⑳ format_resume，1b） */
#include "stfs_volhead.h"    /* 卷头 v3 的构造/校验（唯一实现在包 20；S6/S7 与回读校验用） */
#include "stfs_geo.h"       /* 30 的几何/单位算术唯一实现点（内核子表 ⑱ geo_ops；2026-12-16） */
#include "stfs_api_assembly_internal.h"  /* 包内 SPI：E3 整理执行面的阻塞项诊断（2026-11-13） */
#include "opcode_internal.h"  /* 包内 SPI：O1 的 opcode 派发表（工单 #16，2026-12-09） */
#include "chunk_sched_internal.h" /* 40 压缩空闲作业调度判定三函数（内核子表 ㉒ csg_defaults/csg_init/csg_tick；task-238） */
#include "meta_internal.h" /* 40 提交组配置/收口/待落数（内核子表 ㉗ commit_group_*；W1） */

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

/*
 * `recycle_sweep`（v1.27.0）：回收站清扫的**唯一生产入口** —— 「删除之后谁真正把簇还回去」。
 *
 * 为什么这一条必须进表（而不是让驱动直连 `stfs_meta_recycle_sweep`）：
 *   · 40 早就实现了完整回收（落 TOMB + 主体行 DEAD + 整个对象经 B10 归还），但**驱动零调用点**；
 *   · 驱动直连包根符号是 `windows-driver/abi_baseline.py` 的**门禁债**（`--expect-max 1`，
 *     且那 1 处是认盘闸门的 crc32c、有「表在这条路径上物理不存在」的时序理由）——
 *     本层没有任何时序理由，直连就是纯新增债务。
 *
 * 适配口径（与 `ea_dir_remove_subject` 同一纪律：只搬字段，不改语义）：
 *   · `out == NULL` 合法（调用方只要副作用）；
 *   · `out->struct_size` 必须**恰好**是 `sizeof(*out)`（fail-closed：布局不对就不写，
 *     宁可拒也不按错的布局写 —— 同 `ea_flush_ex`）；
 *   · 40 的结果结构**任何返回值下都有效**（它如实回报「扫了几条、回收几条、放了几簇」），
 *     所以**先拷贝字段、再返回 rc**：错误路径上调用方仍能看到部分进展，不必猜。
 *     这是 40 的既有契约（`meta.h` 该结构头注释原文），本层不发明第二种。
 */
static stfs_status_t ea_recycle_sweep(stfs_handle_t volume, uint32_t force,
                                      stfs_recycle_result_t *out)
{
    stfs_meta_recycle_result_t r;
    stfs_status_t rc;

    if (out != NULL && out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&r, 0, sizeof(r));
    r.struct_size = (uint32_t)sizeof(r);
    rc = stfs_meta_recycle_sweep(volume, force, &r);
    if (out != NULL) {
        out->considered        = r.considered;
        out->purged            = r.purged;
        out->expired           = r.expired;
        out->clusters_released = r.clusters_released;
    }
    return rc;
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
 *     簇数**」（快照与活卷共用旧对象、pack 成员共用 32 簇容器），Lead 已裁定不得当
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

/* ★v1.31.0（2026-12-16）：alloc-walk 的**只观测黑匣子**（不参与任何判定）。
 * 为什么：可写挂载回 -10 (ABI_MISMATCH)，唯一返回点是本文件 ea_walk_entry 的「未知 role」分支；
 *   05 没有写注册表通道，驱动也看不到 owner->kind ⇒ 先取证再改映射。 */
static volatile uint32_t ea_walk_entry_n = 0u;
static volatile uint32_t ea_walk_bad_n = 0u;
static volatile uint32_t ea_walk_bad_kind = 0u;

static stfs_status_t ea_walk_diag(uint32_t what, uint32_t *out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    switch (what) {
    case 1u: *out = ea_walk_entry_n;  return STFS_OK;   /* 进入 walk 的次数 */
    case 2u: *out = ea_walk_bad_kind; return STFS_OK;   /* 最近一次坏 owner->kind 原值 */
    case 3u: *out = ea_walk_bad_n;    return STFS_OK;   /* 坏次数 */
    default: return STFS_ERR_INVALID_ARG;
    }
}

/* ★v1.31.1（2026-12-16，任务 158）：锁表的**只观测**计数（不参与任何判定）。
 * 为什么必须经内核子表外传：槽数只有 40 知道（锁表在它的卷上下文里），驱动看不见 ⇒
 *   「关句柄后槽数回到 0」「因锁被拒可数」这两条判据在驱动侧**没有别的来源**。
 * 纪律与 `walk_diag` 完全同一条：纯观测、可空、老实现不给就跳过。
 * 为什么这里只是**薄转发**（不自己存计数）：计数的事实源是 40 的锁表；05 再存一份就是第二份真相。 */
static stfs_status_t ea_lock_diag(stfs_handle_t volume, uint32_t what, uint32_t *out)
{
    return stfs_meta_lock_diag(volume, what, out);
}

static stfs_status_t ea_walk_entry(void *cookie, stfs_cluster_t first, uint32_t count,
                                   const stfs_meta_used_extent_owner_t *owner)
{
    ea_walk_entry_n++;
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
        ea_walk_bad_n++;
        ea_walk_bad_kind = role;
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
    /* task-226：走「已用簇快照快路径」变体——cursor==0 且该卷的已用簇位图快照全量校验通过时
     * 直接按位图发合并区间（令牌相位 6）；快照缺失/异代/CRC 不符 ⇒ 内部回退慢路径 ex。
     * 口径：快路径对同一占用集给一致的 kind∈USED + 相同条目集合，但 owner 字段恒 0、
     * 无 NOT_MOVABLE/PACK_SHARED 标志（本适配器唯一的产品消费者是驱动 StfsWinAllocRebuild：
     * 只消费 first/count 标已用段，不看 owner/flags）。需要 owner 的调用方（归属探针）直调 ex。 */
    rc = stfs_meta_alloc_walk_ex_fast(volume, opts->cursor, ea_walk_entry, &w,
                                       0u /* 分页由回调按 cap 做，见头注释：照抄 max_extents 会越界写 */,
                                       &st, &next);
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

/* --- 归属探针的参考实现已挪进 footprint_sink.c（2026-12-14）--------------------
 * 归口：它和脚印面是**同一个桥** —— 70 的脚印契约与 40 的归属权威只有本层同时认识。
 * 声明仍在 footprint_internal.h（包内 SPI）；本文件只留 alloc_walk 适配器。 */

static stfs_status_t ea_subject_handover(stfs_handle_t volume, const stfs_subject_t *subject,
                                         const stfs_subject_t *target)
{
    stfs_meta_handover_result_t r;
    return stfs_meta_subject_handover(volume, subject, target, &r);
}

/* --- C5：宿主分配通道的适配器与装载入口已挪进 footprint_sink.c（2026-12-14）-----
 * 归口：通道是「归还 / 脚印」桥的入口（P4 的脚印接线就挂在它的 release_cooled 上）。
 * 本文件只保留**布局**（EA_MAIN_BYTES / EA_AUX_BYTES = ABI）与挂载面的字段清零。
 * 适配器块 ea_host_alloc_ctx_t 的定义随通道走，见 stfs_api_assembly_internal.h。 */

/* 05 的挂载上下文布局（**顺序即 ABI**，只有这里能定义）：
 *   [0, EA_MAIN_BYTES)                    40 的挂载上下文 + 宿主分配通道适配器
 *   [EA_MAIN_BYTES, +EA_AUX_BYTES)        80 的 per-volume 实例（aux 区）
 * 为什么 aux 必须是**同一块调用方内存的相邻一段**：40 的上下文与 80 的实例生命周期
 * 必须同开同关（否则会出现"卷关了、缓存还活着"的悬垂）。相邻一段是唯一不需要额外
 * 约定的形态；分两块就要在两处之间维护指针与所有权，那是第二套语义。
 * 不满足 ⇒ aux **不启用**（如实降级，subject_invalidate 返回 NOT_SUPPORTED），
 * **不**动态分配（本包零全局、零分配）。 */
#define EA_AUX_BYTES  ((uint32_t)STFS_TL_VOLUME_BYTES)   /* EA_MAIN_BYTES 见 stfs_api_assembly_internal.h */

/* --- API v1.3.0（MINOR）适配：per-volume 上下文存储 + 带卷的事务形态 -------------
 * `volume_open`：40 的挂载上下文是**调用方提供内存**的；v1.3.0 在选项结构**尾部追加**了
 * `ctx_storage`/`ctx_size` ⇒ 本层把存储转交 40，自身**零全局、零分配**（不足即拒）。
 * `txn_commit_ex`：40 的实现面多一个 `out` 结果结构 ⇒ 薄适配器（按值接收即弃）。
 * `txn_abort_ex` ：与 40 的 `stfs_meta_txn_abort` **签名逐字一致** ⇒ 直接别名（见表内）。
 */
uint32_t stfs_ea_main_bytes(void)
{
    return EA_MAIN_BYTES;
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

/* --- `stfs_volume_meta_mem_t` 的**旧尺寸下限**：加性闸门的唯一推导点 -------------------
 * 为什么不是 `!= sizeof(*mm)`（v1.23.0 留下的契约漂移，2026-12-14 修）：
 *   `stfs.h:1076` 对这段尾部追加承诺的是**加性** ——「旧调用方按旧 `struct_size` 自述，
 *   实现侧不读本字段（零行为变化）」。精确等长把"加一个字段"变成"破坏性变更"：
 *   旧宿主（按旧 sizeof 自述）拿到 `STFS_ERR_STRUCT_SIZE_INVALID`(-11) ⇒ **整卷挂不上**，
 *   而承诺里写的是"静默降级"。正确写法在同一份头里已有先例：
 *   `stfs.h:1049-1061` 的 `STFS_HOST_ALLOC_FNS_MIN_BYTES = offsetof(space_used)`。
 *
 * 本下限 = 「v1.23.0 最后一个字段的末端」= 旧调用方必然覆盖到的字节数：
 *   `offsetof(io_batch_bytes) + sizeof(io_batch_bytes)`。
 * 将来在尾部追加字段 ⇒ 本宏**不变**（`io_batch_bytes` 仍是旧末字段）⇒ 旧调用方继续被接受，
 * 新字段按"未给"处理（本层不读它们）。**不许**改回 `sizeof(*mm)`，那会让下一次追加
 * 重新变成破坏性变更。 */
#define STFS_VOLUME_META_MEM_MIN_BYTES                                          \
    ((uint32_t)(offsetof(stfs_volume_meta_mem_t, io_batch_bytes) +              \
                sizeof(((stfs_volume_meta_mem_t *)0)->io_batch_bytes)))

/** `meta_mem` 的**逐字段**存在性判据（与 `STFS_VOLUME_OPEN_OPTS_HAS` 同一写法，只是换结构）。
 *  尾部追加字段（v1.31.2 的 `commit_flush`）落在旧下限之后 ⇒ 旧调用方自述的 `struct_size`
 *  覆盖不到它，此时**一个字节都不许读**（读到的就是调用方结构之外的垃圾）。
 *  用法：`STFS_VOLUME_META_MEM_HAS(mm->struct_size, commit_flush) ? … : 0`。 */
#define STFS_VOLUME_META_MEM_HAS(declared, field)                               \
    ((uint32_t)(declared) >=                                                    \
     (uint32_t)(offsetof(stfs_volume_meta_mem_t, field) +                       \
                sizeof(((stfs_volume_meta_mem_t *)0)->field)))

/* --- `stfs_volume_open_options_t` 的**旧尺寸下限**：加性闸门的唯一推导点 ----------------
 * 为什么需要它（2026-12-14 修**越界读**）：
 *   本函数原来**完全不校验** `opts->struct_size`，却无条件读 `ctx_storage`(v1.3.0) /
 *   `host_alloc`(v1.6.0) / `meta_mem`(v1.23.0) 三个**尾部追加**字段。旧调用方按旧
 *   `struct_size` 自述时（`stfs.h:1076` 对 `meta_mem` 明写"实现侧不读本字段"），
 *   那三次读会**越过调用方结构末尾**去取指针 —— 拿到的不是 `-11`，是相邻栈/堆上的
 *   垃圾，再被当 `ctx_storage` 往里写、被当 `host_alloc` 解引用（**野指针**）。
 *
 * 下限 = 「v1.3.0 之前那版布局的末端」= `offsetof(reserved2) + sizeof(reserved2)`
 * （= 64，见 `fs-api-design/CHANGELOG.md` 的 64 → 80）。取它的理由：
 *   · 再短就连**必需字段** `ctx_storage` 都没自述到 ⇒ 那种调用方**永远挂不上**
 *     （下面第二条检查就 `INVALID_ARG`）；拒它不损失任何能工作的调用方，而 `-11`
 *     发生在**任何一次读之前**，不会先踩内存；
 *   · **不能**取 `sizeof(*opts)`：那会把"尾部追加字段"重新变成**破坏性变更**
 *     （v1.3.0 / v1.6.0 / v1.10.0 各自编译的调用方全被拒），与 `stfs.h:840-841`
 *     「只解释已知前缀字段」和 `stfs.h:1049-1061` 的加性口径相反 —— 上面
 *     `STFS_VOLUME_META_MEM_MIN_BYTES` 刚因为同样的理由被修过；
 *   · 将来再在尾部追加 ⇒ 本宏**不变**（`reserved2` 仍是旧末字段）⇒ 旧调用方继续被接受。
 *
 * `struct_size == 0` 同样拒：`stfs.h` 的通用口径是"调用方填自己编译时看到的大小"，
 * 0 不是任何一版的 sizeof，且**无法定位** `ctx_storage`（必需字段）⇒ fail-closed。
 * （40 的 `ledger.c:2127` 对**直调它**的调用方容忍 0；经本层进来的一律先过这里。） */
#define STFS_VOLUME_OPEN_OPTS_MIN_BYTES                                         \
    ((uint32_t)(offsetof(stfs_volume_open_options_t, reserved2) +               \
                sizeof(((stfs_volume_open_options_t *)0)->reserved2)))

/** 该字段是否被调用方自述的 `struct_size` 覆盖（逐字段判存在性的唯一写法）。
 *  用法：`STFS_VOLUME_OPEN_OPTS_HAS(ss, ctx_storage) ? opts->ctx_storage : NULL`。 */
#define STFS_VOLUME_OPEN_OPTS_HAS(declared, field)                              \
    ((uint32_t)(declared) >=                                                    \
     (uint32_t)(offsetof(stfs_volume_open_options_t, field) +                   \
                sizeof(((stfs_volume_open_options_t *)0)->field)))

static stfs_status_t ea_volume_open(const stfs_volume_open_options_t *opts,
                                    stfs_handle_t *out_volume,
                                    stfs_volume_info_t *out_info)
{
    /* 三个**尾部追加**字段的"有效值"：由调用方自述的 `struct_size` 逐字段判定
     * （见 `STFS_VOLUME_OPEN_OPTS_HAS`）。字段不存在 ⇒ NULL/0 = 未给，
     * 语义与调用方**显式**给 NULL/0 逐字相同 —— 绝不去读调用方结构之外的内存。 */
    void *ctx_storage;
    uint32_t ctx_size;
    const stfs_host_alloc_fns_t *host_alloc;
    const stfs_volume_meta_mem_t *meta_mem;
    /* ★task-208：引用计数表缓冲通道（meta_mem 尾追加；enable=0 ⇒ 全 0 ⇒ 不调 attach）。 */
    uint8_t *refcount_entries = NULL;
    uint32_t refcount_entries_bytes = 0u;
    uint32_t refcount_enable = 0u;

    if (opts == NULL || out_volume == NULL || out_info == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 尺寸闸门（推导见 `STFS_VOLUME_OPEN_OPTS_MIN_BYTES`）：**一个字节都不读**就拒。
     * 必须在任何 `opts->` 读取之前 —— 这正是本函数原来缺的那道闸门。 */
    if (opts->struct_size < STFS_VOLUME_OPEN_OPTS_MIN_BYTES) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    /* 逐字段判存在性（**不是**只判一次总闸门）：`ctx_storage` / `host_alloc` /
     * `meta_mem` 分属 v1.3.0 / v1.6.0 / v1.23.0 三次尾部追加 ⇒ 一个"比最旧版长、
     * 比最新版短"的调用方可能只有其中两个。每个字段用自己的 `offsetof + sizeof` 判。 */
    ctx_storage = STFS_VOLUME_OPEN_OPTS_HAS(opts->struct_size, ctx_storage)
                      ? opts->ctx_storage : NULL;
    ctx_size    = STFS_VOLUME_OPEN_OPTS_HAS(opts->struct_size, ctx_size)
                      ? opts->ctx_size : 0u;
    host_alloc  = STFS_VOLUME_OPEN_OPTS_HAS(opts->struct_size, host_alloc)
                      ? opts->host_alloc : NULL;
    meta_mem    = STFS_VOLUME_OPEN_OPTS_HAS(opts->struct_size, meta_mem)
                      ? opts->meta_mem : NULL;
    if (ctx_storage == NULL || ctx_size < EA_MAIN_BYTES) {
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
            ((uint8_t *)ctx_storage + sizeof(stfs_meta_context_t));
        hac0->fns = NULL;
        hac0->tl_state = 0u;
        /* WP2.1：两个冷却状态也由本层清零（install 有"被拒 ⇒ 一个字节都不写"的契约，
         * 不能由它负责初始化；而"有没有接通道"必须是确定的 0/1，不能读历史字节）。 */
        hac0->cooling_on = 0u;
        hac0->last_alloc_ns = 0u;
    }
    {
        stfs_status_t hrc = stfs_ea_host_alloc_install((void *)ctx_storage,
                                                       host_alloc, ctx_size);
        if (hrc != STFS_OK) {
            return hrc;   /* fail-closed：不静默降级成只读 */
        }
    }
    /* aux 区（80 的 per-volume 实例）：**给了空间就必须绑成功**（fail-closed）。
     * 没给空间 ⇒ 不启用（如实降级），subject_invalidate 会返回 NOT_SUPPORTED。 */
    if (ctx_size >= (uint32_t)(EA_MAIN_BYTES + EA_AUX_BYTES)) {
        stfs_tl_volume_t *tl = (stfs_tl_volume_t *)(void *)
            ((uint8_t *)ctx_storage + EA_MAIN_BYTES);
        ea_host_alloc_ctx_t *hac = (ea_host_alloc_ctx_t *)(void *)
            ((uint8_t *)ctx_storage + sizeof(stfs_meta_context_t));
        stfs_status_t trc = stfs_tl_volume_bind(tl, EA_AUX_BYTES,
                                                NULL /* 卷主体先给 NULL：只接失效面 */,
                                                ea_tl_block_read, ctx_storage,
                                                ea_tl_module_locate, ctx_storage);
        if (trc != STFS_OK) {
            return trc;   /* 空间给了却绑不上 ⇒ 拒绝挂载，不静默降级 */
        }
        hac->tl_state = 1u;
    }
    /* ★ v1.23.0：40 的 per-volume 缓冲（**调用方给内存**）。必须在 40 的 open **之前**落进去：
     * 40 在 open 里就按 stage / obj / io 三块决定自己的能力（有没有暂存区、走不走批写），
     * 事后再给等于"挂载完才发现没有暂存区"—— 那类"配置了但没生效"是最难查的一种。 */
    if (meta_mem != NULL) {
        const stfs_volume_meta_mem_t *mm = meta_mem;
        stfs_meta_context_t *mctx = (stfs_meta_context_t *)(void *)ctx_storage;

        /* 加性闸门（见 `STFS_VOLUME_META_MEM_MIN_BYTES`）：只要求调用方自述到**旧末字段**。
         * `struct_size > 下限`（将来更长的头）照收 —— 本层只读自己认识的字段，尾部新字段不读；
         * 连旧字段都没自述全 ⇒ 拒，且**一个字节都不写**（fail-closed，不按错的布局写）。 */
        if (mm->struct_size < STFS_VOLUME_META_MEM_MIN_BYTES) {
            return STFS_ERR_STRUCT_SIZE_INVALID;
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
        /* ★主体表行内存（加性字段）：指针/字节同进同退；旧调用方（旧 struct_size）不读。
         *   必须在 40 的 open 之前落进 mctx：40 在 open 里按 subject_row_memory/bytes 建行表。 */
        /* 门控按实际读取最远字段 subject_row_bytes（offset 96+4）算，避免 struct_size=96..103 读越界；
         * 未提供时显式清 0/0（ea_volume_open 不清 mctx 尾部，ctx 复用会残留旧指针）。 */
        if (STFS_VOLUME_META_MEM_HAS(mm->struct_size, subject_row_bytes)) {
            if ((mm->subject_row == NULL) != (mm->subject_row_bytes == 0u)) {
                return STFS_ERR_INVALID_ARG;
            }
            mctx->subject_row_memory = (void *)mm->subject_row;
            mctx->subject_row_bytes  = mm->subject_row_bytes;
        } else {
            mctx->subject_row_memory = NULL;
            mctx->subject_row_bytes  = 0u;
        }
        /* ★v1.31.2（建通道）：**提交点后置屏障**的开关。
         *   为什么在这里：驱动按纪律不读 40 的上下文（零包内头）⇒ 策略只能经 `meta_mem`
         *   递进来；本层是"把调用方给的策略搬进 40 上下文"的唯一位置（与 `io_batch_bytes`
         *   同一形状：调用方填策略、库不改默认）。
         *   归一：非 0 ⇒ 1（与 40 的 `if (ctx->commit_flush != 0u)` 逐字对齐）；旧调用方
         *   （自述 56 B）覆盖不到本字段 ⇒ **不读**，40 上下文里保持调用方自己清过的 0。 */
        if (STFS_VOLUME_META_MEM_HAS(mm->struct_size, commit_flush)) {
            mctx->commit_flush = (mm->commit_flush != 0u) ? 1u : 0u;
        }
        /* ★task-131（2026-12-16）：**回收站宽限秒数** —— 40 已有 `stfs_meta_recycle_configure`，
         *   本层只做"把调用方的策略搬进 40 上下文"这一件事（与 `commit_flush` 同一形状）。
         *   必须在 40 的 open **之前**：40 在 open 里就按 `ctx->recycle` 决定"这条删除进不进回收站"，
         *   事后再配等于"挂载完才发现宽限没生效"—— 那类"配置了但没生效"是最难查的一种。
         *   0 = 调用方没给（产品构建即如此）⇒ 不读、不调 ⇒ 40 保持默认「开 + 7 天软保留」。
         *   为什么不开新 ABI：裁定 `docs/POLICY-RULINGS-2026-12-16-B.md` 第一节；驱动按纪律不 include
         *   40 的头，这条策略只能经 `meta_mem` 递进来。 */
        if (STFS_VOLUME_META_MEM_HAS(mm->struct_size, recycle_grace_seconds) &&
            mm->recycle_grace_seconds != 0u) {
            stfs_meta_recycle_config_t rcfg;
            stfs_status_t rrc;

            memset(&rcfg, 0, sizeof(rcfg));
            rcfg.struct_size = (uint32_t)sizeof(rcfg);
            rcfg.enabled     = 1u;      /* 只压时长，不改开/关语义（关回收站是另一条裁定） */
            rcfg.grace_seconds = (uint64_t)mm->recycle_grace_seconds;
            rrc = stfs_meta_recycle_configure(mctx, &rcfg);
            if (rrc != STFS_OK) {
                return rrc;             /* 配置不上 ⇒ 拒绝挂载（不静默退回 7 天） */
            }
        }
        /* ★task-208（判据② 的缺口 A）：**引用计数表缓冲通道**。
         *   与 recycle_grace 同一形状：策略/内存写进调用方给的字段，05 只做搬运 + 在
         *   40 open 成功之后调挂载期入口。为什么在 open **之后**：attach 要读盘上的
         *   表 / 走对象图重建，那都依赖 open 已建好的 40 上下文（ledger / tables_present）。
         *   为什么 enable=0 时连指针都不看：加性承诺 —— 旧调用方按旧 struct_size 自述，
         *   这三个字段落在其结构之外（见 STFS_VOLUME_META_MEM_HAS）。 */
        if (STFS_VOLUME_META_MEM_HAS(mm->struct_size, refcount_enable)) {
            refcount_enable       = mm->refcount_enable;
            refcount_entries      = mm->refcount_entries;
            refcount_entries_bytes = mm->refcount_entries_bytes;
            if (refcount_enable != 0u) {
                /* 半给 / 尺寸错 ⇒ 在任何设备访问之前拒（不猜调用方意图）。 */
                if (refcount_entries == NULL ||
                    refcount_entries_bytes < (uint32_t)STFS_REFCOUNT_ENTRY_BYTES ||
                    (refcount_entries_bytes % (uint32_t)STFS_REFCOUNT_ENTRY_BYTES) != 0u) {
                    return STFS_ERR_INVALID_ARG;
                }
            } else {
                refcount_entries = NULL;
                refcount_entries_bytes = 0u;
            }
        }
    } else {
        /* meta_mem == NULL：同口径显式清掉主体表行内存映射，防 ctx 复用残留旧指针（task-18 ①）。 */
        stfs_meta_context_t *mctx0 = (stfs_meta_context_t *)(void *)ctx_storage;
        mctx0->subject_row_memory = NULL;
        mctx0->subject_row_bytes = 0u;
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
        stfs_meta_context_t *mctx = (stfs_meta_context_t *)(void *)ctx_storage;

        if ((opts->flags & (uint64_t)STFS_MOUNT_INIT_TABLES) != 0u) {
            if ((opts->flags & (uint64_t)STFS_MOUNT_READ_ONLY) != 0u) {
                return STFS_ERR_INVALID_ARG;
            }
            mctx->flags |= (uint32_t)STFS_META_OPEN_INIT_TABLES;
        } else {
            /* 不清位的代价见上：一次可写首开会把"建表"粘到后续每一次只读回退上。 */
            mctx->flags &= ~(uint32_t)STFS_META_OPEN_INIT_TABLES;
        }
        /* ★SELFHEAL 2（task-212）：② 态无账只读的**唯一映射点**（驱动→05→40）。
         *   公开位 STFS_MOUNT_ALLOW_DAMAGED_RO ⇒ 40 内部位 STFS_META_OPEN_DAMAGED_RO。
         *   必须与 READ_ONLY 同给（单独给 ⇒ INVALID_ARG：② 态只读放行，不许借此可写）。
         *   按请求置/清（与 INIT_TABLES 同纪律：不粘位）。默认 0 ⇒ 40 标志不变，
         *   总账不可用照旧失败（行为逐字相同）。 */
        if ((opts->flags & (uint64_t)STFS_MOUNT_ALLOW_DAMAGED_RO) != 0u) {
            if ((opts->flags & (uint64_t)STFS_MOUNT_READ_ONLY) == 0u) {
                return STFS_ERR_INVALID_ARG;
            }
            mctx->flags |= (uint32_t)STFS_META_OPEN_DAMAGED_RO;
        } else {
            mctx->flags &= ~(uint32_t)STFS_META_OPEN_DAMAGED_RO;
        }
        /* task-133 / B-01：公开白名单位 STFS_MOUNT_ALLOW_ATTR_MARK ⇒ 40 脏位自写内部位。
         * 与 INIT_TABLES 同纪律：按请求置/清（不粘位）；未带位时 attr_mark 一律 NOT_SUPPORTED。 */
        if ((opts->flags & (uint64_t)STFS_MOUNT_ALLOW_ATTR_MARK) != 0u) {
            mctx->flags |= (uint32_t)STFS_META_OPEN_ATTR_MARK;
        } else {
            mctx->flags &= ~(uint32_t)STFS_META_OPEN_ATTR_MARK;
        }
    }
    {
        stfs_status_t orc = stfs_meta_volume_open((stfs_meta_context_t *)ctx_storage,
                                                  opts, out_volume, out_info);

        if (orc != STFS_OK) {
            return orc;
        }
        /* ★task-208：refcount_enable=1 ⇒ 挂载成功后立刻 attach（表缓冲就位）。
         *   attach 失败（缓冲装不下盘上的表 / 视图上重建被拒等）⇒ 关掉刚打开的卷并
         *   如实上浮错误码 —— 不静默退回「关」（那会让调用方以为记账开着）。 */
        if (refcount_enable != 0u) {
            stfs_status_t arc = stfs_meta_refcount_attach_bytes(
                (stfs_meta_context_t *)ctx_storage, (void *)refcount_entries,
                refcount_entries_bytes);

            if (arc != STFS_OK) {
                (void)stfs_meta_volume_close(*out_volume);
                *out_volume = STFS_HANDLE_INVALID;
                return arc;
            }
        }
        return STFS_OK;
    }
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
     * 那会变成第二套语义（2026-11-12 Lead 裁定，lib-80-90-d0 提出：两层原本各说一套且零覆盖）。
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

/* --- 80 卷级实例的写路径/卸载接线（task-37，2026-12-15）---------------------------
 * 为什么这两处：`ea_subject_invalidate` 只接了**通知面**（外部推来的失效通知），而 80 的
 * 卷级实例还有两条真实生命周期入口没人调：
 *   · `stfs_tl_volume_invalidate` —— **权威递增**：40 的提交把受影响主体的世代推进 +1，
 *     本层把这份权威结果交给 80 的世代映射（缓存命中判定比较的就是它）。只在「映射里
 *     已经有该主体」时推进：映射是缓存索引，里面没有的主体不存在可失效的缓存条目；
 *     有 ⇒ 调 80 的唯一权威入口推进一格（40 一次提交里同一主体最多递一次；affected
 *     条目的 `gen` 字段可能是 0，不能拿它判世代——测试实测 file_truncate 就是 gen=0）。
 *   · `stfs_tl_volume_abort` —— **卸载**时丢弃未提交的暂存位（80 暂存位的生命周期
 *     归调用方；卷关了暂存不许跨生命周期存活）。
 * 未启用 aux（tl_state != 1）⇒ 一次都不调（与 subject_invalidate 同一降级口径）。 */
static void ea_tl_authoritative_bump(stfs_handle_t volume,
                                     const stfs_subject_t *subjects, uint32_t count)
{
    stfs_meta_context_t *ctx;
    ea_host_alloc_ctx_t *hac;
    stfs_tl_volume_t    *tl;
    uint32_t             i;

    if (subjects == NULL || count == 0u) {
        return;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL) {
        return;
    }
    hac = (ea_host_alloc_ctx_t *)(void *)((uint8_t *)ctx + sizeof(stfs_meta_context_t));
    if (hac->tl_state != 1u) {
        return;
    }
    tl = (stfs_tl_volume_t *)(void *)((uint8_t *)ctx + EA_MAIN_BYTES);
    for (i = 0u; i < count; i++) {
        stfs_gen_t cur = (stfs_gen_t)0u;
        if (stfs_tl_gen_map_current(&tl->gen_map, &subjects[i], &cur) != STFS_OK) {
            continue;   /* 映射里没有该主体：没有可失效的缓存条目 */
        }
        /* 40 的 affected 条目 gen 可能为 0（它只保证"主体身份"，不保证世代字段）；
         * 权威递增走 80 的**唯一入口**：推进一格（40 一次提交里同一主体最多递一次）。 */
        (void)stfs_tl_volume_invalidate(tl, &subjects[i]);
    }
}

static stfs_status_t ea_volume_close(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx != NULL) {
        ea_host_alloc_ctx_t *hac =
            (ea_host_alloc_ctx_t *)(void *)((uint8_t *)ctx + sizeof(stfs_meta_context_t));
        if (hac->tl_state == 1u) {
            stfs_tl_volume_t *tl =
                (stfs_tl_volume_t *)(void *)((uint8_t *)ctx + EA_MAIN_BYTES);
            (void)stfs_tl_volume_abort(tl);   /* 丢弃未提交暂存；幂等 */
            hac->tl_state = 0u;
        }
    }
    return stfs_meta_volume_close(volume);
}

static stfs_status_t ea_txn_commit_ex(stfs_handle_t volume, stfs_txn_id_t txn, uint32_t sync,
                                      stfs_seq_t *out_commit_seq, stfs_subject_t *affected,
                                      uint32_t *affected_count)
{
    stfs_meta_commit_result_t r;
    stfs_status_t rc = stfs_meta_txn_commit(volume, txn, sync, out_commit_seq,
                                            affected, affected_count, &r);
    if (rc == STFS_OK && affected != NULL && affected_count != NULL) {
        ea_tl_authoritative_bump(volume, affected, *affected_count);
    }
    return rc;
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
STFS_STATIC_ASSERT(sizeof(stfs_file_attrs_v2_t) == sizeof(stfs_meta_attr_v2_t),
                   "公开属性 v2 结构必须与 40 内部 stfs_meta_attr_v2_t 同尺寸（256）");

static stfs_status_t ea_file_get_attr(stfs_handle_t handle, uint32_t bypass_cache,
                                      stfs_file_attrs_t *out)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(handle, STFS_HANDLE_INVALID);
    stfs_meta_context_t *rctx = (slot == NULL) ? stfs_meta_ctx_of(handle) : NULL;
    stfs_handle_t vol;

    if (slot == NULL && rctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    /* ★oldtix3 残③④：卷句柄 = 根目录（没有句柄槽）；走 40 根属性通道。 */
    vol = (slot != NULL) ? slot->volume : handle;
    if (out != NULL && out->struct_size == (uint32_t)sizeof(stfs_file_attrs_v2_t)) {
        stfs_file_attrs_v2_t *o = (stfs_file_attrs_v2_t *)out;
        stfs_meta_attr_v2_t v2;
        stfs_status_t rc;

        memset(&v2, 0, sizeof(v2));
        rc = stfs_meta_attr_v2_get(vol, handle, &v2);
        if (rc != STFS_OK) { return rc; }
        memset(o, 0, sizeof(*o));
        o->v1 = v2.v1;
        o->v1.struct_size = (uint32_t)sizeof(*o);
        o->attr_ver = v2.attr_ver;
        o->attr_flags = v2.attr_flags;
        o->posix_mode = v2.posix_mode;
        o->uid = v2.uid;
        o->gid = v2.gid;
        o->special_bits = v2.special_bits;
        o->sd_cluster = v2.sd_cluster;
        o->sd_bytes = v2.sd_bytes;
        o->sd_crc32c = v2.sd_crc32c;
        o->xattr_cluster = v2.xattr_cluster;
        o->xattr_bytes = v2.xattr_bytes;
        o->xattr_crc32c = v2.xattr_crc32c;
        o->sec_flags = v2.sec_flags;
        o->reserved0 = v2.reserved0;
        memcpy(o->reserved, v2.reserved, sizeof(o->reserved));
        return STFS_OK;
    }
    if (rctx != NULL) {
        /* 卷根 v1 读：取根属性 v2 再回 v1 前缀（旧卷无记录 ⇒ 卷创建时刻合成）。 */
        stfs_meta_attr_v2_t v2;
        stfs_status_t rc;

        if (out == NULL) { return STFS_ERR_INVALID_ARG; }
        memset(&v2, 0, sizeof(v2));
        rc = stfs_meta_attr_v2_get(handle, handle, &v2);
        if (rc != STFS_OK) { return rc; }
        *out = v2.v1;
        out->struct_size = (uint32_t)sizeof(*out);
        return STFS_OK;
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
        stfs_meta_attr_v2_t v2;
        stfs_status_t qrc;

        memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
        out->class_      = (uint32_t)STFS_FILECLASS_DIRECTORY;
        out->link_count  = 1u;
        /* ★oldtix3 残③④：根属性现在有真值（卷根块 0 属性槽；无记录时 = 卷创建时刻）。 */
        memset(&v2, 0, sizeof(v2));
        qrc = stfs_meta_root_attr_get(volume, &v2);
        if (qrc == STFS_OK) {
            *out = v2.v1;
            out->struct_size = (uint32_t)sizeof(*out);
            out->class_ = (uint32_t)STFS_FILECLASS_DIRECTORY;
            if (out->link_count == 0u) { out->link_count = 1u; }
        }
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
    stfs_meta_context_t *rctx = (slot == NULL) ? stfs_meta_ctx_of(handle) : NULL;
    stfs_handle_t vol;

    if (slot == NULL && rctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    vol = (slot != NULL) ? slot->volume : handle;   /* ★oldtix3 残③④：卷句柄 = 根 */
    if (patch != NULL && patch->struct_size == (uint32_t)sizeof(stfs_file_attrs_patch_v2_t)) {
        const stfs_file_attrs_patch_v2_t *p = (const stfs_file_attrs_patch_v2_t *)patch;
        const uint64_t k_old = (uint64_t)STFS_ATTR_PATCH_SIZE_BYTES |
                               (uint64_t)STFS_ATTR_PATCH_COMPRESSION |
                               (uint64_t)STFS_ATTR_PATCH_ENCRYPTION |
                               (uint64_t)STFS_ATTR_PATCH_CREATED_NS |
                               (uint64_t)STFS_ATTR_PATCH_MODIFIED_NS |
                               (uint64_t)STFS_ATTR_PATCH_ACCESSED_NS |
                               (uint64_t)STFS_ATTR_PATCH_NTFS_ATTRS |
                               (uint64_t)STFS_ATTR_PATCH_CLASS;
        const uint64_t k_v2 = (uint64_t)STFS_ATTR_PATCH_POSIX_MODE |
                              (uint64_t)STFS_ATTR_PATCH_UID |
                              (uint64_t)STFS_ATTR_PATCH_GID |
                              (uint64_t)STFS_ATTR_PATCH_SPECIAL_BITS |
                              (uint64_t)STFS_ATTR_PATCH_SD_REF |
                              (uint64_t)STFS_ATTR_PATCH_XATTR_REF |
                              (uint64_t)STFS_ATTR_PATCH_SEC_FLAGS;
        uint64_t m = p->v1.mask;
        stfs_meta_attr_v2_t v2;
        stfs_status_t rc;

        if ((m & ~(k_old | k_v2)) != 0u) { return STFS_ERR_INVALID_ARG; }
        if ((m & (uint64_t)STFS_ATTR_PATCH_SIZE_BYTES) != 0u) { return STFS_ERR_NOT_SUPPORTED; }
        if ((m & ((uint64_t)STFS_ATTR_PATCH_COMPRESSION | (uint64_t)STFS_ATTR_PATCH_ENCRYPTION)) != 0u) {
            return STFS_ERR_NOT_SUPPORTED;   /* 能力位未宣称：拒写假属性（同旧路径） */
        }
        if ((m & ((uint64_t)STFS_ATTR_PATCH_SD_REF | (uint64_t)STFS_ATTR_PATCH_XATTR_REF)) != 0u) {
            return STFS_ERR_NOT_SUPPORTED;   /* raw 引用不入补丁：引用归 blob 通道所有（attr_blob_set 校验+回收） */
        }
        memset(&v2, 0, sizeof(v2));
        rc = stfs_meta_attr_v2_get(vol, handle, &v2);
        if (rc != STFS_OK) { return rc; }
        if ((m & (uint64_t)STFS_ATTR_PATCH_CLASS) != 0u && p->v1.class_ != v2.v1.class_) {
            return STFS_ERR_NOT_SUPPORTED;   /* v2 路径不改对象类别（class 由对象种类导出） */
        }
        if ((m & (uint64_t)STFS_ATTR_PATCH_CREATED_NS) != 0u) { v2.v1.created_ns = p->v1.created_ns; }
        if ((m & (uint64_t)STFS_ATTR_PATCH_MODIFIED_NS) != 0u) { v2.v1.modified_ns = p->v1.modified_ns; }
        if ((m & (uint64_t)STFS_ATTR_PATCH_ACCESSED_NS) != 0u) { v2.v1.accessed_ns = p->v1.accessed_ns; }
        if ((m & (uint64_t)STFS_ATTR_PATCH_NTFS_ATTRS) != 0u) {
            rc = stfs_meta_attr_v2_set_ntfs(&v2, p->v1.ntfs_attrs);
            if (rc != STFS_OK) { return rc; }
        }
        if ((m & (uint64_t)STFS_ATTR_PATCH_POSIX_MODE) != 0u) {
            rc = stfs_meta_attr_v2_set_mode(&v2, p->posix_mode);
            if (rc != STFS_OK) { return rc; }
        }
        if ((m & ((uint64_t)STFS_ATTR_PATCH_UID | (uint64_t)STFS_ATTR_PATCH_GID)) != 0u) {
            uint32_t uid = ((m & (uint64_t)STFS_ATTR_PATCH_UID) != 0u) ? p->uid : v2.uid;
            uint32_t gid = ((m & (uint64_t)STFS_ATTR_PATCH_GID) != 0u) ? p->gid : v2.gid;

            rc = stfs_meta_attr_v2_set_owner(&v2, uid, gid);
            if (rc != STFS_OK) { return rc; }
        }
        if ((m & (uint64_t)STFS_ATTR_PATCH_SPECIAL_BITS) != 0u) {
            rc = stfs_meta_attr_v2_set_special(&v2, p->special_bits);
            if (rc != STFS_OK) { return rc; }
        }
        if ((m & (uint64_t)STFS_ATTR_PATCH_SEC_FLAGS) != 0u) {
            if ((p->sec_flags & ~(uint32_t)STFS_ATTR_SEC_MASK) != 0u) { return STFS_ERR_INVALID_ARG; }
            v2.sec_flags = p->sec_flags;
        }
        rc = stfs_meta_attr_v2_set(vol, handle, &v2, affected, affected_count);
        if (rc == STFS_OK && affected != NULL && affected_count != NULL) {
            ea_tl_authoritative_bump(vol, affected, *affected_count);
        }
        return rc;
    }
    {
        stfs_status_t rc;

        if (rctx != NULL) {
            return STFS_ERR_NOT_SUPPORTED;   /* ★oldtix3：根属性只收 v2 补丁（v1 补丁无根属性通道） */
        }
        rc = stfs_meta_file_set_attr(vol, handle, patch, affected, affected_count);
        if (rc == STFS_OK && affected != NULL && affected_count != NULL) {
            ea_tl_authoritative_bump(vol, affected, *affected_count);
        }
        return rc;
    }
}

/* --- v1.32.0（属性并集 v2 B 段）：`attr_blob_get` / `attr_blob_set` 适配器 -----------
 * 两个成员只做槽句柄 → volume 的恢复，再转发 40 的 stfs_meta_attr_blob_get/set：
 *   语义（32 KiB 上限 / NO_SPACE / BUFFER_TOO_SMALL / NOT_FOUND / CORRUPT、父目录块惰性升 v2、
 *   旧 blob 回收、快照/批守卫）全在 40 —— 本层不复述任何判词（与 file_set_attr 同一分工）。
 *   set 成功后与 file_set_attr 同口径推进时间线（affected 主体）。 */
STFS_STATIC_ASSERT(STFS_ATTR_BLOB_SD == (uint32_t)STFS_META_ATTR_BLOB_SD &&
                   STFS_ATTR_BLOB_XATTR == (uint32_t)STFS_META_ATTR_BLOB_XATTR &&
                   STFS_ATTR_BLOB_MAX_BYTES == (uint32_t)STFS_META_ATTR_BLOB_MAX_BYTES,
                   "公开 blob 选择常量/上限必须与 40 内部同值");
STFS_STATIC_ASSERT(STFS_ATTR_SEC_MASK == (uint32_t)STFS_META_ATTR_SEC_MASK,
                   "公开 sec_flags 位必须与 40 内部同值");

static stfs_status_t ea_attr_blob_get(stfs_handle_t handle, uint32_t which,
                                      uint8_t *buf, uint32_t cap, uint32_t *out_len)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(handle, STFS_HANDLE_INVALID);

    if (slot == NULL) {
        /* F+：卷根（卷句柄 = 根目录句柄）无槽；根 SD 未物化 ⇒ 如实 NOT_FOUND（
         * 驱动 QUERY_SECURITY 回 NO_SECURITY_ON_OBJECT，而不是 INVALID_HANDLE）。 */
        if (stfs_meta_ctx_of(handle) != NULL) {
            if (out_len != NULL) { *out_len = 0u; }
            return STFS_ERR_NOT_FOUND;
        }
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_attr_blob_get(slot->volume, handle, which, buf, cap, out_len);
}

static stfs_status_t ea_attr_blob_set(stfs_handle_t handle, uint32_t which,
                                      const uint8_t *data, uint32_t len,
                                      stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(handle, STFS_HANDLE_INVALID);
    stfs_status_t rc;

    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_attr_blob_set(slot->volume, handle, which, data, len, affected, affected_count);
    if (rc == STFS_OK && affected != NULL && affected_count != NULL) {
        ea_tl_authoritative_bump(slot->volume, affected, *affected_count);
    }
    return rc;
}

/* --- v1.33.0（属性并集 v2 ② 创建时继承/umask/idmap）：create_profile_* + dir_create_ex ----
 * 公开 profile 与 40 内部结构逐字段同形（见下方静态断言）；适配器只做拷贝/槽→volume 恢复 +
 * dir_create_ex 的父句柄恢复（同 ea_dir_create）；校验/继承/复制语义全在 40。 */
STFS_STATIC_ASSERT(STFS_CREATE_PROFILE_SET == (uint32_t)STFS_META_CREATE_PROFILE_SET &&
                   STFS_ATTR_CREATE_UMASK_DEFAULT == (uint32_t)STFS_META_CREATE_UMASK_DEFAULT,
                   "公开创建模板常量必须与 40 内部同值");

static stfs_status_t ea_create_profile_set(stfs_handle_t volume, const stfs_attr_create_profile_t *profile)
{
    stfs_meta_create_profile_t m;

    if (profile == NULL || profile->struct_size != (uint32_t)sizeof(*profile)) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&m, 0, sizeof(m));
    m.struct_size = (uint32_t)sizeof(m);
    m.umask = profile->umask;
    m.uid = profile->uid;
    m.gid = profile->gid;
    m.special_bits = profile->special_bits;
    m.flags = profile->flags;
    return stfs_meta_create_profile_set(volume, &m);
}

static stfs_status_t ea_create_profile_get(stfs_handle_t volume, stfs_attr_create_profile_t *out)
{
    stfs_meta_create_profile_t m;
    stfs_status_t rc;

    if (out == NULL) { return STFS_ERR_INVALID_ARG; }
    memset(&m, 0, sizeof(m));
    rc = stfs_meta_create_profile_get(volume, &m);
    if (rc != STFS_OK) { return rc; }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->umask = m.umask;
    out->uid = m.uid;
    out->gid = m.gid;
    out->special_bits = m.special_bits;
    out->flags = m.flags;
    return STFS_OK;
}

static stfs_status_t ea_dir_create_ex(stfs_handle_t parent, const char *name,
                                      uint32_t program_folder_set, uint32_t program_folder,
                                      uint32_t create_special_bits,
                                      stfs_handle_t *out_handle, stfs_file_attrs_t *out_attrs)
{
    stfs_meta_handle_slot_t *slot;

    if (parent == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_ARG;
    }
    if (stfs_meta_ctx_of(parent) != NULL) {
        return stfs_meta_dir_create_special(parent, parent, name, program_folder_set,
                                            program_folder, create_special_bits,
                                            out_handle, out_attrs);
    }
    slot = stfs_meta_slot_of(parent, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_dir_create_special(slot->volume, parent, name, program_folder_set,
                                        program_folder, create_special_bits,
                                        out_handle, out_attrs);
}

/* --- v1.34.0（F+ 路）：attr_sd_assign 适配器（槽句柄 → volume + 校验 options 尺寸）--- */
static stfs_status_t ea_attr_sd_assign(stfs_handle_t handle, const stfs_sd_assign_options_t *opts)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(handle, STFS_HANDLE_INVALID);

    if (opts == NULL || opts->struct_size != (uint32_t)sizeof(*opts)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_attr_sd_assign(slot->volume, handle,
                                    opts->explicit_sd, opts->explicit_sd_bytes,
                                    opts->owner_sid, opts->owner_sid_bytes,
                                    opts->group_sid, opts->group_sid_bytes,
                                    opts->is_dir, opts->parent);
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
    {
        stfs_status_t rc = stfs_meta_dir_set_program_folder(slot->volume, handle, is_program,
                                                            propagate, affected, affected_count);
        if (rc == STFS_OK && affected != NULL && affected_count != NULL) {
            ea_tl_authoritative_bump(slot->volume, affected, *affected_count);
        }
        return rc;
    }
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
    /* P8 加性：旧 56B 读选项可用；更短的自述拒绝（不读尾部 hint）。 */
    if (opts->struct_size < STFS_READ_OPTIONS_MIN_BYTES) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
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
    {
        stfs_status_t rc = stfs_meta_file_truncate(slot->volume, handle, size,
                                                   affected, affected_count);
        if (rc == STFS_OK && affected != NULL && affected_count != NULL) {
            ea_tl_authoritative_bump(slot->volume, affected, *affected_count);
        }
        return rc;
    }
}

/* --- E2 §5.14：`file_write` 适配器（API 不带 volume，但 opts 带 handle）----------- */
static stfs_status_t ea_file_write(const stfs_write_options_t *opts, stfs_write_result_t *out)
{
    stfs_meta_handle_slot_t *slot;
    if (opts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* P8 加性：旧 64B 写选项可用；更短的自述拒绝（不读尾部 hint）。 */
    if (opts->struct_size < STFS_WRITE_OPTIONS_MIN_BYTES) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    slot = stfs_meta_slot_of(opts->handle, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    {
        stfs_status_t rc = stfs_meta_file_write(slot->volume, opts, out);
        if (rc == STFS_OK && out != NULL && out->affected != NULL &&
            out->affected_count != 0u) {
            ea_tl_authoritative_bump(slot->volume, out->affected, out->affected_count);
        }
        return rc;
    }
}

/* --- E2：`txn_begin` 薄适配器（40 的实现面多一个"信息出参"）------------------------
 * 事实核对：API 的 `txn_begin` **自带 volume**，与实现面同构 ⇒ 只差一个可选的 info 出参。
 */
static stfs_status_t ea_txn_begin(stfs_handle_t volume, uint32_t scope, uint64_t max_bytes,
                                  stfs_txn_id_t *out_txn)
{
    return stfs_meta_txn_begin(volume, scope, max_bytes, out_txn, NULL);
}

/* --- 公共输入选项的**加性尺寸下限**（2026-12-14；与 40/ledger.c 的
 *     STFS_META_OPEN_OPTS_MIN_BYTES、本层 volume_open 的 STFS_VOLUME_OPEN_OPTS_MIN_BYTES
 *     同一形态）----------------------------------------------------------------------
 *
 * 为什么不能再写 `opts->struct_size != sizeof(*opts)`：这些选项结构每一次尾部追加都按
 * `struct_size` 机制承诺"加性"（旧调用方按旧尺寸自述，实现侧不读新字段）；
 * 而 `!= sizeof` 把"调用方头比库新"直接判 -11 —— 承诺变成空话。
 * 同类缺口已经修过两轮（f16122d / cdcbe9e 的 05 侧、4ebded7 的 40 侧）；本层这 5 处是
 * 第三轮，统一收口成同一形态，免得下次尾部追加又重演"旧调用方挂不上"。
 *
 * 下限 = 「本层**真的读**的最后一个字段的末端」（offsetof + sizeof）：
 *   · 本层对 opts 的读取全部落在下限之内（逐处注释列明读了哪些字段）；
 *   · 尾部 `wait` / `reserved0` / `reserved1` 这类本层不解释的字段留在下限之外
 *     ⇒ 旧调用方按更短的自述也能过，且实现侧**一个字节都不读**它们；
 *   · 将来再在尾部追加 ⇒ 本宏**不变**，旧调用方继续被接受。
 * **不许**改回 `sizeof(*opts)`。 */
#define STFS_EA_OPT_MIN_BYTES(type_, last_)                                      \
    ((uint32_t)(offsetof(type_, last_) + sizeof(((type_ *)0)->last_)))

/* checkpoint：本层只读 `scope` / `wait`（`force` 未解释）⇒ 下限到 `wait` 末端（= 16）。 */
#define STFS_EA_CHECKPOINT_OPTS_MIN_BYTES                    \
    STFS_EA_OPT_MIN_BYTES(stfs_checkpoint_options_t, wait)
/* reclaim / compact：本层只读 `waste_threshold` / `stale_use_threshold`
 * （`stale_days` / `wait` / `reserved0` 未解释）⇒ 下限到 `stale_use_threshold` 末端（= 16）。 */
#define STFS_EA_RECLAIM_OPTS_MIN_BYTES                                     \
    STFS_EA_OPT_MIN_BYTES(stfs_reclaim_options_t, stale_use_threshold)
/* defrag：本层读 `fragment_threshold` / `allow_large_file_move` /
 * `allow_kernel_file_move`（`wait` / `reserved0` 未解释）
 * ⇒ 下限到 `allow_kernel_file_move` 末端（= 16）。 */
#define STFS_EA_DEFRAG_OPTS_MIN_BYTES                                      \
    STFS_EA_OPT_MIN_BYTES(stfs_defrag_options_t, allow_kernel_file_move)
/* kernel_st_config：本层**逐字段展开**到 `cluster_scratch_bytes`（`reserved1` 未解释）
 * ⇒ 下限到 `cluster_scratch_bytes` 末端（= 212，今天 sizeof = 216）。
 * 这条同时修掉一处与本仓说法相反的漂移：`stfs_kernel_types.h:511` 写"加项靠 struct_size
 * 管得住，不动 ABI"—— 原闸门 `!= sizeof` 却让"内核头比库新"直接挂不上。 */
#define STFS_EA_K_ST_CONFIG_MIN_BYTES                                       \
    STFS_EA_OPT_MIN_BYTES(stfs_kernel_st_config_t, cluster_scratch_bytes)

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
    if (opts->struct_size < STFS_EA_CHECKPOINT_OPTS_MIN_BYTES ||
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
    if (opts->struct_size < STFS_EA_RECLAIM_OPTS_MIN_BYTES ||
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
    if (opts->struct_size < STFS_EA_RECLAIM_OPTS_MIN_BYTES ||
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
    if (opts->struct_size < STFS_EA_DEFRAG_OPTS_MIN_BYTES ||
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


/* 70 的**近放置**分配（task-152 L4 的中间一跳）：ctx 不透明 + 命中一个不带 struct_size 的
 * 槽形态偏好结构 ⇒ 必须适配，不能别名。`place_hint` 的"采纳 / 未采纳"在这里**只搬不判**：
 * 70 说没采纳就是没采纳（簇照样发出），本层不改写它。 */
static stfs_kernel_blk_status_t ea_k_blk_alloc_reserve_place(void *ctx, uint64_t cluster_count,
                                                            uint32_t purpose,
                                                            uint64_t near_cluster,
                                                            uint64_t max_distance,
                                                            uint64_t *out_first_cluster,
                                                            uint32_t *out_adopted)
{
    stfs_blk_place_pref_t   pref;
    stfs_blk_place_result_t res;
    stfs_blk_status_t       st;

    pref.near_cluster = near_cluster;
    pref.max_distance = max_distance;
    pref.set          = 1u;
    pref.reserved0    = 0u;
    res.first_cluster = 0u;
    res.distance      = 0u;
    res.adopted       = 0u;
    res.why           = 0u;
    st = stfs_blk_alloc_reserve_place((stfs_blk_alloc_ctx_t *)ctx, cluster_count, purpose,
                                      &pref, &res, out_first_cluster);
    if (out_adopted != NULL) {
        *out_adopted = res.adopted;
    }
    return (stfs_kernel_blk_status_t)st;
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

/* ── ⑫ v1.26.0：到期驱动器（冷却 sweeper）5 条 --------------------------------
 * 与上面 11 条**同规**：`arena` / `alloc_ctx` 都是不透明内存（尺寸由实现给，本层只转指针、
 * 从不读字段），返回类型 `stfs_blk_status_t` ↔ `stfs_kernel_blk_status_t` 逐值相同 ⇒
 * 只做**值转换**、不做映射（映射会静默丢掉 `NO_SCRATCH` / `NOT_HELD` 这类信号型返回码，
 * 而驱动正是靠 `NO_SCRATCH` 决定「记不下就当场直落」）。
 * 出参 `stfs_kernel_cooling_diag_t` 是 70 `stfs_cooling_sweep_diag_t` 的布局镜像
 * （`SAME_SIZE` + 逐字段 `SAME_OFF` 在 `test/test_kernel_types.c`）⇒ 整块交出、不中转拷贝
 * （拷贝会把「写越界」这类缺陷在这里掩盖掉）。
 * `sweep` 的 `alloc_ctx` 与 `blk_alloc_release` 收的是**同一个**上下文：sweeper 内部就是调
 * 那条既有归还通道（不新增簇状态码、不新开释放路径）。 */
static uint64_t ea_k_blk_cooling_bytes(uint64_t total_clusters)
{
    return stfs_cooling_pending_bytes(total_clusters);
}

static stfs_kernel_blk_status_t ea_k_blk_cooling_init(void *arena, uint64_t arena_bytes,
                                                     uint64_t total_clusters, uint64_t bucket_ms,
                                                     uint64_t idle_threshold_ms)
{
    return (stfs_kernel_blk_status_t)stfs_cooling_pending_init(
        arena, arena_bytes, total_clusters, bucket_ms, idle_threshold_ms);
}

static stfs_kernel_blk_status_t ea_k_blk_cooling_pin(void *arena, uint64_t first_cluster,
                                                     uint64_t cluster_count, uint64_t now_ms)
{
    return (stfs_kernel_blk_status_t)stfs_cooling_pending_pin(
        arena, first_cluster, cluster_count, now_ms);
}

static stfs_kernel_blk_status_t ea_k_blk_cooling_sweep(void *arena, void *alloc_ctx,
                                                       uint64_t now_ms, uint32_t trim_state,
                                                       uint32_t scan_max,
                                                       stfs_kernel_cooling_diag_t *out)
{
    return (stfs_kernel_blk_status_t)stfs_cooling_sweep(
        arena, (stfs_blk_alloc_ctx_t *)alloc_ctx, now_ms, trim_state, scan_max,
        (stfs_cooling_sweep_diag_t *)(void *)out);
}

static stfs_kernel_blk_status_t ea_k_blk_cooling_diag(const void *arena,
                                                      stfs_kernel_cooling_diag_t *out)
{
    return (stfs_kernel_blk_status_t)stfs_cooling_pending_diag(
        arena, (stfs_cooling_sweep_diag_t *)(void *)out);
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
/* ── ⑱ 几何/单位算术（2026-12-16；内核子表 418 → 424 B 的那一个成员）──────────────
 * 形状：**一个版本化子结构**（`stfs_geo_ops_t`，首成员 struct_size），不是每函数一个表成员。
 * 理由见契约 §13b ⑱ 与 `30-存储抽象层/stfs_geo.h`：以后加算术只改子结构，本表不再动。
 *
 * 这里只做**一处适配**：段类型在契约侧叫 `stfs_kernel_st_segment_t`（布局镜像），
 * 在 30 侧叫 `stfs_st_segment_t`；两者逐字节同布局（`test_kernel_types.c` 的 SAME_SIZE 断言），
 * 故只换指针类型、不搬数值。其余 9 个成员**逐字别名**（签名与 30 完全一致）。
 *
 * 值一律取 30 的宏/函数（不在这里写第二个 512/4096）：静态初始化只用宏（编译期常量），
 * 所以 05 不持有任何自己的几何数字。 */
static uint32_t ea_k_geo_clusters_from_segments(const stfs_kernel_st_segment_t *segments,
                                                uint32_t segment_count,
                                                uint32_t cluster_size, uint32_t round,
                                                uint64_t *out_clusters)
{
    return stfs_geo_clusters_from_segments((const stfs_st_segment_t *)(const void *)segments,
                                           segment_count, cluster_size, round, out_clusters);
}

static const stfs_geo_ops_t g_ea_geo_ops = {
    (uint32_t)sizeof(stfs_geo_ops_t),        /* struct_size */
    0u,                                      /* flags：v1 恒 0 */
    (uint32_t)STFS_ST_SECTOR_BYTES,          /* sector_bytes = 512（契约事实） */
    (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES,
    (uint32_t)STFS_STORAGE_DEFAULT_CLUSTER_SIZE,
    (uint32_t)STFS_STORAGE_MIN_CLUSTER_SIZE,
    (uint32_t)STFS_STORAGE_MAX_CLUSTER_SIZE,
    (uint32_t)STFS_STORAGE_MAX_SEGMENTS,
    (uint32_t)sizeof(stfs_cluster_t),         /* cluster_width_bytes：类型事实，不是上界 */
    0u,                                      /* reserved0 */
    STFS_GEO_MAX_CLUSTERS,                    /* max_clusters：策略上界（与宽度无关） */
    stfs_geo_sectors_per_cluster,
    stfs_geo_payload_bytes,
    stfs_geo_cluster_size_valid,
    stfs_geo_clusters_of_bytes,
    stfs_geo_clusters_of_span,
    stfs_geo_cluster_span,
    ea_k_geo_clusters_from_segments,
    stfs_geo_sectors_of_bytes,
    stfs_geo_bytes_of_sectors,
    stfs_geo_bytes_of_clusters,
    stfs_geo_disk_lba,
    stfs_geo_sectors_fit,
    stfs_geo_reqmerge_scratch_bytes
};

static const stfs_geo_ops_t *ea_k_geo_ops(void)
{
    return &g_ea_geo_ops;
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
    /* `struct_size` 是"抄写头与本版是不是同一份布局"的**唯一凭据**：
     *   · 小于下限 ⇒ 拒（连本层**读**的最后一个字段都不全 ⇒ 一个字节都不读）；
     *   · 大于下限 ⇒ 收（内核头比库新是**加性**情形：本层只读自己认识的前缀，
     *     尾部新字段不读）；这条正是 `stfs_kernel_types.h:511` 写"加项靠 struct_size
     *     管得住，不动 ABI"的落地形态 —— 原 `!= sizeof` 让那句承诺直接是假的。
     * 那份内存是内核按**它的**头填的：本层只读下限内保证存在的字段，
     * 错读一个字段就等于把野指针当 `cluster_scratch` 交下去。 */
    if (st_cfg->struct_size < STFS_EA_K_ST_CONFIG_MIN_BYTES) {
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
    /*
     * ★task-100：`deallocate` 在 30 的 host_fns 尾部（30 已有 struct_size 门）。
     * 内核配置侧把它放在 `stfs_kernel_st_config_t` 尾部 ⇒ **必须按调用方的 struct_size 判**：
     * 旧驱动（216 B）不覆盖该字段 ⇒ 不读、置 NULL（安全降级）；新驱动（224 B）才抄。
     */
    if (st_cfg->struct_size >= STFS_EA_OPT_MIN_BYTES(stfs_kernel_st_config_t, deallocate)) {
        ctx.host.deallocate = st_cfg->deallocate;
    }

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
    /* ★2026-12-14（人类裁定：判断在库、驱动只转发）：**照抄** 40 挂载期算好的结论。
     *   本适配器**不做任何判断**、不读盘 —— 40 的 `ctx->status` 就是唯一实现点
     *   （`stfs_meta_volume_status()` 同源；不在热路径上再问一次 30 的位图可信度）。 */
    /* ★B-root：走 40 的公开查询面（每次按 ledger.vol_attrs 现算），不直接抄内部缓存字段。 */
    {
        stfs_meta_volume_status_t vst;
        memset(&vst, 0, sizeof(vst));   /* b226: 本文件 freestanding 约定用 memset（无 host 头）；原 RtlZeroMemory 未声明 */
        vst.struct_size = (uint32_t)sizeof(vst);
        if (stfs_meta_volume_status(volume, &vst) == STFS_OK) {
            out->dirty         = vst.dirty;
            out->dirty_verdict = vst.dirty_verdict;
            out->dirty_reasons = vst.dirty_reasons;
            out->needs_replay  = vst.needs_replay;
        } else {
            out->dirty            = ctx->status.dirty;
            out->dirty_verdict    = ctx->status.dirty_verdict;
            out->dirty_reasons    = ctx->status.dirty_reasons;
            out->needs_replay     = ctx->status.needs_replay;
        }
    }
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

/** task-133 / B-01：卷脏位自写（40 的 stfs_meta_ledger_attr_mark 的薄入口）。
 *  判断/持久化全在 40；本层只从卷句柄取 ctx 并转发，不做任何状态推导。 */
/* ㉗ 2026-12-30（W1）：40 提交组配置/收口/待落数（meta_internal.h 既有入口；零语义改写）。 */
static stfs_status_t ea_k_commit_group_config(stfs_handle_t volume, uint32_t n, uint32_t ms)
{
    return stfs_meta_commit_group_config(volume, n, ms);
}
static stfs_status_t ea_k_commit_group_close(stfs_handle_t volume)
{
    return stfs_meta_commit_group_close(volume);
}
static uint32_t ea_k_commit_group_pending(stfs_handle_t volume)
{
    return stfs_meta_commit_group_pending(volume);
}
/* ㉘ 2026-12-30（task-6）：按名查找直连 40 名字/主体索引（零语义改写：属性填充口径同 dir_enum）。 */
static stfs_status_t ea_k_dir_lookup_name(stfs_handle_t volume, stfs_handle_t parent,
                                          const char *name, stfs_dir_entry_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_subject_t psubj;
    stfs_meta_dirent_t de;
    stfs_meta_dir_head_t dh;
    stfs_file_attrs_t at;
    uint8_t *buf;
    uint32_t chunk = 0u;
    uint32_t got = 0u;
    uint32_t ver;
    uint32_t stride;
    stfs_status_t rc;

    if (ctx == NULL || name == NULL || out == NULL) { return STFS_ERR_INVALID_ARG; }
    if (out->struct_size != 0u && out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->obj_scratch == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (ctx->obj_scratch_bytes < (uint32_t)STFS_META_DIR_CAP_BYTES) { return STFS_ERR_NO_SPACE; }
    rc = stfs_meta_dir_parent_subject(volume, parent, &psubj);
    if (rc != STFS_OK) { return rc; }
    buf = ctx->obj_scratch;
    memset(&de, 0, sizeof(de));
    memset(&dh, 0, sizeof(dh));
    rc = stfs_meta_dir_find_entry_loaded(volume, &psubj, name, &de, &chunk, buf, &dh, NULL, &got);
    if (rc != STFS_OK) { return rc; }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->class_ = ((de.flags & STFS_META_DIRENT_FLAG_DIR) != 0u) ? 1u : 0u;
    out->name_len = (uint32_t)de.name_len;
    out->name = de.name;   /* 借用 40 obj_scratch：下一次 40 调用前有效 */
    out->program_folder = ((de.flags & STFS_META_DIRENT_FLAG_PROG) != 0u) ? 1u : 0u;
    out->subject = de.subject;
    memset(&at, 0, sizeof(at));
    at.struct_size = (uint32_t)sizeof(at);
    ver = (uint32_t)buf[4] | ((uint32_t)buf[5] << 8) | ((uint32_t)buf[6] << 16) |
          ((uint32_t)buf[7] << 24);
    stride = stfs_meta_attr_stride_for_version(ver);
    if (stride != 0u && (uint64_t)dh.attrs_off + (uint64_t)dh.attrs_cap <= (uint64_t)got &&
        stfs_meta_attrs_area_get_any(buf + dh.attrs_off, dh.attrs_cap, stride,
                                     de.attrs_slot, &at) == STFS_OK) {
        out->file_id = at.file_id;
        out->folder_id = at.folder_id;
        out->size_bytes = at.size_bytes;
        out->modified_ns = at.modified_ns;
        out->ntfs_attrs = at.ntfs_attrs;
        out->created_ns = at.created_ns;
        out->accessed_ns = at.accessed_ns;
        if (out->class_ == 0u) { out->class_ = at.class_; }
    }
    return STFS_OK;
}
/* ㉙ 2026-12-30（task-15 P0-1/P1-1）：提交组内部计数（只读；供驱动识别回滚/待落数）。 */
/* ㉚ 2026-12-31（b1350 diag）：40/30 空间闸门 NORMAL 拒绝累计（只读；全卷累计）。 */
static uint64_t ea_k_space_gate_nosp(void)
{
    return stfs_meta_space_gate_nosp();
}
static stfs_status_t ea_k_commit_group_stat(stfs_handle_t volume, uint32_t *out_count,
                                            uint64_t *out_seq, uint64_t *out_closes,
                                            uint64_t *out_rollbacks)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_ctx_internal_t *ci;

    if (ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    ci = stfs_meta_ctx_i(ctx);
    if (out_count != NULL) { *out_count = ci->cg_count; }
    if (out_seq != NULL) { *out_seq = ci->cg_seq; }
    if (out_closes != NULL) { *out_closes = ci->cg_closes; }
    if (out_rollbacks != NULL) { *out_rollbacks = ci->cg_rollbacks; }
    return STFS_OK;
}
/* ㉛ 2026-12-31（W1B Step D1b）：40 两段式 file_write 六成员的薄适配器。
 * 只转类型/结构（结果/能力镜像逐字段搬），不改语义；错误码原样上浮。 */
static uint32_t ea_k_file_write_prep_bytes(uint32_t max_write_len)
{
    return stfs_meta_file_write_prep_bytes(max_write_len);
}
static stfs_status_t ea_k_file_write_prepare_begin(stfs_handle_t volume,
        const stfs_write_options_t *opts, void *token, uint32_t token_bytes,
        stfs_write_prepare_result_t *out)
{
    stfs_meta_write_prep_result_t mres;
    stfs_status_t rc;
    if (out == NULL) { return STFS_ERR_INVALID_ARG; }
    if (out->struct_size != 0u && out->struct_size < (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(&mres, 0, sizeof(mres));
    mres.struct_size = (uint32_t)sizeof(mres);
    rc = stfs_meta_file_write_prepare_begin(volume, opts, token, token_bytes, &mres);
    if (rc == STFS_OK) {
        out->struct_size = (uint32_t)sizeof(*out);
        out->flags = mres.flags;
        out->reserved_clusters = mres.reserved_clusters;
        out->runs = mres.runs;
        out->data_bytes = mres.data_bytes;
        out->reserved0 = 0u;
    }
    return rc;
}
static stfs_status_t ea_k_file_write_prepare_data(stfs_handle_t volume, void *token,
        const stfs_write_options_t *opts)
{
    return stfs_meta_file_write_prepare_data(volume, token, opts);
}
static stfs_status_t ea_k_file_write_commit(stfs_handle_t volume, void *token,
        stfs_write_result_t *out)
{
    return stfs_meta_file_write_commit(volume, token, out);
}
static void ea_k_file_write_abort(stfs_handle_t volume, void *token)
{
    stfs_meta_file_write_abort(volume, token);
}
static stfs_status_t ea_k_file_write_prep_info(stfs_write_prep_info_t *out)
{
    stfs_meta_write_prep_info_t mi;
    stfs_status_t rc;
    if (out == NULL) { return STFS_ERR_INVALID_ARG; }
    if (out->struct_size != 0u && out->struct_size < (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(&mi, 0, sizeof(mi));
    mi.struct_size = (uint32_t)sizeof(mi);
    rc = stfs_meta_file_write_prep_info(&mi);
    if (rc != STFS_OK) { return rc; }
    out->struct_size = (uint32_t)sizeof(*out);
    out->caps = mi.caps;
    out->max_write_len = mi.max_write_len;
    out->max_runs = mi.max_runs;
    out->token_bytes_hint = mi.token_bytes_hint;
    out->reserved0 = 0u;
    return STFS_OK;
}

static stfs_status_t ea_kernel_volume_attr_mark(stfs_handle_t volume, uint64_t set,
                                                uint64_t clear, uint32_t *out_wrote)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_ledger_attr_mark(ctx, set, clear, out_wrote);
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
    /*
     * ★2026-12-15（b962，-6 的根）：**全字段**都要搬。
     *   旧实现只填了 cluster_size / txn_id —— 其余 11 格留 0（调用方 memset 过）。
     *   而 20 的 `stfs_safe_ledger_result_t` 与内核镜像 `stfs_kernel_ledger_t` 同为 88 B、
     *   字段逐一同名（test_kernel_types 的 SAME_SIZE/SAME_OFF 钉住），本适配器是**唯一**
     *   的搬运转折点；漏一格 = 驱动读到 0。
     *   后果（958/b960 现场）：驱动按 `led.root_log_cluster / journal_total_bytes /
     *   crossfile_* / checkpoint_cluster` 做**预标**，全 0 ⇒ 只标了 [0,1) ⇒ 建表/写分配
     *   落在簇 1..4（checkpoint 簇与根日志区）⇒ 后续日志/写把表像覆盖 ⇒ 再挂载读表
     *   CRC 不等 → STFS_ERR_CORRUPT(-6)。（加重回归见 test_assembly.c 的⑩）
     */
    out->struct_size            = (uint32_t)sizeof(*out);
    out->version                = lr.version;
    out->cluster_size           = lr.cluster_size;
    out->boot_entry_count       = lr.boot_entry_count;
    out->txn_id                 = (uint64_t)lr.txn_id;
    out->checkpoint_cluster     = (uint64_t)lr.checkpoint_cluster;
    out->crossfile_start_cluster= (uint64_t)lr.crossfile_start_cluster;
    out->root_log_cluster       = (uint64_t)lr.root_log_cluster;
    out->crossfile_clusters     = lr.crossfile_clusters;
    out->from_secondary         = lr.from_secondary;
    out->journal_total_bytes    = (uint64_t)lr.journal_total_bytes;
    out->secondary_lba          = (uint64_t)lr.secondary_lba;
    out->boot_table_lba         = (uint64_t)lr.boot_table_lba;
    out->boot_table_backup_lba  = (uint64_t)lr.boot_table_backup_lba;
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
     * ★ 上界校验（Lead 2026-11-20，审计发现）：两个宏是 **u32 算术**，无上界时会在超大簇上**回绕**。
     *   实例（可复算）：
     *     stage     = align8(STAGE_CLUSTERS·payload) + WORK_BYTES（不含回绕时）
     *                 ⇒ payload = 13,421,568（cs = 13,421,576）时 640·payload + 131072 = 2^33
     *                    ⇒ 回绕成 **0** —— 违反“尺寸永不为 0”的契约；
     *     obj_sratch = OBJECT_MAX_CLUSTERS·payload
     *                 ⇒ payload = 33,554,432（cs = 33,554,440）时恰为 2^32 ⇒ 回绕成 **0**。
     *   为什么在库这边拒、而不是靠驱动 fail-closed：库声明的契约就得由库自己守住，
     *   否则“库给值、驱动照用”的缺陷只会以别层的崩溃形式暴露（人类 2026-11-20 的要求）。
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

/* I7（2026-12-15）：USN 状态（内核镜像类型 → 40 的 meta.h 类型；逐字段搬运，不整结构强转） */
static stfs_status_t ea_k_usn_state(stfs_handle_t volume, stfs_kernel_usn_state_t *out)
{
    stfs_meta_usn_state_t s;
    stfs_status_t rc;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&s, 0, sizeof(s));
    s.struct_size = (uint32_t)sizeof(s);
    rc = stfs_meta_usn_state(volume, &s);
    if (rc != STFS_OK) {
        return rc;
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->active = s.active;
    out->journal_id = s.journal_id;
    out->first_usn = s.first_usn;
    out->next_usn = s.next_usn;
    out->count = s.count;
    out->capacity = s.capacity;
    out->dropped = s.dropped;
    out->reserved0 = 0u;
    out->reserved1 = 0u;
    return STFS_OK;
}

/* v1.31.0（ABI 1.31）定稿的**稳定内核子表形状**：392 B。
 * 为什么要有这个常量：老调用方（v1.31 及更早的驱动）把整个结构清零后再调 `kernel()`，
 * 它的 `struct_size` 入参恒为 0 —— 那是「未声明容量」，不是「容量 0 字节」。
 * 对这种调用方本层只承诺**这个前缀**：写满 392 B、回报 392 B，其余一个字节都不碰。
 * ⇒ 老驱动的「`== sizeof(自己的表)`」判据仍然成立，而新驱动多出来的尾成员不会被写进
 *   老缓冲（v1.31 的 walk_diag 之前正是这么越界的）。 */
#define STFS_EA_KTBL_COMPAT_BYTES 392u
/* 表头 = 4 × uint32。连表头都放不下的容量不是「老调用方」，是真错参。 */
#define STFS_EA_KTBL_MIN_BYTES 16u

STFS_STATIC_ASSERT(STFS_EA_KTBL_COMPAT_BYTES >= STFS_EA_KTBL_MIN_BYTES,
                   "兼容前缀必须至少装得下表头");
STFS_STATIC_ASSERT(STFS_EA_KTBL_COMPAT_BYTES <= (uint32_t)sizeof(stfs_kernel_v1_t),
                   "兼容前缀不得超过本版表尺寸");

/* ══════════════════════════════════════════════════════════════════════════
 * 内核子表 ⑳：format_resume —— 半格式化补全的内核入口（SELFHEAL 1b，2026-12-16）
 *
 * 为什么在 05 而不在 40/50：判据与计划本来就在 D0（`d0_resume_plan` 纯函数），而每一步落盘
 *   属于各自区域的所有者（40 的 ledger_format、50 的 journal head、20 的 volhead、D0 的
 *   marker）。只有装配层同时看得见 30/40/50/20/D0 的公开面 ⇒ 「观察 → 计划 → 写 → 回读」
 *   这条**编排**只能在这里；这里不重写任何一条规则（每个字节的计算都调用所有者）。
 * 与 1a（tools/d0_mkfs.c 的 --resume）：同一份计划（d0_resume_plan）、同一批所有者；
 *   工具那条多了 CLI 打印与宿主文件介质；这条是内核挂载路径可用的无分配版本。
 * 纪律：零分配（工作内存由调用方给）、零打印、零全局；执行点保护（无写回调 ⇒ BLOCKED、
 *   零写）；失败原样上抛，绝不报「已补好」。时钟不注入 ⇒ 40 的 created_ns = 0（同一份意图
 *   补两次产出字节级相同，C1）。
 * ══════════════════════════════════════════════════════════════════════════ */

#define EA_RS_CACHE_SLOTS 8u
/* 根日志区簇数：S5 的唯一写者是 1a 的工具面（MK_ROOT_LOG_CLUSTERS = 2，簇 2..3）——
 * 补全的目标态必须与它写下的字节一致，故这里照抄同一个值（不是第二份推导）。 */
#define EA_RS_ROOT_LOG_CLUSTERS 2u

static stfs_status_t ea_rs_read(stfs_sp_device_t *dev, uint64_t lba, uint8_t *sec)
{
    uint32_t done = 0u;
    uint32_t to = 0u;
    stfs_status_t rc;

    if (dev == NULL || dev->read_sectors == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    rc = dev->read_sectors(dev, lba, 1u, sec, STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &to);
    if (rc != STFS_OK) {
        return rc;
    }
    if (to != 0u || done != 1u) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    return STFS_OK;
}

static stfs_status_t ea_rs_write(stfs_sp_device_t *dev, uint64_t lba, const uint8_t *sec)
{
    uint32_t done = 0u;
    uint32_t to = 0u;
    stfs_status_t rc;

    if (dev == NULL || dev->write_sectors == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    rc = dev->write_sectors(dev, lba, 1u, sec, STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &to);
    if (rc != STFS_OK) {
        return rc;
    }
    if (to != 0u || done != 1u) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    return STFS_OK;
}

static uint32_t ea_rs_blank(const uint8_t *sec)
{
    uint32_t i;
    for (i = 0u; i < (uint32_t)STFS_ST_SECTOR_BYTES; i++) {
        if (sec[i] != 0u) {
            return 0u;
        }
    }
    return 1u;
}

/* 引导文件表：magic + 独立 CRC32C + entry_count<=4（包 20 的盘上约定，与 1a 工具同一判据）。 */
static uint32_t ea_rs_boot_ok(const uint8_t *sec)
{
    stfs_disk_boot_table_t bt;

    memcpy(&bt, sec, sizeof(bt));
    if (bt.magic != STFS_BOOT_TABLE_MAGIC) {
        return 0u;
    }
    if (bt.crc32c != stfs_sp_crc32c(sec, offsetof(stfs_disk_boot_table_t, crc32c))) {
        return 0u;
    }
    return (bt.entry_count <= 4u) ? 1u : 0u;
}

static uint32_t ea_rs_obs_step(int ok, int blank)
{
    return (ok != 0) ? D0_OBS_VALID : ((blank != 0) ? D0_OBS_ABSENT : D0_OBS_BROKEN);
}

/* 工作内存需求（字节）：[40 ctx][cluster scratch][bitmap cache][journal ctx][journal scratch][head]。
 * 布局与 d0_volume_format 的 [ctx][cluster][cache] 同形（同一批 40/30 契约），尾巴再加 S5 需要
 * 的 50 上下文 + 工作缓冲 + 头记录缓冲。调用方按 out->need_bytes 分配一次即可。 */
static uint64_t ea_rs_need_bytes(uint32_t cluster)
{
    uint32_t payload = STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(cluster);
    uint64_t cache = (uint64_t)EA_RS_CACHE_SLOTS *
                     (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
    return (uint64_t)sizeof(stfs_meta_context_t) + (uint64_t)cluster + cache +
           (uint64_t)sizeof(stfs_journal_context_t) +
           (uint64_t)STFS_JOURNAL_SCRATCH_BYTES(payload) + (uint64_t)payload;
}

/* 把调用方给的工作内存切成 40 上下文 + 各工作区（全零起步；不注入时钟）。 */
static stfs_meta_context_t *ea_rs_ctx_setup(uint8_t *base, uint32_t ctx_bytes,
                                            stfs_sp_device_t *dev, uint32_t cluster,
                                            uint64_t volume_sectors)
{
    uint32_t payload = STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(cluster);
    uint64_t cache = (uint64_t)EA_RS_CACHE_SLOTS *
                     (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
    uint64_t need = ea_rs_need_bytes(cluster);
    stfs_meta_context_t *ctx;

    if (base == NULL || (uint64_t)ctx_bytes < need) {
        return NULL;
    }
    memset(base, 0, (size_t)need);
    ctx = (stfs_meta_context_t *)(void *)base;
    ctx->struct_size = (uint32_t)sizeof(*ctx);
    ctx->storage.struct_size = (uint32_t)sizeof(ctx->storage);
    ctx->storage.safe.struct_size = (uint32_t)sizeof(ctx->storage.safe);
    ctx->storage.safe.device = (stfs_handle_t)(uintptr_t)dev;
    ctx->storage.safe.cluster_size = cluster;
    ctx->storage.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    ctx->storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    ctx->storage.cluster_scratch = base + sizeof(stfs_meta_context_t);
    ctx->storage.cluster_scratch_bytes = cluster;
    ctx->storage.cache_memory = base + sizeof(stfs_meta_context_t) + cluster;
    ctx->storage.cache_slots = EA_RS_CACHE_SLOTS;
    ctx->storage.cache_bytes = (uint32_t)cache;
    ctx->storage.geometry.struct_size = (uint32_t)sizeof(ctx->storage.geometry);
    ctx->storage.geometry.cluster_size = cluster;
    ctx->storage.partition_sectors = volume_sectors;
    ctx->host.struct_size = (uint32_t)sizeof(ctx->host);
    ctx->host.cookie = NULL;   /* 不分配簇、不取时钟（created_ns = 0） */
    /* 20 的 L4 安全路径表：40 的 ledger_load / read_copy 经 ctx->safepath 走（ledger_format 内部也
     * 会懒填，但只观测不格式化（k=7 清 marker）那条路径到不了那里 ⇒ 这里一次填好，口径同源）。 */
    (void)stfs_sp_get_safepath_v1(&ctx->safepath);
    (void)payload;
    return ctx;
}

/* 簇号 → 分区内 LBA：唯一实现点在包 30（stfs_st_cluster_lba）。开一个只读的 30 上下文问它、关掉。 */
static stfs_status_t ea_rs_cluster_lba(const stfs_meta_context_t *mctx, uint32_t cluster_size,
                                       uint64_t partition_sectors, stfs_cluster_t cluster,
                                       uint64_t *out_lba)
{
    stfs_st_context_t sctx;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_status_t rc;

    memset(&sctx, 0, sizeof(sctx));
    sctx.struct_size = (uint32_t)sizeof(sctx);
    sctx.safe = mctx->storage.safe;
    sctx.flags = STFS_ST_OPEN_READ_ONLY;
    sctx.cluster_scratch = mctx->storage.cluster_scratch;
    sctx.cluster_scratch_bytes = cluster_size;
    sctx.cache_memory = mctx->storage.cache_memory;
    sctx.cache_slots = EA_RS_CACHE_SLOTS;
    sctx.cache_bytes = (uint32_t)((uint64_t)EA_RS_CACHE_SLOTS *
                                  (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    sctx.partition_sectors = partition_sectors;
    sctx.geometry.struct_size = (uint32_t)sizeof(sctx.geometry);
    sctx.geometry.cluster_size = cluster_size;
    sctx.geometry.partition_sectors = partition_sectors;
    rc = stfs_st_open(&sctx, &h);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_st_cluster_lba(&sctx, cluster, out_lba);
    (void)stfs_st_close(h);
    return rc;
}

/* 盘上观测（d0_resume_plan 的输入）：每个区域用**它自己的判据**判空/可信/有内容但不可信。 */
static stfs_status_t ea_rs_observe(stfs_meta_context_t *ctx, stfs_sp_device_t *dev,
                                   const d0_marker_t *m, uint64_t volume_sectors,
                                   const d0_format_layout_t *lay, uint32_t have_ledger_ctx,
                                   d0_resume_obs_t *o)
{
    stfs_meta_ledger_view_t view;
    stfs_meta_ledger_verify_result_t vr;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    uint8_t vbr[STFS_ST_SECTOR_BYTES];
    uint8_t sup[STFS_ST_SECTOR_BYTES];
    stfs_status_t rc;
    uint32_t blank;
    uint32_t blank_p;

    memset(o, 0, sizeof(*o));
    o->struct_size = (uint32_t)sizeof(*o);
    o->capacity_sectors = volume_sectors;

    /* 卷头（v3，LBA0 主本 / LBA2 副本）：vbr_present = 主本带 STFSHEAD 魔数；
     * selfdesc = 两个扇区各自 stfs_volhead_verify() 全对（与 1a 工具同一口径）。 */
    rc = ea_rs_read(dev, (uint64_t)STFS_VOLHEAD_PRIMARY_LBA, vbr);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = ea_rs_read(dev, (uint64_t)STFS_VOLHEAD_COPY_LBA, sup);
    if (rc != STFS_OK) {
        return rc;
    }
    {
        uint32_t mi;
        uint32_t mok = 1u;

        for (mi = 0u; mi < 8u; mi++) {
            if (vbr[mi] != (uint8_t)STFS_VOLHEAD_MAGIC[mi]) {
                mok = 0u;
                break;
            }
        }
        o->vbr_present = (mok != 0u) ? D0_OBS_VALID : D0_OBS_ABSENT;
    }
    {
        stfs_volhead_t vh0;
        stfs_volhead_t vh2;
        stfs_status_t vrc;

        memset(&vh0, 0, sizeof(vh0));
        vh0.struct_size = (uint32_t)sizeof(vh0);
        memset(&vh2, 0, sizeof(vh2));
        vh2.struct_size = (uint32_t)sizeof(vh2);
        vrc = stfs_volhead_verify(vbr, (uint32_t)STFS_ST_SECTOR_BYTES,
                                  (uint32_t)STFS_VOLHEAD_PRIMARY_LBA, &vh0);
        if (vrc == STFS_OK) {
            vrc = stfs_volhead_verify(sup, (uint32_t)STFS_ST_SECTOR_BYTES,
                                      (uint32_t)STFS_VOLHEAD_COPY_LBA, &vh2);
        }
        blank = (uint32_t)((ea_rs_blank(vbr) != 0u && ea_rs_blank(sup) != 0u) ? 1 : 0);
        o->selfdesc = ea_rs_obs_step((vrc == STFS_OK) ? 1 : 0, (int)blank);
    }

    /* 引导表主/副。 */
    rc = ea_rs_read(dev, lay->primary_boot_table_lba, sec);
    if (rc != STFS_OK) {
        return rc;
    }
    blank = ea_rs_blank(sec);
    o->boot_primary = ea_rs_obs_step((int)ea_rs_boot_ok(sec), (int)blank);
    if (lay->boot_table_backup_lba != 0u) {
        rc = ea_rs_read(dev, lay->boot_table_backup_lba, sec);
        if (rc != STFS_OK) {
            return rc;
        }
        blank = ea_rs_blank(sec);
        o->boot_secondary = ea_rs_obs_step((int)ea_rs_boot_ok(sec), (int)blank);
    } else {
        o->boot_secondary = D0_OBS_ABSENT;
    }

    /* 总账主/副（要有 40 上下文才观测得了；调用方保证 have_ledger_ctx 时才有意义）。 */
    if (have_ledger_ctx != 0u && m != NULL && m->cluster_size != 0u) {
        rc = ea_rs_read(dev, (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA, sec);
        if (rc != STFS_OK) {
            return rc;
        }
        blank_p = ea_rs_blank(sec);
        blank = 0u;
        if (lay->secondary_ledger_lba != 0u) {
            rc = ea_rs_read(dev, lay->secondary_ledger_lba, sec);
            if (rc != STFS_OK) {
                return rc;
            }
            blank = ea_rs_blank(sec);
        }
        memset(&vr, 0, sizeof(vr));
        vr.struct_size = (uint32_t)sizeof(vr);
        rc = stfs_meta_ledger_verify(ctx, (uint32_t)STFS_CHECK_LEDGER, &vr);
        o->ledger_primary = ea_rs_obs_step((rc == STFS_OK && vr.primary_ok != 0u) ? 1 : 0,
                                           (int)blank_p);
        if (lay->secondary_ledger_lba != 0u) {
            o->ledger_secondary = ea_rs_obs_step((rc == STFS_OK && vr.secondary_ok != 0u) ? 1 : 0,
                                                 (int)blank);
        } else {
            o->ledger_secondary = D0_OBS_ABSENT;
        }
        if (o->ledger_primary == D0_OBS_VALID) {
            memset(&view, 0, sizeof(view));
            view.struct_size = (uint32_t)sizeof(view);
            if (stfs_meta_ledger_load(ctx, &view) == STFS_OK && view.valid != 0u &&
                view.from_secondary == 0u) {
                o->primary_view = view;
            }
        }
        /* 根日志区头（仅 TOOL 路径的目标态含 S5）。位置走 30 的分段映射，簇头 8 B 之后才是载荷。 */
        {
            uint64_t jlba = 0u;
            rc = ea_rs_cluster_lba(ctx, m->cluster_size, volume_sectors,
                                   (stfs_cluster_t)m->root_log_cluster, &jlba);
            if (rc != STFS_OK) {
                return rc;
            }
            rc = ea_rs_read(dev, jlba, sec);
            if (rc != STFS_OK) {
                return rc;
            }
            blank = ea_rs_blank(sec);
            {
                uint32_t magic = 0u;
                memcpy(&magic, sec + STFS_STORAGE_CLUSTER_HEAD_BYTES, sizeof(magic));
                o->journal_head = ea_rs_obs_step((magic == STFS_JOURNAL_HEAD_MAGIC) ? 1 : 0,
                                                 (int)blank);
            }
        }
    }
    return STFS_OK;
}

/* S5：根日志区头（仅 TOOL 路径）。头记录的构造/写回只经包 50（stfs_journal_head_init / _write）。 */
static stfs_status_t ea_rs_init_journal(stfs_meta_context_t *mctx, uint8_t *jctx_mem,
                                        uint8_t *scratch, uint32_t scratch_bytes,
                                        uint8_t *head, uint32_t head_bytes,
                                        uint32_t cluster, stfs_cluster_t root_cluster)
{
    stfs_journal_context_t *jctx = (stfs_journal_context_t *)(void *)jctx_mem;
    stfs_journal_open_options_t o;
    stfs_journal_head_init_options_t init;
    stfs_status_t rc;

    memset(jctx, 0, sizeof(*jctx));
    jctx->struct_size = (uint32_t)sizeof(*jctx);
    jctx->storage = mctx->storage;   /* 复用同一份存储配置（同一 I/O 通道） */
    jctx->scratch = scratch;
    jctx->scratch_bytes = scratch_bytes;
    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = cluster;
    o.root_cluster = root_cluster;
    rc = stfs_journal_open(jctx, &o);
    if (rc != STFS_OK) {
        return rc;
    }
    if (head_bytes != jctx->payload_bytes) {
        (void)stfs_journal_close(jctx);
        return STFS_ERR_INVALID_ARG;
    }
    memset(&init, 0, sizeof(init));
    init.struct_size = (uint32_t)sizeof(init);
    init.layer = STFS_JOURNAL_LAYER_TOP;
    init.folder_id = 1u;
    init.parent_folder_id = 0u;
    init.parent_slot = 0u;
    init.log_clusters = EA_RS_ROOT_LOG_CLUSTERS;
    init.entry_area_clusters = 1u;
    init.data_cluster = 0u;
    init.data_clusters = EA_RS_ROOT_LOG_CLUSTERS - 1u;
    init.generation = 1u;
    rc = stfs_journal_head_init(head, jctx->payload_bytes, &init);
    if (rc == STFS_OK) {
        rc = stfs_journal_head_write(jctx, root_cluster, head, jctx->payload_bytes);
    }
    (void)stfs_journal_close(jctx);
    return rc;
}

/* 回读校验：总账（40 ledger_load）+ 卷头两份（20 volhead_verify）+ 引导表（40 boot_probe）。 */
static stfs_status_t ea_rs_verify(stfs_meta_context_t *ctx, stfs_sp_device_t *dev)
{
    stfs_meta_ledger_view_t view;
    stfs_meta_boot_probe_result_t probe;
    stfs_volhead_t vh;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    stfs_status_t rc;

    memset(&view, 0, sizeof(view));
    view.struct_size = (uint32_t)sizeof(view);
    rc = stfs_meta_ledger_load(ctx, &view);
    if (rc != STFS_OK || view.valid == 0u) {
        return (rc != STFS_OK) ? rc : STFS_ERR_CORRUPT;
    }
    memset(&vh, 0, sizeof(vh));
    vh.struct_size = (uint32_t)sizeof(vh);
    rc = ea_rs_read(dev, (uint64_t)STFS_VOLHEAD_PRIMARY_LBA, sec);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_volhead_verify(sec, (uint32_t)STFS_ST_SECTOR_BYTES,
                             (uint32_t)STFS_VOLHEAD_PRIMARY_LBA, &vh);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&vh, 0, sizeof(vh));
    vh.struct_size = (uint32_t)sizeof(vh);
    rc = ea_rs_read(dev, (uint64_t)STFS_VOLHEAD_COPY_LBA, sec);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_volhead_verify(sec, (uint32_t)STFS_ST_SECTOR_BYTES,
                             (uint32_t)STFS_VOLHEAD_COPY_LBA, &vh);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&probe, 0, sizeof(probe));
    probe.struct_size = (uint32_t)sizeof(probe);
    rc = stfs_meta_boot_probe(ctx, &probe);
    return rc;
}

/* S6/S7：卷头两个扇区（纯构造归包 20 的 stfs_volhead_build；参数取自意图记录）。 */
static stfs_status_t ea_rs_write_volheads(stfs_sp_device_t *dev, const d0_marker_t *m)
{
    stfs_volhead_params_t vp;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    stfs_status_t rc;
    uint32_t k;
    uint32_t j;
    uint32_t ascii_ok = 1u;

    memset(&vp, 0, sizeof(vp));
    vp.struct_size = (uint32_t)sizeof(vp);
    vp.bytes_per_sector = (uint32_t)STFS_ST_SECTOR_BYTES;
    vp.cluster_size = m->cluster_size;
    vp.total_sectors = m->total_sectors;
    vp.head_generation = 1ull;
    memcpy(vp.volume_uuid, m->uuid, sizeof(vp.volume_uuid));
    /* 卷标：与 40 ledger_format 同一口径（纯 ASCII 才逐字符阔写成 UTF-16，否则留空）。 */
    for (j = 0u; j < (uint32_t)STFS_VOLHEAD_LABEL_CHARS; j++) {
        uint8_t ch = (uint8_t)m->label[j];
        if (ch == 0u || j >= (uint32_t)m->label_len) {
            break;
        }
        if (ch >= 0x80u) {
            ascii_ok = 0u;
            break;
        }
        vp.volume_label[j] = (uint16_t)ch;
    }
    if (ascii_ok == 0u) {
        memset(vp.volume_label, 0, sizeof(vp.volume_label));
    }
    for (k = 0u; k < 2u; k++) {
        uint32_t lba = (k == 0u) ? (uint32_t)STFS_VOLHEAD_PRIMARY_LBA
                                 : (uint32_t)STFS_VOLHEAD_COPY_LBA;
        vp.self_lba = lba;
        rc = stfs_volhead_build(sec, &vp);
        if (rc != STFS_OK) {
            return rc;
        }
        rc = ea_rs_write(dev, (uint64_t)lba, sec);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    return STFS_OK;
}

static stfs_status_t ea_k_format_resume(const stfs_volume_format_options_t *opts,
                                        stfs_kernel_format_resume_out_t *out)
{
    stfs_sp_device_t *dev;
    uint8_t sec_p[STFS_ST_SECTOR_BYTES];
    uint8_t sec_b[STFS_ST_SECTOR_BYTES];
    d0_marker_t m;
    d0_format_layout_t lay;
    d0_resume_obs_t obs;
    d0_resume_plan_t plan;
    stfs_status_t rc;
    uint32_t i;
    uint32_t why = D0_ACT_WHY_NONE;
    uint32_t cluster = 0u;
    uint64_t need = 0u;
    uint32_t have_ledger_ctx = 0u;
    stfs_meta_context_t *ctx = NULL;

    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    for (i = 0u; i < (uint32_t)sizeof(*out); i++) {
        ((uint8_t *)out)[i] = 0u;
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->action = D0_ACT_CANNOT;
    if (opts->struct_size < (uint32_t)sizeof(*opts)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (opts->device_desc == NULL ||
        opts->device_desc_size < (uint32_t)sizeof(stfs_sp_device_t)) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    dev = (stfs_sp_device_t *)opts->device_desc;
    if (stfs_sp_device_validate(dev) != STFS_OK) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->volume_sectors == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = d0_format_layout(opts->volume_sectors, &lay);
    if (rc != STFS_OK) {
        return rc;
    }

    /* ① 读意图记录（LBA 3/7）——这个动作的唯一输入。 */
    rc = ea_rs_read(dev, (uint64_t)D0_MARKER_LBA_PRIMARY, sec_p);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = ea_rs_read(dev, (uint64_t)D0_MARKER_LBA_BACKUP, sec_b);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&m, 0, sizeof(m));
    rc = d0_marker_select(sec_p, sec_b, &m, &why);
    if (rc == STFS_OK && m.cluster_size != 0u) {
        cluster = m.cluster_size;
        out->cluster_size = cluster;
        out->total_sectors = m.total_sectors;
    }

    /* ② 不需要工作内存就能定的前置结论：无 marker / 几何不符 / CLEAR 的完成证明。
     *    做法：只填「卷头 + 容量」两项观测，交 d0_resume_plan 下结论（同一份判据，不另写一条）。 */
    if (cluster == 0u ||
        (cluster != 0u && m.total_sectors != opts->volume_sectors) ||
        (cluster != 0u && m.state == D0_MARKER_STATE_CLEAR)) {
        rc = ea_rs_observe(NULL, dev, NULL, opts->volume_sectors, &lay, 0u, &obs);
        if (rc != STFS_OK) {
            return rc;
        }
        memset(&plan, 0, sizeof(plan));
        rc = d0_resume_plan(sec_p, sec_b, &obs, &plan);
        if (rc != STFS_OK) {
            return rc;
        }
        out->action = plan.action;
        out->why = plan.why;
        out->why_field = plan.why_field;
        out->observed_k = plan.observed_k;
        return STFS_OK;
    }

    /* ③ 其余情况要观测总账 ⇒ 需要工作内存。首调（ctx_storage==NULL/不足）报 need_bytes。 */
    need = ea_rs_need_bytes(cluster);
    out->need_bytes = (need > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)need;
    ctx = ea_rs_ctx_setup((uint8_t *)opts->ctx_storage, opts->ctx_size, dev, cluster,
                          opts->volume_sectors);
    if (ctx == NULL) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    have_ledger_ctx = 1u;

    rc = ea_rs_observe(ctx, dev, &m, opts->volume_sectors, &lay, have_ledger_ctx, &obs);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&plan, 0, sizeof(plan));
    rc = d0_resume_plan(sec_p, sec_b, &obs, &plan);
    if (rc != STFS_OK) {
        return rc;
    }
    out->action = plan.action;
    out->why = plan.why;
    out->why_field = plan.why_field;
    out->observed_k = plan.observed_k;
    if (plan.action != D0_ACT_DONE) {
        return STFS_OK;   /* NOOP / CANNOT / NOT_SUPPORTED：零写，结论在 out 里 */
    }

    /* ④ 执行点保护：没有写回调 ⇒ BLOCKED、零写（暂时性：换可写通道可再来）。 */
    if (dev->write_sectors == NULL) {
        out->action = D0_ACT_BLOCKED;
        out->why = D0_ACT_WHY_NO_WRITE_CHANNEL;
        return STFS_OK;
    }

    /* ⑤ 按计划写（每一步的字节都由意图记录唯一决定 => 幂等）。 */
    if (plan.need_ledger != 0u) {
        d0_format_request_t req;
        d0_format_result_t dres;

        memset(&req, 0, sizeof(req));
        memset(&dres, 0, sizeof(dres));
        dres.struct_size = (uint32_t)sizeof(dres);
        rc = d0_marker_to_format_request(&m, &req);
        if (rc == STFS_OK) {
            rc = d0_format_volume(ctx, &req, opts->volume_sectors, &dres);
        }
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (plan.need_journal != 0u) {
        uint32_t payload = STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(cluster);
        uint32_t jscratch_bytes = STFS_JOURNAL_SCRATCH_BYTES(payload);
        uint8_t *base = (uint8_t *)opts->ctx_storage;
        uint64_t off = (uint64_t)sizeof(stfs_meta_context_t) + (uint64_t)cluster +
                       (uint64_t)EA_RS_CACHE_SLOTS *
                       (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
        uint64_t off_jctx = off;
        uint64_t off_jscr = off_jctx + (uint64_t)sizeof(stfs_journal_context_t);
        uint64_t off_head = off_jscr + (uint64_t)jscratch_bytes;

        rc = ea_rs_init_journal(ctx, base + off_jctx, base + off_jscr, jscratch_bytes,
                                base + off_head, payload, cluster,
                                (stfs_cluster_t)m.root_log_cluster);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (plan.need_selfdesc != 0u) {
        rc = ea_rs_write_volheads(dev, &m);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (plan.clear_marker != 0u) {
        uint8_t clear[STFS_ST_SECTOR_BYTES];

        rc = d0_marker_build_clear(clear, &m);
        if (rc == STFS_OK) {
            rc = ea_rs_write(dev, (uint64_t)D0_MARKER_LBA_PRIMARY, clear);
        }
        if (rc == STFS_OK) {
            rc = ea_rs_write(dev, (uint64_t)D0_MARKER_LBA_BACKUP, clear);
        }
        if (rc != STFS_OK) {
            return rc;   /* 清不掉无害（下次只补清一次），但这一次要如实说没做成 */
        }
    }
    out->wrote = 1u;

    /* ⑥ 回读校验：不许「补了一部分就当成功」。 */
    rc = ea_rs_verify(ctx, dev);
    if (rc != STFS_OK) {
        return rc;
    }
    return STFS_OK;
}

/* ── ㉒ 2026-12-20（task-238）：40 压缩空闲作业调度三函数的表适配 ─────────────────────
 * 内核子表成员的类型是 stfs_kernel_types.h 的 `stfs_kernel_csg_*_t`（镜像）；40 的
 * `chunk_sched_internal.h` 类型与它同形 —— sizeof 断言 + 指针直传，零字段拷贝。 */
STFS_STATIC_ASSERT(sizeof(stfs_csg_config_t) == sizeof(stfs_kernel_csg_config_t),
                   "csg config 镜像尺寸不一致（改 40 字段序必须同步 stfs_kernel_types.h）");
STFS_STATIC_ASSERT(sizeof(stfs_csg_stats_t) == sizeof(stfs_kernel_csg_stats_t),
                   "csg stats 镜像尺寸不一致");
STFS_STATIC_ASSERT(sizeof(stfs_csg_env_t) == sizeof(stfs_kernel_csg_env_t),
                   "csg env 镜像尺寸不一致");
STFS_STATIC_ASSERT(sizeof(stfs_csg_decision_t) == sizeof(stfs_kernel_csg_decision_t),
                   "csg decision 镜像尺寸不一致");
static void ea_k_csg_defaults(stfs_kernel_csg_config_t *cfg)
{
    stfs_csg_defaults((stfs_csg_config_t *)(void *)cfg);
}
static void ea_k_csg_init(stfs_kernel_csg_stats_t *st)
{
    stfs_csg_init((stfs_csg_stats_t *)(void *)st);
}
static uint32_t ea_k_csg_tick(stfs_kernel_csg_stats_t *st, const stfs_kernel_csg_config_t *cfg,
                              const stfs_kernel_csg_env_t *env, stfs_kernel_csg_decision_t *out)
{
    return stfs_csg_tick((stfs_csg_stats_t *)(void *)st,
                         (const stfs_csg_config_t *)(const void *)cfg,
                         (const stfs_csg_env_t *)(const void *)env,
                         (stfs_csg_decision_t *)(void *)out);
}

/* ㉓ 2026-12-20（task-239 abi 清账）：40 的已用簇位图快照写开关（返回置位前原值 0/1）。
 * 语义只在 40（stfs_meta_used_bitmap_enabled / _set）；本层薄适配：读原值 → 写新值 → 回原值。 */
static uint32_t ea_k_used_bitmap_set(uint32_t on)
{
    uint32_t prev = stfs_meta_used_bitmap_enabled();

    stfs_meta_used_bitmap_set((on != 0u) ? 1 : 0);
    return prev;
}

/* ── ㉔ 2026-12-20（task-240 236b-05）：40 压缩映射（map3）移交的表适配 ─────────────────────
 * 这层只做三件事：`file` 槽→volume（与其它适配器同一处规则）、按属性 size 问 40 的工作区方案、
 * ABI 入参/出参逐项搬运。批准闸门 / 工作区尺寸公式 / 省簇门槛全在 40 —— **不在这里再推导一次**。 */
static stfs_status_t ea_k_compress_handoff(stfs_handle_t file, const stfs_kernel_compress_req_t *kq,
                                           uint8_t *work, uint32_t work_bytes,
                                           stfs_kernel_compress_out_t *ko)
{
    stfs_meta_handle_slot_t *slot;
    stfs_file_attrs_t attrs;
    stfs_meta_compress_work_plan_t plan;
    stfs_meta_compress_req_t rq;
    stfs_meta_compress_io_t io;
    stfs_meta_compress_result_t res;
    stfs_status_t rc;
    uint32_t off;

    if (kq == NULL || ko == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((kq->struct_size != 0u && kq->struct_size < (uint32_t)sizeof(*kq)) ||
        (ko->struct_size != 0u && ko->struct_size < (uint32_t)sizeof(*ko))) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (kq->flags != 0u) {
        return STFS_ERR_INVALID_ARG;       /* 保留位：不认识的东西不猜 */
    }
    memset(ko, 0, sizeof(*ko));
    ko->struct_size = (uint32_t)sizeof(*ko);
    slot = stfs_meta_slot_of(file, STFS_HANDLE_INVALID);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    attrs.struct_size = (uint32_t)sizeof(attrs);
    rc = stfs_meta_file_get_attr(slot->volume, file, 0u, &attrs);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_compress_work_plan((uint64_t)attrs.size_bytes, kq->chunk_pages, &plan);
    if (rc != STFS_OK) {
        return rc;
    }
    ko->need_bytes = plan.total_bytes;
    if (work == NULL || work_bytes < plan.total_bytes) {
        return STFS_ERR_BUFFER_TOO_SMALL;  /* 两段调用：先问尺寸（need_bytes），再按它分配 */
    }
    if ((((uintptr_t)work) & 7u) != 0u) {
        return STFS_ERR_INVALID_ARG;       /* 工作区必须 8 字节对齐（六段就势对齐） */
    }
    memset(&io, 0, sizeof(io));
    off = 0u;
    io.src = work + off;        io.src_cap = plan.src_bytes;           off += plan.src_bytes;
    io.data = work + off;       io.data_cap = plan.data_bytes;         off += plan.data_bytes;
    io.table = work + off;      io.table_cap = plan.table_bytes;       off += plan.table_bytes;
    io.scratch = work + off;    io.scratch_cap = plan.scratch_bytes;   off += plan.scratch_bytes;
    io.page_buf = work + off;   io.page_buf_cap = plan.page_bytes;     off += plan.page_bytes;
    io.lz4_workspace = (void *)(work + off);
    io.lz4_workspace_bytes = plan.lz4_bytes;
    io.struct_size = (uint32_t)sizeof(io);
    memset(&rq, 0, sizeof(rq));
    rq.struct_size = (uint32_t)sizeof(rq);
    rq.chunk_pages = kq->chunk_pages;
    rq.min_saving_permille = kq->min_saving_permille;
    rq.approved = kq->approved;
    rq.job_id = kq->job_id;
    rq.approver_id = kq->approver_id;
    rq.record_crc32c = kq->record_crc32c;
    rq.approved_at_ms = kq->approved_at_ms;
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    rc = stfs_meta_file_compress_handoff(slot->volume, file, &rq, &io, &res);
    ko->status = res.status;
    ko->file_size = res.file_size;
    ko->chunk_pages = res.chunk_pages;
    ko->data_clusters = res.data_clusters;
    ko->table_clusters = res.table_clusters;
    ko->saved_permille = res.saved_permille;
    ko->data_bytes = res.data_bytes;
    ko->table_bytes = res.table_bytes;
    ko->source_crc32c = res.source_crc32c;
    ko->verify_pages = res.verify_pages;
    ko->ordered_clusters = res.ordered_clusters;
    ko->data_first_cluster = res.data_first_cluster;
    ko->table_first_cluster = res.table_first_cluster;
    return rc;
}

/* ── ㉕ 2026-12-20（task-242 236d）：40 压缩待压作业队列表的表适配 ─────────────────────────
 * 零再推导：op/pages 原样转给 40 的 stfs_meta_compress_queue(op, pages)（语义见 meta.h）；返回值就是
 *   40 的「当前待压页数」（QUERY 当前 / PUSH 入队后 / CONSUME 消费后 / RESET 清前）。
 * 进程级（无卷 handle）：与 used_bitmap_set / write_window_* 同族。 */
static uint32_t ea_k_compress_queue(uint32_t op, uint32_t pages)
{
    return stfs_meta_compress_queue(op, pages);
}

/* ── ㉖ 2026-12-20（task-253）：40 压缩待压**作业**表（带批准载荷）的表适配 ────────────────────
 * 零再推导：op + 字段逐项搬运给 40 的 stfs_meta_compress_job(op, &j)；返回值就是 40 的 stfs_status_t 原码。
 * 进程级（无卷 handle）：与 used_bitmap_set / compress_queue 同族。op/POP 的字段值域与 40 同源
 * （下面 STFS_STATIC_ASSERT 钉住 op 值、深度与结构尺寸 —— 抄写头漂了立刻编译红）。 */
STFS_STATIC_ASSERT(sizeof(stfs_meta_compress_job_t) == sizeof(stfs_kernel_compress_job_t),
                   "compress_job 镜像尺寸不一致（改 40 字段序必须同步 stfs_kernel_types.h）");
STFS_STATIC_ASSERT((int)STFS_META_COMPRESS_JOB_QUERY == (int)STFS_KERNEL_COMPRESS_JOB_QUERY &&
                   (int)STFS_META_COMPRESS_JOB_PUSH == (int)STFS_KERNEL_COMPRESS_JOB_PUSH &&
                   (int)STFS_META_COMPRESS_JOB_POP == (int)STFS_KERNEL_COMPRESS_JOB_POP &&
                   (int)STFS_META_COMPRESS_JOB_RESET == (int)STFS_KERNEL_COMPRESS_JOB_RESET,
                   "compress_job 的 op 值必须与 40 STFS_META_COMPRESS_JOB_* 一致（镜像常量过期）");
STFS_STATIC_ASSERT((int)STFS_META_COMPRESS_JOB_DEPTH == (int)STFS_KERNEL_COMPRESS_JOB_DEPTH,
                   "compress_job 深度必须与 40 STFS_META_COMPRESS_JOB_DEPTH 一致");
static stfs_status_t ea_k_compress_job(uint32_t op, stfs_kernel_compress_job_t *kj)
{
    stfs_meta_compress_job_t j;
    stfs_status_t rc;

    if (kj == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (kj->struct_size != 0u && kj->struct_size < (uint32_t)sizeof(*kj)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(&j, 0, sizeof(j));
    j.struct_size = (uint32_t)sizeof(j);
    j.file_id = kj->file_id;
    j.job_id = kj->job_id;
    j.approved_at_ms = kj->approved_at_ms;
    j.pages = kj->pages;
    j.chunk_pages = kj->chunk_pages;
    j.min_saving_permille = kj->min_saving_permille;
    j.approved = kj->approved;
    j.approver_id = kj->approver_id;
    j.record_crc32c = kj->record_crc32c;
    j.reserved = kj->reserved;
    rc = stfs_meta_compress_job(op, &j);
    if (rc == STFS_OK && op == (uint32_t)STFS_META_COMPRESS_JOB_POP) {
        /* POP：队头条目回填给调用方（全部字段；worker 拿它去建 ㉔ 的入参） */
        kj->file_id = j.file_id;
        kj->job_id = j.job_id;
        kj->approved_at_ms = j.approved_at_ms;
        kj->pages = j.pages;
        kj->chunk_pages = j.chunk_pages;
        kj->min_saving_permille = j.min_saving_permille;
        kj->approved = j.approved;
        kj->approver_id = j.approver_id;
        kj->record_crc32c = j.record_crc32c;
    }
    kj->pending_pages = j.pending_pages;
    kj->count = j.count;
    return rc;
}

/* 本表成员的**唯一填写点**：往一张完整尺寸的表里填满（成员清单只此一处）。
 * 它不关心调用方容量 —— 容量协商在 `ea_kernel_table()` 里做，先填本地再按容量拷出。 */
static stfs_status_t ea_kernel_table_fill(stfs_kernel_v1_t *out)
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

    /* ⑫ v1.26.0：到期驱动器（冷却 sweeper）的 5 个（368 字节里的最后 40）
     * 与上面 11 条同一族：arena 由调用方给、时间由调用方的单调时钟给、
     * 释放走的是**同一条**既有归还通道。 */
    out->blk_cooling_bytes = ea_k_blk_cooling_bytes;
    out->blk_cooling_init  = ea_k_blk_cooling_init;
    out->blk_cooling_pin   = ea_k_blk_cooling_pin;
    out->blk_cooling_sweep = ea_k_blk_cooling_sweep;
    out->blk_cooling_diag  = ea_k_blk_cooling_diag;

    /* ⑬ v1.28.0：I7 USN 风格变更流（368 → 384）—— 状态薄适配器 + 读面别名 */
    out->usn_state = ea_k_usn_state;
    out->usn_read  = stfs_meta_usn_read;

    /* ⑭ v1.31.0：alloc-walk 黑匣子（纯观测；可空纪律：老调用方 384 B 时不读） */
    out->walk_diag = ea_walk_diag;

    /* ⑮ v1.31.1：锁表的只观测计数（392 → 400 B；尾追加、免抬 MINOR）。
     * 可空纪律同上：容量只到 392 B 的老调用方**根本收不到**这个成员（`ea_kernel_table` 的
     * 容量协商保证第 393 字节起零写入）⇒ 老驱动按「成员不在」处理、降级不失败。 */
    out->lock_diag = ea_lock_diag;

    /* ⑯ 2026-12-16（驱动薄层化 ①）：首扇区归类 —— **直接别名**，零适配
     *   （`d0_selfdesc_vbr_class` 的签名与本成员逐字一致：入参 vbr/bytes、返回 D0_VBR_*）。
     * 为什么归 D0：它答的正是「盘上 VBR 在哪几个字节」这项知识，而 VBR 布局的唯一事实源
     *   是 `D0-卷与分区管理/d0_selfdesc.h`（D0_VBR_OFF_*）。驱动零包内头 ⇒ 只能经表拿到它。
     * 可空纪律：老调用方（392 B）不读；老实现不填 ⇒ 驱动降级为「直接问 volume_identify」。 */
    out->vbr_class = d0_selfdesc_vbr_class;

    /* ⑰ 2026-12-16（驱动薄层化 ②）：格式化入参检查 —— **直接别名**，零适配
     *   （D0 的 `d0_format_check_options()` 与成员签名逐字一致）。判据与簇缺省都归 D0，
     *   驱动只做搬运：把 IOCTL 的 InputBufferLength 递进去、把原因码与簇大小带回来。 */
    out->format_check = d0_format_check_options;

    /* ⑱ 2026-12-16：几何/单位算术（尾追加、可选；418 → 424 B）。
     * 契约里可选、壳里必需：本表只保证「填了」；Windows FSD 拿不到就拒绝挂载（见驱动侧）。 */
    out->geo_ops = ea_k_geo_ops;

    /* ⑲ 2026-12-16（task-152 L4）：70 的**近放置**分配（424 → 432 B；可选、尾追加）。
     * 填了它，40 的 `alloc_clusters_near` 才有东西可调（驱动侧的 host fns 已经把偏好递过来）；
     * 不填 ⇒ 驱动如实回 NOT_SUPPORTED ⇒ 40 记「未采纳」并退回旧通道。 */
    out->blk_alloc_reserve_place = ea_k_blk_alloc_reserve_place;

    /* ⑳ 2026-12-16（SELFHEAL 1b）：半格式化补全（432 → 440 B；可选、尾追加、不抬 MINOR）。
     * 判据/计划走 D0 的 d0_resume_plan，落盘走各区域所有者；本成员只是挂载漏斗的内核入口。 */
    out->format_resume = ea_k_format_resume;
    /* ㉑ 2026-12-17（abi 清账）：30 的提交窗口写合并开关（全局开关）——**直接别名**，零适配。
     * 驱动 3 处直连（stfs_win.c:1868/11201/11202）搬到表上 ⇒ abi_baseline 债清零。 */
    out->write_window_set = stfs_st_write_window_set;
    out->write_window_on  = stfs_st_write_window_on;
    /* ㉒ 2026-12-20（task-238 abi 清账）：40 压缩空闲作业调度三函数（可选、尾追加、456 → 480 B）。
     * 驱动 D39 worker 的 StfsWinCompressTick 只走 d->ktbl.csg_*；缺了（老库）⇒ 驱动跳过 tick。 */
    out->csg_defaults = ea_k_csg_defaults;
    out->csg_init     = ea_k_csg_init;
    out->csg_tick     = ea_k_csg_tick;
    /* ㉓ 2026-12-20（task-239 abi 清账）：40 已用簇位图快照写开关（可选、尾追加、480 → 488 B）。
     * 驱动挂载期走 d->ktbl.used_bitmap_set（Parameters\UsedBitmapSnap 的请求位）；缺了（老库）⇒ 驱动跳过。 */
    out->used_bitmap_set = ea_k_used_bitmap_set;
    /* ㉔ 2026-12-20（task-240 236b-05）：40 压缩映射（map3）移交的唯一产品入口（可选、尾追加、488 → 496 B）。
     * 调用方（驱动/工具）走本成员；缺了（老库）⇒ 如实 NOT_SUPPORTED、不拒绝（可空纪律同 walk_diag）。 */
    out->compress_handoff = ea_k_compress_handoff;
    /* ㉕ 2026-12-20（task-242 236d）：40 压缩待压作业队列表（可选、尾追加、496 → 504 B）。
     * 驱动 D39 worker 的 StfsWinCompressTick 走本成员 QUERY 喂 env.queue_pages、RUN 后 CONSUME；缺了（老库）⇒ 旧行为。 */
    out->compress_queue = ea_k_compress_queue;
    /* ㉖ 2026-12-20（task-253）：40 压缩待压**作业**表（带批准载荷；可选、尾追加、504 → 512 B）。
     * 驱动 FSCTL op=1 提交走本成员 PUSH；D39 worker 放行（RUN）时 POP 队头并调 ㉔ 执行；缺了（老库）⇒ 旧行为。 */
    out->compress_job = ea_k_compress_job;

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
    out->volume_attr_mark = ea_kernel_volume_attr_mark;
    /* ㉗ 2026-12-30（W1）：40 提交组（可选、尾追加、不抬 MINOR；520 → 544 B）。
     * 驱动按 Parameters\CommitGroupN/Ms 在写 IRP 作用域内 config(N,ms)→file_write→close→config(1,0)。 */
    out->commit_group_config = ea_k_commit_group_config;
    out->commit_group_close = ea_k_commit_group_close;
    out->commit_group_pending = ea_k_commit_group_pending;
    out->dir_lookup_name = ea_k_dir_lookup_name;
    out->commit_group_stat = ea_k_commit_group_stat;
    out->space_gate_nosp = ea_k_space_gate_nosp;
    /* ㉛ 2026-12-31（W1B Step D1b）：40 两段式 file_write 六成员（可选、尾追加、不抬 MINOR；568 → 616 B）。
     * 可空纪律：老库缺任一成员 ⇒ 驱动保持旧同步写（WritePrep=0 等价）。 */
    out->file_write_prep_bytes = ea_k_file_write_prep_bytes;
    out->file_write_prepare_begin = ea_k_file_write_prepare_begin;
    out->file_write_prepare_data = ea_k_file_write_prepare_data;
    out->file_write_commit = ea_k_file_write_commit;
    out->file_write_abort = ea_k_file_write_abort;
    out->file_write_prep_info = ea_k_file_write_prep_info;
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

/* 内核子表的**发布点**：容量入参 / 容量出参（尺寸握手，2026-12-16；尾部加性 / 不抬 MINOR）。
 * ----------------------------------------------------------------------------
 * 入参口径：`out->struct_size` = 调用方缓冲的字节数；**0 = 老调用方**（未声明容量）。
 * 出参口径：
 *   · 协商路径（入参 != 0）：回报**库侧完整尺寸**。调用方据此算「库比我多认识 N 字节」
 *     （N = 回报值 - 自己的容量），并按 `min(两部分)` 解释成员。
 *   · 兼容路径（入参 == 0）：回报**兼容前缀长度**（392）。老驱动的精确相等判据继续成立。
 * 写在容量之外的字节数恒为 0 —— 这条是「加成员不炸旧驱动」的全部要害。 */
static stfs_status_t ea_kernel_table(stfs_kernel_v1_t *out)
{
    stfs_kernel_v1_t full;
    uint32_t cap;
    uint32_t lib = (uint32_t)sizeof(stfs_kernel_v1_t);
    uint32_t written;
    uint32_t compat;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    compat = (out->struct_size == 0u) ? 1u : 0u;
    cap    = (compat != 0u) ? STFS_EA_KTBL_COMPAT_BYTES : out->struct_size;
    if (cap < STFS_EA_KTBL_MIN_BYTES) {
        return STFS_ERR_STRUCT_SIZE_INVALID;   /* 表头都放不下：不写、不猜、不越界 */
    }
    /* 声明容量大于本版表尺寸 ⇒ 只按本版表尺寸写。两个理由：
     *   ① 多写没有意义（本层没有那么多成员可写）；
     *   ② 把「调用方忘了初始化 struct_size」这条真实风险（垃圾值当容量）关死：
     *      不夹住就得按垃圾值 memset —— 那是比越界更快的崩法。 */
    if (cap > lib) {
        cap = lib;
    }
    memset(&full, 0, sizeof(full));
    (void)ea_kernel_table_fill(&full);
    written = (cap < lib) ? cap : lib;
    /* 先把容量范围内清零再拷：调用方只认前 `written` 字节，写不到的尾部必须**没有**
     * 残留（老调用方的缓冲里可能是上次运行留下的垃圾，被当成成员指针就是 BSOD）。 */
    memset(out, 0, cap);
    memcpy(out, &full, written);
    out->struct_size = (compat != 0u) ? STFS_EA_KTBL_COMPAT_BYTES : lib;
    return STFS_OK;
}

/* ==========================================================================
 * issue #15（2026-12-09）· 未实现成员的真桩：**表内 NULL 必须为 0**
 * ==========================================================================
 * 缺陷：契约声明了 76 个函数成员（v1.27.0 起 77），装配处只填了 56 个，**20 个留空**。消费者按契约持表
 * 调用时（A0 的 IPC 客户端、`tools/stfs_use.c` 这类生产消费者），拿到的是**进程级崩溃**，
 * 不是错误码 —— 宿主 RAM 卷实测：`volume_query` rc=0；`quota_get` 退出码 `-1073741819`
 * （0xC0000005 访问违例，进程当场没了）。
 *
 * 为什么这比"返回 NOT_SUPPORTED"恶劣得多：
 *   ① 崩溃点无法从现象反推（用户只看到"程序闪退"），诊断成本极高；
 *   ② 契约里明明有 `STFS_ERR_NOT_SUPPORTED`(-4)，而**最应该产生它的那条路径根本走不到
 *      错误码机制上** ⇒ "没做完"被伪装成"能用"。
 *
 * 本段的止血口径（**只做这一件事**）：
 *   · 20 个成员一律指向**如实返回 `-4` 的桩**；
 *   · 桩**不看任何参数**：先判参就会把"未实现"说成"你传错了"，调用方会去改调用点、
 *     而不是走降级路径 —— 错误码指向错的地方，比崩了更难查；
 *   · 不新增功能、不改 ABI、不改磁盘格式、不动 `fs-api-design/stfs.h`、不碰 40/30/50；
 *   · 已实现的 56 个成员**逐字未动**（本段只增 20 个静态函数，表里只增 20 条初始化器）。
 *
 * 替换它们的正确姿势：`verify/api-coverage.md` 里同一批行的状态**仍是** `未具备`/`延后`。
 * "表里非 NULL" ≠ "已实现"：真实现必须带行为级判据（见该文件每行的"取证"列），并在
 * **同一提交**里把状态行改掉。桩的唯一作用是把"崩溃"降级成"契约里一等公民的错误码"。
 *
 * 2026-12-09（事务旧形态接线，见下方 ①）：`txn_commit`/`txn_abort` 曾换成真适配器（反查面在 40）。
 * **2026-12-31（R-12 D3 / task-27，v1.35.0）**：旧形态退休——量测证明与 `_ex` 差 ≤ 噪声（无省时价值），
 * 实现面已从 40 删除；两成员保留 ABI 槽位，改绑独立退休桩 `ea_txn_retired_commit/abort`（恒 -4）。
 * ⇒ 本段语义上恢复 20 个 -4 成员，表内 NULL 仍是 0。桩数不是完成度，只是"这一批还没接的成员数"。
 */

/* ① 事务旧形态（**无 volume** 的 `txn_commit`/`txn_abort`）：v1.35.0 退休（R-12 D3 / task-27）。
 *
 *    裁定（Lead 2026-12-31，依据人类 2026-12-09 03:03「有价值就是新的一部分，没价值就不存在」）：
 *    同机/同镜像/同卷（128MiB 夹具卷，空事务 txn_begin→commit，ledger_dirty=1 真写主体表/提交点）
 *    实测旧形态（经 `stfs_meta_txn_volume` 反查）vs `_ex`（volume 直传）各 3 次 commit、4 轮交错：
 *      中位差 0~0.1us ≤ 同形态 3 次极差（噪声界）0.1~0.4us；io-count 两形态一致（wr=4 / rd=0）。
 *    ⇒ 旧形态没有可测的省时价值（反而多一次 8 槽线性反查）⇒ 按「没价值就不存在」删除实现。
 *
 *    ABI 策略（D′）：两成员位于 `stfs_api_v1_t` 中间，删成员会移动其后所有成员偏移 = MAJOR 布局变更
 *    （不为一处死代码砸整表布局），故**保留槽位**、绑定退休桩：
 *      · 任意入参（含 txn=0 / 陌生 id / 进行中事务）恒回 `STFS_ERR_NOT_SUPPORTED`(-4)；
 *      · 不解析事务、不触碰 40、不改事务状态；
 *      · 请改用 `txn_commit_ex` / `txn_abort_ex`（带 volume 直传）。
 *    40 的反查实现（`g_txn_reg` / `stfs_meta_txn_volume` 等）已同步删除；契约 stfs.h 两槽位注释已改
 *    「v1.35.0 退休」，`STFS_ABI_MINOR` 34→35。 */
static stfs_status_t ea_txn_retired_commit(stfs_txn_id_t txn, uint32_t sync,
                                           stfs_seq_t *out_commit_seq,
                                           stfs_subject_t *affected,
                                           uint32_t *affected_count)
{
    (void)txn;
    (void)sync;
    (void)out_commit_seq;
    (void)affected;
    (void)affected_count;
    return STFS_ERR_NOT_SUPPORTED;
}

static stfs_status_t ea_txn_retired_abort(stfs_txn_id_t txn)
{
    (void)txn;
    return STFS_ERR_NOT_SUPPORTED;
}

/* ② 窗口（task-63 / #15；D4 公开面裁定 2026-12-15）：50 有实现
 *    （`stfs_journal_window_begin/commit/status`，吃 `stfs_journal_context_t*`，
 *    `layer.c:208/268/368`，判据 `test_checkpoint.c:2065-2207`）；API 给**卷句柄** ⇒
 *    这层只做「卷 → 日志上下文」（`stfs_meta_journal_of`，同 checkpoint）+ 两种结果
 *    结构的逐字段映射。
 *
 * **D4 已落地（契约 v1.29.0 尾追加 + 本层加性闸门）**：
 *   · `empty_window` / `crossed_half_count` 以前没有字段（A-5）⇒ 现在原样外传；
 *   · `mutated_subjects` 以前没有容量字段 ⇒ 现在 `mutated_capacity`（输入）：
 *     50 报 `mutated_count != 0` 而容量不足 / 没给缓冲 ⇒ `STFS_ERR_BUFFER_TOO_SMALL`
 *     （契约原文：不截断、不写半份），不再用 `NOT_SUPPORTED` 冒充；
 *   · 旧调用方（struct_size = 56，v1.28 及以前）照收：只写旧字段，新字段不读不写。
 * 公开消费路径：`stfs_query_interface` → `kernel().journal_open_ex(meta_handle=volume)`
 *   把 50 上下文绑到卷（`stfs_journal_open_ex` 的原子绑定）→ 表成员 `window_*`；
 *   判据 `test/test_window_public.c`（只经公开头）与 `test/test_assembly.c` 的窗口段。
 *
 * **非空主体集窗口（task-165）**：主体集合由 40 圈定（`journal.h` H.0 裁定 1：不由调用方传）。
 *   40 的 `stfs_meta_subject_window_set`（`subject.c`）给出「本窗口该含哪些主体」=
 *   待移交主体（FROZEN / CONVERTING 且未移交过）+ 各自转换目标；`ea_window_begin` 把它们
 *   原样交给 50 的 `stfs_journal_window_begin`（执行输入），`window_commit` 在窗口边界
 *   执行移交。集合为空（没有待移交主体）⇒ 仍走空窗口（50 的一等事实：零世代变化、零 IO，
 *   `layer.c:288-298`）——**空窗口现状不变**。API 的 `stfs_window_options_t` 仍无主体集合
 *   字段（也不需要：集合是 40 的判定义务）。
 *   🟦 wait=1 / 未绑日志 ⇒ NOT_SUPPORTED（客观不允许，同前）。 */

/* v1.29.0 加性闸门：旧调用方只到 `mutated_subjects` 末端（= 56 B）就合法；
 * 新字段（mutated_capacity / empty_window / crossed_half_count）按 struct_size
 * 逐字段判存在性 —— 与 `ea_volume_open` 的 `STFS_VOLUME_OPEN_OPTS_HAS` 同一口径。 */
#define STFS_EA_WINDOW_RESULT_MIN_BYTES                                          \
    STFS_EA_OPT_MIN_BYTES(stfs_window_result_t, mutated_subjects)
#define STFS_EA_WINDOW_RESULT_HAS(declared, field)                               \
    ((declared) >= (uint32_t)(offsetof(stfs_window_result_t, field) +            \
                              sizeof(((stfs_window_result_t *)0)->field)))

/* 把 50 的结果投影进 API 结构（commit / status 共用一份映射，避免两处漂移）。
 * 需写 mutated 列表而调用方没给缓冲 / 容量不够 ⇒ BUFFER_TOO_SMALL，且**一个输出字段
 * 都不写**（失败不留半份）。 */
static stfs_status_t ea_window_project_result(const stfs_journal_window_result_t *jr,
                                              uint64_t window_id,
                                              stfs_window_result_t *out)
{
    uint32_t cap = STFS_EA_WINDOW_RESULT_HAS(out->struct_size, mutated_capacity)
                       ? out->mutated_capacity
                       : 0u;
    uint32_t i;

    if (jr->mutated_count != 0u &&
        (out->mutated_subjects == NULL || cap < jr->mutated_count)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    out->window_id         = window_id;
    out->handed_over_count = jr->handed_over_count;
    out->mutated_count     = jr->mutated_count;
    for (i = 0u; i < jr->mutated_count; i++) {
        out->mutated_subjects[i] = jr->mutated[i];
    }
    out->converted_entries = 0u;   /* 没做转换（见段头 convert_budget 条）：不是"转了 0 个" */
    out->deferred_entries  = 0u;
    if (STFS_EA_WINDOW_RESULT_HAS(out->struct_size, empty_window)) {
        out->empty_window = jr->empty_window;
    }
    if (STFS_EA_WINDOW_RESULT_HAS(out->struct_size, crossed_half_count)) {
        out->crossed_half_count = jr->crossed_half_count;
    }
    return STFS_OK;
}

static stfs_status_t ea_window_begin(stfs_handle_t volume,
                                     const stfs_window_options_t *opts,
                                     uint64_t *out_window_id)
{
    stfs_journal_context_t       *jc;
    stfs_journal_window_request_t req;
    stfs_subject_t                wsubj[STFS_META_WINDOW_SET_MAX];
    stfs_subject_t                wtarg[STFS_META_WINDOW_SET_MAX];
    uint32_t                      wcount = 0u;
    stfs_status_t                 rc;

    if (opts == NULL || out_window_id == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 本层只读 `struct_size` 与 `wait`（`convert_budget` 不解释）⇒ 加性下限到 `wait` 末端。 */
    if (opts->struct_size < STFS_EA_OPT_MIN_BYTES(stfs_window_options_t, wait)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (opts->wait != 0u) {
        /* 🟦 客观不允许：50 没有等待点（`journal.h:949-952`；要支持得先在 50 建异步窗口模型）。 */
        return STFS_ERR_NOT_SUPPORTED;
    }
    jc = (stfs_journal_context_t *)stfs_meta_journal_of(volume);
    if (jc == NULL) {
        /* 🟦 客观不允许：宿主没调 `stfs_meta_journal_bind()`，卷上没有日志引擎（不假装"已开窗"）。 */
        return STFS_ERR_NOT_SUPPORTED;
    }
    /*
     * 主体集合由 40 圈定（journal.h H.0 裁定 1：不由调用方传）：
     * `stfs_meta_subject_window_set` 给出「本窗口该含哪些主体」= 待移交（FROZEN / CONVERTING、
     * 未移交过）的主体 + 各自的转换目标；本层把这对数组原样交给 50 当**执行输入**，
     * 50 的 window_commit 在窗口边界一次性执行移交（转换完剩余簇 + 目标世代 +1）。
     * 集合为空 ⇒ 0 条 ⇒ 50 走空窗口（完全无操作，现状不变）。
     * 40 报错（如 >16 条待移交 ⇒ BUFFER_TOO_SMALL）原样透出，不悄悄截断。
     */
    rc = stfs_meta_subject_window_set(volume, wsubj, wtarg,
                                      STFS_META_WINDOW_SET_MAX, &wcount);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&req, 0, sizeof(req));
    req.struct_size   = (uint32_t)sizeof(req);
    req.subject_count = wcount;
    req.subjects      = (wcount != 0u) ? wsubj : NULL;
    req.targets       = (wcount != 0u) ? wtarg : NULL;
    return stfs_journal_window_begin(jc, &req, out_window_id);
}

static stfs_status_t ea_window_commit(stfs_handle_t volume, uint64_t window_id,
                                      stfs_window_result_t *out)
{
    stfs_journal_context_t       *jc;
    stfs_journal_window_result_t  jr;
    stfs_status_t                 rc;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size < STFS_EA_WINDOW_RESULT_MIN_BYTES) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    jc = (stfs_journal_context_t *)stfs_meta_journal_of(volume);
    if (jc == NULL) {
        return STFS_ERR_NOT_SUPPORTED;   /* 🟦 同上：卷上没有日志引擎 */
    }
    memset(&jr, 0, sizeof(jr));
    jr.struct_size = (uint32_t)sizeof(jr);
    rc = stfs_journal_window_commit(jc, window_id, &jr);
    if (rc != STFS_OK) {
        return rc;   /* INVALID_ARG（窗口号不符）/ ... 原样透出：50 的判词，本层不重写 */
    }
    return ea_window_project_result(&jr, window_id, out);
}

static stfs_status_t ea_window_status(stfs_handle_t volume, stfs_window_result_t *out)
{
    stfs_journal_context_t       *jc;
    stfs_journal_window_result_t  jr;
    stfs_status_t                 rc;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size < STFS_EA_WINDOW_RESULT_MIN_BYTES) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    jc = (stfs_journal_context_t *)stfs_meta_journal_of(volume);
    if (jc == NULL) {
        return STFS_ERR_NOT_SUPPORTED;   /* 🟦 同上 */
    }
    memset(&jr, 0, sizeof(jr));
    jr.struct_size = (uint32_t)sizeof(jr);
    rc = stfs_journal_window_status(jc, &jr);
    if (rc != STFS_OK) {
        return rc;   /* **没窗口 ⇒ NOT_FOUND** 原样透出（`journal.h:1018-1023` 的三条硬口径之 2） */
    }
    /* 窗口号：50 的 status 出参没有它，唯一账本在公开结构 `journal.h:265-269` 的 `window_id`。 */
    return ea_window_project_result(&jr, jc->window_id, out);
}

/* ③ 引导：**能力面在 40/20，装配只在 05**（2026-12-14 批 W）----------------------------
 *  `boot_table_read` 接 40 的 `stfs_meta_boot_probe()`：这是卷作用域下的唯一实现点
 *  （挂载期卷属性探测 `ledger.c:2519`、defrag 闸门、以及 `tools/stfs_image|stfs_use|d0_mkfs`
 *  三处工具共用同一份判据：主引导表坏 → 副表；magic/CRC/条目合法性全在那里判）。
 *  为什么不接 20 的 `boot_table_parse`：它按**布局公式**算 LBA，而"结构位置只有盘上记录
 *  这一个来源"是 2026-12 的裁定（`stfs_win.c:16337` 件 170 同一条）——卷一句柄能问到的是
 *  **本卷总账记录的那个地址**，40 的探测正好按它读；20 那份仍是"引导期没有总账上下文"的入口。
 *  签名差什么：API 收卷句柄 + 6 字段结果；40 收挂载上下文 + 7 字段探测结果（多 `bootable` /
 *  `kernel_entries`）⇒ 薄适配器只搬字段，**不**把 `out` 直接当探测结果传：两边 `sizeof`
 *  不同（40 会按 56 B 清零，而 API 结果只有 48 B ⇒ 静默越界写 8 B）。
 *
 *  `boot_handover` 仍是如实桩（🟥，差什么）：实现只在 B0（`stfs_b0_boot_handover()`），
 *  对象是 EFI freestanding、参数是 `stfs_b0_volume_t*`，而 05 不链接 B0（`build.py` 的
 *  `link_only` 没有它）；契约把单一判据点钉在 B0（`stfs.h:2159`），在库侧另写一份就是
 *  第二份判据点。要接：先有"内核↔B0 交接通道"的定义（阶段/世代/authority 的语义归它）。
 *
 *  `boot_stage` 仍是桩（🟦 新语义，不是装配）：读数能由 `volume_info.boot_stage` 派生
 *  （`ledger.c:1925`），但"哪个阶段算合法、越界怎么处置"是 40 的语义，不是本层发明。
 */
static stfs_status_t ea_boot_table_read(stfs_handle_t volume,
                                        stfs_safe_boot_table_result_t *out)
{
    stfs_meta_context_t          *ctx;
    stfs_meta_boot_probe_result_t probe;
    stfs_status_t                 rc;
    uint32_t                      i;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* `struct_size` 闸门**加性**（82e2c9c 口径）：旧调用方按旧尺寸自述必须还能用；
     * 自述尺寸小于本版 == 它不知道本版布局 ⇒ 拒（不按错的布局写）。 */
    if (out->struct_size != 0u && out->struct_size < (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;   /* 未挂载/已关闭/陌生句柄：不拿别人的上下文读盘 */
    }
    memset(&probe, 0, sizeof(probe));
    probe.struct_size = (uint32_t)sizeof(probe);
    rc = stfs_meta_boot_probe(ctx, &probe);
    if (rc != STFS_OK) {
        return rc;   /* CORRUPT / 读失败原样上浮：不把"读不到"说成"没有引导表" */
    }
    memset(out, 0, sizeof(*out));
    out->struct_size    = (uint32_t)sizeof(*out);
    out->entry_count    = probe.entry_count;
    out->from_secondary = probe.from_secondary;
    for (i = 0u; i < 4u; i++) {
        out->entries[i] = probe.entries[i];
    }
    return STFS_OK;
}

static stfs_status_t ea_stub_boot_handover(stfs_handle_t volume,
                                          const stfs_boot_handover_options_t *opts,
                                          stfs_boot_handover_result_t *out)
{
    (void)volume; (void)opts; (void)out;
    return STFS_ERR_NOT_SUPPORTED;
}

static stfs_status_t ea_stub_boot_stage(stfs_handle_t volume, uint32_t *out_stage)
{
    (void)volume; (void)out_stage;
    return STFS_ERR_NOT_SUPPORTED;
}

/* ④ 数据面 `batch_open`：**如实拒绝**（🟦 客观），不是"漏装配" ----------------------
 * 这条 ABI 要的是`out_mapping` / `out_header`：一块**共享内存 ring 的映射** + 它的头
 * （`fs-api-design/stfs.h:2987`，ring 结构 `stfs.h:864-911`）。今天接不上，差的是三样东西，
 * 每样都能点名（task-151，2026-12-16，`docs/BATCH-OPEN-REFUSAL-2026-12-16.md`）：
 *
 *  ① **没有内存通道**：`batch_open` 只给 capacity/slot_size，memory 由实现"给出"；而本库的
 *     一贯纪律是**内存由调用方给、实现不自行分配**（`stfs.h:1174-1180` 的 meta_mem 段、
 *     `stfs.h:1220-1223` 的 ctx_storage 段）。`stfs_volume_open_options_t` 里只有
 *     `ring_capacity`（`stfs.h:1216`，"0 = 不启用数据面"），**没有缓冲指针**；40 对它只透传
 *     不解释（`ledger.c:2979`），驱动恒 0（`handoff-2026-11-11/blocks/drv-win.md:247/360`）。
 *  ② **没有提交/消费入口**：`stfs_api_v1_t` 没有 batch_submit / consume / ack 成员。ring 的
 *     消费者 `stfs_st_batch_run_ring`（`30-存储抽象层/storage.c:2930`）在**包内头**
 *     （`storage_internal.h:73`），而 `30-存储抽象层/storage.h:753` 明写"数据面 ring 接线未落地"。
 *     它还要 30 的存储句柄 + slot 解码回调，而 05 里没有"卷句柄 → 30 句柄 + 解码器"的映射。
 *  ③ **`out_mapping` 在内核态的语义没有定义**（MDL / 用户映射 / 谁保证生命周期）。这是 E3
 *     数据面的设计问题，不是装配问题。
 *
 * 为什么**不**把它接到 30 的批次面：`30` 的公开批次入口是
 * `stfs_st_batch_run_and_discard(handle, ops, count, …)`（`storage.c:2809`，声明
 * `storage.h:896`）—— 入参是**调用方给的 ops 数组**、出参是结果数组；`batch_open` 要的是
 * "给我一块 ring 的映射"。两者**所有权模型与签名都不可对偶**（一个要数组，一个要映射），
 * 硬接只能造出一个"看起来接上了"的空壳。WAVE3 计划里"30 有 178 行批次面 ⇒ 接线活"这一行
 * 把两件不同的东西对在了一起，已在 `docs/WAVE3-PLAN-2026-12-14.md` 与
 * `docs/BATCH-OPEN-REFUSAL-2026-12-16.md` 里更正。
 *
 * 产品路径消费者 = 0（`git grep batch_open`：驱动 / tools / 06 各端零命中；`supports_batch`
 * 如实报 0，`assembly.c:3183`）。点 `supports_batch` 的唯一地方是 05 的用例在断言它必须为 0。 */

static stfs_status_t ea_stub_batch_open(stfs_handle_t volume, uint32_t capacity,
                                        uint32_t slot_size, uint32_t may_block,
                                        void **out_mapping,
                                        stfs_ring_header_t **out_header)
{
    (void)volume; (void)capacity; (void)slot_size; (void)may_block;
    (void)out_mapping; (void)out_header;
    return STFS_ERR_NOT_SUPPORTED;
}

/* ⑤ 引擎侧**零实现**的四族（`api-coverage.md` 记 `未具备`，不是"漏装配"）：
 *    ADS（`stream_enum`/`stream_remove`）、send/recv 四件、SSD 放置提示（`place_hint`）。
 *    每一族都要先在 30/40/70 落地存储语义与判据（部分动磁盘格式），本票不碰。
 *    字节范围锁**已移出本段**（2026-12-14，W3-4）：40 的 `lock.c` 是它的唯一实现，
 *    本层只做直接别名（见 `g_api` 的 ⑤ 段），不再是桩。
 *    配额**也已在 2026-12-15 移出本段**：40 的 `quota.c` 是唯一实现（上限表 + 派生用量 +
 *    硬限制闸门），本层只做直接别名（签名与 API 成员逐字一致）⇒ 表里 `.quota_get/.quota_set`
 *    指向 `stfs_meta_quota_get/_set`，派发表两行 STUB→WIRED。 */
static stfs_status_t ea_stub_stream_enum(stfs_handle_t volume,
                                         const stfs_stream_enum_options_t *opts,
                                         stfs_stream_enum_result_t *out)
{
    (void)volume; (void)opts; (void)out;
    return STFS_ERR_NOT_SUPPORTED;
}

static stfs_status_t ea_stub_stream_remove(stfs_handle_t volume, stfs_handle_t file,
                                           const char *stream_name, uint32_t name_bytes)
{
    (void)volume; (void)file; (void)stream_name; (void)name_bytes;
    return STFS_ERR_NOT_SUPPORTED;
}


static stfs_status_t ea_stub_send_begin(stfs_handle_t volume,
                                        const stfs_send_options_t *opts,
                                        stfs_handle_t *out_stream)
{
    (void)volume; (void)opts; (void)out_stream;
    return STFS_ERR_NOT_SUPPORTED;
}

static stfs_status_t ea_stub_send_read(stfs_handle_t stream, stfs_send_chunk_t *chunk)
{
    (void)stream; (void)chunk;
    return STFS_ERR_NOT_SUPPORTED;
}

static stfs_status_t ea_stub_send_end(stfs_handle_t stream)
{
    (void)stream;
    return STFS_ERR_NOT_SUPPORTED;
}

static stfs_status_t ea_stub_recv_stream(stfs_handle_t volume,
                                         const stfs_recv_options_t *opts,
                                         const void *stream_bytes, uint64_t byte_count,
                                         stfs_recv_result_t *out)
{
    (void)volume; (void)opts; (void)stream_bytes; (void)byte_count; (void)out;
    return STFS_ERR_NOT_SUPPORTED;
}

/* ⑥ SSD 语义化放置（API v1.9.0）：**接受并登记** —— 不是"不做"，也不是如实 -4。
 *
 * 判词（task-152 上限：本版能到哪儿就说到哪儿）：
 *   · hint 是**可选性能建议**，不是动作；结构没有 out 通道 ⇒ "采纳了没"只能从
 *     `stfs_meta_place_diag()` 的 adopted / rejected / dist_sum 读（驱动侧落成诊断键）。
 *   · 能表达的作用域只有「参照某个簇」：文件档 ⇒ 参照 = 该文件首段首簇（位置真相在
 *     映射里，只有 `extent_query` 读得到）；卷档没有参照簇 ⇒ **如实 NOT_SUPPORTED**
 *     （不假装登记成功）；目录档本版没有段视图可参照 ⇒ 同样 NOT_SUPPORTED。
 *   · 登记成功必须意味着"可能生效"：宿主没有近放置通道时 `stfs_meta_place_pref_set()`
 *     返回 NOT_SUPPORTED，这里**原样上浮**（不把 -4 改写成 OK）。
 *   · 本版对**产品路径**行为影响 = 0：驱动不调本成员（`git grep 'api->place_hint'` 零命中），
 *     且驱动今天也没填 `alloc_clusters_near`（见 docs/PLACE-HINT-2026-12-16.md）。
 */
static stfs_status_t ea_place_hint(stfs_handle_t volume, const stfs_place_hint_t *hint)
{
    stfs_meta_place_entry_t      pe;
    stfs_extent_query_options_t  qo;
    stfs_extent_query_result_t   qr;
    stfs_file_extent_t           ext;
    stfs_status_t                rc;

    if (hint == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 加性下限：只认本层**真的读**的字段（尾部长出来也不拒）。 */
    if (hint->struct_size < (uint32_t)(offsetof(stfs_place_hint_t, target_kind) +
                                         sizeof(uint32_t))) {
        return STFS_ERR_INVALID_ARG;
    }
    if (hint->flags != 0u || hint->place_class > (uint32_t)STFS_PLACE_APPEND) {
        return STFS_ERR_INVALID_ARG;        /* 保留位 / 不认识的放置类：不猜 */
    }
    if (hint->target_kind == 0u) {
        return STFS_ERR_NOT_SUPPORTED;      /* 卷档：没有参照簇可言 */
    }
    if (hint->target_kind > 2u) {
        return STFS_ERR_INVALID_ARG;        /* 0/1/2 之外没有定义 */
    }
    if (hint->target_kind == 2u) {
        return STFS_ERR_NOT_SUPPORTED;      /* 目录档：本版没有目录段视图可参照 */
    }
    memset(&ext, 0, sizeof(ext));
    memset(&qo, 0, sizeof(qo));
    qo.struct_size  = (uint32_t)sizeof(qo);
    qo.file         = hint->target;
    qo.start_offset = 0u;
    qo.max_entries  = 1u;
    qo.entries      = &ext;
    memset(&qr, 0, sizeof(qr));
    qr.struct_size  = (uint32_t)sizeof(qr);
    rc = stfs_meta_file_extent_query(volume, &qo, &qr);
    if (rc != STFS_OK) {
        return rc;                          /* 坏句柄 / 坏卷：原样上浮，不猜 */
    }
    if (qr.entry_count == 0u || (ext.flags & (uint32_t)STFS_EXTENT_HOLE) != 0u ||
        ext.first_cluster == 0u) {
        return STFS_ERR_NOT_SUPPORTED;      /* 空文件 / 全洞：没有可参照的簇 */
    }
    memset(&pe, 0, sizeof(pe));
    pe.set          = 1u;
    pe.subject_id   = 0u;                   /* 卷级：本版唯一能透传到分配的时刻 */
    pe.near_cluster = ext.first_cluster;
    pe.max_distance = 0u;                   /* 契约没有距离字段 ⇒ 不限 */
    return stfs_meta_place_pref_set(volume, &pe);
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
    .volume_close      = ea_volume_close,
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
    /* v1.35.0 退休（R-12 D3）：槽位保留仅为 ABI 布局稳定，绑退休桩恒回 -4（不解析事务/不触 40）。
     * 请用下面的 txn_commit_ex / txn_abort_ex；见上文 ① 段的量测与裁定。 */
    .txn_commit        = ea_txn_retired_commit,
    .txn_abort         = ea_txn_retired_abort,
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
    /* v1.27.0：回收站清扫 —— 删除之后**真正还簇**的唯一入口（驱动 D39 tick 与工具共用）。
     * 语义零改动：本层只搬字段；「宽限到期才落盘」由 40 的 `force` 判词决定，本层不参与。
     * 为什么不与 `.kernel` 合并：它属主表（卷作用域元数据操作），不属内核子表。 */
    .recycle_sweep     = ea_recycle_sweep,
    /* v1.32.0：属性并集 v2 B 段 —— 属性 blob（SD / xattr）读/写（40 的 blob 通道薄适配）。 */
    .attr_blob_get     = ea_attr_blob_get,
    .attr_blob_set     = ea_attr_blob_set,
    /* v1.33.0：属性并集 v2 ② —— 创建模板（umask/uid/gid/special）+ 带请求位的目录创建。 */
    .create_profile_set = ea_create_profile_set,
    .create_profile_get = ea_create_profile_get,
    .dir_create_ex     = ea_dir_create_ex,
    /* v1.34.0：F+ 路 —— 创建后 SD 指派（显式 SD 原样存 / 默认+父继承生成）。 */
    .attr_sd_assign    = ea_attr_sd_assign,
    /* --- issue #15 止血（2026-12-09；同日两处接线后剩 15 个）------------------------------
     * 原 20 个未实现成员 ⇒ 如实 NOT_SUPPORTED 的桩；`txn_commit`/`txn_abort` 已换成真适配器
     * （表上方的 v1.8.0 段）、`window_begin/commit/status` 已换成 task-63 的薄适配器
     * （上方 ② 段），本段不再包含它们。
     * 这些行**不表示**已实现：状态仍是 `verify/api-coverage.md` 的 `未具备`/`延后`。
     * 它们在这里的唯一职责是把"持表调用 ⇒ 崩溃"降级成"持表调用 ⇒ -4"。
     * 替换成真实现时：**连同** api-coverage.md 的状态行与行为级判据一起改，别只把这行
     * 指向新函数（那正是本票要防的"看起来能用"）。 */
    .window_begin      = ea_window_begin,
    .window_commit     = ea_window_commit,
    .window_status     = ea_window_status,
    .boot_table_read   = ea_boot_table_read,
    .boot_handover     = ea_stub_boot_handover,
    .boot_stage        = ea_stub_boot_stage,
    .batch_open        = ea_stub_batch_open,
    .stream_enum       = ea_stub_stream_enum,
    .stream_remove     = ea_stub_stream_remove,
    /* --- ⑤ 配额（2026-12-15，W3-7）：**不再是桩** -------------------------------------
     * API 成员签名 `(volume, const stfs_subject_t *, stfs_quota_t *)` / `(volume,
     * const stfs_quota_t *)` 与 40 的实现面 `stfs_meta_quota_get` / `stfs_meta_quota_set`
     * **逐字一致** ⇒ 直接别名，零适配（与 `file_lock` 同一形态）。
     *
     * 为什么落点在 40：配额的被计量物是**责任主体**（`obj_clusters` 的主体表镜像在 40），
     * 硬限制的判定点也在 40 的写/建对象执行点。本层若自己记一份上限表 ⇒ 第二份实现，
     * 用户态与系统态各一套（人类 2026-12-15 00:08 定的原则：判断下沉到库，平台只给能力）。
     *
     * 语义缺口（如实，不在本层补）：主体词汇表里**没有用户/组/目录子树** ⇒ 只能按
     * VOLUME / FILE 计量；上限表**不落盘**（挂载即空表，持久化要动格式 ⇒ 未做）；
     * 硬限制越界的拒绝码契约两处不一致（`stfs.h:1698` 写 NO_SPACE、设计文档 §21.2 写
     * QUOTA_EXCEEDED）⇒ 40 取更具体的 -71。明细见 `40-元数据引擎/quota.c` 头注释。 */
    .quota_get         = stfs_meta_quota_get,
    .quota_set         = stfs_meta_quota_set,
    .send_begin        = ea_stub_send_begin,
    .send_read         = ea_stub_send_read,
    .send_end          = ea_stub_send_end,
    .recv_stream       = ea_stub_recv_stream,
    /* --- ⑤ 字节范围锁（2026-12-14，W3-4）：**不再是桩** ------------------------------
     * API 成员签名 `(stfs_handle_t volume, const stfs_lock_range_t *)` 与 40 的实现面
     * `stfs_meta_file_lock` / `stfs_meta_file_unlock` **逐字一致** ⇒ 直接别名，零适配。
     *
     * 为什么落点在 40 而不是本层：锁的主体是**文件对象**，而「句柄 → 文件对象」的唯一
     * 权威映射是 40 的槽；锁表是**卷实例**的内存态（不落盘、不动格式）。本层若自己建一张
     * 锁表，就要第二份句柄映射 ⇒ 两份必然漂（这正是本票要消灭的形态）。
     *
     * 语义缺口（如实，不在本层补）：`stfs_lock_range_t` 只有入参 ⇒ 冲突时**报不出**
     * "和谁冲突、哪段区间"；`STFS_LOCK_WAIT`（阻塞）被 40 如实拒成 `-4`（契约有位、
     * 没有超时/取消通道）；"锁表满"与"释放不存在的锁"两个码契约也没给名
     * （分别取 `-2` / `-40`，见 `40/lock.c` 的注释与 `verify/api-coverage.md` 的取证行）。 */
    .file_lock         = stfs_meta_file_lock,
    .file_unlock       = stfs_meta_file_unlock,
    .place_hint        = ea_place_hint,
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


/* --- issue #15（判据①）：装配后自检 —— **表内 NULL 成员 = 0** ---------------------
 * 为什么这件事只能在运行期问：C 语言**没有办法**在编译期发现"某个指定初始化器漏写"
 * —— 漏写是合法的，默认就是 NULL，编译器一句话都不说。所以判据是"装配后跑一次自检"：
 * 把 76 个名字逐个取址判 NULL，并报出**第一个**空位的名字（可诊断，不是只说"有空洞"）。
 *
 * 为什么用 X 宏而不是手写 76 行 if：手写名单会漂 —— 新增成员忘了登记，自检就变成
 * "永远绿"。本仓已经踩过同类：自检文案手抄"53 个函数成员"，实测 56（audit §0.7）。
 * 这里名字与下面两条编译期闸门一起把**总数**钉住：
 *   · `stfs.h` 增删函数成员 ⇒ `sizeof(stfs_api_v1_t)` 变 ⇒ 编译红；
 *   · 本名单漏写一个成员 ⇒ 计数变 ⇒ 编译红。
 * 类型与顺序不归这份名单管：那由 `g_api` 的指定初始化器在编译期抓（签名不一致就是
 * `-Werror=incompatible-pointer-types`；站错格子则是 ABI 布局问题，另有尺寸闸门）。
 */
#define EA_API_MEMBER_LIST(X)                                                  \
    X(info) X(volume_open) X(volume_close) X(volume_query) X(volume_flush)    \
    X(file_open) X(file_close) X(file_read) X(file_write) X(file_seek)        \
    X(file_truncate) X(file_get_attr) X(file_set_attr) X(file_ioctl)          \
    X(dir_enum) X(dir_create) X(dir_remove) X(dir_rename) X(dir_link)         \
    X(dir_set_program_folder) X(txn_begin) X(txn_commit) X(txn_abort)         \
    X(checkpoint) X(snapshot_create) X(snapshot_destroy) X(snapshot_list)     \
    X(snapshot_clone) X(subvol_create) X(subvol_destroy) X(subvol_list)       \
    X(fs_check) X(defrag) X(compact) X(reclaim) X(event_drain)                \
    X(event_ack) X(bad_sector_report) X(device_health) X(progress_query)      \
    X(subject_query) X(subject_gen_map) X(subject_invalidate)                 \
    X(subject_freeze) X(subject_handover) X(window_begin) X(window_commit)    \
    X(window_status) X(boot_table_read) X(boot_handover) X(boot_stage)        \
    X(batch_open) X(safepath) X(volume_format) X(txn_commit_ex)               \
    X(txn_abort_ex) X(discard) X(alloc_walk) X(stream_enum)                   \
    X(stream_remove) X(extent_query) X(quota_get) X(quota_set)                \
    X(send_begin) X(send_read) X(send_end) X(recv_stream)                     \
    X(file_lock) X(file_unlock) X(place_hint) X(flush_ex)                     \
    X(dir_remove_subject) X(volume_identify) X(dir_close) X(file_query)       \
    X(kernel) X(recycle_sweep) X(attr_blob_get) X(attr_blob_set)              \
    X(create_profile_set) X(create_profile_get) X(dir_create_ex) \
    X(attr_sd_assign)

#define EA_COUNT_1(m) + 1u
enum { EA_API_MEMBER_COUNT = 0 EA_API_MEMBER_LIST(EA_COUNT_1) };
#undef EA_COUNT_1

/* 两条编译期闸门（它们自己也是判据：下面任何一条成立不了，编译就红）：
 *   ① 名单里的成员数 == 契约里的函数成员数；
 *   ② 4 个表头 u32 + N 个函数指针 == 结构尺寸（用 sizeof 而不是写死 624/320：
 *      这样"契约加了一个成员、本名单没跟上"会在**编译期**就红，而不是等运行时崩）。
 * 注：`stfs_api_v1_t` 的表头是 4 个 u32（16 B），其后全是函数指针，无填充 ⇒ 等式成立；
 * 各目标（windows/linux/uefi x86_64、x86）都由本断言守着，平台若改了填充规则会先红。 */
STFS_STATIC_ASSERT(EA_API_MEMBER_COUNT == 83u,
                   "stfs_api_v1_t 的函数成员数不是 79（契约变了 ⇒ 本名单与判据①要同步）");
STFS_STATIC_ASSERT(sizeof(stfs_api_v1_t) == 4u * sizeof(uint32_t) +
                                              EA_API_MEMBER_COUNT * sizeof(void *),
                   "stfs_api_v1_t 的尺寸与 EA_API_MEMBER_LIST 不一致（增删成员必须同步本名单）");

uint32_t stfs_ea_table_gaps(const char **out_first)
{
    uint32_t gaps = 0u;
    const char *first = NULL;

#define EA_GAP_1(m)                                                        \
    if (g_api.m == NULL) {                                                 \
        gaps++;                                                            \
        if (first == NULL) { first = #m; }                                 \
    }
    EA_API_MEMBER_LIST(EA_GAP_1)
#undef EA_GAP_1

    if (out_first != NULL) { *out_first = first; }
    return gaps;
}

const stfs_api_v1_t *stfs_ea_table(void)
{
    /* 装配自检的**执行点之一**（另一处是 `stfs_query_interface`）：表里只要有一个 NULL，
     * 持表调用就是 0xC0000005（issue #15 的现场）。宁可在这里"不给表"，也不交一张会崩的
     * 表 —— 取表方（`assembly_host.c` 的 `stfs_ea_host_open`）本来就判 NULL，会如实报
     * `STFS_ERR_NOT_READY`，而不是拿着空指针往下走。 */
    return (stfs_ea_table_gaps(NULL) == 0u) ? &g_api : NULL;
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
    /* 装配自检的**执行点之二**：交出表 = 承诺"表里每个成员都能按契约调用"。表里只要有一个
     * NULL，调用方拿到的就是 0xC0000005（issue #15 的现场），而不是错误码 ⇒ 这里
     * fail-closed，报 `STFS_ERR_NOT_READY`（与 `assembly_host.c` 的"对端没装配这个能力"
     * 同一口径：缺能力是 NOT_READY，不是参数错）。代价是每次取表多 76 次指针判空。 */
    if (stfs_ea_table_gaps(NULL) != 0u) {
        return STFS_ERR_NOT_READY;
    }
    *out = &g_api;
    return STFS_OK;
}

/* ==========================================================================
 * O1（工单 #16，2026-12-09）· `opcode → 内部函数` 的 dispatch 表 + 未实现项的如实桩
 * ==========================================================================
 * 改前：`stfs.h` 的 74 个 `STFS_OP_*` 在实现侧**0 处分发** —— 全仓只有 5 处把码写进结果结构
 * 当标签（本文件 `:1031/1174/1236/1311`、`40/ledger.c:3594`），从没有人按码调用过。
 * 于是「某个操作码到底有没有实现」只能读文档猜；也没有任何东西阻止“表里留空 ⇒ 调用即崩”。
 * 改后：74 行全登记，每一行都能被调、都返回明确码；**可调用指针的空位 = 0**；空位由装配后
 * 自检报出来（`stfs_ea_opcode_holes`，与 #15 的 `stfs_ea_table_gaps` 同形）。
 *
 * 为什么表在**本文件**里、而不是一个 `opcode_dispatch.c`（有意为之，别抄成两处）：
 * 74 行里有 28 行的落点是本文件的 **static 适配器**（`ea_file_read` 之类）。表放到别的
 * 翻译单元就只能对这 28 个适配器“去掉 static”把它们变成导出符号 —— 那是为了摆表而扩大
 * 本包的对外面（本包纪律：只接线，不重写、不扩面）。表与它指向的函数放在同一 TU 里，
 * 地址是编译期常量、链接器一条都不用猜。
 *
 * 三类的派发体（逐个为什么这么写）：
 *
 *  ① `ea_op_wired`（61 行）—— `impl` 已指向真实函数；其中 **20 行已做 O3 实参编组**
 *     （2026-12-15，task-61 第二步：`ea_op_wired` 按 `req->opcode` 编组到真实落点；约定与
 *     清单写在函数上方的注释里）。这 20 行是 O3_DIRECT 里签名能由 `(volume, in*, out*)`
 *     直接承载的行（含 QUOTA_GET/SET、VOLUME_QUERY/FLUSH、DIR_ENUM、FILE_EXTENT_QUERY、
 *     FS_CHECK、EVENT_DRAIN、DEVICE_HEALTH、SUBJECT_QUERY/INVALIDATE/FREEZE、COMPACT、
 *     DEFRAG、RECLAIM、DISCARD、ALLOC_WALK、FILE_CLOSE、FILE_LOCK/UNLOCK）。
 *     其余 WIRED 行继续如实回 `STFS_ERR_NOT_READY`（-1）：能力在库里、**这个入口**还没编组
 *     （实参形态要逐个定，不能替契约拍板）。
 *     为什么不是 -4：-4 是“这个能力没有”，而它有；为什么不是 -20：那是把“没接”说成“你传错
 *     了”，错误码会指向错的地方（#15 的同一条教训）。
 *     对 NULL / `struct_size` 不对的 `req`，**所有** WIRED 行仍回 -1（已编组行先过同一道门）
 *     ⇒ 老 74 行探针（NULL + junk 请求）的读数逐字不变。
 *
 *  ② 桩族（16 行）—— 一律 `STFS_ERR_NOT_SUPPORTED`（-4），**不判参**：
 *     `req` 连看一眼都不看（连 NULL 都合法）。先判参就会把“未实现”说成“参数错”，调用方会去
 *     改调用点而不是走降级路径。判据：坏参数（`in`/`out` 是野指针、句柄全 1、`struct_size`
 *     是垃圾）与 NULL 得到**同一个码**（`test/test_opcode.c` 逐行验 74 行）。
 *
 *  ③ `ea_op_sentinel`（1 行 = `STFS_OP_NONE`）—— 一律 `STFS_ERR_INVALID_ARG`（-20）。
 *     O0 表 C 第 0 行原文：「哨兵 ⇒ 一律拒收 `STFS_ERR_INVALID_ARG`（O1 建表时登记，不许留
 *     空项）」。第 0 号不是“未实现”，是“契约里没有这个操作”。
 *
 * 行是怎么写的（漂移靠编译器挡，不靠手抄）：
 *   · 码与名字都从枚举名来 —— `EA_OP_WIRED(STFS_OP_FILE_READ, ...)` 里 `opcode` 是枚举值、
 *     `name` 是 `#STFS_OP_FILE_READ` ⇒ **码与名不可能对不上**；
 *   · `impl` 与 `target` 是同一个标识符 —— `(void (*)(void))(ea_file_read)` 取地址、
 *     `#ea_file_read` 取名字 ⇒ **地址与名字不可能对不上**；符号不存在就编不过/链不上；
 *   · `owner` 逐行照抄 O0 表 C 的「落点」列，那一侧由 `test/opcode_reconcile.py` 对账
 *     （工单判据④：不一致即红；`build.py` 每次编译完都跑它）。
 *
 * 本段**不**做的事（别读成“已可用”）：
 *   · O2 已接驱动 FSCTL（15 行，经 `StfsWinEaCall/Ex → stfs_ea_dispatch`；带 sidecar 或 req 直通）；
 *     O3 只编组了 20 行（余下的 WIRED 行仍 -1）；不新增操作码；不改 `stfs.h`、不改磁盘格式；
 *   · 不改任何已实现函数的行为 —— 编组只做"取字段 → 传参"，语义全在落点里。
 *
 * 判据（`test/test_opcode.c`；输出 74 行探针）：
 *   ① 74 行逐个可调、返回明确码、无崩溃；② 桩对坏参数与 NULL 回同一个码；
 *   ③ 可调用指针空位 = 0，且**故意清掉一个槽 ⇒ 自检报错**（负对照）；④ 与 O0 表逐行对账。
 */

/* ① 已指向真实函数（61 行）。O3 编组：**逐族**把 `req` 编成落点函数的实参。
 *
 * 约定（与 `opcode_internal.h` 的 `stfs_ea_op_request_t` 注释同一份）：
 *   · `req` 必须非 NULL 且 `struct_size == sizeof(stfs_ea_op_request_t)`，否则回 -1
 *     （"没编组"/"调用方没按结构填" 同一个码：老 74 行探针的 NULL/junk 读数逐字不变）；
 *   · `volume` / `object` = 卷 / 对象句柄；`in` / `out` = 该 opcode 在 `stfs.h` 里的
 *     per-op 结构指针（函数自己还会核 `struct_size`）；`flags` = 该 op 的标量位；
 *   · 编组的行**只**是签名能由 `(volume, in*, out*)` / `(volume, scalars-in-flags)` 承载的
 *     O3_DIRECT 行（下表）；其余 WIRED 行继续回 -1（NOT_READY）—— 不是"坏了"，是"还没排到"。
 *
 * 另 O2 15 行（driver 入口已切；sidecar/req 直通；见 stfs_ea_o2.h 与 windows-driver/README.md）：
 *   VOLUME_OPEN/CLOSE/IDENTIFY、FILE_OPEN/READ/WRITE/GET_ATTR/LOCK/UNLOCK、DIR_ENUM/CREATE/REMOVE、
 *   CHECKPOINT、FS_CHECK、ALLOC_WALK。
 *
 * 已编组（20 行；`test/test_opcode.c` 的 O3 段逐行钉住）：
 *   0x0103 VOLUME_QUERY         0x0104 VOLUME_FLUSH         0x0202 FILE_CLOSE
 *   0x020C FILE_EXTENT_QUERY    0x020D FILE_LOCK            0x020E FILE_UNLOCK
 *   0x0301 DIR_ENUM             0x0601 FS_CHECK             0x0602 DEFRAG
 *   0x0603 COMPACT              0x0604 RECLAIM             0x0605 EVENT_DRAIN
 *   0x0608 DEVICE_HEALTH        0x060A DISCARD             0x060B ALLOC_WALK
 *   0x060C QUOTA_GET            0x060D QUOTA_SET           0x0701 SUBJECT_QUERY
 *   0x0703 SUBJECT_INVALIDATE   0x0704 SUBJECT_FREEZE
 * 唯一用 `flags` 标量的是 VOLUME_FLUSH：bit0 = sync（旧信封 `arg0` 的同义，未知位忽略）。
 * 不解释指针指向的内容（那是落点的事）：marshaller 只做"取字段 → 传参"这一件事。 */
static stfs_status_t ea_op_wired(const stfs_ea_op_request_t *req)
{
    if (req == NULL || req->struct_size != (uint32_t)sizeof(stfs_ea_op_request_t)) {
        return STFS_ERR_NOT_READY;
    }

    switch (req->opcode) {
    case (uint32_t)STFS_OP_VOLUME_QUERY:
        return stfs_meta_volume_query(req->volume, (stfs_volume_info_t *)req->out);
    case (uint32_t)STFS_OP_VOLUME_FLUSH:
        return ea_volume_flush(req->volume, (uint32_t)(req->flags & 1u));
    case (uint32_t)STFS_OP_FILE_CLOSE:
        return stfs_meta_file_close(req->object);
    case (uint32_t)STFS_OP_FILE_EXTENT_QUERY:
        return stfs_meta_file_extent_query(req->volume,
                                           (const stfs_extent_query_options_t *)req->in,
                                           (stfs_extent_query_result_t *)req->out);
    case (uint32_t)STFS_OP_FILE_LOCK:
        return stfs_meta_file_lock(req->volume, (const stfs_lock_range_t *)req->in);
    case (uint32_t)STFS_OP_FILE_UNLOCK:
        return stfs_meta_file_unlock(req->volume, (const stfs_lock_range_t *)req->in);
    case (uint32_t)STFS_OP_DIR_ENUM:
        return ea_dir_enum((const stfs_dir_enum_options_t *)req->in,
                           (stfs_dir_enum_result_t *)req->out);
    case (uint32_t)STFS_OP_FS_CHECK:
        return stfs_meta_fs_check(req->volume, (const stfs_fscheck_options_t *)req->in,
                                  (stfs_progress_t *)req->out);
    case (uint32_t)STFS_OP_DEFRAG:
        return ea_defrag(req->volume, (const stfs_defrag_options_t *)req->in,
                         (stfs_progress_t *)req->out);
    case (uint32_t)STFS_OP_COMPACT:
        return ea_compact(req->volume, (const stfs_reclaim_options_t *)req->in,
                          (stfs_progress_t *)req->out);
    case (uint32_t)STFS_OP_RECLAIM:
        return ea_reclaim(req->volume, (const stfs_reclaim_options_t *)req->in,
                          (stfs_progress_t *)req->out);
    case (uint32_t)STFS_OP_EVENT_DRAIN:
        return stfs_meta_event_drain(req->volume, (const stfs_event_drain_options_t *)req->in,
                                     (stfs_event_drain_result_t *)req->out);
    case (uint32_t)STFS_OP_DEVICE_HEALTH:
        return stfs_meta_device_health(req->volume, (stfs_device_health_t *)req->out);
    case (uint32_t)STFS_OP_DISCARD:
        return ea_discard(req->volume, (const stfs_discard_options_t *)req->in,
                          (stfs_discard_result_t *)req->out);
    case (uint32_t)STFS_OP_ALLOC_WALK:
        return ea_alloc_walk(req->volume, (const stfs_alloc_walk_options_t *)req->in,
                             (stfs_alloc_walk_result_t *)req->out);
    case (uint32_t)STFS_OP_QUOTA_GET:
        return stfs_meta_quota_get(req->volume, (const stfs_subject_t *)req->in,
                                   (stfs_quota_t *)req->out);
    case (uint32_t)STFS_OP_QUOTA_SET:
        return stfs_meta_quota_set(req->volume, (const stfs_quota_t *)req->in);
    case (uint32_t)STFS_OP_SUBJECT_QUERY:
        return stfs_meta_subject_query(req->volume, (const stfs_subject_t *)req->in,
                                       (stfs_subject_query_result_t *)req->out);
    case (uint32_t)STFS_OP_SUBJECT_INVALIDATE:
        return ea_subject_invalidate(req->volume,
                                     (const stfs_subject_invalidate_options_t *)req->in);
    case (uint32_t)STFS_OP_SUBJECT_FREEZE:
        return ea_subject_freeze(req->volume, (const stfs_subject_t *)req->in);
    case (uint32_t)STFS_OP_VOLUME_CLOSE:
        return ea_volume_close(req->volume);
    case (uint32_t)STFS_OP_CHECKPOINT:
        return ea_checkpoint(req->volume, (const stfs_checkpoint_options_t *)req->in,
                             (stfs_progress_t *)req->out);
    case (uint32_t)STFS_OP_VOLUME_OPEN: {
        const stfs_ea_o2_vopen_args_t *x = (const stfs_ea_o2_vopen_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return ea_volume_open(x->opts, x->out_volume, x->out_info);
    }
    case (uint32_t)STFS_OP_VOLUME_IDENTIFY: {
        const stfs_ea_o2_videntify_args_t *x = (const stfs_ea_o2_videntify_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return ea_volume_identify(x->device_desc, x->device_desc_size, x->timeout_ms, x->out);
    }
    case (uint32_t)STFS_OP_FILE_OPEN: {
        const stfs_ea_o2_fopen_args_t *x = (const stfs_ea_o2_fopen_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return stfs_meta_file_open(x->volume, x->opts, x->out_handle, x->out_attrs, x->out_created);
    }
    case (uint32_t)STFS_OP_FILE_READ: {
        const stfs_ea_o2_fread_args_t *x = (const stfs_ea_o2_fread_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return ea_file_read(x->opts, x->out);
    }
    case (uint32_t)STFS_OP_FILE_WRITE: {
        const stfs_ea_o2_fwrite_args_t *x = (const stfs_ea_o2_fwrite_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return ea_file_write(x->opts, x->out);
    }
    case (uint32_t)STFS_OP_FILE_GET_ATTR: {
        const stfs_ea_o2_fgetattr_args_t *x = (const stfs_ea_o2_fgetattr_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return ea_file_get_attr(x->handle, x->bypass_cache, x->out);
    }
    case (uint32_t)STFS_OP_DIR_CREATE: {
        const stfs_ea_o2_dcreate_args_t *x = (const stfs_ea_o2_dcreate_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return ea_dir_create(x->parent, x->name, x->program_folder_set, x->program_folder,
                             x->out_handle, x->out_attrs);
    }
    case (uint32_t)STFS_OP_DIR_REMOVE: {
        const stfs_ea_o2_dremove_args_t *x = (const stfs_ea_o2_dremove_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return ea_dir_remove(x->parent, x->name, x->recursive, x->mark_only,
                             x->affected, x->affected_count);
    }
    case (uint32_t)STFS_OP_VOLUME_FORMAT: {
        const stfs_ea_o2_format_args_t *x = (const stfs_ea_o2_format_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return d0_volume_format(x->opts, x->result);
    }
    case (uint32_t)STFS_OP_FILE_SET_ATTR: {
        const stfs_ea_o2_attr_args_t *x = (const stfs_ea_o2_attr_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return ea_file_set_attr(x->handle, x->patch, x->affected, x->affected_count);
    }
    case (uint32_t)STFS_OP_FILE_TRUNCATE: {
        const stfs_ea_o2_truncate_args_t *x = (const stfs_ea_o2_truncate_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return ea_file_truncate(x->handle, x->size, x->affected, x->affected_count);
    }
    case (uint32_t)STFS_OP_DIR_RENAME: {
        const stfs_ea_o2_rename_args_t *x = (const stfs_ea_o2_rename_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return ea_dir_rename(x->opts, x->affected, x->affected_count);
    }
    case (uint32_t)STFS_OP_SNAPSHOT_CLONE: {
        const stfs_ea_o2_clone_args_t *x = (const stfs_ea_o2_clone_args_t *)req->in;
        if (x == NULL || x->struct_size != (uint32_t)sizeof(*x)) { return STFS_ERR_NOT_READY; }
        return ea_snapshot_clone(x->volume, x->source, x->target_subvol, x->mode, x->progress);
    }
    default:
        /* 未编组的 WIRED 行：能力在库里、opcode 入口还没编组实参 ⇒ -1（NOT_READY）。 */
        return STFS_ERR_NOT_READY;
    }
}

/* ③ 第 0 号哨兵：契约里没有“零号操作”。 */
static stfs_status_t ea_op_sentinel(const stfs_ea_op_request_t *req)
{
    (void)req;
    return STFS_ERR_INVALID_ARG;
}

/* ② 桩族（16 行、9 个函数）。每族一个函数、族内共享：16 份几乎相同的函数只会让读者跳过
 *    理由。“为什么是桩”写在函数上方，表里只放分类（`why`）。
 *    纪律：函数体只有 `(void)req; return STFS_ERR_NOT_SUPPORTED;`，**一行判参都没有**。 */

/* 事务旧形态（opcode 0x0402/0x0403）：v1.35.0 起 API 旧形态已退休（见上文 ①：恒 -4），40 的
 * txn→volume 反查面也一并删除；操作码路径没有按 id 的 40 落点（O0 表 C 记的
 * `stfs_meta_txn_commit_by_id()`/`_abort_by_id()` 从未存在）。
 * 本行仍是桩，原因换成了 O1 自己的边界：`stfs_ea_op_request_t` 的信封字段语义要到 O3
 * （与契约 §6 一并定）才有权威解释，O1 只登记、不编组实参 ⇒ 这里连 txn_id 都还没有一个
 * "契约批准"的位置（同本段头 ① 的"为什么不调"）。请改用带卷的 `txn_commit_ex`/`txn_abort_ex`。 */
static stfs_status_t ea_op_stub_txn(const stfs_ea_op_request_t *req)
{
    (void)req;
    return STFS_ERR_NOT_SUPPORTED;
}

/* 引导表读：**落点在驱动 B0**。引导文件表只在引导介质上、只在 EFI 引导期可达；B0 的卷实例
 * 持有解析结果（`stfs_efi.h:381 bt` / `:327 boot_entry_count`）与 `boot_table_lba`（`:332`），
 * 库侧没有引导期设备上下文。解析规则在 20（`stfs_sp_op_boot_table_parse`，B0 link_only 20）。
 * ⇒ API 侧只能是桩；O2 若要在 Windows 侧暴露它，得先决定“驱动侧入口怎么过来”。 */
static stfs_status_t ea_op_stub_boot_table(const stfs_ea_op_request_t *req)
{
    (void)req;
    return STFS_ERR_NOT_SUPPORTED;
}

/* 阶段交接：**B0 侧已有唯一实现**（`stfs_b0_boot_handover()`，AC-B0.8/9/10 判据齐），但 API
 * 侧的表位仍是桩（O0 表 C 的“只看结果会误读的一行”）。也就是说：这个 opcode 的落点不在库，
 * 而“Windows 侧要不要暴露这个入口”是 O3 与信封一并定的决定，O1 不替它决定 ⇒ 如实桩，
 * 并在文档里写明这**不是**“B0 没做”。 */
static stfs_status_t ea_op_stub_boot_handover(const stfs_ea_op_request_t *req)
{
    (void)req;
    return STFS_ERR_NOT_SUPPORTED;
}

/* 引导阶段读数：数据源其实已在 40（`volume_query` 回填 `volume_info.boot_stage`，
 * `ledger.c:1881`）⇒ 只差 1 行派生 + 装配。但“哪个阶段算合法”是**新语义**（要定枚举与越界
 * 处置），属后续单；今天如实桩。 */
static stfs_status_t ea_op_stub_boot_stage(const stfs_ea_op_request_t *req)
{
    (void)req;
    return STFS_ERR_NOT_SUPPORTED;
}

/* ADS（备用数据流）：40 无 `stfs_meta_file_stream_*`（全仓 0 命中），契约的
 * `stfs_stream_enum_opts_t` 已在 ⇒ 引擎零实现。 */
static stfs_status_t ea_op_stub_stream(const stfs_ea_op_request_t *req)
{
    (void)req;
    return STFS_ERR_NOT_SUPPORTED;
}


/* send / recv 流式复制：40 无 `stfs_meta_send_*` / `stfs_meta_recv_stream`（全仓 0 命中），
 * 契约的 `stfs_send_*` 结构齐、引擎无。 */
static stfs_status_t ea_op_stub_sendrecv(const stfs_ea_op_request_t *req)
{
    (void)req;
    return STFS_ERR_NOT_SUPPORTED;
}

/* SSD 语义化放置提示：**落点是 70**（“空闲空间的唯一权威”），70 无 `stfs_block_place_hint`
 * （全仓 0 命中）；30 只提供设备命令通道与能力判定，不占落点。 */
static stfs_status_t ea_op_stub_place_hint(const stfs_ea_op_request_t *req)
{
    (void)req;
    return STFS_ERR_NOT_SUPPORTED;
}

/* ==========================================================================
 * 表行宏：把“可能漂”的三对事实各自合成一份（见本段头「行是怎么写的」）
 * ==========================================================================
 * 为什么不手写结构体字面量：`{ 0x0203u, "STFS_OP_FILE_READ", "ea_file_read", ... ,
 * (void (*)(void))ea_file_read }` 里码、名、地址是四份**可以各自写错**的文本；写成宏之后
 * 它们只有一份来源（枚举名 / 同一个标识符）。剩下的唯一错法是“把人名写成另一个真实函数”，
 * 那由 `test/opcode_reconcile.py` 与 O0 表逐行对账抓。
 */
#define EA_OP_WIRED(opc, own, tgt, grp)                                       \
    { (uint32_t)(opc), #opc, (own), #tgt, STFS_EA_OP_KIND_WIRED,               \
      STFS_EA_OP_WHY_NONE, (grp), (void (*)(void))(tgt), ea_op_wired }

#define EA_OP_STUB(opc, own, tgt, wh, body)                                   \
    { (uint32_t)(opc), #opc, (own), #tgt, STFS_EA_OP_KIND_STUB, (wh),          \
      STFS_EA_OP_GROUP_NONE, (void (*)(void))0, (body) }

#define EA_OP_SENTINEL(opc, own, tgt)                                         \
    { (uint32_t)(opc), #opc, (own), #tgt, STFS_EA_OP_KIND_SENTINEL,            \
      STFS_EA_OP_WHY_NONE, STFS_EA_OP_GROUP_NONE, (void (*)(void))0, ea_op_sentinel }

/* 唯一一处 `impl != target` 的形态：**05 侧的可调面是一张子表**。
 * 20 把 L4 的 7 个安全路径面封在 `stfs_safepath_v1_t` 里，由 `stfs_sp_get_safepath_v1()` 在
 * 运行期填成员函数指针（成员函数本身**不在** `safepath.h` 里声明，05 也取不到它们的地址）；
 * 05 已装配的可调面就是那个取表入口（`g_api.safepath`）。
 * ⇒ 这 7 行的 `impl` 指向取表入口、`target` 仍写 O0 的成员函数名。这不是抄错，是 20 的封装
 * 形态决定的；`test/opcode_reconcile.py` 对这 7 行按本条规则核，其余 WIRED 行必须 `impl==target`。 */
#define EA_OP_WIRED_VIA(opc, own, tgt, via, grp)                              \
    { (uint32_t)(opc), #opc, (own), #tgt, STFS_EA_OP_KIND_WIRED,               \
      STFS_EA_OP_WHY_NONE, (grp), (void (*)(void))(via), ea_op_wired }

/* 74 行（顺序与 O0 表 C 一致；`opcode` 升序 —— 用例里断言这一条，便于二分与肉眼对账）。
 * 落点列逐行照抄 O0 表 C；「零实现 / 只差接线 / 驱动侧」三类由宏的形态自证：
 *   WIRED    = 取真实函数地址 ⇒ 符号不存在就链不上；
 *   STUB     = 不取地址（目标函数可能根本不存在）+ 族桩；
 *   SENTINEL = 第 0 号。 */
static const stfs_ea_op_entry_t g_op_entries[] = {
    EA_OP_SENTINEL(STFS_OP_NONE, "库 · 05", stfs_ea_dispatch),
    EA_OP_WIRED(STFS_OP_VOLUME_OPEN, "库 · 40", ea_volume_open, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_VOLUME_CLOSE, "库 · 40", ea_volume_close, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_VOLUME_QUERY, "库 · 40", stfs_meta_volume_query, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_VOLUME_FLUSH, "库 · 40", ea_volume_flush, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_VOLUME_FORMAT, "库 · D0", d0_volume_format, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_VOLUME_IDENTIFY, "库 · 40", ea_volume_identify, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_FILE_OPEN, "库 · 40", stfs_meta_file_open, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_FILE_CLOSE, "库 · 40", stfs_meta_file_close, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_FILE_READ, "库 · 40", ea_file_read, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_FILE_WRITE, "库 · 40", ea_file_write, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_FILE_SEEK, "库 · 40", ea_file_seek, STFS_EA_OP_GROUP_O3_ENVELOPE),
    EA_OP_WIRED(STFS_OP_FILE_TRUNCATE, "库 · 40", ea_file_truncate, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_FILE_GET_ATTR, "库 · 40", ea_file_get_attr, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_FILE_SET_ATTR, "库 · 40", ea_file_set_attr, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_FILE_IOCTL, "库 · 40", ea_file_ioctl, STFS_EA_OP_GROUP_O3_ENVELOPE),
    EA_OP_STUB(STFS_OP_FILE_STREAM_ENUM, "库 · 40", stfs_meta_file_stream_enum, STFS_EA_OP_WHY_ZERO_IMPL, ea_op_stub_stream),
    EA_OP_STUB(STFS_OP_FILE_STREAM_REMOVE, "库 · 40", stfs_meta_file_stream_remove, STFS_EA_OP_WHY_ZERO_IMPL, ea_op_stub_stream),
    EA_OP_WIRED(STFS_OP_FILE_EXTENT_QUERY, "库 · 40", stfs_meta_file_extent_query, STFS_EA_OP_GROUP_O3_DIRECT),
    /* 字节范围锁（2026-12-14，W3-4）：40 的 `lock.c` 已有实现 ⇒ 取真实函数地址。
     * 分组 O3_DIRECT：两个参数（volume + 只读结构指针）/ 1 个指针 / 返回 stfs_status_t，
     * 信封的 in/out 已能承载 ⇒ 不需要扩 §6 信封（与 `opcode_groups.py` 的机械规则一致）。 */
    // 2026-12-16（task-158）：驱动 IRP_MJ_LOCK_CONTROL 已接，经函数表直接调同一内部函数
    // ⇒ 按机械规则由 O3_DIRECT 升 O2（不是「为了方便」改分组，是规则算出来的）
    EA_OP_WIRED(STFS_OP_FILE_LOCK, "库 · 40", stfs_meta_file_lock, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_FILE_UNLOCK, "库 · 40", stfs_meta_file_unlock, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_DIR_ENUM, "库 · 40", ea_dir_enum, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_DIR_CREATE, "库 · 40", ea_dir_create, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_DIR_REMOVE, "库 · 40", ea_dir_remove, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_DIR_RENAME, "库 · 40", ea_dir_rename, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_DIR_LINK, "库 · 40", stfs_meta_dir_link, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_DIR_SET_PROGRAM_FOLDER, "库 · 40", ea_dir_set_program_folder, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_TXN_BEGIN, "库 · 40", ea_txn_begin, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_STUB(STFS_OP_TXN_COMMIT, "库 · 40", stfs_meta_txn_commit_by_id, STFS_EA_OP_WHY_ZERO_IMPL, ea_op_stub_txn),
    EA_OP_STUB(STFS_OP_TXN_ABORT, "库 · 40", stfs_meta_txn_abort_by_id, STFS_EA_OP_WHY_ZERO_IMPL, ea_op_stub_txn),
    EA_OP_WIRED(STFS_OP_CHECKPOINT, "库 · 50", ea_checkpoint, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_SNAPSHOT_CREATE, "库 · 40", ea_snapshot_create, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_SNAPSHOT_DESTROY, "库 · 40", stfs_meta_snapshot_destroy, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_SNAPSHOT_LIST, "库 · 40", stfs_meta_snapshot_list, STFS_EA_OP_GROUP_O3_DIRECT),
    /* task-51（2026-12-15）：驱动 FSCTL 经 `d->api->snapshot_clone` 已在调同一内部函数
     * ⇒ 按机械规则由 O3_DIRECT 升 O2。 */
    EA_OP_WIRED(STFS_OP_SNAPSHOT_CLONE, "库 · 40", ea_snapshot_clone, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_SUBVOL_CREATE, "库 · 40", ea_subvol_create, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_SUBVOL_DESTROY, "库 · 40", stfs_meta_subvol_destroy, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_SUBVOL_LIST, "库 · 40", stfs_meta_subvol_list, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_STUB(STFS_OP_SEND_BEGIN, "库 · 40", stfs_meta_send_begin, STFS_EA_OP_WHY_ZERO_IMPL, ea_op_stub_sendrecv),
    EA_OP_STUB(STFS_OP_SEND_READ, "库 · 40", stfs_meta_send_read, STFS_EA_OP_WHY_ZERO_IMPL, ea_op_stub_sendrecv),
    EA_OP_STUB(STFS_OP_SEND_END, "库 · 40", stfs_meta_send_end, STFS_EA_OP_WHY_ZERO_IMPL, ea_op_stub_sendrecv),
    EA_OP_STUB(STFS_OP_RECV_STREAM, "库 · 40", stfs_meta_recv_stream, STFS_EA_OP_WHY_ZERO_IMPL, ea_op_stub_sendrecv),
    /* 2026-12-16（SELFHEAL 2 / task-212）：驱动深校验（PASSIVE worker）经 d->api->fs_check 调同一实现
     * ⇒ 机械规则算出 O2（与 snapshot_clone / file_lock 同一条升组路径）。 */
    EA_OP_WIRED(STFS_OP_FS_CHECK, "库 · 40", stfs_meta_fs_check, STFS_EA_OP_GROUP_O2),
    EA_OP_WIRED(STFS_OP_DEFRAG, "库 · 70", ea_defrag, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_COMPACT, "库 · 70", ea_compact, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_RECLAIM, "库 · 70", ea_reclaim, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_EVENT_DRAIN, "库 · 40", stfs_meta_event_drain, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_EVENT_ACK, "库 · 40", stfs_meta_event_ack, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_BAD_SECTOR_REPORT, "库 · 40", stfs_meta_bad_sector_report, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_DEVICE_HEALTH, "库 · 40", stfs_meta_device_health, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_PROGRESS_QUERY, "库 · 40", stfs_meta_progress_query, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_DISCARD, "库 · 30", ea_discard, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_ALLOC_WALK, "库 · 40", ea_alloc_walk, STFS_EA_OP_GROUP_O2),
    /* 配额（2026-12-15，W3-7）：40 的 `quota.c` 是唯一实现（上限表 + 派生用量 + 硬限制闸门）
     * ⇒ 两行由 STUB 改 WIRED，`impl` 取真实函数地址（`O3_DIRECT`：适配面就是函数本身）。
     * 派发体仍是 `ea_op_wired`（回 -1）：信封字段语义归 O3，本表只**登记落点**。 */
    EA_OP_WIRED(STFS_OP_QUOTA_GET, "库 · 40", stfs_meta_quota_get, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_QUOTA_SET, "库 · 40", stfs_meta_quota_set, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_STUB(STFS_OP_PLACE_HINT, "库 · 70", stfs_block_place_hint, STFS_EA_OP_WHY_ZERO_IMPL, ea_op_stub_place_hint),
    EA_OP_WIRED(STFS_OP_SUBJECT_QUERY, "库 · 40", stfs_meta_subject_query, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_SUBJECT_GEN_MAP, "库 · 40", stfs_meta_subject_gen_map, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_SUBJECT_INVALIDATE, "库 · 80", ea_subject_invalidate, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_SUBJECT_FREEZE, "库 · 40", ea_subject_freeze, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_SUBJECT_HANDOVER, "库 · 40", ea_subject_handover, STFS_EA_OP_GROUP_O3_DIRECT),
    /* 窗口三行（task-63）：适配器在函数表那侧（上方 ② 段的 `ea_window_*`，即 `.window_*` 成员的值）；
     * 本行 `impl` 仍指 50 的落点函数（O0 表 C 的名字，reconcile 对账列）⇒ WIRED 成立（落点存在），
     * 派发体仍回 -1（未编组实参，与其余行同形）。⚠ O3 编组时别拿 `req->volume` 直调 50：转换在适配器里。 */
    EA_OP_WIRED(STFS_OP_WINDOW_BEGIN, "库 · 50", stfs_journal_window_begin, STFS_EA_OP_GROUP_O3_ENVELOPE),
    EA_OP_WIRED(STFS_OP_WINDOW_COMMIT, "库 · 50", stfs_journal_window_commit, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED(STFS_OP_WINDOW_STATUS, "库 · 50", stfs_journal_window_status, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_STUB(STFS_OP_BOOT_TABLE_READ, "驱动 · B0", stfs_b0_boot_table_read, STFS_EA_OP_WHY_DRIVER, ea_op_stub_boot_table),
    EA_OP_STUB(STFS_OP_BOOT_HANDOVER, "驱动 · B0", stfs_b0_boot_handover, STFS_EA_OP_WHY_DRIVER, ea_op_stub_boot_handover),
    EA_OP_STUB(STFS_OP_BOOT_STAGE, "库 · 40", stfs_meta_volume_query, STFS_EA_OP_WHY_NOT_WIRED, ea_op_stub_boot_stage),
    EA_OP_WIRED_VIA(STFS_OP_SAFE_SECTOR_READ, "库 · 20", stfs_sp_op_sector_read, stfs_sp_get_safepath_v1, STFS_EA_OP_GROUP_O3_ENVELOPE),
    EA_OP_WIRED_VIA(STFS_OP_SAFE_SECTOR_WRITE, "库 · 20", stfs_sp_op_sector_write, stfs_sp_get_safepath_v1, STFS_EA_OP_GROUP_O3_ENVELOPE),
    EA_OP_WIRED_VIA(STFS_OP_SAFE_VERIFY, "库 · 20", stfs_sp_op_verify_crc32c, stfs_sp_get_safepath_v1, STFS_EA_OP_GROUP_O3_ENVELOPE),
    EA_OP_WIRED_VIA(STFS_OP_SAFE_LEDGER_PARSE, "库 · 20", stfs_sp_op_ledger_parse, stfs_sp_get_safepath_v1, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED_VIA(STFS_OP_SAFE_BOOT_TABLE_PARSE, "库 · 20", stfs_sp_op_boot_table_parse, stfs_sp_get_safepath_v1, STFS_EA_OP_GROUP_O3_DIRECT),
    EA_OP_WIRED_VIA(STFS_OP_SAFE_KERNEL_READ, "库 · 20", stfs_sp_op_kernel_read, stfs_sp_get_safepath_v1, STFS_EA_OP_GROUP_O3_ENVELOPE),
    EA_OP_WIRED_VIA(STFS_OP_SAFE_EVENT_APPEND, "库 · 20", stfs_sp_event_append, stfs_sp_get_safepath_v1, STFS_EA_OP_GROUP_O3_ENVELOPE),
};

/* 编译期闸门：行数必须是 74。少了 ⇒ 某个 opcode 没登记（O0 表 C 有 74 行、`stfs.h` 有 74 个
 * 枚举值）；多了 ⇒ 登记了契约里没有的码。两边都会让 `test/opcode_reconcile.py` 红，
 * 这条让它在**编译期**就更早红。 */
STFS_STATIC_ASSERT(sizeof(g_op_entries) / sizeof(g_op_entries[0]) == STFS_EA_OPCODE_COUNT,
                   "opcode 派发表必须是 74 项（O0 表 C 的 74 行 / stfs.h 的 74 个枚举值）");

/* 第二张 `const` 表（本包纪律：零可变全局状态 —— 这张也只读）。 */
static const stfs_ea_op_table_t g_op_table = {
    (uint32_t)sizeof(stfs_ea_op_table_t),
    (uint32_t)(sizeof(g_op_entries) / sizeof(g_op_entries[0])),
    g_op_entries
};

static const stfs_ea_op_entry_t *ea_op_lookup_in(const stfs_ea_op_table_t *table, uint32_t opcode)
{
    uint32_t i;

    if (table == NULL || table->entries == NULL) {
        return NULL;
    }
    for (i = 0u; i < table->count; i++) {
        if (table->entries[i].opcode == opcode) {
            return &table->entries[i];
        }
    }
    return NULL;
}

const stfs_ea_op_entry_t *stfs_ea_opcode_lookup(uint32_t opcode)
{
    return ea_op_lookup_in(&g_op_table, opcode);
}

/* 装配后自检（判据③）：三条“这一行不能用”的形态都算空位，并报**第一个**的码与名字
 * （只说“有空洞”等于没给定位手段）。`table` 由调用方给 ⇒ 负对照可以拿一份改坏的副本进来。 */
uint32_t stfs_ea_opcode_holes(const stfs_ea_op_table_t *table,
                              uint32_t *out_first_opcode, const char **out_first_name)
{
    uint32_t holes = 0u;
    uint32_t first = 0xFFFFFFFFu;
    const char *first_name = NULL;
    uint32_t i;

    if (out_first_opcode != NULL) { *out_first_opcode = 0xFFFFFFFFu; }
    if (out_first_name != NULL) { *out_first_name = NULL; }

    if (table == NULL || table->entries == NULL || table->count == 0u) {
        return 1u;   /* 表本身没有 —— 报 1 个空位，码用 0xFFFFFFFF 表示“不是某一行” */
    }

    for (i = 0u; i < table->count; i++) {
        const stfs_ea_op_entry_t *e = &table->entries[i];
        uint32_t bad = 0u;

        /* ① 持表调用会崩的那个空指针（#15 的现场形态）。 */
        if (e->fn == NULL) { bad = 1u; }
        /* ② 归属/落点/名字缺一个，这一行就等于没登记（诊断也报不出东西）。 */
        else if (e->name == NULL || e->name[0] == '\0') { bad = 1u; }
        else if (e->owner == NULL || e->owner[0] == '\0') { bad = 1u; }
        else if (e->target == NULL || e->target[0] == '\0') { bad = 1u; }
        /* ③ 分类与“有没有地址”必须一致，否则 `kind` 在骗人（“已接线”却没有函数）。 */
        else if (e->kind > (uint32_t)STFS_EA_OP_KIND_SENTINEL) { bad = 1u; }
        else if (e->kind == (uint32_t)STFS_EA_OP_KIND_WIRED && e->impl == NULL) { bad = 1u; }
        else if (e->kind != (uint32_t)STFS_EA_OP_KIND_WIRED && e->impl != NULL) { bad = 1u; }
        else if (e->kind == (uint32_t)STFS_EA_OP_KIND_SENTINEL &&
                 e->why != (uint32_t)STFS_EA_OP_WHY_NONE) { bad = 1u; }

        if (bad != 0u) {
            holes++;
            if (first == 0xFFFFFFFFu) {
                first = e->opcode;
                first_name = e->name;
            }
        }
    }

    if (out_first_opcode != NULL) { *out_first_opcode = first; }
    if (out_first_name != NULL) { *out_first_name = first_name; }
    return holes;
}

const stfs_ea_op_table_t *stfs_ea_opcode_table(void)
{
    /* 装配后自检的**执行点之一**（同 `stfs_ea_table`）：表里有空位就不给表。交出一张“调了就
     * 回错码 / 就崩”的表，比说“没装配好”恶劣得多。 */
    return (stfs_ea_opcode_holes(&g_op_table, NULL, NULL) == 0u) ? &g_op_table : NULL;
}

stfs_status_t stfs_ea_dispatch_with(const stfs_ea_op_table_t *table, uint32_t opcode,
                                    const stfs_ea_op_request_t *req)
{
    const stfs_ea_op_entry_t *e;
    stfs_ea_op_request_t stamped;
    const stfs_ea_op_request_t *pass = req;

    if (table == NULL || table->entries == NULL || table->count == 0u) {
        return STFS_ERR_NOT_READY;
    }
    e = ea_op_lookup_in(table, opcode);
    if (e == NULL) {
/* 74 个以外的码**不在契约里** ⇒ 调用方传错，不是“未实现”（未实现的 16 个都已登记）。 */
        return STFS_ERR_INVALID_ARG;
    }
    if (e->fn == NULL) {
        /* 槽被人清掉的兜底：绝不拿空指针调（#15 的教训），如实报“没就绪”。 */
        return STFS_ERR_NOT_READY;
    }
    /* 桩/哨兵不看 `req`（所以坏参数与 NULL 得到同一个码）；O3 编组要按码选实参形状 ⇒
     * 把**入口带的码**写进调用方请求的**副本**（不动调用方内存）再传下去。 */
    if (req != NULL) {
        stamped = *req;
        stamped.opcode = opcode;
        pass = &stamped;
    }
    return e->fn(pass);
}

stfs_status_t stfs_ea_dispatch(uint32_t opcode, const stfs_ea_op_request_t *req)
{
    /* 装配后自检的**执行点之二**：表里有一个空位就整体 fail-closed（代价是每次 74 次判空，
     * 与 `stfs_query_interface` 对 76 个成员的做法同口径）。 */
    if (stfs_ea_opcode_holes(&g_op_table, NULL, NULL) != 0u) {
        return STFS_ERR_NOT_READY;
    }
    return stfs_ea_dispatch_with(&g_op_table, opcode, req);
}
