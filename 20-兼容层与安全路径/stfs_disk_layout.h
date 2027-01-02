/*
 * stfs_disk_layout.h — StFS 磁盘格式 v2：安全路径所依赖的固定偏移结构
 * ============================================================================
 *
 * 归属：开发包 `20-兼容层与安全路径`。
 *
 * 地位说明（按 StFS开发包/README.md 维护规则）：
 *   - `stfs.h`（API 仓库）是对外 C ABI 的单一事实源，本文件**不重复**其任何定义；
 *   - 磁盘字节布局（总账 / 引导文件表 / 事件记录落在分区哪些扇区、字段怎么排）
 *     在 `stfs.h` 与设计稿中只有概念级描述（设计稿 §二.3 / §13.2，开发包 40 要求
 *     "字段偏移与大小一经冻结不可改"），本文件给出 **v1 冻结提案**；
 *   - 包 `30`、`40`、`50`、`B0` 必须直接 include 本文件引用这些常量，
 *     不得自建副本（Token 膨胀与漂移防线，同 `10-公共约定` 的规则）。
 *
 * 单位与端序
 * ---------------------------------------------------------------------------
 *   - 所有 LBA 以 512 字节扇区为单位、相对**分区起始**（宿主负责把
 *     stfs_safe_context_t::device 绑定到分区设备；安全路径不做设备发现）；
 *   - 簇号字段以簇为单位，簇大小记录在总账内（4096 / 16384 / 65536）；
 *   - 本文件所有磁盘结构按**小端**编码。v1 仅支持小端宿主
 *     （UEFI x86_64 / AArch64 均为小端）；解析入口在运行期检查宿主端序，
 *     大端宿主返回 STFS_ERR_NOT_SUPPORTED，绝不静默错读。
 *
 * 设计出处
 * ---------------------------------------------------------------------------
 *   - 主总账：分区头，64–256 KB（10-公共约定 §3 磁盘格式常量）
 *   - 副总账：分区中部，结构与主总账相同
 *   - 引导文件表：固定 4 条（同上）
 *   - 事件区：定长 64 B 记录（STFS_SAFEPATH_EVENT_SIZE），可借用紧急保留空间
 *   - 兼容区：32–64 MB，仅传统 BIOS 引导与引导配置
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_DISK_LAYOUT_H
#define STFS_DISK_LAYOUT_H

#include "stfs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 磁盘格式版本
 * ========================================================================== */

/* ★REV 2026-12-02（v2 头定稿）：磁盘格式版本 **1 → 2**。
 * 为什么抬版本：特性位必须受 CRC 保护，而 v1 的 CRC 只覆盖 [0,32)、特性位在 [36,...)
 * ⇒ 破损的特性位会被**静默接受**，而它决定的正是"这卷能不能写"。
 * 故按 STFS-COORD/52-盘上版本管理-三档特性位-2026-12-02.md 附二把头部重排成 128 B、
 * 特性区独立 CRC。**发布之后不许再动 version**，一切演进走下面三组特性位。
 * v1 卷的处置（REV:2026-12-02-3，人类裁定）：**不认**。全世界没有 v1 的盘存重要数据，
 * v1 读路径随裁定一起退役 ⇒ v1 卷走到这里就是"格式不认识"，由上层如实拒（不再有
 * "只读挂载旧卷"这条兼容路）。向后预留只走本文件的三组特性位，**不再靠 version 分叉**。
 * 对应 R9①「不许拒绝挂载」的限定：那条只对**本格式**卷成立；不本格式的卷**如实拒收**
 * （`NOT_SUPPORTED`，**不是 `CORRUPT`**）。 */
#define STFS_DISK_FORMAT_VERSION 2u

/* ---------------------------------------------------------------- v2 超级块头（128 B）
 * 归属：盘上布局（**本文件是唯一常量源**）；消费者：**无**（历史布局记录）——
 *   构造/校验器（D0 d0_selfdesc_build_vbr/build_super/verify）已于 task-228（2026-12-20）删除；
 *   v2 卷头已被 v3 卷头（见本文件 §2b）取代。保留本段只作为**旧卷盘上布局的记录**
 *   （旧卷归类只用偏移 1024 的总账魔数 STFSLDG1 + struct_size，见 20 stfs_volhead；
 *    R-05 起不再用旧 v2 的 BPB/OEM/55AA 首扇区做识别锚点）。
 * 位置：分区偏移 1024（LBA 2）那个 512 B 扇区起始，小端。
 *
 *   偏移       宽度  字段                    说明
 *   [  0,  8)  8    magic                 STFS_LEDGER_MAGIC
 *   [  8, 12)  4    struct_size           = 128（v1 = 36；唯一定长权威）
 *   [ 12, 16)  4    version               = STFS_DISK_FORMAT_VERSION（2）
 *   [ 16, 20)  4    cluster_size
 *   [ 20, 28)  8    total_sectors         u64
 *   [ 28, 32)  4    vbr_crc32c            覆盖首扇区整 512 B
 *   [ 32, 36)  4    head_crc32c           覆盖 [0, 32)（与 v1 同口径、位置不变）
 *   [ 36, 40)  4    tail_crc32c           覆盖 [40, struct_size) ← 一把管住全部扩展字段
 *   [ 40, 44)  4    feature_set_size      = 32（本头里特性区的字节数）
 *   [ 44, 52)  8    compat_bits           未知位 ⇒ 照常读写
 *   [ 52, 60)  8    ro_compat_bits        未知位 ⇒ 只读挂载
 *   [ 60, 68)  8    incompat_bits         未知位 ⇒ 拒绝挂载
 *   [ 68, 72)  4    flags_reserved        预埋：通用布尔位（当前必须 0）
 *   [ 72, 88) 16    volume_uuid           预埋：卷身份（全 0 = 未生成）
 *   [ 88, 96)  8    format_tool_ver       预埋：格式化工具/版本（全 0 = 未知）
 *   [ 96,128) 32    reserved_ext          预埋：通用扩展（当前必须 0）
 *   [128,512) 384   reserved_big          预埋：将来大结构（**必须全 0**）
 *
 * 两个 CRC 各管一段、互不覆盖：head 保头部前 32 B；tail 保 40 之后的一切（含三组特性位
 * 与全部预埋位）⇒ **将来启用任何预埋字段不必再改 CRC 覆盖范围**，也就不必再抬 version。
 * 读取方一律用 min(盘上 struct_size, 本构建的结构大小) 当有效长度，不假定等长。
 *
 * 注意 [128,512) **不在 tail CRC 覆盖内**（tail 只到 struct_size）：该区的"必须全 0"
 * 由校验方显式判（历史上是 D0 d0_selfdesc_verify()；v2 校验器 task-228 已删），否则改那里的字节会无声通过。 */
