/*
 * stfs_physdisk.h — 宿主侧**物理盘（按盘号）**访问面 + 真盘护栏（**盘无关**版）
 * ============================================================================
 * 归属：`stoa-impl/tools/`（**共享工程工具**，归底层/协调；不是任何开发包的交付面）。
 *
 * 为什么在这里、而不在包 20 / 包 A0（归属依据，逐条）：
 *   1. 设备接口**已经**由包 20 提供：`stfs_sp_user_open()` 打开 `\\.\PhysicalDriveN`
 *      走 CreateFileW + FILE_FLAG_OVERLAPPED（硬性超时）+ `IOCTL_DISK_GET_LENGTH_INFO`
 *      探容量。本文件**复用它**做扇区读写，**不另造第二份设备实现**（反重复实现；
 *      每源恰好编译一次）。
 *   2. 包 20 与包 A0 都是**冻结包**（各有 FREEZE.md + `PackageSpec.sources` 清单）。
 *      往它们的源清单里加文件 = 动冻结面；而"真盘首次上真设备"是**宿主工具的一次
 *      交付作业**（没有对应的 AC-*）——按 `tools/README.md` 的归属约定，宿主工具
 *      及其安全护栏归 `tools/`。
 *   3. 本文件只被宿主工具（`tools/d0_mkfs.c`）链接；库侧 20/30/40/50 **零改动**。
 *
 * 本文件承载的护栏（缺一不可；任一不中 ⇒ 中止，绝不"尽力而为"）：
 *   · **盘号必须由操作者显式声明**：`--disk N` 是**唯一**入口，库层只接受
 *     `[0, STFS_PHYS_MAX_DISK]` 内的显式值；`STFS_PHYS_DISK_UNSET`（未声明）与越界值
 *     在**打开任何设备之前**就被拒绝。**没有自动挑盘、没有默认盘**。
 *   · **序列号硬闸**：`--expect-serial <SN>` 与设备实测 `Serial` **不一致即拒**
 *     （去尾空白、ASCII 大小写不敏感）。序列号是**身份判据**——盘号会因换线而漂移，
 *     容量会撞车（本机就有一块同为 119.24 GB 的伪装盘），**序列号不会**。
 *     实测读不到序列号 ⇒ 同样拒（fail closed）。
 *   · **宿主保护**：`IsBoot == true`（宿主 OS 卷所在盘）或 `IsSystem == true`
 *     （宿主系统分区 / ESP / 活动分区所在盘）**一律拒**；两者**读不到也拒**。
 *   · **毒盘黑名单**（按 Model 子串，不依赖盘号）：命中即拒。
 *   · **分区数 == 0**：两个来源（`IOCTL_DISK_GET_DRIVE_LAYOUT_EX` 与扇区 0 字节级解析）
 *     取**更严者**；无法确认 ⇒ 拒。
 *     **opt-in 放宽（`--allow-stfs-partition`，默认关闭）**：盘上已有**合法** StFS MBR 分区时
 *     允许继续（见 `stfs_phys_guard()` 判据 ⑥ 与 `STFS_PHYS_ALLOW_STFS_PART`）。
 *     判据是"**LBA0 的 MBR 里每一个 present 分区项都是 StFS 类型**"⇒ 混合盘（StFS + 其它）
 *     / 未知类型 / 非 MBR（GPT）**仍然拒**；**绝不**放松成"任何分区都行"。
 *     存在的理由：格式化后盘上**必有** StFS 分区，否则"文件级操作"会被自己的护栏锁死。
 *   · **容量合理性下限**：容量读不到 / 为 0 / 小于 `STFS_PHYS_MIN_BYTES` ⇒ 拒。
 *     **不再有固定容量窗口**（旧版的 119.24 GiB ±1% 是旧目标盘的身份，不是通用护栏）。
 *   · **核身 / 写入分两次打开**：核身用只读句柄（GENERIC_READ）；判据全中后才以
 *     读写重开。判据不中时**连一个可写句柄都不存在**。
 *   · **零写核身**：`stfs_phys_identify()` 只做 IOCTL 与读扇区，**不写任何字节**；
 *     工具面 `--identify-only` 一个字节都不写。
 *   · **魔数打点**：写前向 LBA 0 写 `STFS_PHYS_PROBE_MAGIC` 并**读回逐字节比对**。
 *     只有 `--probe-only` 与真正的写入路径会打点；`--identify-only` 与 `--verify-only`
 *     都**不打点**（零写）。
 *
 * 不做什么：**不安装任何宿主驱动**（纯 CreateFile 路径）；不改任何既有声明的语义。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_PHYSDISK_H
#define STFS_PHYSDISK_H

#include "safepath.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 授权目标（**盘无关**：授权的是"操作者显式声明的这一块盘"，由序列号钉死身份）
 * ========================================================================== */

