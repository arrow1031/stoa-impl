/*
 * d0_part_table.h — MBR / GPT 分区表的解析与生成（**纯逻辑层**）
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`（分区表读写在全仓**只此一份实现**）。
 *
 * 边界（本批 = S1 的"分区表读写纯逻辑层"，见包开发包 §1.4 / §8.4）：
 *   · **不打开设备、不做任何 IO、不做块大小 ↔ 扇区换算**（换算归包 20，§16.1）；
 *   · **零动态分配**：入参/出参全部由调用方提供缓冲区（夹具全部在栈上构造）；
 *   · 分区类型标识（MBR 类型字节 / GPT 类型 GUID）**一律由调用方传入**
 *     （`AC-D0.16`）：本包源码内**不得**出现 `0x7F` 或本 FS 的 GUID 字面量——
 *     常量值的单一事实源是 `10-公共约定.md` §3 与 `stfs.h`
 *     （`STFS_MBR_TYPE_BYTE` / `STFS_GPT_TYPE_GUID`）。
 *
 * 端序（`10-公共约定` §16.5）：
 *   · 描述结构体里的 GUID 一律**显示序**（内部/总账口径）；
 *   · 盘上字节（GPT 条目 / 表头）一律**混合端序**；
 *   · 两者之间的转换**只**发生在 `d0_guid.c`（唯一实现点，`AC-D0.5`）。
 *
 * 单位：LBA 的字节数取自 `STFS_ST_SECTOR_BYTES`（FS 扇区，冻结格式），
 *       本文件不做任何"设备块 ↔ 扇区"的换算。
 *
 * 盘上结构尺寸（UEFI 规范公共知识，非 StFS 布局常量；`AC-D0.28` 编译期锁定）：
 *   GPT 表头 92 B · GPT 条目 128 B · GPT 条目数组最小 16 KiB（128 条）
 *   · MBR 条目 16 B · MBR 扇区 512 B · GUID 16 B
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_D0_PART_TABLE_H
#define STFS_D0_PART_TABLE_H

#include "stfs.h"
#include "d0_guid.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 尺寸与常量
 *
 * 说明：以下都是 **UEFI 规范**的公共数值（不是 StFS 布局常量），故不受
 * `10-公共约定` §14.4"唯一实现点"约束；但仍须编译期断言锁定（`AC-D0.28`），
 * 且不得把魔数散落到表达式里。
 * ========================================================================== */

#define D0_MBR_SECTOR_BYTES   512u                    /* MBR 恒占一个 512 B 扇区 */
#define D0_MBR_ENTRY_BYTES    16u                     /* MBR 分区条目 */
#define D0_MBR_MAX_PRIMARY    4u                      /* 主分区上限（AC-D0.11） */
#define D0_MBR_LBA_MAX        UINT64_C(0xFFFFFFFF)    /* MBR 的 LBA 字段是 32 位 */
#define D0_MBR_SIGNATURE_LO   0x55u
#define D0_MBR_SIGNATURE_HI   0xAAu
#define D0_MBR_BOOTABLE_FLAG  0x80u
#define D0_MBR_TYPE_PROTECTIVE 0xEEu                  /* GPT 保护分区（UEFI 规范固定） */

#define D0_GPT_HEADER_BYTES   92u
#define D0_GPT_ENTRY_BYTES    128u
#define D0_GPT_ENTRY_MIN      128u                    /* 条目数组最小条目数 */
#define D0_GPT_ENTRY_ARRAY_MIN_BYTES (D0_GPT_ENTRY_MIN * D0_GPT_ENTRY_BYTES)
#define D0_GPT_NAME_CHARS     36u                     /* 名称 72 B = 36 个 UTF-16 单元 */
#define D0_GPT_SIGNATURE      UINT64_C(0x5452415020494645)  /* "EFI PART" 小端 */
#define D0_GPT_REVISION       0x00010000u             /* UEFI 规范 1.0 */

/* 描述数组容量（= GPT 条目数组的最小条目数）。 */
#define D0_MAX_PARTITIONS     128u

/* GPT 表头字段偏移（92 B 头部内） */
#define D0_GPT_OFF_SIGNATURE        0u
#define D0_GPT_OFF_REVISION         8u
#define D0_GPT_OFF_HEADER_SIZE      12u
#define D0_GPT_OFF_HEADER_CRC       16u
#define D0_GPT_OFF_RESERVED         20u
#define D0_GPT_OFF_MY_LBA           24u
#define D0_GPT_OFF_ALT_LBA          32u
#define D0_GPT_OFF_FIRST_USABLE     40u
#define D0_GPT_OFF_LAST_USABLE      48u
#define D0_GPT_OFF_DISK_GUID        56u
#define D0_GPT_OFF_ENTRY_LBA        72u
#define D0_GPT_OFF_ENTRY_COUNT      80u
#define D0_GPT_OFF_ENTRY_SIZE       84u
#define D0_GPT_OFF_ENTRY_ARRAY_CRC  88u

