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
 * ③ **分区自述也在这里落盘**（`E4-补`）：维护者 2026-10-01 判据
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
#include "d0_selfdesc.h"   /* 分区自述（首扇区 VBR + LBA 2 精简超级块）的纯构造/校验 */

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

/**
 * 分区自述的**落盘点**（首扇区 VBR + `D0_SELFDESC_SUPER_LBA` 精简超级块）。
 *
 * 为什么必须在这里（而不只在 `tools/d0_mkfs.c`）：维护者 2026-10-01 判据
 * （`verify/T18-缺口上报.md:76-90`）把"快速格式化"写成两条可判定的验收标准——
 * **判据 A：外部软件都不读错**（首扇区无外来签名 + 含 StFS 自述）；**判据 B：自己不被
 * 脏盘影响**（埋脏镜像与全 0 镜像产出同一份结构）。`AC-A0.8` 要求"经驱动做原生管理
 * （…格式化）"，驱动走的就是 API ⇒ 自述必须在 API 路径落盘。
 *
 * **顺序：最后写**。自述是"格式化成功"的标志 —— 前面任何一步失败都不许留下它，
 * 否则一张半成品盘会自称是合法 StFS 卷（比"未知"更糟）。
 *
 * 构造归 `d0_selfdesc.c`（规则 ①③④ 的唯一实现点：整扇区先清零再落字段）；
 * 本函数只负责"把这两个扇区写下去"，不重写任何字段偏移。
 */
static stfs_status_t d0_vf_write_selfdesc(stfs_sp_device_t *dev, uint64_t total_sectors,
                                          uint32_t cluster_size)
{
    uint8_t vbr[(uint32_t)STFS_ST_SECTOR_BYTES];
    uint8_t super[(uint32_t)STFS_ST_SECTOR_BYTES];
    stfs_status_t rc;

    rc = d0_selfdesc_build_vbr(vbr, total_sectors, cluster_size);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = d0_selfdesc_build_super(super, vbr, total_sectors, cluster_size);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = d0_vf_wr(dev, 0u, 1u, vbr);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = d0_vf_wr(dev, (uint64_t)D0_SELFDESC_SUPER_LBA, 1u, super);
    if (rc != STFS_OK) {
        return rc;
    }
    return STFS_OK;
}

/**
 * 分区自述的**回读校验**（`STFS_FORMAT_VERIFY` 的一半）：
 * 从设备读回首扇区与超级块，交给 `d0_selfdesc_verify()`（规则 ⑤ 的唯一实现点：
 * magic + 版本 + CRC 三者全对才认，脏盘一律 `STFS_ERR_CORRUPT`）。
 */
static stfs_status_t d0_vf_check_selfdesc(stfs_sp_device_t *dev)
{
    uint8_t vbr[(uint32_t)STFS_ST_SECTOR_BYTES];
    uint8_t super[(uint32_t)STFS_ST_SECTOR_BYTES];
    uint32_t done = 0u;
    uint32_t timed_out = 0u;
    stfs_status_t rc;

    if (dev == NULL || dev->read_sectors == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    rc = dev->read_sectors(dev, 0u, 1u, vbr, STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &timed_out);
    if (rc != STFS_OK) {
        return rc;
    }
    if (timed_out != 0u || done != 1u) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    done = 0u;
    timed_out = 0u;
    rc = dev->read_sectors(dev, (uint64_t)D0_SELFDESC_SUPER_LBA, 1u, super,
                           STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &timed_out);
    if (rc != STFS_OK) {
        return rc;
    }
    if (timed_out != 0u || done != 1u) {
        return STFS_ERR_INTEGRITY_UNCERTAIN;
    }
    return d0_selfdesc_verify(vbr, super);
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
 * 两条判据（维护者 2026-11-11 裁定，本文件按此实现）：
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

stfs_status_t d0_volume_format(const stfs_volume_format_options_t *opts,
                               stfs_volume_format_result_t *out)
{
    stfs_meta_context_t *ctx;
    stfs_sp_device_t *dev;
    d0_format_layout_t lay;
    d0_format_request_t req;
    d0_format_result_t dres;
    uint8_t *base;
    uint64_t scratch;
    uint64_t cache;
    uint64_t need;
    uint32_t cluster;
    uint32_t i;
    stfs_status_t rc;

    if (opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->struct_size < (uint32_t)sizeof(*opts) ||
        out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    /* `STFS_FORMAT_*` 的位族校验：**未定义的位一律拒绝**（fail-closed）。
     * 为什么不是"忽略"：本 API 的结果结构没有"被忽略的标志位"上报通道
     * （`features_ignored` 只覆盖 `features`），静默忽略会让调用方以为它要求的动作发生了。 */
    if ((opts->flags & ~(STFS_FORMAT_ZERO_METADATA | STFS_FORMAT_VERIFY)) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->device_desc == NULL || opts->ctx_storage == NULL ||
        opts->device_desc_size < (uint32_t)sizeof(stfs_sp_device_t)) {
        /* 双通道缺一 ⇒ 如实报不支持（本层**不打开设备**、不猜） */
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (opts->volume_sectors == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->label_len != 0u && opts->label == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* **设备身份是 uuid 的唯一性来源**（见 `d0_vf_uuid()` 上方判据 ①）：
     * 调用方不给设备路径 ⇒ 本层无法保证"两台不同设备得到不同 uuid"
     * ⇒ **如实报不支持**，不回落成"只按 label+容量派生"（那正是被修掉的缺陷）。 */
    if (opts->device == NULL || opts->device[0] == '\0') {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if ((uint32_t)opts->label_len >= (uint32_t)STFS_META_LABEL_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    cluster = (opts->cluster_size != 0u) ? opts->cluster_size : D0_VF_DEFAULT_CLUSTER;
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
    /* 分区自述（首扇区 VBR + LBA 2 超级块）：**最后写** —— 它是"格式化成功"的标志。
     * 没有这一步，经 API 格式化的卷首扇区仍是脏的（维护者 2026-10-01 判据 A/B 直接不成立）。 */
    rc = d0_vf_write_selfdesc(dev, opts->volume_sectors, cluster);
    if (rc != STFS_OK) {
        return rc;
    }
    /* `flags` 的 VERIFY：格式化后**从设备回读**校验；不成立即报错，
     * 绝不返回"看起来成功"（回读面的唯一所有者是包 40，见 `d0_vf_verify()` 注释；
     * 自述那半由 `d0_selfdesc_verify()` 判）。 */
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
    out->features = opts->features;      /* 如实回填请求位（本版不忽略任何位） */
    out->features_ignored = 0u;
    for (i = 0u; i < D0_GUID_BYTES; i++) {
        out->uuid[i] = req.uuid[i];
    }
    return STFS_OK;
}