#define STFS_SUPER_V2_STRUCT_SIZE        128u
#define STFS_SUPER_V2_HEAD_CRC_BYTES     32u   /* head_crc32c 覆盖 [0,32) */
#define STFS_SUPER_V2_TAIL_CRC_FIRST     40u   /* tail_crc32c 覆盖 [40, struct_size) */
#define STFS_SUPER_V2_FEATURE_SET_SIZE   32u   /* feature_set_size 的定值 */

/* 字段偏移（唯一来源；D0/驱动/工具不得再写字面量） */
#define STFS_SUPER_OFF_MAGIC             0u
#define STFS_SUPER_OFF_STRUCT_SIZE       8u
#define STFS_SUPER_OFF_VERSION           12u
#define STFS_SUPER_OFF_CLUSTER_SIZE      16u
#define STFS_SUPER_OFF_TOTAL_SECTORS     20u
#define STFS_SUPER_OFF_VBR_CRC32C        28u
#define STFS_SUPER_OFF_HEAD_CRC32C       32u
#define STFS_SUPER_OFF_TAIL_CRC32C       36u
#define STFS_SUPER_OFF_FEATURE_SET_SIZE  40u
#define STFS_SUPER_OFF_COMPAT_BITS       44u
#define STFS_SUPER_OFF_RO_COMPAT_BITS    52u
#define STFS_SUPER_OFF_INCOMPAT_BITS     60u
#define STFS_SUPER_OFF_FLAGS_RESERVED    68u
#define STFS_SUPER_OFF_VOLUME_UUID       72u
#define STFS_SUPER_OFF_FORMAT_TOOL_VER   88u
#define STFS_SUPER_OFF_RESERVED_EXT      96u
#define STFS_SUPER_OFF_RESERVED_BIG      128u

/* 字段宽度（字节） */
#define STFS_SUPER_MAGIC_BYTES           8u
#define STFS_SUPER_STRUCT_SIZE_BYTES     4u
#define STFS_SUPER_VERSION_BYTES         4u
#define STFS_SUPER_CLUSTER_SIZE_BYTES    4u
#define STFS_SUPER_TOTAL_SECTORS_BYTES   8u
#define STFS_SUPER_CRC32C_BYTES          4u
#define STFS_SUPER_FEATURE_SET_SIZE_BYTES 4u
#define STFS_SUPER_FEATURE_BITS_BYTES    8u    /* compat/ro_compat/incompat 各 8 字节（64 位） */
#define STFS_SUPER_FLAGS_RESERVED_BYTES  4u
#define STFS_SUPER_VOLUME_UUID_BYTES     16u
#define STFS_SUPER_FORMAT_TOOL_VER_BYTES 8u
#define STFS_SUPER_RESERVED_EXT_BYTES    32u
#define STFS_SUPER_RESERVED_BIG_BYTES    384u

/* ---- 布局静态锁定（偏移/宽度漂移一律编译期失败） ---- */
STFS_STATIC_ASSERT(STFS_SUPER_V2_STRUCT_SIZE + STFS_SUPER_RESERVED_BIG_BYTES == 512u,
                   "v2 头 128 B + 预埋大区 384 B 必须恰好铺满一个 512 B 扇区");
STFS_STATIC_ASSERT(STFS_SUPER_OFF_VOLUME_UUID + STFS_SUPER_VOLUME_UUID_BYTES ==
                   STFS_SUPER_OFF_FORMAT_TOOL_VER,
                   "volume_uuid [72,88) 必须紧接 format_tool_ver 88");
STFS_STATIC_ASSERT(STFS_SUPER_OFF_FORMAT_TOOL_VER + STFS_SUPER_FORMAT_TOOL_VER_BYTES ==
                   STFS_SUPER_OFF_RESERVED_EXT,
                   "format_tool_ver [88,96) 必须紧接 reserved_ext 96");
STFS_STATIC_ASSERT(STFS_SUPER_OFF_RESERVED_EXT + STFS_SUPER_RESERVED_EXT_BYTES ==
                   STFS_SUPER_V2_STRUCT_SIZE,
                   "reserved_ext [96,128) 必须正好收在 struct_size");
STFS_STATIC_ASSERT(STFS_SUPER_OFF_FLAGS_RESERVED + STFS_SUPER_FLAGS_RESERVED_BYTES -
                   STFS_SUPER_OFF_FEATURE_SET_SIZE == STFS_SUPER_V2_FEATURE_SET_SIZE,
                   "feature_set_size=32 必须恰覆盖 [40,72)（三段 64 位特性位 + 4 B flags_reserved）");