/* GPT 条目字段偏移（128 B 条目内） */
#define D0_GPT_ENTRY_OFF_TYPE_GUID   0u
#define D0_GPT_ENTRY_OFF_UNIQUE_GUID 16u
#define D0_GPT_ENTRY_OFF_FIRST_LBA   32u
#define D0_GPT_ENTRY_OFF_LAST_LBA    40u
#define D0_GPT_ENTRY_OFF_ATTRS       48u
#define D0_GPT_ENTRY_OFF_NAME        56u

/* MBR 扇区内的偏移 */
#define D0_MBR_OFF_BOOT_CODE     0u
#define D0_MBR_OFF_DISK_SIG      440u
#define D0_MBR_OFF_RESERVED      444u
#define D0_MBR_OFF_ENTRIES       446u
#define D0_MBR_OFF_SIGNATURE     510u

/* MBR 条目内的偏移 */
#define D0_MBR_ENTRY_OFF_BOOT_FLAG 0u
#define D0_MBR_ENTRY_OFF_START_CHS 1u
#define D0_MBR_ENTRY_OFF_TYPE      4u
#define D0_MBR_ENTRY_OFF_END_CHS   5u
#define D0_MBR_ENTRY_OFF_START_LBA 8u
#define D0_MBR_ENTRY_OFF_COUNT     12u

/*
 * 备份表不一致：**复用** stfs.h 已有的错误码，本包**不新增错误码**
 * （新增属 API 仓 MINOR 变更，见包开发包 §2.1 / §8.4）。
 * 语义：主/备两侧都声称有效 ⇒ 盘上状态可疑，必须上报"需调用方裁定"，
 * **不得静默选边**（`AC-D0.10`；对照包 20 的 L4 恢复路径允许降级——那是恢复路径，
 * 本包是管理面）。
 */
#define D0_ERR_BACKUP_MISMATCH STFS_ERR_RECOVERY_REQUIRED

/* ==========================================================================
 * 2. 类型
 * ========================================================================== */

/* MBR 扇区（512 B）与条目（16 B）：按原始字节容器持有，保证往返逐字节相同。 */
typedef struct d0_mbr_sector {
    uint8_t bytes[D0_MBR_SECTOR_BYTES];
} STFS_ALIGN8 d0_mbr_sector_t;

typedef struct d0_mbr_entry {
    uint8_t bytes[D0_MBR_ENTRY_BYTES];
} STFS_ALIGN8 d0_mbr_entry_t;

/*
 * GPT 表头：92 B 原始字节容器。
 *
 * **刻意不加 `STFS_ALIGN8`**：92 不是 8 的倍数，加上 8 字节对齐会把 `sizeof`
 * 抬到 96，与 UEFI 规范不符。它也不是"跨 ABI 参数结构体"，而是**盘上字节的容器**
 * （字段访问一律走显式小端读写 + 偏移常量）。`AC-D0.29` 的 8 字节对齐要求
 * 适用于跨 ABI 的参数结构体（`d0_partition_t` / `d0_gpt_table_t` / …）。
 */
typedef struct d0_gpt_header {
    uint8_t bytes[D0_GPT_HEADER_BYTES];
} d0_gpt_header_t;

typedef struct d0_gpt_entry {
    uint8_t bytes[D0_GPT_ENTRY_BYTES];
} STFS_ALIGN8 d0_gpt_entry_t;

/*
 * 一个分区的**描述**（调用方视角）。
 *
 * 区间语义：**半开** `[start_lba, start_lba + count)`——相邻分区
 * （前者末尾 == 后者起始）**不算重叠**（`AC-D0.20` 的负对照专打这里）。
 */
typedef struct d0_partition {
    uint64_t start_lba;                     /* 起始 LBA（含） */
    uint64_t count;                         /* 扇区数（> 0） */
    uint8_t  type_guid[D0_GUID_BYTES];      /* GPT 类型 GUID（**显示序**；MBR 时忽略） */
    uint8_t  unique_guid[D0_GUID_BYTES];    /* GPT 分区唯一 GUID（**显示序**；MBR 时忽略） */
    uint64_t attrs;                         /* GPT 属性位；MBR 恒 0 */
    uint8_t  type_byte;                     /* MBR 类型字节（**调用方传入**，AC-D0.16） */
    uint8_t  bootable;                      /* MBR：可引导标志 */
    uint8_t  present;                        /* 该槽是否有分区 */
    uint8_t  start_chs[3];                  /* MBR 起始 CHS：原样保留（D0 **不生成** CHS） */
    uint8_t  end_chs[3];                    /* MBR 结束 CHS：同上 */
    uint16_t name[D0_GPT_NAME_CHARS];       /* GPT 名称（UTF-16 单元，盘上按小端写） */
} STFS_ALIGN8 d0_partition_t;