/** 未显式声明盘号的哨兵（`--disk` 缺省）。库层见到它 ⇒ 一律拒。 */
#define STFS_PHYS_DISK_UNSET        0xFFFFFFFFu

/** 显式盘号上界（与 `\\.\PhysicalDrive%u` 路径拼接的上界一致）。 */
#define STFS_PHYS_MAX_DISK          64u

/**
 * 可用容量**合理性下限**（字节）＝ 64 MiB。
 * 这不是身份判据，只是防呆：容量读不到 / 为 0 / 小到装不下一个卷 ⇒ 拒。
 */
#define STFS_PHYS_MIN_BYTES         UINT64_C(67108864)

/** 毒盘黑名单（Model 子串；命中即中止）。与交接报告「绝不能碰」逐条对应。 */
#define STFS_PHYS_DENY_MODEL_COUNT  3u
extern const char *const stfs_phys_deny_models[STFS_PHYS_DENY_MODEL_COUNT];

/* ==========================================================================
 * 2. 魔数打点（第三道护栏）
 *    "写前向扇区 0 打魔数并**读回比对**；不 MATCH ⇒ 中止"。
 *    长度必须 == STFS_PHYS_PROBE_MAGIC_LEN（一个 512 B 扇区的前 16 字节）。
 * ========================================================================== */

#define STFS_PHYS_PROBE_MAGIC       "StFS-DISK0-PROBE"
#define STFS_PHYS_PROBE_MAGIC_LEN   16u

/* ==========================================================================
 * 3. 身份记录 + 判据（**纯函数**：不碰设备 ⇒ 可离线自测，见 d0_mkfs --selftest-*）
 * ========================================================================== */

/** 盘身份（每个字段配一个 `*_known`：读不到就如实未知，绝不填 0 冒充"读到了 0"）。 */
/**
 * 盘上一个分区的**范围**（来源①`IOCTL_DISK_GET_DRIVE_LAYOUT_EX`，**MBR 与 GPT 同一套**）。
 * `start_lba` / `sectors` 由 `StartingOffset`/`PartitionLength`（字节 ÷512）换算；
 * `is_stfs` 仅为**信息**（MBR 比 `STFS_MBR_TYPE_BYTE`；GPT 因未定 StFS 类型 GUID 恒 0）。
 */
#define STFS_PHYS_MAX_PART_RANGES 24u
typedef struct stfs_phys_range {
    uint64_t start_lba;
    uint64_t sectors;
    uint32_t is_stfs;
    uint32_t present;
} stfs_phys_range_t;