STFS_STATIC_ASSERT(STFS_SUPER_OFF_HEAD_CRC32C + STFS_SUPER_CRC32C_BYTES ==
                   STFS_SUPER_OFF_TAIL_CRC32C,
                   "head_crc32c [32,36) 必须紧接 tail_crc32c 36");
STFS_STATIC_ASSERT(STFS_SUPER_V2_TAIL_CRC_FIRST == STFS_SUPER_OFF_FEATURE_SET_SIZE,
                   "tail CRC 从 feature_set_size 起覆盖（[40, struct_size)）");

/*
 * 主总账魔数 STFS_LEDGER_MAGIC（"STFSLDG1"）由 **stfs.h 定义**——格式常量
 * 单一事实源在 API 仓库。本包不再自建副本（API 适配报告 v1.0.1 修正 R-6）：
 * 上收后与本地定义逐位一致，二进制零影响。
 *
 * 下面这一段是**有意保留的历史记载**（含旧名与旧值，故必须逐字豁免改名引擎，
 * 否则重跑改名会把历史值一并改掉、从而把这段话变成假话）。保护区标记由
 * `stfs_rename.py` 的 PRESERVE 识别。
 */
/*!stfs-rename:preserve*/
/* ★ 2026-10-04 深层改名（NXFS → StFS）把**魔数的值本身**也改了，故如实并列两代值：
 * 上收当时: NXFS_LEDGER_MAGIC = 0x3147444C5346584E = "NXFSLDG1"
 * 现行值  : STFS_LEDGER_MAGIC = 0x3147444C53465453 = "STFSLDG1"
 * ⇒ 旧镜像里的 "NXFSLDG1" 不再被识别。这是**第二次**不兼容变更（第一次是上收，
 *   那次零影响），与上收事件无关，成因是本次改名。详见迁移说明。 */
/*!stfs-rename:end*/
#if !defined(STFS_LEDGER_MAGIC)
#  error "需要 stfs.h v1.0.1+（ABI 1.1）：STFS_LEDGER_MAGIC 已上收到 API 头。请更新 fs-api-design 子模块。"
#endif

/*
 * v1.1.0（ABI **1.2**）在 `stfs_safe_ledger_result_t` **尾部追加**了副本地址
 * （`secondary_lba` / `boot_table_lba` / `boot_table_backup_lba`）。本包要**上报**这三个字段，
 * 故头文件必须 ≥ ABI 1.2——过旧时在**预处理期**明确报错，而不是编译出一堆"没有成员"
 * 的次级错误（也顺带防住"子模块指针忘了 bump"）。
 */
#if defined(STFS_ABI_MAJOR) && defined(STFS_ABI_MINOR) && \
    (STFS_ABI_MAJOR < 1u || (STFS_ABI_MAJOR == 1u && STFS_ABI_MINOR < 2u))
#  error "需要 stfs.h v1.1.0+（ABI 1.2）：副本地址字段由 v1.1.0 尾部追加。请更新 fs-api-design 子模块。"
#endif
STFS_STATIC_ASSERT(STFS_LEDGER_MAGIC == UINT64_C(0x3147444C53465453),
                   "总账魔数必须是 STFSLDG1（4E 58 46 53 4C 44 47 31 小端）");

/* ==========================================================================
 * 2. 分区内固定布局（LBA 单位 = 512 B 扇区，相对分区起始）
 * ========================================================================== */

/* 兼容区：32 MiB，仅传统 BIOS 引导与引导配置；安全路径不读它。 */
#define STFS_LAYOUT_COMPAT_SECTORS      65536u

/* 主总账区：256 KiB（512 扇区）。结构体位于区首第一个扇区，其余留作尾部追加。
 *
 * 版本策略（**B7 更正**）：原写"只允许尾部追加，禁止改序/改宽"——那是本包首次
 * 冻结时的自我约束，用意是保证**同一版本号内**旧卷仍可读。B7（地址宽度
 * u32→u64）**有意破例**：32 位簇号是 4 KiB 簇下 16 TiB 的硬天花板，必须宽化；
 * 本批按 §H「单一版本、不保留旧宽度读路径、旧账不要求兼容」执行 ⇒ 88 → 104 字节，
 * **旧卷不再保证可读**（宽度自述不符即 `STFS_ERR_NOT_SUPPORTED`，与"盘损坏"区分）。
 * 此处不再声称"禁止改宽"，以免在树里留下一句假话；改动已登记于本包 FREEZE 的 B7 节。 */
#define STFS_LAYOUT_LEDGER_SECTORS      512u
#define STFS_LAYOUT_LEDGER_PRIMARY_LBA  65536u /* 32 MiB，紧跟兼容区 */

/* 引导文件表（主）：紧跟主总账区，单扇区。 */
#define STFS_LAYOUT_BOOT_TABLE_LBA      (STFS_LAYOUT_LEDGER_PRIMARY_LBA + STFS_LAYOUT_LEDGER_SECTORS)

/* 事件区（主）：256 扇区 = 256 条记录（每条占一整个扇区，见 §5）。 */
#define STFS_LAYOUT_EVENT_LOG_LBA       (STFS_LAYOUT_BOOT_TABLE_LBA + 1u)
#define STFS_LAYOUT_EVENT_LOG_SECTORS   256u

/* 紧急保留借用区：事件区满时借用，64 扇区 = 64 条记录。
 * 属 INV-8 的"紧急保留空间"中显式划给安全路径的区段，常规写入不得占用。 */