/* MBR 表：4 个固定槽位 + 扇区前缀（引导代码 / 磁盘签名 / 保留），保证往返逐字节相同。 */
typedef struct d0_mbr_table {
    d0_partition_t parts[D0_MBR_MAX_PRIMARY];
    uint8_t  boot_code[440];
    uint8_t  disk_signature[4];
    uint8_t  reserved[2];
    uint32_t count;                         /* 有效分区数（type_byte != 0 的槽位数） */
} STFS_ALIGN8 d0_mbr_table_t;

/* GPT 生成的几何入参（盘总 LBA 与磁盘 GUID；磁盘 GUID 为**显示序**）。
 *
 * `block_bytes`（**加性**，4Kn 修正）：设备自述逻辑块大小（字节）。
 *   · `0` ⇒ `STFS_ST_SECTOR_BYTES`（512）—— 既有调用方**零改动**，512 路径逐字节不变；
 *   · `> 512` ⇒ `total_lbas` 的单位随之变成**设备逻辑块**（4Kn 上 LBA1 = 字节 4096），
 *     且表头里的 `MyLBA/AlternateLBA/PartitionEntryLBA/FirstUsable/LastUsable`
 *     全部按设备块表达（摆位推导仍只在 `d0_geometry.c` 一处）。
 * 调用方**必须**填实测值（宿主探询 BLKSSZGET / UEFI BlockSize）；**不许**假定 512。 */
typedef struct d0_gpt_geom {
    uint64_t total_lbas;
    uint8_t  disk_guid[D0_GUID_BYTES];
    uint32_t block_bytes;                   /* 设备逻辑块大小；0 = FS 扇区（512） */
} STFS_ALIGN8 d0_gpt_geom_t;

/* GPT 表（主表头 + 备份表头 + 两套条目数组的原始字节）。 */
typedef struct d0_gpt_table {
    d0_gpt_header_t primary;
    d0_gpt_header_t backup;
    d0_gpt_entry_t  entries[D0_MAX_PARTITIONS];
    d0_gpt_entry_t  backup_entries[D0_MAX_PARTITIONS];
    uint32_t entry_count;
    uint64_t primary_entry_lba;
    uint64_t backup_entry_lba;
    uint64_t backup_header_lba;
    uint64_t disk_last_lba;
} STFS_ALIGN8 d0_gpt_table_t;

/* 盘上的分区表种类（`AC-D0.13`：存在合法 GPT ⇒ 优先按 GPT 解析）。 */
typedef enum d0_table_kind {
    D0_TABLE_NONE = 0,
    D0_TABLE_MBR  = 1,
    D0_TABLE_GPT  = 2
} d0_table_kind_t;

/* 尺寸锁（`AC-D0.28`：编译期，禁止运行期）。 */
STFS_STATIC_ASSERT(sizeof(d0_mbr_sector_t) == 512u, "MBR 扇区必须为 512 字节");
STFS_STATIC_ASSERT(sizeof(d0_mbr_entry_t) == 16u, "MBR 条目必须为 16 字节");
STFS_STATIC_ASSERT(sizeof(d0_gpt_header_t) == 92u, "GPT 表头必须为 92 字节");
STFS_STATIC_ASSERT(sizeof(d0_gpt_entry_t) == 128u, "GPT 条目必须为 128 字节");
STFS_STATIC_ASSERT(D0_GPT_ENTRY_ARRAY_MIN_BYTES == 16384u, "GPT 条目数组最小 16 KiB");

/* ==========================================================================
 * 3. MBR
 * ========================================================================== */

/** MBR 签名（`0x55AA` @ 510）是否在场。长度不足或指针为空一律返回 0。 */
int32_t d0_mbr_signature_ok(const uint8_t *buf, size_t len);

/**
 * 解析 MBR（512 B）。
 *
 * 错误（**不猜、不返回"0 个分区"**，`AC-D0.7`）：
 *   · 指针为空 ⇒ `STFS_ERR_INVALID_ARG`
 *   · 长度 < 512 ⇒ `STFS_ERR_BUFFER_TOO_SMALL`
 *   · 签名不是 `0x55AA` ⇒ `STFS_ERR_CORRUPT`
 *   · 某条目"起始 LBA + 扇区数"在 32 位 LBA 域内回绕（末 LBA > 0xFFFFFFFF）
 *     ⇒ `STFS_ERR_INVALID_ARG`
 *
 * 全零条目（空分区表）**不是错误**：解析为 `count == 0`（`AC-D0.6` 的负对照）。
 */
stfs_status_t d0_mbr_parse(const uint8_t *buf, size_t len, d0_mbr_table_t *out);