typedef struct stfs_phys_identity {
    uint32_t number;             /* 盘号（IOCTL_STORAGE_GET_DEVICE_NUMBER） */
    uint32_t number_known;
    char     model[64];          /* 型号（STORAGE_DEVICE_PROPERTY.ProductId） */
    uint32_t model_known;
    char     serial[64];         /* 序列号（同上 SerialNumber）—— **身份硬闸的判据** */
    uint32_t serial_known;
    uint64_t size_bytes;         /* 容量（IOCTL_DISK_GET_LENGTH_INFO） */
    uint32_t size_known;
    uint32_t partitions;         /* **有效**分区数（见下两个来源，取更严者） */
    int32_t  partitions_ioctl;   /* -1 = 未知；来源①：IOCTL_DISK_GET_DRIVE_LAYOUT_EX */
    int32_t  partitions_bytes;   /* -1 = 未知；来源②：扇区 0 的字节级解析（D0 公开面） */
    uint32_t partitions_known;
    uint32_t stfs_parts;         /* **来源②**里 type_byte == STFS_MBR_TYPE_BYTE 的 present 分区数 */
    uint32_t stfs_parts_known;   /* 0 = 来源②不可判定（非 MBR / 扇区 0 读不到）⇒ 放宽模式**仍拒** */
    uint32_t is_boot;            /* 宿主 OS 卷（%SystemDrive%）所在盘 = 1 */
    uint32_t is_boot_known;
    uint32_t is_system;          /* 宿主系统分区（ESP / 活动分区）所在盘 = 1 */
    uint32_t is_system_known;
    /* —— 来源①的分区**范围**（MBR/GPT 通用）：供"范围式"护栏判据用 —— */
    stfs_phys_range_t part_ranges[STFS_PHYS_MAX_PART_RANGES];
    uint32_t part_ranges_count;
    uint32_t part_ranges_known;   /* 0 = 来源①不可用 **或条目数超上限** ⇒ 范围判据 fail closed */
    /* —— B5 真机：**逻辑扇区尺寸**（IOCTL_DISK_GET_DRIVE_GEOMETRY_EX 的 BytesPerSector）——
     * 形状判据（932 GB / 512 B）用它；读不到 ⇒ sector_known = 0 ⇒ 形状判据 **fail closed**。 */
    uint32_t sector_bytes;
    uint32_t sector_known;
} stfs_phys_identity_t;

/**
 * 核身结论。**只有 `stfs_phys_verdict_is_allow()` 为真才允许继续**；其余一律中止。
 *
 * ⚠ 调用方**不得**写 `vd != STFS_PHYS_ALLOW`：那会把 opt-in 放宽结论
 * （`STFS_PHYS_ALLOW_STFS_PART`）误判成拒绝。统一用 `stfs_phys_verdict_is_allow()`。
 * （新值一律**追加在枚举末尾**，既有取值的数值保持不变。）
 */
typedef enum stfs_phys_verdict {
    STFS_PHYS_ALLOW = 0,
    STFS_PHYS_DENY_DISK_NO,      /* 盘号未显式声明 / 越界（打开设备之前） */
    STFS_PHYS_DENY_BLACKLIST,    /* 命中毒盘黑名单（按 Model） */
    STFS_PHYS_DENY_BOOT,         /* IsBoot == true（或读不到）：宿主启动盘 */
    STFS_PHYS_DENY_SYSTEM,       /* IsSystem == true（或读不到）：宿主系统分区所在盘 */
    STFS_PHYS_DENY_NUMBER,       /* Number != 请求盘号（或读不到） */
    STFS_PHYS_DENY_SERIAL,       /* Serial != --expect-serial（或读不到 / 未给） */
    STFS_PHYS_DENY_SIZE,         /* 容量读不到 / 为 0 / 小于合理性下限 */
    STFS_PHYS_DENY_PARTITIONS,   /* 分区数 != 0（或无法确认）；放宽模式不成立时也走这里 */
    STFS_PHYS_ALLOW_STFS_PART,   /* ★ opt-in 放宽成立：盘上只有合法 StFS MBR 分区 */
    STFS_PHYS_ALLOW_RANGE,       /* ★ 范围式放宽成立：范围完整落在同一分区内或未分配段内 */
    /* —— B5 真机三件套（**只追加在末尾**，既有取值的数值保持不变）—— */
    STFS_PHYS_DENY_EXACT,        /* 序列号/型号**逐字节**比对不符（或应当比对却没有可比的值） */
    STFS_PHYS_DENY_SHAPE,        /* 容量/逻辑扇区尺寸与场景期望不符（或读不到） */
    STFS_PHYS_DENY_CONFIRM       /* 破坏性双确认缺失：env STFS_DESTRUCTIVE_OK=1 ∧ 命令行旗标 */
} stfs_phys_verdict_t;

/**
 * 盘号"是否被显式声明"检查：`ALLOW` 或 `DENY_DISK_NO`。**不碰设备**。
 * `STFS_PHYS_DISK_UNSET` 与 `> STFS_PHYS_MAX_DISK` 一律 `DENY_DISK_NO`。
 */
stfs_phys_verdict_t stfs_phys_disk_allowed(uint32_t disk_no);

/**
 * 序列号硬闸（**纯函数**）：`expect_serial` 非空、`id->serial` 已知，且两者
 * 去尾空白后 **ASCII 大小写不敏感**相等 ⇒ 1；否则 0（含"未给 / 读不到"）。
 */
