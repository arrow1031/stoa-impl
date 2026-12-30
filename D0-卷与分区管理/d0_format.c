/*
 * d0_format.c — 格式化入口实现（归属：开发包 `D0-卷与分区管理`）
 * ============================================================================
 * 见 `d0_format.h` 的契约说明。本文件的两条纪律（机器可核）：
 *
 *   ① **不重写布局推导**：副总账 LBA 与副引导表 LBA 一律经包 `20` 的
 *      `stfs_layout_*()` 唯一实现点取得；本文件内不出现 `& ~(...)` 一类推导，
 *      也不出现"常量硬加"（`10-公共约定` §14.4，F 段由 `AC-D0.24` 的负对照把关）。
 *
 *   ② **不自建盘上结构**：卷结构的落盘委托包 `40` 的 `stfs_meta_ledger_format()`；
 *      本文件不填充 `stfs_disk_ledger_t` 的任何字段，也不 include 别包**内部**头。
 *
 * ③ **分区自述也在这里落盘**（`E4-补`）：人类 2026-10-01 判据
 *      （`verify/T18-缺口上报.md:76-90`）要求"快速格式化后所有软件都不读错分区
 *      + 自己不被脏盘影响"，其落地就是"**清残留 + 自述**"两件事。此前它只落在
 *      `tools/d0_mkfs.c`，经 **API** 格式化的卷首扇区仍是脏的 ⇒ 工具把 StFS 分区
 *      误报成旧文件系统。现在 API 路径也写：构造归 `d0_selfdesc.c`（纯函数），
 *      落盘经**调用方注入的设备 vtable**。
 *
 * 本文件不做 IO、不打开设备、不分配内存、不打印（`AC-D0.26` / `AC-D0.30` 扫描面）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_format.h"
#include "d0_guid.h"
#include "d0_selfdesc.h"
#include "stfs_volhead.h"   /* ★task-200：卷头 v3 的校验（唯一实现在包 20）；v2 构造器 task-228 已删 */
#include "d0_format_marker.h"  /* 半格式化意图记录（S0/S8 的构造与落盘点，1a） */

/* 摆位结构只装 64/32 位整数：64 位字段必须真的落在 8 字节边界（编译期锁定）。 */
STFS_STATIC_ASSERT(sizeof(d0_format_layout_t) == 64u,
                   "摆位结构不得出现隐式填充漂移");