/** 生成 MBR（512 B，逐字节可往返，`AC-D0.6`）。`cap` 必须是容量（≥ 512）。 */
stfs_status_t d0_mbr_generate(const d0_mbr_table_t *t, uint8_t *buf, size_t cap);

/**
 * 追加一个主分区到第一个空槽。**4 主分区上限**：已有 4 个 ⇒
 * `STFS_ERR_NOT_SUPPORTED`（`AC-D0.11`）；恰好 4 个成功。
 */
stfs_status_t d0_mbr_add_partition(d0_mbr_table_t *t, const d0_partition_t *p,
                                   uint32_t *out_slot);

/** 有效分区数。 */
uint32_t d0_mbr_partition_count(const d0_mbr_table_t *t);

/** 该 MBR 是否含 GPT 保护分区（`0xEE`）。 */
int32_t d0_mbr_is_protective(const d0_mbr_table_t *t);

/* ==========================================================================
 * 4. GPT
 * ========================================================================== */

/** GPT 表头签名（`"EFI PART"`）是否在场。 */
int32_t d0_gpt_signature_ok(const uint8_t *header, size_t len);

/**
 * 生成 GPT：主表头 + 主条目数组 + 备份条目数组 + 备份表头。
 *
 * 摆位由 `d0_geometry_gpt_layout()` **单点**推导（本函数不重写公式）。
 * 条目标识一律来自 `parts[i]`（显示序 ⇒ 盘上序的转换在 `d0_guid.c`）。
 * `count > D0_GPT_ENTRY_MIN` 或盘太小 ⇒ `STFS_ERR_NO_SPACE`。
 */
stfs_status_t d0_gpt_generate(const d0_partition_t *parts, uint32_t count,
                              const d0_gpt_geom_t *geom, d0_gpt_table_t *out);

/**
 * 解析 GPT（主/备两侧都必须在场）。
 *
 * 错误（各自**可区分**，`AC-D0.9` / `AC-D0.10`）：
 *   · 签名非 `"EFI PART"` ⇒ `STFS_ERR_NOT_SUPPORTED`
 *   · 长度不足（表头 < 92 / 条目数组 < 声明长度）⇒ `STFS_ERR_BUFFER_TOO_SMALL`
 *   · 表头 CRC32C 不符 / `HeaderSize` 非 92 ⇒ `STFS_ERR_CORRUPT`
 *   · 条目数组 CRC32C 不符 ⇒ `STFS_ERR_INTEGRITY_UNCERTAIN`
 *   · 条目尺寸非 128 / 条目数为 0 或超上限 ⇒ `STFS_ERR_INVALID_ARG`
 *   · 备份表缺失（`bh == NULL` 或 `bh_len == 0`）⇒ `STFS_ERR_NOT_FOUND`
 *     （**不静默用主表**，`AC-D0.8`）
 *   · 主/备不一致 ⇒ `D0_ERR_BACKUP_MISMATCH`（`AC-D0.10`）
 */
stfs_status_t d0_gpt_parse(const uint8_t *primary_header, size_t ph_len,
                           const uint8_t *primary_entries, size_t pe_len,
                           const uint8_t *backup_header, size_t bh_len,
                           const uint8_t *backup_entries, size_t be_len,
                           d0_gpt_table_t *out);

/** 从 GPT 表取出分区描述（GUID 还原为**显示序**）。`out` 容量须 ≥ `cap`。 */
stfs_status_t d0_gpt_get_partitions(const d0_gpt_table_t *t, d0_partition_t *out,
                                    uint32_t cap, uint32_t *out_count);

/** 校验主/备互为镜像；不一致返回 `D0_ERR_BACKUP_MISMATCH`。 */
stfs_status_t d0_gpt_verify_mirror(const d0_gpt_table_t *t);

/* ==========================================================================
 * 5. 盘级判定
 * ========================================================================== */

/**
 * 判定 LBA0 / LBA1 上是什么表（**GPT 优先**，`AC-D0.13`）：
 *   · LBA1 有合法 `"EFI PART"` ⇒ `D0_TABLE_GPT`（保护性 MBR 不作为用户分区上报）；
 *   · 否则必须是合法 MBR ⇒ `D0_TABLE_MBR`；
 *   · "有 `0xEE` 保护分区却没有 GPT 签名" ⇒ `STFS_ERR_CORRUPT`（畸形盘，
 *     **不得**退化成把 `0xEE` 当普通分区上报）。
 */
stfs_status_t d0_disk_classify(const uint8_t *lba0, size_t lba0_len,
                               const uint8_t *lba1, size_t lba1_len,
                               d0_table_kind_t *kind);

#ifdef __cplusplus
}
#endif

#endif /* STFS_D0_PART_TABLE_H */