/** TOCTOU 判据：open 后重读的身份必须与 open 前**全量**一致（serial/model/size/sector/boot/system）。 */
int stfs_phys_identity_same(const stfs_phys_identity_t *a, const stfs_phys_identity_t *b);

int stfs_phys_serial_ok(const stfs_phys_identity_t *id, const char *expect_serial);

/**
 * 全部判据（黑名单 → IsBoot/IsSystem → Number → Serial → Size → Partitions）。
 * `requested` = 用户**显式**请求的盘号；`expect_serial` = `--expect-serial`（必填）。
 * `id` 为 NULL ⇒ 一律拒；`expect_serial` 为 NULL/空 ⇒ `DENY_SERIAL`（fail closed）。
 *
 * `allow_stfs_part`：判据 ⑥ 的 **opt-in 放宽**（命令行 `--allow-stfs-partition`），
 * **默认 0 = 现行严格语义一字不变**。置 1 时，判据 ⑥ 只在
 * 「`stfs_parts_known != 0` 且 `stfs_parts >= 1` 且 **`stfs_parts == partitions`**」时放行
 * （即"LBA0 的 MBR 里每一个 present 分区项都是 StFS 类型"）⇒ 混合盘 / 未知类型 / 非 MBR
 * **仍然拒**；返回 `STFS_PHYS_ALLOW_STFS_PART`（**不是** `ALLOW`，放宽必须可见）。
 */
/** --image/--selftest-image 的路径守卫：设备/卷前缀 ⇒ 1（调用方必须拒，绝不打开）。 */
int stfs_phys_path_is_device_like(const char *path_utf8);

stfs_phys_verdict_t stfs_phys_guard(const stfs_phys_identity_t *id, uint32_t requested,
                                    const char *expect_serial, uint32_t allow_stfs_part);

/**
 * **范围式**护栏（命令行 `--range-only`；`allow_range == 0` ⇒ 直接 `DENY_PARTITIONS`，默认行为一字不变）。
 * 判据 ⓪~⑤ 与 `stfs_phys_guard` **完全相同**（同一实现 `phys_guard_pre()`），只把判据 ⑥ 换成范围判据：
 *   1. `count_sectors != 0`、不溢出、且 `[start_lba, start_lba+count_sectors)` 落在盘内；
 *   2. **绝不触碰** `[0,34)`（MBR+GPT 头/表）与**末 33 个 LBA**（GPT 备份）；
 *   3. 范围必须**完整落在同一个已存在分区内**，或**完整落在未分配段内**（都只依据来源① ⇒ **MBR/GPT 通用**）；
 *   4. `part_ranges_known == 0`（不可用或条目超上限）⇒ **拒**（fail closed，不猜）；
 * 成立时返回 `STFS_PHYS_ALLOW_RANGE`（**独立结论**，不复用 `ALLOW` / `ALLOW_STFS_PART`）。
 * 语义边界："落在某个分区内"= 操作者**显式指定**要用那个分区 ⇒ 本入口只保证**范围外一个字节不动**；
 * 是否该覆盖该分区里的既有文件系统，属操作者决策（日志会打印该分区范围/类型，放宽可见）。
 */
stfs_phys_verdict_t stfs_phys_guard_range(const stfs_phys_identity_t *id, uint32_t requested,
                                          const char *expect_serial,
                                          uint64_t start_lba, uint64_t count_sectors,
                                          uint32_t allow_range);

/** 结论的短名（"ALLOW" / "ALLOW_STFS_PART" / "DENY_SERIAL" …）与一句人话原因。 */
const char *stfs_phys_verdict_name(stfs_phys_verdict_t v);
const char *stfs_phys_verdict_why(stfs_phys_verdict_t v);

/**
 * 结论是否"允许继续"（**唯一**判据）：`ALLOW` 与 `ALLOW_STFS_PART` 为真，其余为假。
 * 调用方一律用它，不要自己写 `!= STFS_PHYS_ALLOW`。
 */
int stfs_phys_verdict_is_allow(stfs_phys_verdict_t v);

/** 把身份逐字段打印（**实际值**，不是期望值）；`tag` 例如 "phys" / "selftest"。 */
void stfs_phys_identity_dump(const char *tag, const stfs_phys_identity_t *id);