#define STFS_LAYOUT_EVENT_BORROW_LBA      (STFS_LAYOUT_EVENT_LOG_LBA + STFS_LAYOUT_EVENT_LOG_SECTORS)
#define STFS_LAYOUT_EVENT_BORROW_SECTORS  64u

/* 副总账 LBA 由设备容量推导（副总账区起始 = 向下取整到 1024 扇区对齐的分区中点）。
 * 副总账区之后紧跟引导文件表（副），再之后才是其余区域。
 * 为保证主/副区互不重叠，分区容量有下限（见下）。
 *
 * ⚠️ **本规则（R1）的唯一实现点就在下面三个 `static inline` 里**（`10-公共约定` §14.4 / §14.5）：
 *    任何包都**不得**再写 `(cap / 2) & ~(1023)` 这类推导（F 段机器强制，含宏包装形式）。
 *    消费者只调用；测试侧的**故意独立复算**（如用字面量）是允许且鼓励的，但不计为实现点。 */
#define STFS_LAYOUT_SECONDARY_ALIGN_SECTORS 1024u
#define STFS_LAYOUT_SECONDARY_GAP_SECTORS   1024u

/** 分区最小容量：保证副总账落在事件借用区之后且留有隔离带。
 *   secondary_min = borrow_end + gap = 66369 + 1024 = 67393
 *   total_min ≥ 2 * (secondary_min + align - 1) = 136832 扇区 ≈ 66.8 MiB */
#define STFS_LAYOUT_MIN_PARTITION_SECTORS 136832u

/* ---------------------------------------------------------------- 副本地址（唯一实现点）
 * R1：副总账区起始 LBA ＝ 容量中点向下对齐 `STFS_LAYOUT_SECONDARY_ALIGN_SECTORS`。
 * R2：副引导文件表 LBA ＝ 副总账区起始 LBA ＋ `STFS_LAYOUT_LEDGER_SECTORS`（纯加法）。
 *
 * 为什么放在这里而不是各包各写：两侧漂移后，消费者会拿着自己算出的地址去读写**另一个扇区**，
 * 而全链路无一处报错——这是静默的数据面风险（`§14.5` 的成因说明）。
 *
 * 契约：
 *   · `stfs_layout_secondary_ledger_lba()` 是**纯推导**（不做合法性判断）；
 *   · `stfs_layout_secondary_ledger_usable()` 是"有无立足区"的**标准判据**（分区下限 + 隔离带）；
 *   · `stfs_layout_boot_table_backup_lba()` 是**纯加法**。
 *   各调用点**各自的下游判据**（若有）保持不变——那属于调用方的错误映射，不是本规则的一部分。
 */
static inline uint64_t stfs_layout_secondary_ledger_lba(uint64_t total_sectors)
{
    return (total_sectors / 2u) &
           ~((uint64_t)STFS_LAYOUT_SECONDARY_ALIGN_SECTORS - 1u);
}