stfs_status_t d0_format_layout(uint64_t total_sectors, d0_format_layout_t *out)
{
    uint64_t boot_table_end;

    if (out == NULL || total_sectors == 0u) {
        return STFS_ERR_INVALID_ARG;
    }

    /* 主总账区之后紧跟引导文件表（1 个扇区）与事件区（主）——常量全部取自包 20。 */
    boot_table_end = STFS_LAYOUT_EVENT_LOG_LBA + (uint64_t)STFS_LAYOUT_EVENT_LOG_SECTORS;

    out->total_sectors = total_sectors;
    out->min_partition_sectors = (uint64_t)STFS_LAYOUT_MIN_PARTITION_SECTORS;
    out->primary_ledger_lba = (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA;
    out->primary_boot_table_lba = (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA;
    out->primary_event_log_lba = (uint64_t)STFS_LAYOUT_EVENT_LOG_LBA;
    out->secondary_usable = 0u;
    out->reserved0 = 0u;
    out->secondary_ledger_lba = 0u;
    out->boot_table_backup_lba = 0u;

    /* 分区必须先容得下"兼容区 + 主总账区 + 引导表 + 事件区（主）"。
     * 放不下 ⇒ 明确报错（**不静默截断**、不假装布局成立）。 */
    if (total_sectors < boot_table_end) {
        return STFS_ERR_NO_SPACE;
    }

    /*
     * 副总账是否**有立足区**由包 20 的标准判据给出（分区下限 + 隔离带）；
     * 只在判据成立时取推导值 ⇒ 无立足区时上表两字段保持 0（不假装知道）。
     */
    if (stfs_layout_secondary_ledger_usable(total_sectors) != 0) {
        out->secondary_usable = 1u;
        out->secondary_ledger_lba = stfs_layout_secondary_ledger_lba(total_sectors);
        out->boot_table_backup_lba =
            stfs_layout_boot_table_backup_lba(out->secondary_ledger_lba);
    }
    return STFS_OK;
}

stfs_status_t d0_format_volume(stfs_meta_context_t *ctx,
                               const d0_format_request_t *req,
                               uint64_t volume_sectors,
                               d0_format_result_t *out)
{
    d0_format_layout_t lay;
    stfs_meta_format_request_t mreq;
    stfs_status_t rc;
    uint32_t i;

    if (ctx == NULL || req == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->struct_size < sizeof(d0_format_request_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }

    for (i = 0u; i < (uint32_t)sizeof(*out); i++) {
        ((uint8_t *)out)[i] = 0u;
    }
    out->struct_size = (uint32_t)sizeof(*out);

    /* ① 摆位：放不下即到此为止——**此时还没有触碰任何设备**。 */
    rc = d0_format_layout(volume_sectors, &lay);
    if (rc != STFS_OK) {
        return rc;
    }
    out->layout = lay;
    out->volume_sectors = volume_sectors;

    /* ② 卷结构要求总账双份；无立足区就如实拒绝，绝不产出"半份卷"。 */
    if (lay.secondary_usable == 0u) {
        return STFS_ERR_NO_SPACE;
    }

    /* ③ 把摆位交给元数据引擎的公开产物入口（卷结构的落盘实现只有一个所有者）。
     *    盘上 LBA 字段由包 40 用**同一份**包 20 布局接口落账，本包不参与填充。 */
    for (i = 0u; i < (uint32_t)sizeof(mreq); i++) {
        ((uint8_t *)&mreq)[i] = 0u;
    }
    mreq.struct_size = (uint32_t)sizeof(mreq);
    mreq.cluster_size = req->cluster_size;
    mreq.boot_entry_count = 0u;          /* 空卷：无引导条目（可由包 40/50 后续登记） */
    mreq.root_log_cluster = req->root_log_cluster;
    mreq.checkpoint_cluster = req->checkpoint_cluster;
    mreq.crossfile_start_cluster = req->crossfile_start_cluster;
    mreq.crossfile_clusters = req->crossfile_clusters;
    mreq.journal_total_bytes = req->journal_total_bytes;
    mreq.vol_attrs = req->vol_attrs;
    for (i = 0u; i < 16u; i++) {
        mreq.uuid[i] = req->uuid[i];
        mreq.fs_type_guid[i] = req->fs_type_guid[i];
    }
    for (i = 0u; i < (uint32_t)STFS_META_LABEL_BYTES; i++) {
        mreq.label[i] = req->label[i];
    }

    rc = stfs_meta_ledger_format(ctx, &mreq, NULL);
    out->format_rc = (int32_t)rc;
    return rc;
}

/* ==========================================================================
 * E4：卷格式化（API 面）· 设备与上下文双通道
 * ========================================================================== */

#define D0_VF_ROOT_LOG_CLUSTER    32u
#define D0_VF_CHECKPOINT_CLUSTER  33u
#define D0_VF_CROSSFILE_START     64u
#define D0_VF_CROSSFILE_CLUSTERS  16u
#define D0_VF_CACHE_SLOTS         8u
#define D0_VF_JOURNAL_BYTES       UINT64_C(65536)
#define D0_VF_DEFAULT_CLUSTER     4096u

static void d0_vf_zero(void *p, uint64_t n)
{
    uint8_t *b = (uint8_t *)p;
    uint64_t i;
    for (i = 0u; i < n; i++) {
        b[i] = 0u;
    }
}

/* ==========================================================================
 * E4-补：`STFS_FORMAT_*` 标志位（`stfs.h:968-973`）的**唯一实现点**
 * --------------------------------------------------------------------------
 * 为什么必须有这一段：API 声明了 `STFS_FORMAT_ZERO_METADATA` / `STFS_FORMAT_VERIFY`
 * 两位，而此前 `d0_volume_format()` **一个字节都没读过 `opts->flags`** ⇒ 声明的位是
 * "指空实现"（原始设计语言九：API 不能指空实现）。两位按 `stfs.h` 原文落地：
 *   · `ZERO_METADATA` —— "显式要求清零元数据区"：把总账 / 引导表 / 事件区（主副各一份）
 *     整段写零，**再**产出卷结构 ⇒ 元数据区里除新结构外一字节旧内容不留
 *     （与 `d0_selfdesc.h` 规则 ④「快速格式化只写元数据区，不全盘清零」同一口径）；
 *   · `VERIFY` —— "格式化后回读校验；失败即报错"：回读校验**不在这里重写**，
 *     直接调包 40 的两个**回读面**（总账核验 `stfs_meta_ledger_verify()` 与
 *     引导文件表探测 `stfs_meta_boot_probe()`）——它们各自是那一半的唯一所有者。
 * 未知位一律 `INVALID_ARG`（fail-closed：本 API 没有"被忽略位"的上报通道，就不许静默吞）。
 * 设备面只经**调用方注入**的 `stfs_sp_device_t` vtable：本层仍不打开设备、不认设备路径
 * ⇒ `AC-D0.26` 的死线扫描面不变。
 * ========================================================================== */

/** 栈上零缓冲的扇区数：8 × 512 B = 4 KiB（零动态分配，`AC-D0.30`）。 */
#define D0_VF_ZERO_SECTORS 8u

/** 一次 vtable 写：**只认回调**，不认设备路径。半写/超时一律如实报错，不假装成功。 */
static stfs_status_t d0_vf_wr(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                              const uint8_t *buf)
{
    uint32_t done = 0u;
    uint32_t timed_out = 0u;
    stfs_status_t rc;

    if (dev == NULL || dev->write_sectors == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    rc = dev->write_sectors(dev, lba, count, buf, STFS_SAFEPATH_IO_TIMEOUT_MS,
                            &done, &timed_out);
    if (rc != STFS_OK) {
        return rc;
    }
    if (timed_out != 0u) {
        return STFS_ERR_TIMEOUT;
    }
    if (done != count) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    return STFS_OK;
}

/*
 * 意图记录（S0 / S8）的落盘点：主份 LBA 3 + 备份 LBA 7，各一次扇区写。
 *
 * **为什么不是一个「先读后判」**（2026-12-14 人类定：读写按动作管理）：
 *   这个动作的输入就是 `*m`（意图记录本体，由调用方算好）；输出就是这两个扇区的字节。
 *   读盘不参与 —— 读回来的东西与这份意图是否一致，是另一个动作（`--resume`）的事。
 *   写失败 ⇒ 原样上抛：S0 失败**不开始格式化**（fail-closed），S8 失败**无害**（见调用点）。
 */
static stfs_status_t d0_vf_marker_write_both(stfs_sp_device_t *dev,
                                             const d0_marker_t *m, uint32_t clear)
{
    uint8_t sec[(uint32_t)STFS_ST_SECTOR_BYTES];
    stfs_status_t rc;

    if (m == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = (clear != 0u) ? d0_marker_build_clear(sec, m) : d0_marker_build(sec, m);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = d0_vf_wr(dev, (uint64_t)D0_MARKER_LBA_PRIMARY, 1u, sec);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 备份是冗余：主份写成功、备份失败 ⇒ 依旧可用（主份是判定首选）。两份都写，
     * 因为「备份在」正是 512 B 撕裂时的救回路径（4 KiB 撕裂不承诺，见头注释）。 */
    return d0_vf_wr(dev, (uint64_t)D0_MARKER_LBA_BACKUP, 1u, sec);
}

/** 把 `[lba, lba+sectors)` **显式**写零（分块；最后一块用实际剩余扇区数）。 */
static stfs_status_t d0_vf_zero_range(stfs_sp_device_t *dev, uint64_t lba, uint64_t sectors)
{
    uint8_t zero[D0_VF_ZERO_SECTORS * (uint32_t)STFS_ST_SECTOR_BYTES];
    uint64_t i;

    for (i = 0u; i < (uint64_t)sizeof(zero); i++) {
        zero[i] = 0u;
    }
    while (sectors > 0u) {
        uint32_t n = (sectors > (uint64_t)D0_VF_ZERO_SECTORS)
                         ? (uint32_t)D0_VF_ZERO_SECTORS
                         : (uint32_t)sectors;
        stfs_status_t rc = d0_vf_wr(dev, lba, n, zero);
        if (rc != STFS_OK) {
            return rc;
        }
        lba += (uint64_t)n;
        sectors -= (uint64_t)n;
    }
    return STFS_OK;
}

/**
 * `STFS_FORMAT_ZERO_METADATA`：元数据区整段写零。
 *
 * 区间**全部取自摆位结果与包 20 的布局常量**，本函数不重推任何公式：
 *   主总账 [`primary_ledger_lba`, +`STFS_LAYOUT_LEDGER_SECTORS`)
 *   主引导表 [`primary_boot_table_lba`, `primary_event_log_lba`)  ← 用两者之差，不写"1 扇区"
 *   事件区   [`primary_event_log_lba`, +`STFS_LAYOUT_EVENT_LOG_SECTORS`)
 *   事件借用 [`STFS_LAYOUT_EVENT_BORROW_LBA`, +`STFS_LAYOUT_EVENT_BORROW_SECTORS`)
 *   副总账与副引导表：仅当 `secondary_usable`（无立足区时地址恒 0，不去写 0 号扇区）
 */
static stfs_status_t d0_vf_zero_metadata(stfs_sp_device_t *dev,
                                         const d0_format_layout_t *lay)
{
    stfs_status_t rc;

    rc = d0_vf_zero_range(dev, lay->primary_ledger_lba,
                          (uint64_t)STFS_LAYOUT_LEDGER_SECTORS);
    if (rc != STFS_OK) {
        return rc;
    }
    if (lay->primary_event_log_lba > lay->primary_boot_table_lba) {
        rc = d0_vf_zero_range(dev, lay->primary_boot_table_lba,
                              lay->primary_event_log_lba - lay->primary_boot_table_lba);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    rc = d0_vf_zero_range(dev, lay->primary_event_log_lba,
                          (uint64_t)STFS_LAYOUT_EVENT_LOG_SECTORS);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = d0_vf_zero_range(dev, (uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA,
                          (uint64_t)STFS_LAYOUT_EVENT_BORROW_SECTORS);
    if (rc != STFS_OK) {
        return rc;
    }
    if (lay->secondary_usable != 0u) {
        rc = d0_vf_zero_range(dev, lay->secondary_ledger_lba,
                              (uint64_t)STFS_LAYOUT_LEDGER_SECTORS);
        if (rc != STFS_OK) {
            return rc;
        }
        if (lay->boot_table_backup_lba != 0u) {
            rc = d0_vf_zero_range(dev, lay->boot_table_backup_lba, 1u);
            if (rc != STFS_OK) {
                return rc;
            }
        }
    }
    return STFS_OK;
}

/*
 * ★task-200（2026-12-16）：**本层不再写"分区自述"**。
 *
 * 改前：这里把「首扇区 VBR（BPB 形状 + OEM STFS + 55 AA）+ 偏移 1024 的 128 B 精简超级块」
 *   写下去（人类 2026-10-01 判据 A/B 的来源）。
 * 改后：卷首是 **v3 卷头**（512 B，无跳转 / 无 55 AA / 无 BPB 字段族），由
 *   **包 40 的 `stfs_meta_ledger_format()`** 与总账一并落盘（那是"盘上结构怎么写"的
 *   唯一所有者入口，本包只委托）。若在这里再写一遍 v2 自述，会把卷头覆盖成 BPB ⇒
 *   新卷立刻被判"混代/CORRUPT"（本包一度就是这样，见 landing 文档 §3 的顺序判据）。
 * 留在这里的判断：**格式化后仍要回读校验卷头**（见 `d0_vf_check_selfdesc()`）。
 */
/**
 * 卷头（v3）的**回读校验**（`STFS_FORMAT_VERIFY` 的一半）：
 * 从设备读回**两个**卷头扇区（主本 LBA0 / 副本 LBA2），逐个交给包 20 的
 * `stfs_volhead_verify()`（magic/struct_size/version/两段 CRC/tail_tag/预留/self_lba/几何
 * 全对才认，且 self_lba 必须与所在位置相符）。
 *
 * 为什么判据是"回读 + 每份自校验"而不是"看内存里的变量"：格式化失败的形态是
 * **盘上少了一个卷头**（掉电/写失败），只有从设备读回来才能看见（同 `d0_vf_verify()` 纪律）。
 * 为什么不是旧的 `d0_selfdesc_verify(vbr, super)`（该 v2 校验器已于 task-228 删除）：v2 的"VBR + 精简超级块"本版起不再是由我们
 * 写入的形态（自己的卷首是 v3 卷头），继续按 v2 判据验只会验出一个假结论。
 */
static stfs_status_t d0_vf_check_selfdesc(stfs_sp_device_t *dev)
{
    uint8_t head[(uint32_t)STFS_ST_SECTOR_BYTES];
    uint8_t copy[(uint32_t)STFS_ST_SECTOR_BYTES];
    stfs_volhead_t vh;
    uint32_t pass;
    stfs_status_t rc;

    if (dev == NULL || dev->read_sectors == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    for (pass = 0u; pass < 2u; pass++) {
        uint8_t *buf = (pass == 0u) ? head : copy;
        uint32_t expect_lba = (pass == 0u) ? (uint32_t)STFS_VOLHEAD_PRIMARY_LBA
                                           : (uint32_t)STFS_VOLHEAD_COPY_LBA;
        uint64_t lba = (uint64_t)expect_lba;
        uint32_t done = 0u;
        uint32_t timed_out = 0u;

        memset(buf, 0, (uint32_t)STFS_ST_SECTOR_BYTES);
        rc = dev->read_sectors(dev, lba, 1u, buf, STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &timed_out);
        if (rc != STFS_OK) {
            return rc;
        }
        if (timed_out != 0u || done != 1u) {
            return STFS_ERR_INTEGRITY_UNCERTAIN;
        }
        memset(&vh, 0, sizeof(vh));
        vh.struct_size = (uint32_t)sizeof(vh);
        rc = stfs_volhead_verify(buf, (uint32_t)STFS_ST_SECTOR_BYTES, expect_lba, &vh);
        if (rc != STFS_OK) {
            return rc;   /* 卷头缺失/不认/坏 ⇒ 格式化没完成（不返回"看起来成功"） */
        }
    }
    return STFS_OK;
}

/**
 * `STFS_FORMAT_VERIFY`：格式化后**回读校验**。
 *
 * 两份产物各问它的所有者，不在这里重写校验算法：
 *   · 总账两份（主 + 副）→ 包 40 `stfs_meta_ledger_verify(ctx, STFS_CHECK_LEDGER, …)`，
 *     要求 `primary_ok == 1 && secondary_ok == 1`（`STFS_CHECK_LEDGER` 只核总账本身，
 *     空卷没有元数据表，故不升到 `METADATA`/`FULL`）；
 *   · 引导文件表 → 包 40 `stfs_meta_boot_probe()`（主坏降副，两坏即 `CORRUPT`）。
 * 两者都**从设备读回**（`stfs_meta_ledger_read_copy` / `led_read_sector`）⇒ 是回读，
 * 不是"看内存里的变量"。
 */
static stfs_status_t d0_vf_verify(stfs_meta_context_t *ctx)
{
    stfs_meta_ledger_verify_result_t vr;
    stfs_meta_boot_probe_result_t bp;
    uint64_t i;
    stfs_status_t rc;

    for (i = 0u; i < (uint64_t)sizeof(vr); i++) {
        ((uint8_t *)&vr)[i] = 0u;
    }
    vr.struct_size = (uint32_t)sizeof(vr);
    rc = stfs_meta_ledger_verify(ctx, (uint32_t)STFS_CHECK_LEDGER, &vr);
    if (rc != STFS_OK) {
        return rc;
    }
    if (vr.primary_ok == 0u || vr.secondary_ok == 0u) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;   /* 有一份读回不成立 ⇒ 校验失败 */
    }

    for (i = 0u; i < (uint64_t)sizeof(bp); i++) {
        ((uint8_t *)&bp)[i] = 0u;
    }
    bp.struct_size = (uint32_t)sizeof(bp);
    rc = stfs_meta_boot_probe(ctx, &bp);
    if (rc != STFS_OK) {
        return rc;
    }
    return STFS_OK;
}

static int d0_vf_hex(char c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a') + 10;
    if (c >= 'A' && c <= 'F') return (int)(c - 'A') + 10;
    return -1;
}

/* GUID 文本（8-4-4-4-12）→ **显示序** 16 字节（盘上序转换由 d0_guid_display_to_disk 负责）。 */
static int d0_vf_guid_parse(const char *s, uint8_t display[D0_GUID_BYTES])
{
    uint32_t i = 0u;
    uint32_t n = 0u;

    if (s == NULL) {
        return -1;
    }
    while (s[i] != '\0' && n < D0_GUID_BYTES) {
        int hi;
        int lo;
        if (s[i] == '-') {
            i++;
            continue;
        }
        hi = d0_vf_hex(s[i]);
        lo = (s[i + 1u] != '\0') ? d0_vf_hex(s[i + 1u]) : -1;
        if (hi < 0 || lo < 0) {
            return -1;
        }
        display[n] = (uint8_t)((hi << 4) | lo);
        n++;
        i += 2u;
    }
    return (n == D0_GUID_BYTES) ? 0 : -1;
}

/* ==========================================================================
 * 卷 uuid：**确定性派生**，但必须带**设备身份**
 * --------------------------------------------------------------------------
 * 两条判据（人类 2026-11-11 裁定，本文件按此实现）：
 *   ① **两台不同设备 + 同 label + 同容量 ⇒ 必须得到不同 uuid**。
 *      为什么：uuid 标识的是"**一次格式化产出**"，不是"容量"。此前只混 (label, sectors)
 *      ⇒ 两个同标签同容量的卷撞同一个 uuid，而 uuid 是跨挂载稳定卷 id 的来源
 *      （`CEMENT-FLOW.md:100-101` 的 `unique_id`）⇒ MountMgr 侧行为不可预期。
 *   ② **不许把确定性派生值伪装成 RFC 4122 v4**。
 *      此前实现把版本位置 4、变体位置 10xxxxxx，外部工具会按"122 位随机"理解它，
 *      而实际熵只有三个已知输入的混合 ⇒ 可预测、可碰撞。
 *
 * 设备身份取 `stfs.h:978` 的 `device`（"设备路径，非卷内路径"）——它是本层唯一能拿到的
 * 接口路径；`stfs_sp_device_t`（`20/safepath.h:151-165`）里**没有**序列号一类稳定标识
 * （只有 cookie 与函数指针，cookie 是宿主私有、无契约）⇒ 不去猜它。
 * 取不到设备路径时 `d0_volume_format()` **如实报 `NOT_SUPPORTED`**（见该函数首部），
 * 不回落成"只按容量派生"——那正是要修掉的那个缺陷。
 *
 * 版本位/变体位固定写 **0**（NCS 保留形态）⇒ 机器可判：`(out[6] >> 4) == 0 && (out[8] >> 6) == 0`。
 * ========================================================================== */

/** 设备路径参与派生的最大字节数（`device` 是 NUL 终止串，给一个硬上限防无界扫描）。 */
#define D0_VF_DEVICE_PATH_MAX 512u

static void d0_vf_uuid(uint8_t out[D0_GUID_BYTES], const char *device,
                       const char *label, uint32_t label_len, uint64_t sectors)
{
    uint64_t h = UINT64_C(1469598103934665603);
    uint32_t i;

    for (i = 0u; i < D0_VF_DEVICE_PATH_MAX && device != NULL && device[i] != '\0'; i++) {
        h = (h ^ (uint8_t)device[i]) * UINT64_C(1099511628211);
    }
    for (i = 0u; i < label_len && label != NULL; i++) {
        h = (h ^ (uint8_t)label[i]) * UINT64_C(1099511628211);
    }
    for (i = 0u; i < 8u; i++) {
        h = (h ^ (uint8_t)((sectors >> (8u * i)) & 0xFFu)) * UINT64_C(1099511628211);
    }
    for (i = 0u; i < D0_GUID_BYTES; i++) {
        out[i] = (uint8_t)((h >> (8u * (i % 8u))) & 0xFFu);
        h = (h ^ (uint64_t)(i + 1u)) * UINT64_C(1099511628211);
    }
    /* 版本位与变体位**固定 0**：明确"不是 RFC 4122 v4"，不再伪装（见上方判据 ②）。 */
    out[6] = (uint8_t)(out[6] & 0x0Fu);
    out[8] = (uint8_t)(out[8] & 0x3Fu);
}
stfs_status_t d0_format_check_options(const stfs_volume_format_options_t *opts,
                                     uint32_t avail_bytes,
                                     uint32_t *out_why,
                                     uint32_t *out_cluster)
{
    uint32_t why = D0_FMT_WHY_NONE;
    uint32_t cluster;

    if (out_why != NULL) { *out_why = D0_FMT_WHY_NONE; }
    if (out_cluster != NULL) { *out_cluster = 0u; }
    if (opts == NULL) {
        if (out_why != NULL) { *out_why = D0_FMT_WHY_STRUCT_SIZE; }
        return STFS_ERR_INVALID_ARG;
    }
    /* ① 形状：只要求**至少**达到本版（加性）。更新的调用方（更大 struct_size）照过。 */
    if (opts->struct_size < (uint32_t)sizeof(*opts)) {
        why = D0_FMT_WHY_STRUCT_SIZE;
    } else if ((opts->flags & ~(STFS_FORMAT_ZERO_METADATA | STFS_FORMAT_VERIFY)) != 0u) {
        /* 未定义的位一律拒绝（fail-closed）：结果结构没有"被忽略的标志位"通道，
         * 静默忽略会让调用方以为它要求的动作发生了。 */
        why = D0_FMT_WHY_FLAGS;
    } else if (opts->device_desc == NULL || opts->ctx_storage == NULL ||
               opts->device_desc_size < (uint32_t)sizeof(stfs_sp_device_t)) {
        /* 双通道缺一 ⇒ 如实报不支持（本层不打开设备、不猜）。 */
        if (out_why != NULL) { *out_why = D0_FMT_WHY_NO_CHANNEL; }
        return STFS_ERR_NOT_SUPPORTED;
    } else if (opts->volume_sectors == 0u) {
        why = D0_FMT_WHY_SECTORS;
    } else if (opts->label_len != 0u && opts->label == NULL) {
        why = D0_FMT_WHY_LABEL_PTR;
    } else if (opts->device == NULL || opts->device[0] == '\0') {
        /* 设备身份是 uuid 的唯一性来源；不给 ⇒ 不支持（不回落成只按 label+容量派生）。 */
        if (out_why != NULL) { *out_why = D0_FMT_WHY_NO_DEVICE_ID; }
        return STFS_ERR_NOT_SUPPORTED;
    } else if ((uint32_t)opts->label_len >= (uint32_t)STFS_META_LABEL_BYTES) {
        why = D0_FMT_WHY_LABEL_LEN;
    } else if (avail_bytes != 0u &&
               avail_bytes < ((uint32_t)sizeof(*opts) + (uint32_t)opts->label_len)) {
        /* 驱动传的是 IOCTL 的 InputBufferLength：结构体之后紧跟 label 字节，装不下就是装不下。 */
        why = D0_FMT_WHY_INPUT_BYTES;
    } else {
        cluster = (opts->cluster_size != 0u) ? opts->cluster_size : D0_VF_DEFAULT_CLUSTER;
        if (out_cluster != NULL) { *out_cluster = cluster; }
        return STFS_OK;
    }
    if (out_why != NULL) { *out_why = why; }
    /* 状态码与 2026-12-16 之前的 `d0_volume_format()` **逐字同口径**：形状不符是
     * `STRUCT_SIZE_INVALID`（调用方该按加性理解、不是「参数错」），其余才是 `INVALID_ARG`。
     * 这条不能顺手统一 —— 05 与驱动的拒绝分类都按它分流。 */
    return (why == D0_FMT_WHY_STRUCT_SIZE) ? STFS_ERR_STRUCT_SIZE_INVALID
                                            : STFS_ERR_INVALID_ARG;
}


stfs_status_t d0_volume_format(const stfs_volume_format_options_t *opts,
                               stfs_volume_format_result_t *out)
{
/* ★2026-12-16（驱动薄层化 ②）：契约格式化参数的**唯一判据点**（纯函数：不 IO / 不分配 / 不写盘）。
 *
 * 改前，三类判断在驱动侧自己拼：
 *   ① `struct_size` **精确等于本版** —— 比库更严：一个按更新契约自述的调用方会被拒，
 *      而契约对 options 一直是**加性**的（v1.4.0 / v1.8.0 两次尾追加都承诺旧调用方能过）；
 *   ② `label_len` 的本地上限 64（注释自认「不是第二份事实源」）—— 事实是它就是第二份；
 *   ③ 簇大小 `0` 的缺省策略：驱动用「卷当前簇大小」兜底，而契约写的是 `0 = 实现缺省`；
 *      库那边用的是 `D0_VF_DEFAULT_CLUSTER`。同一个 0，两边给出不同答案。
 *
 * 判据写法：**先判「库认识的形状」，再判「调用方给的空间够不够」**。次序不能反：
 *   空间不足时结构体本身可能读不全（`avail_bytes` 可能 < sizeof），先算长度会读越界。
 */

    stfs_meta_context_t *ctx;
    stfs_sp_device_t *dev;
    d0_format_layout_t lay;
    d0_format_request_t req;
    d0_format_result_t dres;
    d0_marker_t marker;
    uint8_t *base;
    uint64_t scratch;
    uint64_t cache;
    uint64_t need;
    uint32_t cluster;
    uint32_t why;      /* d0_format_check_options() 的原因码（本函数只回状态码，故仅作落地） */
    uint32_t i;
    stfs_status_t rc;

    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    /* ★2026-12-16（驱动薄层化 ②）：入参判据**只有一处** —— d0_format_check_options()。
     *   本函数原来自己列了六段（struct_size / flags / 双通道 / sectors / label / 设备身份），
     *   而驱动侧另有一份互为镜像的同类判据 ⇒ 两份一起漂，红的永远是「格式化静默变了语义」。
     *   出参 `cluster` = **实际会采用**的簇大小（`0 = 实现缺省` 已折算），缺省策略也归它。 */
    rc = d0_format_check_options(opts, 0u, &why, &cluster);
    if (rc != STFS_OK) {
        return rc;
    }
    dev = (stfs_sp_device_t *)opts->device_desc;
    /* B9 隐患④：绑定闸门单一直源（含魔数）；理由见 20/safepath.h §1c。
     * 本层在此处历史上**一律**报 INVALID_ARG，故保持不变（含旧尺寸描述符）——
     * 加性：只多拒绝"魔数不符"这一类。 */
    if (stfs_sp_device_validate(dev) != STFS_OK) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = d0_format_layout(opts->volume_sectors, &lay);
    if (rc != STFS_OK) {
        return rc;                                  /* 放不下 ⇒ NO_SPACE（不静默截断） */
    }
    scratch = (uint64_t)cluster;
    cache = (uint64_t)D0_VF_CACHE_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
    need = (uint64_t)sizeof(stfs_meta_context_t) + scratch + cache;
    if ((uint64_t)opts->ctx_size < need) {
        /* **调用方给的工作内存不够**，与「卷空间不足」是两件事 ⇒ 用 `BUFFER_TOO_SMALL(-24)`。
         * 依据（`stfs.h` 既有约定，同一形状）："`out->mutated_subjects` 由调用方给缓冲，
         * 容量不足 ⇒ `STFS_ERR_BUFFER_TOO_SMALL`（不截断）"；`NO_SPACE(-70)` 在本仓的用法是
         * "卷/分区放不下"（本函数上面 `d0_format_layout()` 那条）。
         * 2026-11-13 改：原来是 `NO_SPACE`，会把"你的 scratch 太小"读成"盘太小"。
         * 判据：`tools/adversarial_probe.c` 的 B08c-b（`ctx_size = 64 B ≪ 所需`）。 */
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    base = (uint8_t *)opts->ctx_storage;
    d0_vf_zero(base, need);
    ctx = (stfs_meta_context_t *)(void *)base;
    ctx->struct_size = (uint32_t)sizeof(*ctx);
    ctx->storage.struct_size = (uint32_t)sizeof(ctx->storage);
    ctx->storage.safe.struct_size = (uint32_t)sizeof(ctx->storage.safe);
    ctx->storage.safe.device = (stfs_handle_t)(uintptr_t)dev;
    ctx->storage.safe.cluster_size = cluster;
    ctx->storage.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    ctx->storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    ctx->storage.cluster_scratch = base + sizeof(stfs_meta_context_t);
    ctx->storage.cluster_scratch_bytes = (uint32_t)scratch;
    ctx->storage.cache_memory = base + sizeof(stfs_meta_context_t) + scratch;
    ctx->storage.cache_slots = D0_VF_CACHE_SLOTS;
    /* 库自证（30 层 2026-11-20）：`cache_memory != NULL` ⇒ 本字段必须 ≥ slots × stride，
     * 且**不许为 0**（0 正是"调用方把乘积算成 0"的形态 ⇒ stfs_st_open 回 BUFFER_TOO_SMALL）。
     * 与上面 `cache_memory` / `cache_slots` 同源：都是 `cache` 这一个乘积。 */
    ctx->storage.cache_bytes = (uint32_t)cache;
    ctx->storage.geometry.struct_size = (uint32_t)sizeof(ctx->storage.geometry);
    ctx->storage.geometry.cluster_size = cluster;
    ctx->storage.partition_sectors = opts->volume_sectors;
    ctx->host.struct_size = (uint32_t)sizeof(ctx->host);
    ctx->host.cookie = NULL;
    /* 格式化路径**不分配簇、不取时钟**（摆位与卷结构都是算出来的）⇒ 宿主回调全留 NULL。 */
    d0_vf_zero(&req, (uint64_t)sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.cluster_size = cluster;
    req.root_log_cluster = D0_VF_ROOT_LOG_CLUSTER;
    req.checkpoint_cluster = D0_VF_CHECKPOINT_CLUSTER;
    req.crossfile_start_cluster = D0_VF_CROSSFILE_START;
    req.crossfile_clusters = D0_VF_CROSSFILE_CLUSTERS;
    req.journal_total_bytes = D0_VF_JOURNAL_BYTES;
    req.vol_attrs = STFS_VOLATTR_HAS_SECONDARY_LEDGER;
    d0_vf_uuid(req.uuid, opts->device, opts->label, opts->label_len, opts->volume_sectors);
    if (d0_vf_guid_parse(STFS_GPT_TYPE_GUID, req.fs_type_guid) != 0) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < (uint32_t)opts->label_len && (i + 1u) < (uint32_t)STFS_META_LABEL_BYTES; i++) {
        req.label[i] = opts->label[i];
    }
    /*
     * S0（本提案新增，**格式化第一步**）：写「我要干什么」的意图记录。
     *
     * 为什么必须是第一步、且在 `ZERO_METADATA` 之前：清元数据区会把总账/引导表/事件区
     * 整段写零；marker 若排在它之后就可能在掉电时「结构已清、意图还没写」⇒ 半格式化卷
     * 与「从没格式化过的盘」在盘上再次无差别（本提案要消灭的正是这一种）。
     * 反过来，`ZERO_METADATA` 的区间清单里**没有** LBA 3/7（见 `d0_vf_zero_metadata`），
     * 故 marker 先写也不会被这一步清掉。
     *
     * **不放时间戳 / 设备路径**：marker 必须是 (请求, 容量) 的纯函数，否则 C1 的
     * 「补 N 次产出字节级相同」不成立（uuid 已是派生产物，重放它即可）。
     */
    for (i = 0u; i < (uint32_t)sizeof(marker); i++) {
        ((uint8_t *)&marker)[i] = 0u;
    }
    marker.struct_size = (uint32_t)sizeof(marker);
    marker.state = D0_MARKER_STATE_BEGIN;
    marker.seq = 1u;                       /* 一次格式化 = 一个意图（同一份 marker 幂等） */
    marker.origin = D0_MARKER_ORIGIN_API;  /* ★API 路径：目标态**没有** S5（根日志区头） */
    marker.cluster_size = cluster;
    marker.label_len = opts->label_len;
    marker.total_sectors = opts->volume_sectors;
    marker.vol_attrs = req.vol_attrs;
    marker.journal_total_bytes = req.journal_total_bytes;
    marker.root_log_cluster = (uint64_t)req.root_log_cluster;
    marker.checkpoint_cluster = (uint64_t)req.checkpoint_cluster;
    marker.crossfile_start_cluster = (uint64_t)req.crossfile_start_cluster;
    marker.crossfile_clusters = req.crossfile_clusters;
    marker.format_flags = (uint32_t)opts->flags;
    for (i = 0u; i < 16u; i++) {
        marker.uuid[i] = req.uuid[i];
        marker.fs_type_guid[i] = req.fs_type_guid[i];
    }
    for (i = 0u; i < (uint32_t)STFS_META_LABEL_BYTES; i++) {
        marker.label[i] = req.label[i];
    }
    rc = d0_vf_marker_write_both(dev, &marker, 0u);
    if (rc != STFS_OK) {
        return rc;   /* S0 失败 ⇒ **不开始格式化**（fail-closed：没有意图就不动结构） */
    }
    /* `flags` 的 ZERO_METADATA：**先**清元数据区，**再**产出卷结构（顺序即语义 ——
     * 反过来的话，新结构之外那部分旧内容不会被清掉）。 */
    if ((opts->flags & STFS_FORMAT_ZERO_METADATA) != 0u) {
        rc = d0_vf_zero_metadata(dev, &lay);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    rc = d0_format_volume(ctx, &req, opts->volume_sectors, &dres);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ★task-200：卷头（v3，512 B）已由包 40 的 `stfs_meta_ledger_format()` 随总账一起落盘；
     * 本层不再写第二份"自述"（见上一条注释）。 */
    /*
     * S8：把意图记录置为 CLEAR（主备两份）。
     *
     * 失败**不算格式化失败**（设计裁定）：完成证明是自述超级块（S7，最后写），它已经在盘上；
     * marker 只是「这次格式化从哪开始」的记录。清不掉 ⇒ 下一次 `--resume` 看到
     * 「自述完整 + marker BEGIN」⇒ 只补一次清 marker（k=7），**幂等、无害**。
     *
     * 这不是「静默忽略」：本 API 没有警告通道，且失败时**卷的目标态已经成立**（自述证明）；
     * 我们不会因为这一步失败而声称「格式化没完成」—— 那反而是假话。工具面会把这一行
     * 打印出来（`tools/d0_mkfs.c` 的 S8 打印点），人能看到它没清掉。
     */
    (void)d0_vf_marker_write_both(dev, &marker, 1u);
    /* `flags` 的 VERIFY：格式化后**从设备回读**校验；不成立即报错，
     * 绝不返回"看起来成功"（回读面的唯一所有者是包 40，见 `d0_vf_verify()` 注释；
     * 卷头那半由 `d0_vf_check_selfdesc()`（内部调包 20 `stfs_volhead_verify()`）判）。 */
    if ((opts->flags & STFS_FORMAT_VERIFY) != 0u) {
        rc = d0_vf_verify(ctx);
        if (rc != STFS_OK) {
            return rc;
        }
        rc = d0_vf_check_selfdesc(dev);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    out->cluster_size = cluster;
    out->total_bytes = opts->volume_sectors * (uint64_t)STFS_ST_SECTOR_BYTES;
    out->ledger_lba = lay.primary_ledger_lba;
    out->secondary_lba = lay.secondary_ledger_lba;
    /* 特性位：本实现**一个都做不到** —— 9 个 `STFS_FEATURE_*` 在 .c/.h 里行为命中为 0
     * （唯一有命中的 AUTO_DEFRAG 那几处全在 bench/ 与 test/，2026-12-15 核过）。
     * 因此不能把请求位当「已生效」回填：`features_ignored` 正是为这件事存在的上报通道
     * （与 :534-536 对 `flags` 那条 fail-closed 是同一条道理，只是 flags 没有通道、features 有）。
     * 将来某一位真能做了：把它从「忽略」移到「生效」，并补一条判据到 test/test_vformat.c。 */
    out->features = 0u;
    out->features_ignored = opts->features;
    for (i = 0u; i < D0_GUID_BYTES; i++) {
        out->uuid[i] = req.uuid[i];
    }
    return STFS_OK;
}

/* ==========================================================================
 * 5. 补全路径的映射（唯一一份：marker → 本包的产出请求）
 * ========================================================================== */

stfs_status_t d0_marker_to_format_request(const struct d0_marker *m,
                                          d0_format_request_t *out)
{
    uint32_t i;

    if (m == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < (uint32_t)sizeof(*out); i++) {
        ((uint8_t *)out)[i] = 0u;
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->cluster_size = m->cluster_size;
    out->root_log_cluster = (stfs_cluster_t)m->root_log_cluster;
    out->checkpoint_cluster = (stfs_cluster_t)m->checkpoint_cluster;
    out->crossfile_start_cluster = (stfs_cluster_t)m->crossfile_start_cluster;
    out->crossfile_clusters = m->crossfile_clusters;
    out->journal_total_bytes = m->journal_total_bytes;
    out->vol_attrs = m->vol_attrs;
    for (i = 0u; i < 16u; i++) {
        out->uuid[i] = m->uuid[i];
        out->fs_type_guid[i] = m->fs_type_guid[i];
    }
    for (i = 0u; i < m->label_len; i++) {
        out->label[i] = m->label[i];
    }
    return STFS_OK;
}