/** 把**期望**（显式盘号 + `--expect-serial`）打印出来，与上面那行实际值对拍。 */
void stfs_phys_expect_dump(const char *tag, uint32_t requested, const char *expect_serial);

/* ==========================================================================
 * §3b **B5 真机三件套护栏**（`--disk N` 模式强制；**全部在打开任何写句柄之前**）
 *
 * 为什么另起一段而不是改 `stfs_phys_guard()`：既有判据（盘号/黑名单/boot/system/序列号/
 * 容量下限/分区数）是**盘无关**的安全底座，B5 只是**在它之上加三件**场景判据；
 * 改底座会同时改掉 `d0_mkfs` 与既有 26 条离线自测的语义。故：
 *   ① 逐字节身份（序列号 + 型号，trim 尾部空白后 **区分大小写**逐字节相等）；
 *   ② 形状（容量 == 场景期望 ∧ 逻辑扇区 == 场景期望；读不到 ⇒ 拒，fail closed）；
 *   ③ 破坏性双确认（`STFS_DESTRUCTIVE_OK=1` **且** `--i-know-this-erases-the-disk`）。
 * 三件的**唯一实现点**在本文件；调用方（工具 CLI）只把 argv/env 原样递进来。
 * ========================================================================== */

/** 环境变量名：破坏性操作的**第一半**确认（值必须恰为 "1"）。 */
#define STFS_PHYS_DESTRUCTIVE_ENV   "STFS_DESTRUCTIVE_OK"
/** 命令行旗标名：破坏性操作的**第二半**确认（出现在 argv 里即算给了）。 */
#define STFS_PHYS_DESTRUCTIVE_FLAG  "--i-know-this-erases-the-disk"

/** 目标盘场景期望（物理盘 0 示例：931.51 GiB、512 B 逻辑扇区）。 */
#define STFS_PHYS_REALDISK_EXPECT_BYTES   UINT64_C(1000204886016)
#define STFS_PHYS_REALDISK_EXPECT_SECTOR  512u

/**
 * 环境变量 `STFS_DESTRUCTIVE_OK` 是否为 "1"（**纯读环境**；其它值/未设 ⇒ 0）。
 * 之所以只认精确的 "1"：`0`/`yes`/`true` 都不算——破坏性操作的确认**不许有歧义**。
 */
int stfs_phys_env_destructive_ok(void);

/** 双确认判据（**纯函数**）：两半都给到才 1。任一为 0 ⇒ 0。 */
int stfs_phys_confirm_ok(uint32_t env_ok, uint32_t flag_ok);

/**
 * **逐字节**文本比对（**纯函数**）：先去掉两端空白（驱动器回的定长填充串必须容忍），
 * 之后 `strcmp` —— **区分大小写、不做子串/前缀**匹配。空期望/空实测 ⇒ 0（fail closed）。
 */
uint32_t stfs_phys_text_exact_eq(const char *actual, const char *expect);

/**
 * B5 真机三件套 + 既有底座判据（**纯函数**：可离线自测，不碰设备）。
 *
 * 判据顺序：先用 `stfs_phys_guard()` 跑完底座（盘号/黑名单/boot/system/容量下限/分区数），
 * 底座拒 ⇒ 原样返回；底座放行后依次：
 *   ① 序列号逐字节（期望为空 ⇒ `DENY_EXACT`）；型号：`expect_model` 非空才比（空 = 不比）；
 *   ② 形状：`expect_bytes != 0` 必须 `size_known` 且**相等**；`expect_sector != 0` 必须
 *      `sector_known` 且**相等**；任一读不到/不等 ⇒ `DENY_SHAPE`；
 *   ③ 双确认：`env_ok ∧ flag_ok`，否则 `DENY_CONFIRM`。
 * 全中 ⇒ 返回底座结论（`ALLOW` 或 `ALLOW_STFS_PART`/`ALLOW_RANGE`，**放宽必须可见**）。
 */
stfs_phys_verdict_t stfs_phys_guard_realdisk(const stfs_phys_identity_t *id, uint32_t requested,
                                             const char *expect_serial, const char *expect_model,
                                             uint64_t expect_bytes, uint32_t expect_sector,
                                             uint32_t allow_stfs_part,
                                             uint32_t env_ok, uint32_t flag_ok);