static inline int stfs_layout_secondary_ledger_usable(uint64_t total_sectors)
{
    const uint64_t borrow_end = (uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA +
                                (uint64_t)STFS_LAYOUT_EVENT_BORROW_SECTORS;
    if (total_sectors < (uint64_t)STFS_LAYOUT_MIN_PARTITION_SECTORS) {
        return 0;
    }
    return stfs_layout_secondary_ledger_lba(total_sectors) >
           borrow_end + (uint64_t)STFS_LAYOUT_SECONDARY_GAP_SECTORS;
}

static inline uint64_t stfs_layout_boot_table_backup_lba(uint64_t secondary_lba)
{
    return secondary_lba + (uint64_t)STFS_LAYOUT_LEDGER_SECTORS;
}

/* 内核文件单文件上限（v1 防御性上限，避免病态入参拖垮顺序读）。 */
#define STFS_LAYOUT_KERNEL_MAX_BYTES (1024u * 1024u * 1024u) /* 1 GiB */

/* 引导条目 role 取值（stfs_safe_boot_entry_t::role）。 */
#define STFS_BOOT_ROLE_KERNEL 0u
#define STFS_BOOT_ROLE_INITRD 1u
#define STFS_BOOT_ROLE_CONFIG 2u
#define STFS_BOOT_ROLE_UNUSED 3u

/* ==========================================================================
 * 2b. 卷头 v3（分区偏移 0 的 512 B 卷首 + 偏移 1024 的副本）
 * ==========================================================================
 * 出处：`docs/VOLHEAD-DESIGN-2026-12-09.md` §3.1 的偏移图与字段表（**逐字节照抄**），
 *       `docs/DESIGN-卷头v3-2026-12-09.md` §2/§3/§4 的语义。两份设计单在**字段偏移**上
 *       有分歧（v3 单的偏移图是早期草图：uuid@0x040 / label@0x050），本文件取
 *       VOLHEAD 单 §3.1 的字段表为准（它逐行给出宽度与语义，且是后一地定稿）；
 *       分歧与裁定记在 `docs/VOLHEAD-LANDING-2026-12-16.md` §0（不在这里发明第二套）。
 *
 * 首扇区**不是 BPB、不是引导扇区**（人类 2026-12-09 第 4 条）：无 x86 跳转、无 55 AA、
 * 无 BPB 字段族；整块是一个数据结构，末两字节定值 'F','S'（**永不为 55 AA**）。
 *
 * v2 的 128 B 精简超级块（`STFS_SUPER_*`）仍在偏移 1024 的语义位置上，但 v3 起
 * 那里放的是**同构的卷头副本**（magic 同为 `STFSHEAD`）；v2 卷没有 `STFSHEAD`
 * ⇒ 新旧代码互不误认（VOLHEAD §3.6），且按 2026-12-16 兼容政策**旧卷如实拒挂**。
 * 总账魔数 / 总账 LBA / 事件区等既有布局常量**一个不动**（VOLHEAD §3.7 末段）。 */

#define STFS_VOLHEAD_VERSION             3u    /* 卷头自述版本；>3 ⇒ 如实拒（不降级只读） */
#define STFS_VOLHEAD_STRUCT_SIZE         512u  /* 本头定长；读方取 min(盘上, 本构建) */
#define STFS_VOLHEAD_FEATURE_SET_SIZE    24u   /* 三组 u64 的字节数 */
#define STFS_VOLHEAD_SECTOR_BYTES        512u
#define STFS_VOLHEAD_PRIMARY_LBA         0u    /* 主本所在分区相对 LBA（self_lba 定值） */
#define STFS_VOLHEAD_COPY_LBA            2u    /* 副本所在 LBA（= 分区偏移 1024，ext4 惯例） */
#define STFS_VOLHEAD_MAGIC               "STFSHEAD"  /* 8 B ASCII，只认全等 */
#define STFS_VOLHEAD_MAGIC_BYTES         8u
#define STFS_VOLHEAD_UUID_BYTES          16u
#define STFS_VOLHEAD_LABEL_BYTES         64u   /* UTF-16LE，32 个码元，零填充 */
#define STFS_VOLHEAD_LABEL_CHARS         (STFS_VOLHEAD_LABEL_BYTES / 2u)
#define STFS_VOLHEAD_TAIL_TAG            0x53465453u /* 小端字节序 `53 54 46 53` = 'S','T','F','S'（末两字节 'F','S'） */
#define STFS_VOLHEAD_FORMAT_TOOL_VER     1u    /* 本版格式化工具版本（全 0 = 未知；诊断用） */

/* 字段偏移（**唯一来源**；D0/40/05/驱动/工具不得再写字面量） */
#define STFS_VOLHEAD_OFF_MAGIC                0x000u
#define STFS_VOLHEAD_OFF_STRUCT_SIZE          0x008u
#define STFS_VOLHEAD_OFF_VERSION              0x00Cu
#define STFS_VOLHEAD_OFF_FEATURE_SET_SIZE     0x010u
#define STFS_VOLHEAD_OFF_COMPAT_BITS          0x014u
#define STFS_VOLHEAD_OFF_RO_COMPAT_BITS       0x01Cu
#define STFS_VOLHEAD_OFF_INCOMPAT_BITS        0x024u
#define STFS_VOLHEAD_OFF_HEAD_CRC32C          0x02Cu
#define STFS_VOLHEAD_OFF_SELF_LBA             0x030u
#define STFS_VOLHEAD_OFF_BYTES_PER_SECTOR     0x034u
#define STFS_VOLHEAD_OFF_CLUSTER_SIZE         0x038u
#define STFS_VOLHEAD_OFF_TOTAL_SECTORS        0x03Cu
#define STFS_VOLHEAD_OFF_VOLUME_UUID          0x044u
#define STFS_VOLHEAD_OFF_VOLUME_LABEL         0x054u
#define STFS_VOLHEAD_OFF_LEDGER_PRIMARY_LBA   0x094u
#define STFS_VOLHEAD_OFF_LEDGER_SECTORS       0x09Cu
#define STFS_VOLHEAD_OFF_BOOT_TABLE_LBA       0x0A0u
#define STFS_VOLHEAD_OFF_EVENT_LOG_LBA        0x0A4u
#define STFS_VOLHEAD_OFF_EVENT_LOG_SECTORS    0x0ACu
#define STFS_VOLHEAD_OFF_SECONDARY_LEDGER_LBA 0x0B0u
#define STFS_VOLHEAD_OFF_BOOT_TABLE_BACKUP_LBA 0x0B8u
#define STFS_VOLHEAD_OFF_FLAGS                0x0BCu
#define STFS_VOLHEAD_OFF_HEAD_GENERATION      0x0C0u
#define STFS_VOLHEAD_OFF_FORMAT_TOOL_VER      0x0C8u
#define STFS_VOLHEAD_OFF_RESERVED0            0x0CCu
#define STFS_VOLHEAD_OFF_RESERVED             0x0D0u
#define STFS_VOLHEAD_RESERVED_BYTES           296u
#define STFS_VOLHEAD_OFF_TAIL_CRC32C          0x1F8u
#define STFS_VOLHEAD_OFF_TAIL_TAG             0x1FCu

/* 校验覆盖区间（精确到字节；VOLHEAD §3.4） */
#define STFS_VOLHEAD_HEAD_CRC_FIRST       0x000u
#define STFS_VOLHEAD_HEAD_CRC_END         0x02Cu   /* head CRC 覆盖 [0x000, 0x02C) */
#define STFS_VOLHEAD_TAIL_CRC_FIRST       0x030u
#define STFS_VOLHEAD_TAIL_CRC_END         0x1F8u   /* tail CRC 覆盖 [0x030, 0x1F8)，含全部预留 */

/* 几何合法集（沿用既有实现的簇大小集合，见包 20/30） */
#define STFS_VOLHEAD_BPS_512              512u
#define STFS_VOLHEAD_BPS_4096             4096u
#define STFS_VOLHEAD_CLUSTER_MIN          4096u
#define STFS_VOLHEAD_CLUSTER_MID          16384u
#define STFS_VOLHEAD_CLUSTER_MAX          65536u

/* incompat 位分配（**格式侧的唯一来源**；压缩提案 §3.1 的 bit0）。
 * 位值在 v4 冻结时才定稿 —— 这一阶段它只是"第一个使用者"，用来把拒绝码表跑起来。 */
#define STFS_VOLHEAD_INCOMPAT_CHUNK_COMPRESSION 0x0000000000000001ull
#define STFS_VOLHEAD_KNOWN_INCOMPAT_MASK        (STFS_VOLHEAD_INCOMPAT_CHUNK_COMPRESSION)

/* ---- 布局静态锁定（偏移/宽度漂移一律编译期失败） ---- */
STFS_STATIC_ASSERT(STFS_VOLHEAD_OFF_MAGIC + STFS_VOLHEAD_MAGIC_BYTES ==
                   STFS_VOLHEAD_OFF_STRUCT_SIZE, "卷头 magic [0,8) 必须紧接 struct_size 8");
STFS_STATIC_ASSERT(STFS_VOLHEAD_OFF_FEATURE_SET_SIZE + 4u == STFS_VOLHEAD_OFF_COMPAT_BITS,
                   "feature_set_size [16,20) 必须紧接 compat_bits 20");
STFS_STATIC_ASSERT(STFS_VOLHEAD_OFF_COMPAT_BITS + STFS_VOLHEAD_FEATURE_SET_SIZE ==
                   STFS_VOLHEAD_OFF_HEAD_CRC32C,
                   "三组特性位必须恰好铺满 [0x014,0x02C)（feature_set_size=24）");
STFS_STATIC_ASSERT(STFS_VOLHEAD_OFF_HEAD_CRC32C + 4u == STFS_VOLHEAD_OFF_SELF_LBA,
                   "head_crc32c [0x02C,0x030) 必须紧接 self_lba");
STFS_STATIC_ASSERT(STFS_VOLHEAD_OFF_VOLUME_UUID + STFS_VOLHEAD_UUID_BYTES ==
                   STFS_VOLHEAD_OFF_VOLUME_LABEL, "volume_uuid 必须紧接 volume_label");
STFS_STATIC_ASSERT(STFS_VOLHEAD_OFF_VOLUME_LABEL + STFS_VOLHEAD_LABEL_BYTES ==
                   STFS_VOLHEAD_OFF_LEDGER_PRIMARY_LBA, "volume_label(64 B) 必须紧接 ledger_primary_lba");
STFS_STATIC_ASSERT(STFS_VOLHEAD_OFF_FLAGS + 4u == STFS_VOLHEAD_OFF_HEAD_GENERATION,
                   "flags [0x0BC,0x0C0) 必须紧接 head_generation");
STFS_STATIC_ASSERT(STFS_VOLHEAD_OFF_RESERVED0 + 4u == STFS_VOLHEAD_OFF_RESERVED,
                   "reserved0 必须紧接 reserved 区");
STFS_STATIC_ASSERT(STFS_VOLHEAD_OFF_RESERVED + STFS_VOLHEAD_RESERVED_BYTES ==
                   STFS_VOLHEAD_OFF_TAIL_CRC32C, "reserved[296] 必须正好收在 tail_crc32c");
STFS_STATIC_ASSERT(STFS_VOLHEAD_OFF_TAIL_CRC32C + 4u == STFS_VOLHEAD_OFF_TAIL_TAG,
                   "tail_crc32c 必须紧接 tail_tag");
STFS_STATIC_ASSERT(STFS_VOLHEAD_OFF_TAIL_TAG + 4u == STFS_VOLHEAD_STRUCT_SIZE,
                   "tail_tag 必须收在一个 512 B 扇区末尾");
STFS_STATIC_ASSERT(STFS_VOLHEAD_HEAD_CRC_END == STFS_VOLHEAD_OFF_HEAD_CRC32C,
                   "head CRC 覆盖到 head_crc32c 之前");
STFS_STATIC_ASSERT(STFS_VOLHEAD_TAIL_CRC_FIRST == STFS_VOLHEAD_OFF_SELF_LBA,
                   "tail CRC 从 self_lba 起覆盖");
STFS_STATIC_ASSERT(((STFS_VOLHEAD_TAIL_TAG >> 16) & 0xFFu) == 0x46u &&
                   ((STFS_VOLHEAD_TAIL_TAG >> 24) & 0xFFu) == 0x53u,
                   "tail_tag 末两字节必须是 'F','S'（0x46,0x53），永不为 55 AA");
STFS_STATIC_ASSERT(STFS_VOLHEAD_COPY_LBA * STFS_VOLHEAD_SECTOR_BYTES == 1024u,
                   "副本在分区偏移 1024（LBA 2）——与 v2 超级块同槽位，版本判定只读两个扇区");

/* ==========================================================================
 * 3. 磁盘结构（小端；自然对齐无内嵌填充；offsetof 全部静态锁定）
 * ========================================================================== */

/**
 * 主/副总账，104 字节，位于总账区首扇区起始。
 *
 * B7（地址宽度 u32→u64）：三个簇号字段宽化到 `stfs_cluster_t`（= 64 位），
 * 88 → 104 字节。宽化后 `crossfile_clusters`（u32，**簇数**，不随地址位宽变）
 * 与下一个 8 字节对齐的 `journal_total_bytes` 之间空出 4 字节，由 `reserved0`
 * **显式**占位——负隐式填充纪律：填充字节必须为 0，且落在 CRC 覆盖范围内。
 * 尾部同样补 `reserved1`，使结构在 8 字节对齐下正好 104（无隐藏尾填充）。
 *
 * 旧卷（88 字节前缀）**不再保证可读**：宽度不符时 `struct_size` 自述与期望不符，
 * 读路径据此给出 `STFS_ERR_NOT_SUPPORTED`（**不是** `STFS_ERR_CORRUPT`——
 * "宽度/版本不认识"与"盘损坏"必须是两种可见结论）。详见本包 FREEZE 的 B7 节。
 *
 * 扩展记录**不在本结构体尾部**，而在**同区下一扇区**（见 `:14` 与本包 README）：
 * 故本结构体宽化不会与扩展记录重叠（扇区 512 B 远大于 104 B）。
 */
typedef struct stfs_disk_ledger {
    uint64_t      magic;                  /* STFS_LEDGER_MAGIC */
    uint32_t      struct_size;            /* = 104 */
    uint32_t      version;                /* STFS_DISK_FORMAT_VERSION */
    uint32_t      cluster_size;           /* 4096 / 16384 / 65536 */
    uint32_t      boot_entry_count;       /* 0..4，与引导文件表一致 */
    stfs_txn_id_t txn_id;                 /* 当前全局事务 ID */
    stfs_cluster_t checkpoint_cluster;    /* 检查点位置（簇号；B7：u32→u64） */
    stfs_cluster_t root_log_cluster;      /* 根文件夹日志区（簇号；B7：u32→u64） */
    stfs_cluster_t crossfile_start_cluster;/* 跨文件区起始（簇号；B7：u32→u64） */
    uint32_t      crossfile_clusters;     /* 跨文件区大小（**簇数**，保持 u32） */
    uint32_t      reserved0;              /* 必须为 0：8 字节对齐填充位，纳入 CRC */
    uint64_t      journal_total_bytes;    /* 日志区总量 */
    uint64_t      secondary_lba;          /* 副总账区起始 LBA（自描述，供上层核对） */
    uint64_t      boot_table_lba;         /* 引导文件表（主）LBA */
    uint64_t      boot_table_backup_lba;  /* 引导文件表（副）LBA */
    /* ★ R9（2026-11-12/13）：**格式次版本**。本格原为 `reserved1`（"必须为 0"）。
     * 为什么复用这一格而不是加字段：本结构 `struct_size` 恒 104、扩展记录在同区下一扇区；
     * 加字段就要改 `struct_size` ⇒ 旧代码按 104 读会**拒整卷**。复用保留位则
     * **旧卷（本格为 0）逐字节不变**，只是"没有反向指针"这一能力缺失。
     * 语义（不许只写数字）：`0` = 旧格式（主体表行不含反向指针 ⇒ `file_query` 返
     * `NOT_SUPPORTED`）；`STFS_DISK_FORMAT_MINOR_REVERSE_PTR` = 主体表行含
     * `parent_folder_id` / `attrs_slot` 且**权威**。
     * 三条硬要求（FREEZE R9）：① 低次版本**不得拒绝挂载**（只读/降级都行）；
     * ② 新卷 format 时写新值，**旧卷不做原地升级**；③ 读侧**不许**把"格子里是 0"
     * 当成"没读到" —— 0 就是"旧格式"这个确定的答案。 */
    uint32_t      format_minor;           /* STFS_DISK_FORMAT_MINOR_*；纳入 CRC */
    uint32_t      crc32c;                 /* 整个总账的 CRC32C，覆盖 [0, 100) */
} STFS_ALIGN8 stfs_disk_ledger_t;

/* ★task-24：引导表条目数的**唯一来源**。此前 20/21 与 B0 各写各的字面 4
 *   （布局里 entries[4]、safepath.c 里 > 4u、B0 里 i < 4u），中间没有绑定 ⇒
 *   哪天条目数改了，B0 会**静默截断**而不是编译失败。现在宏既是数组长度、
 *   又是所有校验/遍历的上界；下面的编译期静态断言把"宏 == 实际条目数"钉死。 */
/** 格式次版本值（`stfs_disk_ledger_t::format_minor`）。**0 必须保持"旧格式"语义**。 */
#define STFS_DISK_FORMAT_MINOR_LEGACY        0u
/** 主体表行含反向指针（`parent_folder_id` / `attrs_slot`）且权威。R9 的唯一标记位。 */
#define STFS_DISK_FORMAT_MINOR_REVERSE_PTR   1u

#define STFS_SAFE_BOOT_ENTRIES 4u

/** 引导文件表，120 字节，单扇区。 */
typedef struct stfs_disk_boot_table {
    uint64_t               magic;        /* = STFS_BOOT_TABLE_MAGIC（stfs.h） */
    uint32_t               struct_size;  /* = 120 */
    uint32_t               entry_count;  /* 0..STFS_SAFE_BOOT_ENTRIES */
    stfs_safe_boot_entry_t entries[STFS_SAFE_BOOT_ENTRIES];   /* 固定条数；count 之外全 0、role=UNUSED */
    uint32_t               reserved0;    /* 必须为 0 */
    uint32_t               crc32c;       /* 覆盖 [0, 116) */
} STFS_ALIGN8 stfs_disk_boot_table_t;

/**
 * 事件记录，64 字节（= STFS_SAFEPATH_EVENT_SIZE）。
 *
 * 落盘规则（v1）：**一条记录独占一个 512 B 扇区**（记录在本扇区 [0,64)，
 * 其余为 0）。这样"追加"= 单扇区写，失败时受撕裂影响的只有本条记录，
 * 不会因读改写把同扇区里已提交的旧记录一起破坏。因此事件区容量按扇区数计
 * （256 + 64 条），不按 64 B 胶囊打包。
 *
 * 空槽判定：kind == 0；占用记录必须 kind != 0 且 crc32c 校验通过。
 * crc 校验不过的占用槽视为已损坏（纪律一：靠 CRC32C 识别并丢弃），可被覆盖。
 */
typedef struct stfs_disk_event_record {
    uint32_t       kind;      /* stfs_event_kind_t；0 = 空槽 */
    /* [4,8) 为 8 字节对齐产生的隐式填充：必须为 0，纳入 CRC 覆盖范围。 */
    stfs_subject_t subject;   /* 40 B，责任主体（8 字节对齐 → 落在 8） */
    uint64_t       offset;    /* 事件关联字节偏移（如 LBA*512） */
    uint32_t       length;    /* 事件关联字节长度（≤ 0xFFFFFFFF；更大范围以 subject.a/b 为准） */
    uint32_t       crc32c;    /* 覆盖 [0, 60) */
} STFS_ALIGN8 stfs_disk_event_record_t;

/* ---- 布局静态锁定（sizeof 与关键字段偏移漂移一律编译期失败） ---- */

STFS_STATIC_ASSERT(sizeof(stfs_disk_ledger_t) == 104,
                   "stfs_disk_ledger_t 必须为 104 字节（B7：三个簇号 u32→u64）");
STFS_STATIC_ASSERT(offsetof(stfs_disk_ledger_t, txn_id) == 24, "总账 txn_id 偏移必须为 24");
STFS_STATIC_ASSERT(offsetof(stfs_disk_ledger_t, checkpoint_cluster) == 32, "总账 checkpoint_cluster 偏移必须为 32");
STFS_STATIC_ASSERT(offsetof(stfs_disk_ledger_t, root_log_cluster) == 40, "总账 root_log_cluster 偏移必须为 40");
STFS_STATIC_ASSERT(offsetof(stfs_disk_ledger_t, crossfile_start_cluster) == 48, "总账 crossfile_start_cluster 偏移必须为 48");
STFS_STATIC_ASSERT(offsetof(stfs_disk_ledger_t, crossfile_clusters) == 56, "总账 crossfile_clusters 偏移必须为 56");
STFS_STATIC_ASSERT(offsetof(stfs_disk_ledger_t, reserved0) == 60,
                   "总账 reserved0 必须精确落在对齐填充位（偏移 60）——它存在就是为了消灭隐式填充");
STFS_STATIC_ASSERT(offsetof(stfs_disk_ledger_t, journal_total_bytes) == 64, "总账 journal_total_bytes 偏移必须为 64");
STFS_STATIC_ASSERT(offsetof(stfs_disk_ledger_t, secondary_lba) == 72, "总账 secondary_lba 偏移必须为 72");
STFS_STATIC_ASSERT(offsetof(stfs_disk_ledger_t, format_minor) == 96,
                   "总账 format_minor 必须精确落在原尾部对齐填充位（偏移 96；R9 复用保留位，不许挪）");
STFS_STATIC_ASSERT(offsetof(stfs_disk_ledger_t, crc32c) == 100, "总账 crc32c 偏移必须为 100");

STFS_STATIC_ASSERT(sizeof(stfs_disk_boot_table_t) == 120, "stfs_disk_boot_table_t 必须为 120 字节");
STFS_STATIC_ASSERT(offsetof(stfs_disk_boot_table_t, entries) == 16, "引导表 entries 偏移必须为 16");
STFS_STATIC_ASSERT(offsetof(stfs_disk_boot_table_t, crc32c) == 116, "引导表 crc32c 偏移必须为 116");
STFS_STATIC_ASSERT(sizeof(stfs_safe_boot_entry_t) == 24, "stfs_safe_boot_entry_t 必须为 24 字节");
/* ★task-24：宏与实际条目数不一致 ⇒ 编译期就红（不是运行期静默截断）。 */
STFS_STATIC_ASSERT(STFS_SAFE_BOOT_ENTRIES ==
                   (sizeof(((stfs_disk_boot_table_t *)0)->entries) / sizeof(stfs_safe_boot_entry_t)),
                   "STFS_SAFE_BOOT_ENTRIES 必须等于引导表实际条目数");

STFS_STATIC_ASSERT(sizeof(stfs_disk_event_record_t) == STFS_SAFEPATH_EVENT_SIZE,
                   "事件记录必须等于规范常量 STFS_SAFEPATH_EVENT_SIZE（64 字节）");
STFS_STATIC_ASSERT(offsetof(stfs_disk_event_record_t, subject) == 8, "事件记录 subject 偏移必须为 8");
STFS_STATIC_ASSERT(offsetof(stfs_disk_event_record_t, offset) == 48, "事件记录 offset 偏移必须为 48");
STFS_STATIC_ASSERT(offsetof(stfs_disk_event_record_t, length) == 56, "事件记录 length 偏移必须为 56");
STFS_STATIC_ASSERT(offsetof(stfs_disk_event_record_t, crc32c) == 60, "事件记录 crc32c 偏移必须为 60");

STFS_STATIC_ASSERT(STFS_LAYOUT_LEDGER_PRIMARY_LBA >= STFS_LAYOUT_COMPAT_SECTORS, "主总账必须落在兼容区之后");
STFS_STATIC_ASSERT(STFS_LAYOUT_EVENT_BORROW_LBA + STFS_LAYOUT_EVENT_BORROW_SECTORS <= STFS_LAYOUT_MIN_PARTITION_SECTORS,
                   "分区最小容量必须容下事件借用区");

#ifdef __cplusplus
}
#endif

#endif /* STFS_DISK_LAYOUT_H */