/**
 * **只有三件套**（不含底座）：逐字节身份 → 形状 → 双确认。
 * 全中 ⇒ `STFS_PHYS_ALLOW`；否则 `DENY_EXACT`/`DENY_SHAPE`/`DENY_CONFIRM`。
 *
 * 单列的理由：底座有**两种形态**（分区式 `stfs_phys_guard` / 范围式 `stfs_phys_guard_range`），
 * 而三件套对两者**完全相同** ⇒ 把它做成独立纯函数，调用方在任一底座之上再判一次，
 * 避免"为范围模式复制一份三件套"（那正是第二套口径）。
 */
/* ★真机默认形状判据：分区表覆盖上界（字节）。known=0 = 不可判定（fail closed）。
 *   expect_bytes = UINT64_MAX（自动模式）时，b5 用它做“ioctl size vs 分区上界”的内部交叉校验；
 *   调用方也可拿它落证据（disk_size_ioctl / part_table_max / size_consistent）。 */
uint64_t stfs_phys_part_table_max(const stfs_phys_identity_t *id, int *known);

/* 形状证据：disk_size_ioctl / part_table_max / part_ranges_known / size_consistent（真机默认模式用）。 */
void stfs_phys_size_evidence_dump(const char *tag, const stfs_phys_identity_t *id);

stfs_phys_verdict_t stfs_phys_b5_checks(const stfs_phys_identity_t *id, const char *expect_serial,
                                        const char *expect_model, uint64_t expect_bytes,
                                        uint32_t expect_sector,
                                        uint32_t env_ok, uint32_t flag_ok);

/** 把真机三件套的**期望值**逐项打印（与 `stfs_phys_identity_dump` 的实际值对拍）。 */
void stfs_phys_expect_dump_realdisk(const char *tag, uint32_t requested,
                                    const char *expect_serial, const char *expect_model,
                                    uint64_t expect_bytes, uint32_t expect_sector,
                                    uint32_t env_ok, uint32_t flag_ok);

/**
 * 解析自测用身份文本：`"N|MODEL|SERIAL|SIZE_BYTES|PARTITIONS|ISBOOT|ISSYSTEM|STFS_PARTS"`。
 * 空 MODEL / 空 SERIAL ⇒ 对应 `*_known = 0`（如实"未知"，用于造反例）。
 * 第 6/7 段（ISBOOT/ISSYSTEM）可省、可为空、可为 `?` ⇒ 对应 `*_known = 0`；
 * 接受 `0`/`1`（以及 `false`/`true`、`no`/`yes`，大小写不敏感）。
 * **第 8 段（STFS_PARTS）可省**：省略/空 ⇒ `stfs_parts_known = 0`（来源②不可判定）。
 * 它用于自测 opt-in 放宽的两条有牙判据：`PARTITIONS=1|STFS_PARTS=1` ⇒ 放行；
 * `PARTITIONS=1|STFS_PARTS=0`（= 那个分区不是 StFS 类型）⇒ **仍拒**。
 * 返回 STFS_OK / STFS_ERR_INVALID_ARG。
 */
stfs_status_t stfs_phys_identity_parse(const char *text, stfs_phys_identity_t *out);

/* ==========================================================================
 * 4. 物理盘访问（Windows 有实现；其它平台一律 STFS_ERR_NOT_SUPPORTED）
 * ========================================================================== */

/**
 * **只读**核身：以 GENERIC_READ 打开 `\\.\PhysicalDrive{disk_no}`，取实际身份后**立即关闭**
 * 该句柄。本函数**不写任何字节**，也不返回句柄。
 *
 * 错误（原样上浮，不吞）：`STFS_ERR_ACCESS_DENIED`（未提权 / 被占用）、
 * `STFS_ERR_NOT_FOUND`、`STFS_ERR_INVALID_ARG`（盘号未显式声明 / 越界）、
 * `STFS_ERR_NOT_SUPPORTED`（非 Windows 平台）。
 */
stfs_status_t stfs_phys_identify(uint32_t disk_no, stfs_phys_identity_t *id_out);

/**
 * 以**读写**方式打开物理盘并装配成包 20 的设备描述符（`read_sectors`/`write_sectors`/
 * `capacity_sectors` 三个成员就是 20 的那一套实现——本函数只做"先核身、后重开"）。
 *
 * **调用方必须先跑 `stfs_phys_disk_allowed()` + `stfs_phys_identify()` + `stfs_phys_guard()`
 * 并拿到 ALLOW**；本函数**再核一次盘号显式性**（纵深防御），但不重复其余判据。
 */
stfs_status_t stfs_phys_open(uint32_t disk_no, stfs_sp_user_ctx_t *uctx_out,
                             stfs_sp_device_t *dev_out, stfs_handle_t *handle_out);

/** 关闭 `stfs_phys_open` 打开的句柄（两块内存仍归调用方所有）。 */
stfs_status_t stfs_phys_close(stfs_handle_t handle);

/**
 * 魔数打点（**写前自证**）：向设备 LBA 0 写入 `STFS_PHYS_PROBE_MAGIC`，读回逐字节比对。
 * MATCH ⇒ STFS_OK（并打印实际读回的字节）；不 MATCH / IO 失败 ⇒ 非 0（调用方**必须中止**）。
 *
 * 契约：`dev` 是**整盘视角**设备（LBA 0 = 介质第 0 扇区）。本函数只写 1 个扇区。
 * **只有 `--probe-only` 与真正的写入路径才调用它**；零写子命令不得调用。
 */
stfs_status_t stfs_phys_probe_magic(stfs_sp_device_t *dev, uint32_t timeout_ms);

/* ==========================================================================
 * §4 可选能力：discard / TRIM（SSD 小优化 S2，Windows）
 *
 * 为什么落在本文件：包 20 的设备抽象只声明"可选回调"（`stfs_sp_discard_fn`），
 * 真正的 OS 调用（IOCTL）必须由**宿主胶水**提供，而本文件就是物理盘的宿主胶水。
 *
 * 三条纪律（与包 20 的声明逐条对应）：
 *   ① **探测不破坏数据**：支持性用 `IOCTL_STORAGE_QUERY_PROPERTY` +
 *      `StorageDeviceTrimProperty` 读 `TrimEnabled`，**不下发任何 discard**；
 *   ② **不支持就降级**：老 HDD / 不支持的驱动 ⇒ `TrimEnabled == 0`、
 *      或 IOCTL 返回 `ERROR_INVALID_FUNCTION` / `ERROR_NOT_SUPPORTED` ⇒
 *      保持"无能力"（回调 NULL、能力位 0），上层照旧**空操作**，绝不报错中断；
 *   ③ **不碰格式**：discard 只把"这些块没用了"告诉设备，不写任何 StFS 结构。
 *
 * 归属说明：这里是**工具侧**实现（`tools/`），不是任何开发包的交付面；
 * 包 20/30 只依赖回调指针，不依赖本文件。
 * ========================================================================== */

/**
 * 探测该句柄是否支持 discard（零破坏性：只发查询 IOCTL，一个字节都不写）。
 *
 * @param os_handle        Windows HANDLE（`stfs_sp_user_ctx_t::os_handle`）
 * @param out_trim_enabled 1 = 支持；0 = 不支持（**不是错误**）
 * @return STFS_OK（含"不支持"）/ `STFS_ERR_NOT_SUPPORTED`（非 Windows 平台）/
 *         `STFS_ERR_INVALID_ARG`。
 */
stfs_status_t stfs_phys_trim_probe(void *os_handle, uint32_t *out_trim_enabled);

/**
 * 对 [offset_bytes, offset_bytes + length_bytes) 下发一次 discard。
 *
 * 契约：`offset_bytes` 与 `length_bytes` 都是 512 的整数倍且非 0（由调用方保证；
 * 不满足 ⇒ `STFS_ERR_INVALID_ARG`）。**设备/驱动不支持 ⇒ `STFS_ERR_NOT_SUPPORTED`**，
 * 由调用方（包 20 的设备层）转为空操作。
 */
stfs_status_t stfs_phys_discard(void *os_handle, uint64_t offset_bytes,
                                uint64_t length_bytes);

/**
 * 包 20 的 `stfs_sp_discard_fn` 形状的适配器（LBA 单位 = 512 B 扇区）。
 *
 * **前提**：`dev` 是 `stfs_phys_open()` / `stfs_sp_user_open()` 造出来的设备，
 * 即 `dev->cookie == stfs_sp_user_ctx_t*`（本适配器靠它取 OS 句柄）。
 * 其它来源的设备不得安装本回调（换用你们自己的适配器）。
 */
stfs_status_t stfs_phys_discard_cb(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                   uint32_t timeout_ms);

/**
 * 把上面的能力接到设备描述符上（**S2 的接线点**）。
 *
 * 行为：
 *   · 探测到支持 ⇒ `dev->caps |= STFS_SP_DEV_CAP_DISCARD`、
 *     `dev->discard_sectors = stfs_phys_discard_cb`，`*out_enabled = 1`；
 *   · 不支持 / 非 Windows ⇒ **保持或恢复为"无能力"**（位清 0、回调置 NULL），
 *     `*out_enabled = 0`，返回 `STFS_OK` —— 于是上层（20/30）自动走空操作，
 *     行为与未接本能力时逐字相同。
 *
 * **开关归属**：`--no-discard` 的解析在工具 CLI（`tools/d0_mkfs.c`）里；
 * 调用方**只在未给 `--no-discard` 时**才调本函数。
 */
stfs_status_t stfs_phys_enable_discard(stfs_sp_device_t *dev, uint32_t *out_enabled);

/**
 * 整卷 discard 的**工具侧入口**（格式化路径用，等价 `blkdiscard`）。
 *
 * 只在 `--no-discard` **未给**、且 `stfs_phys_enable_discard()` 报支持时才调；
 * 设备不支持 ⇒ 空操作（`*out_sectors == 0`）且返回 `STFS_OK`，绝不中断格式化。
 */
stfs_status_t stfs_phys_discard_whole(stfs_sp_device_t *dev, uint32_t timeout_ms,
                                      uint64_t *out_sectors);

/** 单次 discard 下发的扇区上限（32 MiB，与包 20 的单次 I/O 上限同口径）。 */
#define STFS_PHYS_DISCARD_CHUNK_SECTORS 65536u
/**
 * discard 的超时（毫秒）。为什么比包 20 的 100 ms I/O 超时宽松得多：一条 32 MiB 的
 * TRIM 在真设备上可能远超 100 ms。Windows 侧当前是**同步 IOCTL**（忽略该值，
 * 由驱动决定何时返回），本常量留给将来带超时旋钮的后端。
 */
#define STFS_PHYS_DISCARD_TIMEOUT_MS 5000u

/**
 * 对该设备的 [lba, lba+sectors) 下发 discard（**范围版**，格式化路径用它）。
 *
 * 与 `stfs_phys_discard_whole()` 的区别只有范围：**绝不丢到给定范围之外**——
 * 格式化时传的永远是"即将被覆盖的那一段"，因此不可能连带丢掉别的分区。
 *
 * 降级：设备不支持 ⇒ 空操作（`*out_sectors == 0`）且**返回 STFS_OK**（不是错误）；
 * 真错误（越界/超时/介质）原样上浮。超长范围按 `STFS_PHYS_DISCARD_CHUNK_SECTORS` 分块。
 */
stfs_status_t stfs_phys_discard_range(stfs_sp_device_t *dev, uint64_t lba, uint64_t sectors,
                                      uint64_t *out_sectors);

/**
 * 解析工具开关 `--no-discard`（**纯函数**：不碰设备、不读全局状态）。
 *
 * **默认行为**（与文档、报告逐字一致）：`--no-discard` **未给** ⇒
 * `*out_enabled = 1`，即"设备报告 TrimEnabled 时下发 discard"；
 * 给了 ⇒ `*out_enabled = 0`，此时**一个 discard IOCTL 都不发**，
 * 整卷格式化路径与未接 S2 时逐字相同。
 *
 * 为什么放在这里而不是 CLI 里：开关的**语义**（默认值、出现即关）是 S2 的交付面，
 * 归 S2 的所有者；CLI 只负责把 argv 原样递过来（`tools/d0_mkfs.c` 一行调用）。
 *
 * @return 1 = argv 里出现 `--no-discard`；0 = 没出现。
 */
int stfs_phys_discard_flag_parse(int argc, const char *const *argv,
                                 uint32_t *out_enabled);

#ifdef __cplusplus
}
#endif

#endif /* STFS_PHYSDISK_H */
