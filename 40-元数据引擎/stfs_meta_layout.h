/*
 * stfs_meta_layout.h — StFS 开发包 40（元数据引擎）磁盘格式：v2 追加部分
 * ============================================================================
 *
 * 归属：开发包 `40-元数据引擎`。
 *
 * 地位（与包 20 / 包 30 的分工，见 meta 仓 README 的"三仓分工"）：
 *   - `stfs.h`（API 仓）是对外 C ABI 的单一事实源，本文件**不重复**其任何定义；
 *   - 分区固定偏移与**总账 v1 前缀**（104 B `stfs_disk_ledger_t`，B7 后）由包 20 的
 *     `stfs_disk_layout.h` 定义并冻结，本文件**只引用、不复制**；
 *   - 本文件定义总账的 **v2 尾部追加**（`stfs_meta_ledger_ext_t`，落在总账区内
 *     第 1 个扇区）与**元数据对象**（落在数据区的簇载荷空间）。
 *
 * 为什么总账扩展是"同区、下一扇区"而不是"接在 104 B 后面的同结构体尾部"：
 *   包 20 的 v1 前缀 CRC32C 覆盖 `[0, 100)`（`offsetof(crc32c)`，B7 后；见 `stfs_disk_layout.h:209`/`:257`），**冻结不可改**；
 *   若把新字段追加在同一结构体尾部，它们**不被任何校验和覆盖**——一个静默失守的
 *   校验盲区。故扩展自成一记录：自带魔数、版本、自描述尺寸与独立 CRC32C，
 *   与 v1 前缀靠 `txn_id` / `cluster_size` / `root_log_cluster` **交叉校验**绑定。
 *   这是"只能靠 version + 尾部追加"（开发包 40 关键设计点 1）在总账区（512 扇区，
 *   只用了第 0 扇区）内的落法。
 *
 * 一致性锚点（本包最容易出错处之一）：
 *   两份记录各自 CRC 自洽，**不代表它们属于同一次提交**。故扩展带 `txn_id`、
 *   `cluster_size`、`root_log_cluster` 三个交叉字段：与 v1 前缀逐项相符才被采信。
 *   半写窗口（v1 已写、扩展未写，或反之）因此可被机械识别，而不是"看起来有效"。
 *
 * 单位与端序：与包 20 / 30 一致——LBA = 512 B 扇区、相对分区起始；簇号 = 簇；
 *   全部小端；v1 只支持小端宿主（大端明确 `STFS_ERR_NOT_SUPPORTED`，绝不静默错读）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_META_LAYOUT_H
#define STFS_META_LAYOUT_H

#include "stfs.h"
#include "stfs_disk_layout.h"       /* 包 20：总账 v1 前缀、引导表、固定偏移 */
#include "stfs_storage_layout.h"    /* 包 30：簇头、簇大小档位、STFS_ST_SECTOR_BYTES */

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 格式版本与魔数
 * ========================================================================== */

/**
 * 本包定义的磁盘格式版本。
 *
 * v1 = 初版（总账扩展 + 元数据对象 + 主体/快照/子卷表）。
 * 与包 20 的 `STFS_DISK_FORMAT_VERSION`、包 30 的 `STFS_STORAGE_FORMAT_VERSION`
 * 同属"盘上格式家族"，**各自独立演进**（各包只管自己追加的部分）。
 */
/*
 * v5（2026-12-20，task-226）：总账扩展**尾追加**已用簇位图快照指针（used_bitmap_cluster/clusters）。
 * 版本纪律（按 2026-12-16 兼容政策 · 阶段一「最后窗口」）：
 *   · 只认当前版本（v5）；旧卷（v3/v4：struct_size 248 / 264）**如实拒挂**
 *     —— led_parse_ext() 返回 STFS_ERR_VERSION_MISMATCH（分类码），不静默只读降级、不判 CORRUPT；
 *   · 尾追加、加性：v4 及更早的字段偏移/大小**一个字节都不动**；新增字段只在 264 之后，
 *     由第二个 CRC（crc32c_tail，覆盖 [0, offsetof(crc32c_tail))）独立保护；
 *   · v3 的读闸门（规范化成 0）随本版**退场**：旧卷不再被读成没有某张表。
 */
#define STFS_META_FORMAT_VERSION 5u   /* v5：+已用簇位图快照指针（尾追加，crc32c_tail 保护） */
/** v4 的总账扩展记录字节数（仅文档口径：v5 解析器不读旧版本字节，直接 VERSION_MISMATCH）。 */
#define STFS_META_LEDGER_EXT_V4_BYTES 264u
/** 对象身份 ID 起始值（0 = root/无效保留，ID 从 1 起单调分配）。 */
#define STFS_META_OBJ_ID_FIRST 1u

/** 总账扩展记录的魔数 "STFSMET1"（小端）。 */
#define STFS_META_LEDGER_EXT_MAGIC UINT64_C(0x3154454D53465453)
/** 元数据对象头的魔数 "STFSMOBJ"（小端）。 */
#define STFS_META_OBJECT_MAGIC     UINT64_C(0x4A424F4D53465453)
/** 元数据表容器的魔数 "STFSTAB1"（小端）。 */
#define STFS_META_TABLE_MAGIC      UINT64_C(0x3142415453465453)

/* ==========================================================================
 * 2. 总账区布局（相对总账区起始 LBA 的扇区偏移）
 * ========================================================================== */

/** 总账扩展记录所在的扇区偏移（总账区第 1 扇区；第 0 扇区是 v1 前缀）。 */
#define STFS_META_LEDGER_EXT_SECTOR_OFFSET 1u
/**
 * 扩展记录的双缓冲槽数（占总账区第 1、2 扇区）。
 *
 * **为什么需要两个槽**：扩展的 CRC32C 只保护自己，无法与 v1 前缀构成一次原子写。
 * 单槽时"扩展已写、v1 未写"会把旧扩展覆盖掉，回滚所需的旧表指针随之丢失；
 * 两个槽让旧扩展始终还在——装载端按"与 v1 的 txn_id 相符"挑槽，
 * 半写窗口因此**自动回滚**，不需要任何恢复代码（总账区 512 扇区，代价可忽略）。
 */
#define STFS_META_LEDGER_EXT_SLOTS 2u
/** 总账扩展记录的字节数（= sizeof(stfs_meta_ledger_ext_t)；记录独占一扇区）。 */
#define STFS_META_LEDGER_EXT_BYTES 288u   /* v5：v4 的 264 + 尾追加 16 B + crc32c_tail/reserved2 */
/** 卷标字节上限（UTF-8，NUL 终止；与 `stfs_volume_info_t::label` 一致）。 */
#define STFS_META_LABEL_BYTES 64u
/** 快照/子卷名的字节上限（定长字段，UTF-8，NUL 填充；**字节**域不是字符域）。
 *
 * 为什么是 255 而不是 765：这两个名字住在**定长表条目**里（16 条/簇载荷 4088 B）。
 * 766 B 的条目会把容量压到 4 条/簇（16×832 > 4088），255 B 时条目 320/312 B，
 * 容量 12 条仍≤4088（12×320+表头 24=3864）⇒ 取 255 字节。 */
#define STFS_META_NAME_BYTES 255u
/** 目录项名字的字节上限 = 255 个 UTF-16 字符的最坏 UTF-8 展开（3 B/字符）。 */
#define STFS_META_DIRENT_NAME_BYTES 765u

/* 量化常量（与 10-公共约定 §3 一致，编译期钉住，避免各处各写一个字面量）。 */

/** 日志区总量上限比例：分区容量的 1%（万分比整数，10-公共约定 §2 禁浮点）。 */
#define STFS_META_JOURNAL_LIMIT_PERMYRIAD 100u
/** 万分比基数。 */
#define STFS_META_PERMYRIAD_BASE 10000u
/** 检查点间隔下限 / 上限（秒）——时间侧的另一条触发线（判定在本包、执行在包 50）。 */
#define STFS_META_CHECKPOINT_MIN_SECONDS 1800u
#define STFS_META_CHECKPOINT_MAX_SECONDS 3600u

/**
 * 总账 v2 扩展记录（240 B，落在总账区第 1 扇区）。
 *
 * 字段分工：
 *   - 交叉校验三件套：`txn_id` / `cluster_size` / `root_log_cluster`（必须与
 *     同一次提交写入的 v1 前缀逐项相符）；
 *   - 元数据表指针：主体表 / 快照表 / 子卷表（各自是一个 `STFS_META_OBJ_*` 对象）；
 *   - 卷标识：`fs_type_guid`（分区标识，10-公共约定 §3）、`uuid`（卷身份）、`label`；
 *   - 计数与策略：快照/子卷计数、日志量上限比例、引导阶段。
 *
 * **为什么扩展里没有"数据区几何"**：簇空间只有**一份**推导，即包 30 的
 *   `stfs_st_geometry_default()`（数据区 67393 起、绕开分区中部副总账区、
 *   位图贴分区尾）。冻结的总账 v1 里没有"数据区起始"字段，v1 的事实约定就是
 *   40/70 **都按那一份推导**解释总账里的簇号（`checkpoint_cluster` /
 *   `root_log_cluster` / `crossfile_start_cluster`）。若本包在自己的扩展里再放一份
 *   段表，就出现了第二个权威——那正是包 30 README R-1 要避免的"40/70 各说各话"；
 *   要按卷配置数据区起点，属**格式 v2 议题**（需在 API/账本层补字段），
 *   不在 40/70 各自发明。
 */
typedef struct stfs_meta_ledger_ext {
    uint64_t magic;                   /* = STFS_META_LEDGER_EXT_MAGIC */
    uint32_t struct_size;             /* = 288（v5；含 next_obj_id + 引用计数表指针 + 尾追加字段） */
    uint32_t version;                 /* = STFS_META_FORMAT_VERSION */
    stfs_txn_id_t txn_id;             /* 交叉校验：当前全局事务 ID */
    /* --- B7：簇号一律 u64，集中排在记录前部 ⇒ 记录内**零隐式填充** --- */
    stfs_cluster_t root_log_cluster;        /* 交叉校验：根文件夹日志区（簇号） */
    stfs_cluster_t subject_table_cluster;   /* 主体表对象首簇；0 = 尚未建立 */
    stfs_cluster_t snapshot_table_cluster;  /* 快照表对象首簇；0 = 尚未建立 */
    stfs_cluster_t subvol_table_cluster;    /* 子卷表对象首簇；0 = 尚未建立 */
    uint64_t vol_attrs;               /* STFS_VOLATTR_*（挂载时探测得出的权威副本） */
    uint64_t features;                /* 当前生效的 STFS_FEATURE_* */
    uint64_t features_ignored;        /* 请求但被忽略的位（纪律三：降级必须可见） */
    uint64_t created_ns;              /* 卷创建时间（纳秒，Unix epoch） */
    uint64_t epoch;                   /* 总账提交代次（每次提交 +1） */
    uint8_t  fs_type_guid[16];        /* 分区标识 GUID（**显示序**，即 GUID 字符串书写序；
                                       * **不是** GPT 盘上序 —— UEFI 的 EFI_GUID 前 3 字段小端，
                                       * 写分区表时须转换，唯一实现点归 D0，见 10-公共约定 §16.5） */
    uint8_t  uuid[16];                /* 卷身份 UUID */
    char     label[STFS_META_LABEL_BYTES]; /* UTF-8，NUL 终止 */
    /* --- u32 尾部：尺寸 / 计数 / 保留 --- */
    uint32_t cluster_size;            /* 交叉校验：簇大小 */
    uint32_t subject_table_clusters;  /* 主体表对象簇数 */
    uint32_t snapshot_table_clusters;
    uint32_t subvol_table_clusters;
    uint32_t snapshot_count;          /* 快照计数（权威在总账） */
    uint32_t subvol_count;            /* 子卷计数（权威在总账） */
    uint32_t boot_stage;              /* stfs_boot_stage_t */
    uint32_t journal_limit_permyriad; /* 日志量上限（万分比；0 → 取默认 100） */
    /** v3：下一个可分配的**对象身份 ID**（FILE/FOLDER_LOG 的 `subject.a`）。
     * 单调只增、永不回退/复用；0 或 < `STFS_META_OBJ_ID_FIRST` 视为损坏。
     * 位于 CRC 覆盖区 `[0, offsetof(crc32c))` 内 ⇒ 与创建同一次 ledger 原子提交。 */
    uint64_t next_obj_id;
    /* --- v4（F1.1b）：引用计数表（盘上 side table）的根索引指针 --- */
    stfs_cluster_t refcount_table_cluster;  /* 根索引对象首簇；0 = 未建立 */
    uint32_t refcount_table_clusters;       /* 根索引对象簇数（与首簇同 0 同非 0） */
    uint32_t refcount_reserved0;            /* 必须为 0（v4 新增；纳入 CRC） */
    uint32_t format_flags;            /* 保留（必须为 0；未来以位域追加） */
    uint32_t reserved0;               /* 必须为 0 */
    uint32_t crc32c;                  /* 覆盖 [0, offsetof(crc32c)) = [0, 240)；含 next_obj_id */
    uint32_t reserved1;               /* 必须为 0（补齐 8 字节对齐，纳入不覆盖区） */
    /* --- v5（task-226）：已用簇位图快照指针 —— 尾追加（v4 字段偏移/大小逐字节不动）--- */
    stfs_cluster_t used_bitmap_cluster;  /* 位图对象首簇；0 = 未建立 */
    uint32_t used_bitmap_clusters;        /* 位图对象簇数（与首簇同 0 同非 0，≤ 单对象上限） */
    uint32_t used_bitmap_reserved0;       /* 必须为 0 */
    uint32_t crc32c_tail;                 /* 覆盖 [0, offsetof(crc32c_tail)) = [0, 280)（含新字段） */
    uint32_t reserved2;                   /* 必须为 0 */
} STFS_ALIGN8 stfs_meta_ledger_ext_t;

/* ==========================================================================
 * 3. 元数据对象（数据区簇载荷空间）
 *
 *    对象内容 = 首簇载荷的 [头 72 B][载荷…] 连续跨簇：
 *
 *      簇 i 载荷（payload_bytes = cluster_size − 8，簇头 CRC 由包 30 维护）
 *      ┌────────────┬────────────┬────────────┐
 *      │ 对象头 72B │  载荷 …    │   载荷 …   │
 *      └────────────┴────────────┴────────────┘
 *
 *    为什么对象的簇必须是**连续区间**：对象头不携带簇链（否则头要变长、且链本身
 *    也要 CoW）；连续区间让"对象 = 起始簇 + 簇数"，也顺带满足机械盘的顺序落盘取向。
 *    分配器（包 70）必须给出连续区间，本包在 `alloc_clusters` 回调里明确要求。
 *
 *    校验分工（分层，不重复）：
 *      - **载荷**（含表内容）由包 30 的**每簇簇头 CRC32C** 覆盖（INV-4：只搬簇、
 *        算/验簇头校验和）；
 *      - **对象头**由本字段 `crc32c` 覆盖 `[0, 68)`，用于识别头撕裂/错对象/串版本。
 *    两者合起来覆盖整个对象：头靠本包、载荷靠包 30，各管一段，没有校验盲区。
 * ========================================================================== */

/** 元数据对象头字节数（= sizeof(stfs_meta_object_head_t)）。 */
#define STFS_META_OBJECT_HEAD_BYTES 72u
/**
 * 单个元数据对象的簇数（**一期临时闸门 = 债务 D-4，不是设计上限**）。
 *
 * ★ **定性（人类裁定 2026-11-12，裁定 5）**：128 **不是设计上限**，是**一期实现的临时闸门**。
 *   依据《原始设计语言》六：「有关块的一切都做了解限制」「块是纯自适应大小」
 *   「不只是文件块大小适应，**数量也有破锁适应**」——设计要的是无上限。
 *   ⇒ 登记为 **债务 D-4：临时闸门，B4 之前必须拆除**；到期未拆 ⇒ **门禁红**（不是"记一笔"）。
 *   ⚠️ **禁止**在任何文档/注释里把它表述为「设计上限」或「与卷容量同量级」——
 *   前者直接违反第六节，后者是原裁定里对**防呆上限**的要求（口径不同，别混用）。
 *   实际形态：主体表已由 **C-46 分片链**绕过本上限（见 §4.1）；剩下的硬依赖见
 *   `cow.c` 的对象读/写/转换路径与 `ledger.c` 的表簇数校验。
 *
 * **2026-09-28 容量批次：由 2 提到 128。**
 * 原因：原先"元数据表 = 单簇对象"把**整卷主体数**钉死在 `STFS_META_SUBJECT_CAPACITY`
 * （实测第 31 个对象即 `NO_SPACE`），而目录载荷也被同一个上限夹住（单目录 4 条）。
 * 抬到 128 后，**满容量主体表**（48 B 容器头 + 4096 × `STFS_META_SUBJECT_ENTRY_BYTES`(128) = 524 336 B 载荷）
 * 需要 129 簇 ⇒ **超越本上限**（现存形态已改为 C-46 分片，见下文 §4.1）；
 * **不需要**给对象头加簇链（对象格式仍是"起始簇 + 簇数"，与 README §4.2 一致）。
 *
 * 代价（如实说清）：内存公式 `STFS_META_OBJ_SCRATCH_BYTES` / `STFS_META_STAGE_BYTES`
 * 随本常量线性增长；**它们只与"单对象字节上限"同量级，与簇大小无关**
 * （4 KiB 簇：对象读缓冲 523 264 B、暂存区 2 616 320 B）。
 */
#define STFS_META_OBJECT_MAX_CLUSTERS 128u
/* ==========================================================================
 * 8. 卷头 owner 租约（多进程 L2「一写多读」）—— **布局现在就定死**（L3 预留）
 * ==========================================================================
 * 人类裁定 2026-11-12（裁定 8）：L1（同实例多进程）归驱动；**L2（盘上 owner 租约 ⇒ 一写多读）归 40**；
 * L3（多写者并发）一期排除，但**卷头 owner/lease 字段的布局现在定死（含 `epoch`）**，
 * 二期只加协议、不改盘上布局。
 *
 * 位置：总账区内**第 4 个扇区**（0 = v1 前缀，1..2 = 两个扩展槽，3 未用）——
 * 用独立扇区而不是扩展记录尾部的空闲字节，原因：`led_build_ext()` 每次提交都会
 * `memset(sec, 0, 512)` 再写扩展记录 ⇒ 尾部字节会被每次提交抹掉（这是本轮实测发现的坑）。
 *
 * 语义（一写多读）：
 *   · **读路径零改动**：只读挂载不读也不写租约；
 *   · 读写挂载做一次 **CAS**：owner 非 0 且未过期且不是我 ⇒ 拒绝（可区分的错误码，不是权限类）；
 *   · 租约带过期时间 ⇒ 崩溃后自动可抢；`epoch` 单调 +1，用于判定"谁更新"；
 *   · 卸载时把 owner 清零，**epoch 保留**（保证单调，不被回退）。
 */
#define STFS_META_LEASE_LBA_OFFSET   4u    /* 相对总账区起始 LBA 的扇区号 */
#define STFS_META_LEASE_OWNER_BYTES  16u
#define STFS_META_LEASE_MAGIC  UINT64_C(0x4D53454C53544653) /* "STFSLEMS" LE */
typedef struct stfs_meta_lease_block {
    uint64_t magic;         /* = STFS_META_LEASE_MAGIC */
    uint32_t struct_size;   /* = sizeof(stfs_meta_lease_block_t) = 56 */
    uint32_t version;       /* = STFS_META_FORMAT_VERSION */
    uint8_t  owner[STFS_META_LEASE_OWNER_BYTES]; /* 全 0 = 无租约 */
    uint64_t epoch;         /* 每次获取 +1（单调；L3 只加语义不改布局） */
    uint64_t expires_ns;    /* 同机相对时刻；now >= 它 ⇒ 可抢 */
    uint32_t crc32c;        /* 覆盖 [0, offsetof(crc32c)) = [0, 48) */
    uint32_t reserved0;     /* 必须为 0 */
} STFS_ALIGN8 stfs_meta_lease_block_t;
STFS_STATIC_ASSERT(sizeof(stfs_meta_lease_block_t) == 56,
                   "租约块必须为 56 字节（布局定死，L3 只加协议不改布局）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_lease_block_t, owner) == 16,
                   "租约块 owner 偏移必须为 16");
STFS_STATIC_ASSERT(offsetof(stfs_meta_lease_block_t, epoch) == 32,
                   "租约块 epoch 偏移必须为 32");
STFS_STATIC_ASSERT(offsetof(stfs_meta_lease_block_t, expires_ns) == 40,
                   "租约块 expires_ns 偏移必须为 40");
STFS_STATIC_ASSERT(offsetof(stfs_meta_lease_block_t, crc32c) == 48,
                   "租约块 crc32c 偏移必须为 48（覆盖 [0,48)）");

/** 元数据对象的用途分类（对象头 `kind`）。 */
#define STFS_META_OBJ_SUBJECT_TABLE  1u /* 责任主体表 */
#define STFS_META_OBJ_SNAPSHOT_TABLE 2u /* 快照表 */
#define STFS_META_OBJ_SUBVOL_TABLE   3u /* 子卷表 */
#define STFS_META_OBJ_FOLDER_LOG     4u /* 文件夹日志区（目录内容；由 70/90 填充语义） */
#define STFS_META_OBJ_FILE           5u /* 文件元数据 / 簇映射 */
#define STFS_META_OBJ_PACK           6u /* 小文件成员容器（B2：32 连续簇 = 128 KiB） */
#define STFS_META_OBJ_REFCOUNT_TABLE 7u /* 引用计数表（v4：根索引 + 分片；载荷见 §9） */
#define STFS_META_OBJ_USED_BITMAP    8u /* 已用簇位图快照（v5；载荷见 §10） */
#define STFS_META_OBJ_USED_BITMAP_CHUNK 9u /* task-237：位图**分块**对象（chunked 布局；载荷 = 位图字节切片，无头，完整长度 = 该块应覆盖的字节数） */
#define STFS_META_OBJ_ATTR_BLOB     10u /* 2026-12-21 属性并集 v2 B 段：属性记录 v2 的 sd/xattr 变长 blob（载荷=原始字节；对象头 payload_len/crc32c 覆盖它；属性记录存 {cluster,bytes,crc32c} 引用） */
/** 对象头标志位（v1 恒 0；读取时忽略未知位——10-公共约定 §8）。 */
#define STFS_META_OBJ_FLAG_NONE 0u

typedef struct stfs_meta_object_head {
    uint64_t magic;         /* = STFS_META_OBJECT_MAGIC */
    uint32_t struct_size;   /* = 72 */
    uint32_t version;       /* = STFS_META_FORMAT_VERSION */
    uint32_t kind;          /* STFS_META_OBJ_* */
    uint32_t flags;         /* STFS_META_OBJ_FLAG_*（v1 恒 0） */
    uint64_t id;            /* 对象 ID（FileId / FolderId / 表实例号） */
    stfs_gen_t gen;         /* 对象世代（提交时 +1；0 为非法值） */
    uint64_t epoch;         /* CoW 代次：每次改写 +1；旧版本按引用情况回收 */
    uint32_t payload_len;   /* 载荷字节数（不含头） */
    uint32_t cluster_count; /* 本对象占用簇数（含首簇） */
    uint32_t owner_a;       /* 归属：主体 a 语义（如 FolderId / subvol id） */
    uint32_t owner_b;       /* 归属：主体 b 语义（如条目下标） */
    uint32_t reserved0;     /* 必须为 0 */
    uint32_t crc32c;        /* 覆盖 [0, offsetof(crc32c)) = [0, 68) */
} STFS_ALIGN8 stfs_meta_object_head_t;

/**
 * 元数据表容器头（位于对象载荷起始）。表内容 = 容器头 + 定长条目数组。
 *
 * 表容器自己不带 CRC32C：它整体是某个对象（`STFS_META_OBJ_*_TABLE`）的载荷，
 * 已由"对象头 CRC + 包 30 簇头 CRC"覆盖。再叠一层就是重复。
 */
typedef struct stfs_meta_table_head {
    uint64_t magic;         /* = STFS_META_TABLE_MAGIC */
    uint32_t struct_size;   /* = 48 */
    uint32_t version;       /* = STFS_META_FORMAT_VERSION */
    uint32_t kind;          /* STFS_META_OBJ_*_TABLE，必须与对象头 kind 一致 */
    uint32_t count;         /* 已用条目数 */
    /**
     * 条目容量：本表的**逻辑行数上限**（= 各表的 `STFS_META_*_CAPACITY` 常量，必须逐字相符）。
     *
     * 表对象载荷的落盘长度**不要求**等于 `capacity`：写入侧按 `count` 编码
     * （`payload_len = 48 + count × entry_bytes`，见 `cow.c::edit_build_mirror_objects`），
     * 读取侧接受 `48 + count × entry_bytes ≤ payload_len ≤ 48 + capacity × entry_bytes`
     * 且 `(payload_len − 48) % entry_bytes == 0`（`cow.c::stfs_meta_table_head_check`）。
     * 这样"表随对象数增长"只写**已用前缀**，而 `capacity` 仍是行数权威、仍能拦住篡改。
     */
    uint32_t capacity;
    uint32_t reserved0;     /* 必须为 0 */
    uint64_t epoch;         /* 表代次（每次改写 +1） */
    uint64_t next_id;       /* 下一个可分配的 ID（快照/子卷表用） */
} STFS_ALIGN8 stfs_meta_table_head_t;

/* ==========================================================================
 * 4. 责任主体表条目（40 B 主体标识 + 状态/对象指针 + 转换断点）
 * ========================================================================== */

/** 表容器头字节数（先于主体表几何定义：几何按簇载荷推导）。 */
#define STFS_META_TABLE_HEAD_BYTES 48u

/** 单条主体表条目字节数。 */
#define STFS_META_SUBJECT_ENTRY_BYTES 128u

/* ==========================================================================
 * 4.1 主体表：**盘上分片链 + 分片索引**（C-46；裁定《容量上限-彻底拆除》§2.1/§2.2）
 *
 * 为什么不再有"容量 = 某个定长条数"的常量：
 *   旧格式把整卷对象数钉死在 `STFS_META_SUBJECT_CAPACITY = 4096`（格式常量），
 *   而裁定（2026-09-29）要求上限**只能**由两个真实约束决定：
 *     ① 盘上剩余空间；② 调用方愿意提供的内存。此外不得人为设限。
 *
 * 本批的落法：
 *   盘上 —— 每个**数据分片**是一个 1 簇对象，容纳 `STFS_META_SUBJECT_SHARD_ROWS(payload)`
 *           行（4 KiB 簇 = 31 行；按簇载荷推导，故与服务端簇大小解耦）；
 *           分片首簇记在**根索引对象**里（`stfs_meta_subject_root_t`，1 簇可容纳
 *           `STFS_META_SUBJECT_INDEX_SLOTS(payload)` 个分片指针（除数 = `sizeof(stfs_cluster_t)`，B7 后 8 B）⇒ 4 KiB 簇 = 504 片
 *           = 约 1.56 万行；16 KiB 簇 = 2040 片 × 127 行 = 约 25.9 万行）。
 *   内存 —— 行镜像由**调用方提供**（`stfs_meta_context_t::subject_rows`；未提供时取
 *           暂存区的主体槽），因此"调用方给多少内存就能装多少行"。
 *   ⇒ 两个常量都消失：盘上是"分片数 × 每片行数"（都可增长），内存是调用方内存。
 *
 * ★**宿主契约（C-46 新增，必须照做）**：分片对象**只**由根索引可达——总账里只有
 *   `subject_table_cluster/clusters`（指向根索引），行镜像里也没有分片指针。因此
 *   **任何"从盘上元数据重建分配位图/水印"的宿主，都必须把
 *   `stfs_meta_subject_chain_t::slots[0 .. shard_count)` 的 `cluster` 一并算进"在用集"**。
 *   漏掉它们的后果不是"少回收"，而是**误发**：分配器会把仍在用的分片簇发给别的对象，
 *   而首片装满（4 KiB 簇 = **31 行** = (4088 − 72 对象头 − 48 容器头) ÷ 128 B 条目）之后其内容恒定
 *   ⇒ 不再是脏片 ⇒ **永不重写**（`subject.c` 的脏判据 = 内容 CRC 变化）⇒ 之后的任何挂载都会读到
 *   被覆盖的对象，表现为 `CORRUPT`（分类拒收，不静默——这是本实现刻意保留的"响亮失败"）。
 *   跨片点 = **第 32 个主体**（31 行/片 + 1），已由 `test/test_capacity.c` 的
 *   `test_cap_shard_boundary()` 机器钉住（`CAP_CHECK_EQ(r, STFS_META_SUBJECT_SHARD_ROWS(CAP_PAYLOAD), …)`）。
 *   ⚠ 本锚点**按符号**（函数名/宏名），不引行号 —— 行号会随容量用例扩缩漂（2026-12-15 修）。
 *   实测（2026-09-30，`tools/stfs_use`，**当时每片 33 行的旧宽度**）：写满 4 条目录项后 `watermark: next=41`
 *   恰等于分片 0 的簇号 ⇒ 第 5 条 / 第 34 个嵌套目录起 `CORRUPT`。
 *   **【B8 复算 2026-10-07】** 条目 120 B → **128 B**（B7 放宽簇号宽度）⇒ 每片 33 → **31 行**，
 *   旧测的"第 34 个"随之前移到"**第 32 个主体**"；`next=<分片首簇>` 的具体数值随卷布局而变
 *   （**不是常量**），故只留形态、不留数字。
 *
 * 每个分片**独立 CoW**：一次提交只重写"脏分片 + 根索引"，单次提交 I/O 与
 * **脏行数**同阶，而不再与整表行数同阶（这是 C-28「整表 CoW ⇒ O(N²)」的结构修复）。
 * ========================================================================== */

/** 每个数据分片最多容纳的行数（按簇载荷推导；不含对象头 72 B）。 */
#define STFS_META_SUBJECT_SHARD_ROWS(payload_bytes)                            \
    (((payload_bytes) > STFS_META_TABLE_HEAD_BYTES)                            \
         ? (((payload_bytes) - STFS_META_TABLE_HEAD_BYTES) /                   \
            STFS_META_SUBJECT_ENTRY_BYTES)                                     \
         : 0u)

/** 根索引对象可容纳的分片指针条数（容器头 48 B + total_rows/reserved 8 B）。 */
#define STFS_META_SUBJECT_INDEX_SLOTS(payload_bytes)                           \
    (((payload_bytes) > (STFS_META_TABLE_HEAD_BYTES + 8u))                     \
         ? (((payload_bytes) - STFS_META_TABLE_HEAD_BYTES - 8u) /               \
            sizeof(stfs_cluster_t))                                            \
         : 0u)

/**
 * 主体表对象的**角色**（记在对象头 `owner_a`）。
 *
 * 只有两种合法角色：`ROOT`（根索引对象）与 `SHARD`（分片对象）。
 * REV:2026-12-02-3 —— 原有 `NONE = v1 单对象整表（兼容读）` 一档**已撤**（人类 2026-12-02
 * 裁定：V1 兼容允许撤，全世界没有 V1 的盘存重要数据）⇒ 装载时角色不是 `ROOT` 的根对象
 * 按 **CORRUPT** 拒收，不再猜"它可能是旧整表"。
 */
#define STFS_META_SUBJECT_ROLE_ROOT  1u
#define STFS_META_SUBJECT_ROLE_SHARD 2u

/**
 * 主体表**根索引对象**载荷：容器头 + 全表行数 + 分片首簇数组。
 *
 * 回收记录（T8/reclaim 的"旧像可回收"）：把**上一版根索引**的（首簇，簇数）记在这里，
 * 下一次提交在分配新根之前归还宿主。分片各自的旧版本由提交路径的通用回收
 * （每个 edit 对象的 `old_cluster`）逐段归还，不需要多段表。
 *
 * B7：见 `stfs_meta_subject_root_t` —— 首簇与簇数改为两个字段直接承载，不再打包。
 */
/** 镜像缓冲里"行数组"之前的保留字节数 = 对象头 72 + 容器头 48。 */
#define STFS_META_SUBJECT_MIRROR_OFFSET                                        \
    (STFS_META_OBJECT_HEAD_BYTES + STFS_META_TABLE_HEAD_BYTES)
/** 容纳 `rows` 行所需的镜像缓冲字节数（含预留头）。 */
#define STFS_META_SUBJECT_MIRROR_BYTES(rows)                                   \
    (STFS_META_SUBJECT_MIRROR_OFFSET + (rows) * STFS_META_SUBJECT_ENTRY_BYTES)

/**
 * 主体表**空表**占用的对象簇数：根索引对象载荷 = 容器头 48 B + 8 B ⇒ 1 簇。
 * （数据分片按需出现；`subject_table_clusters` 记的是**根索引**的簇数。）
 */
#define STFS_META_SUBJECT_TABLE_CLUSTERS 1u

/**
 * 主体表条目。
 *
 * `subject.gen` 是**缓存一致性的唯一权威**（10-公共约定 §6）：校验是版本比较，
 * 因此失效通知幂等、可丢失、可乱序、可重放。`gen` 为 0 是非法值——新建主体
 * 首次登记即置 1，之后每次权威变更 +1。
 *
 * 转换四件套（冻结 → 预算制增量转换 → 完成时递增**目标**世代）：
 *   `state` / `next` / `cursor` / `dst_cluster`。
 *   `cursor` 是转换断点（已就位的**簇数**），支持中断续作；
 *   `dst_cluster` 记住本次转换的目标区间，否则中断后无法续作（那会变成"从头来"）。
 */
typedef struct stfs_meta_subject_entry {
    stfs_subject_t subject;   /* 40 B：kind / a / b / gen（缓存一致性权威粒度） */
    stfs_subject_t next;      /* 转换目标身份；a/b/gen 全 0 = 只能整体丢弃 */
    uint64_t cursor;          /* 转换断点：已就位的簇数 */
    uint32_t state;           /* stfs_subject_state_t */
    uint32_t obj_clusters;    /* 当前对象簇数（0 = 无对象） */
    stfs_cluster_t obj_cluster; /* 当前对象首簇（B7：u64 地址） */
    stfs_cluster_t dst_cluster; /* 转换目标对象首簇（B7：u64 地址） */
    uint32_t dst_clusters;    /* 转换目标对象簇数（0 = 无进行中的转换） */
    /**
     * 1 = 曾作为移交的**目标**实际接管（权威方已切、世代已递增）。
     * 为什么必须落盘：`stfs_subject_query_result_t::handed_over` 是"已实际移交"
     * 的判据，而"越半数是资格、完成才是执行"这两件事**必须能分开回答**——
     * 只看世代号分不出"移交完成"与"另有变更"。
     */
    uint32_t handed_over;
    /**
     * ★ R9（Lead 2026-11-13 裁定，格式语义变更）：**反向指针**（file_id → 目录项）。
     *
     * **仅当 `format_minor >= STFS_DISK_FORMAT_MINOR_REVERSE_PTR` 时有效**
     * （标记在总账的 `format_minor`，**不是**卷属性探测副本 —— 理由见 FREEZE §R9 与 RULINGS R9）。
     *
     * 为什么需要它：属性记录与 `attrs_slot` 只在**父目录载荷**里，主体表行原先只存文件自己的
     *   对象位置 ⇒ 按 `file_id` 查属性没有 O(1) 入口（`file_query` 因此一直阻塞）。
     *
     * **不许用 0 当「未知」**：根目录的 FolderId 就是 **0**，`attrs_slot = 0` 也是**合法槽号** ——
     *   用 0 当哨兵会与合法值撞车（与 `STFS_CLUSTER_NONE` 取全 1 是同一条纪律）。
     *   故「有没有这个指针」只由 `format_minor` 判，不由字段值判。
     *
     * 写入点：**唯一**一处（见 `file.c` 的 `file_row_set_reverse_ptr`），建文件/改名/移动都走它；
     *   改名或移动后**必须更新** —— 查到旧父目录是「看起来完全正常」的最坏错误。
     */
    uint32_t parent_folder_id;   /* 父目录 FolderId（0 = 根目录）；仅 minor >= 1 时有效 */
    uint32_t attrs_slot;         /* 本条目在父目录属性区的槽号（0 是合法槽）；仅 minor >= 1 时有效 */
} STFS_ALIGN8 stfs_meta_subject_entry_t;

/**
 * 主体表**根索引对象**载荷：容器头 + 全表行数 + 分片首簇数组。
 *
 * 回收记录（reclaim 的"旧像可回收"）：把**上一版根索引**的（首簇，簇数）记在这里，
 * 下一次提交在分配新根之前归还宿主。分片各自的旧版本由提交路径的通用回收
 * （每个 edit 对象的 `old_cluster`）逐段归还，不需要多段表。
 *
 * B7：首簇是 64 位地址而簇数另需 32 位，两者**再也塞不进一个 u64**（旧实现按
 * `(首簇 << 32) | 簇数` 打包，u64 地址下会静默丢掉高 32 位）。故拆成两个字段：
 * `head.next_id` = 首簇，`reserved0` = 簇数（0 表示无记录，且 ≤ OBJECT_MAX_CLUSTERS）。
 */
typedef struct stfs_meta_subject_root {
    stfs_meta_table_head_t head; /* count=分片数；capacity=索引槽数；next_id=死区记录 */
    uint32_t total_rows;         /* 全表已用行数（权威） */
    uint32_t reserved0;          /* B7：回收记录的**簇数**（0 = 无记录；配套 head.next_id = 首簇） */
    stfs_cluster_t shard[1];     /* 分片首簇（每片 1 簇，B7：u64）；实际长度 = head.capacity */
} STFS_ALIGN8 stfs_meta_subject_root_t;

/** 主体表**数据分片**载荷：容器头 + 本片行。 `head.count` = 本片已用行数。 */
typedef struct stfs_meta_subject_shard {
    stfs_meta_table_head_t head;       /* count=本片行数；capacity=每片行数 */
    stfs_meta_subject_entry_t rows[1]; /* 实际长度 = head.capacity */
} STFS_ALIGN8 stfs_meta_subject_shard_t;

/** 主体表分片索引槽：分片首簇 + 已提交内容的 CRC32C（内存态，用于定位脏分片）。 */
typedef struct stfs_meta_subject_slot {
    stfs_cluster_t cluster; /* 分片首簇（B7：u64；0 = 尚未落盘） */
    uint32_t crc32c;  /* 该分片已提交内容的 CRC32C */
} STFS_ALIGN8 stfs_meta_subject_slot_t;

/**
 * 主体表**分片链的运行时状态**（内存索引 + 标量；行镜像见 `stfs_meta_subject_table_t`）。
 *
 * - `slots[s]` = 第 s 个分片的当前首簇与内容校验码（每片恰好 1 簇）；
 * - 分片数恒等于 `ceil(总行数 / 每片行数)`（顺序填满，可由行数推导 ⇒ 可交叉校验）。
 *
 * REV:2026-12-02-3 原 `legacy`（= 1 表示盘上是 v1 单对象整表、只读）**已撤**：
 * 本格式只有"根索引 + 分片"这一种形态，v1 读路径随人类 2026-12-02 裁定一起退役。
 */
typedef struct stfs_meta_subject_chain {
    stfs_meta_subject_slot_t *slots; /* 分片索引（内存，调用方内存的一部分） */
    uint32_t  slots_capacity;        /* 索引槽数（= 缓冲尾部字节 / sizeof(stfs_meta_subject_slot_t)） */
    uint32_t  shard_count;           /* 已落盘的分片数 */
    stfs_cluster_t cluster;          /* 当前根索引对象首簇（B7：u64；0 = 尚未落盘） */
    uint32_t  clusters;              /* 当前根索引对象簇数 */
    uint32_t  reserved0;
} STFS_ALIGN8 stfs_meta_subject_chain_t;

/**
 * 主体表**内存镜像**（B1：镜像外置）。
 *
 * `entries` 是**指针**而非内嵌定长数组：行内存由调用方给（默认取暂存区主体槽）。
 * 镜像缓冲的布局 = `[对象头 72 B 预留][容器头 48 B][行…]`，于是
 * **同一个缓冲既是读镜像、又是 CoW 对象的内容缓冲**（`object_build` 就地组装，
 * 载荷指针 = entries − 48，内容基址 = entries − 120）。
 */
typedef struct stfs_meta_subject_table {
    stfs_meta_table_head_t head;        /* 镜像容器头（capacity = 调用方行缓冲行数） */
    stfs_meta_subject_entry_t *entries; /* 行镜像（调用方内存；不再内嵌定长） */
    uint32_t rows_capacity;             /* entries 可容纳的行数 */
    uint32_t reserved0;                 /* 必须为 0（占位） */
} STFS_ALIGN8 stfs_meta_subject_table_t;

/* ==========================================================================
 * 5. 快照表 / 子卷表条目
 * ========================================================================== */

/** 快照表容量（16 条 = 1536 B，连同容器头 1584 B ≤ 单簇载荷）。 */
#define STFS_META_SNAPSHOT_CAPACITY 16u   /* 名字 255 B ⇒ 条目 320 B；16×320+48=5168 ≤ 2×4088（2 簇对象，复用既有多簇 object core） */
/** 单条快照表条目字节数。 */
#define STFS_META_SNAPSHOT_ENTRY_BYTES 320u
/** 子卷表容量（16 条 = 1408 B，连同容器头 1456 B ≤ 单簇载荷）。 */
#define STFS_META_SUBVOL_CAPACITY 16u     /* 名字 255 B ⇒ 条目 312 B；16×312+48=5040 ≤ 2×4088 */
/** 单条子卷表条目字节数。 */
#define STFS_META_SUBVOL_ENTRY_BYTES 312u

/**
 * 快照条目。
 *
 * `root_cluster` / `root_clusters` 指向**快照时刻的元数据根对象**：创建快照
 * **不复制数据**，只冻结元数据视图（开发包 40 关键设计点 6），此后的改写走 CoW 到
 * 新簇，因此这里记下的旧簇对快照始终有效——这正是"空间增量 ≈ 元数据量"的来源。
 * `parent` 构成快照树，用于批量销毁与空间核算（销毁前必须无子节点）。
 */
typedef struct stfs_meta_snapshot_entry {
    stfs_snapshot_id_t id;
    stfs_snapshot_id_t parent;    /* 0 = 树根 */
    stfs_subvol_id_t   subvol;    /* 所属子卷 */
    uint64_t created_ns;
    uint64_t epoch;               /* 快照时刻的元数据代次 */
    stfs_cluster_t root_cluster;  /* 快照时刻元数据根对象首簇（B7：u64） */
    uint32_t root_clusters;       /* 该对象的簇数（空间核算） */
    uint32_t writable;            /* 可写快照：写入时的 CoW 目标不同（对外表现） */
    uint32_t active;              /* 1 = 存在；0 = 已销毁（槽位可复用） */
    char     name[STFS_META_NAME_BYTES]; /* UTF-8，NUL 填充 */
} STFS_ALIGN8 stfs_meta_snapshot_entry_t;

/** 子卷条目：独立命名空间；`parent` 支持克隆来源追溯。 */
typedef struct stfs_meta_subvol_entry {
    stfs_subvol_id_t id;
    stfs_subvol_id_t parent;      /* 0 = 根子卷 */
    uint64_t created_ns;
    stfs_cluster_t root_cluster;  /* 子卷元数据根对象首簇（B7：u64） */
    uint32_t root_clusters;
    uint32_t active;
    uint32_t reserved0;           /* 必须为 0 */
    uint64_t epoch;               /* 子卷元数据代次 */
    char     name[STFS_META_NAME_BYTES];
} STFS_ALIGN8 stfs_meta_subvol_entry_t;

typedef struct stfs_meta_snapshot_table {
    stfs_meta_table_head_t head;
    stfs_meta_snapshot_entry_t entries[STFS_META_SNAPSHOT_CAPACITY];
} STFS_ALIGN8 stfs_meta_snapshot_table_t;

typedef struct stfs_meta_subvol_table {
    stfs_meta_table_head_t head;
    stfs_meta_subvol_entry_t entries[STFS_META_SUBVOL_CAPACITY];
} STFS_ALIGN8 stfs_meta_subvol_table_t;

/* ==========================================================================
 * 6. 布局静态锁定（sizeof 与关键字段偏移漂移一律编译期失败）
 * ========================================================================== */

/*
 * C-46：`STFS_META_SUBJECT_CAPACITY` / `STFS_META_SUBJECT_TABLE_FULL_CLUSTERS`
 * 已**删除**——"容量 = 4096""满表 121 簇"都是把上限写进格式常量的做法，
 * 裁定《容量上限-彻底拆除》禁止。改为按簇载荷推导的几何：
 *   `STFS_META_SUBJECT_SHARD_ROWS(payload)` / `STFS_META_SUBJECT_INDEX_SLOTS(payload)`
 * （见 4.1 节），容量 = min(盘空间, 调用方内存)。
 */

STFS_STATIC_ASSERT(sizeof(stfs_meta_ledger_ext_t) == STFS_META_LEDGER_EXT_BYTES,
                   "总账扩展记录必须锚定 STFS_META_LEDGER_EXT_BYTES");
STFS_STATIC_ASSERT(STFS_META_LEDGER_EXT_BYTES == 288,
                   "总账扩展记录字节数常量必须与 README 一致（v5：264 + 尾追加字段 + crc32c_tail）");
STFS_STATIC_ASSERT(STFS_META_LEDGER_EXT_V4_BYTES == 264,
                   "v4 扩展记录字节数锚定 264（旧卷拒挂的分类口径，写死才不会漂）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_ledger_ext_t, txn_id) == 16,
                   "总账扩展 txn_id 偏移必须为 16（交叉校验锚点）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_ledger_ext_t, cluster_size) == 192,
                   "总账扩展 cluster_size 偏移必须为 192（B7 重排后；交叉校验锚点）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_ledger_ext_t, label) == 128,
                   "总账扩展卷标偏移必须为 128（B7 重排后）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_ledger_ext_t, crc32c) == 256,
                   "总账扩展 crc32c 偏移必须为 256（v4：refcount 指针@240..255 也在 CRC 内）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_ledger_ext_t, refcount_table_cluster) == 232,
                   "v4 引用计数表指针必须紧跟 next_obj_id（v3 前缀字节保持不变）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_ledger_ext_t, refcount_reserved0) == 244,
                   "v4 refcount_reserved0 必须在 244（v3 的 AND 尾部三个 u32 整体后移到 248 起）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_ledger_ext_t, used_bitmap_cluster) == 264,
                   "v5 尾追加字段必须从 264 起（v4 结构逐字节不动）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_ledger_ext_t, crc32c_tail) == 280,
                   "v5 crc32c_tail 必须在 280（覆盖 [0,280)，把新字段纳入校验）");
STFS_STATIC_ASSERT(sizeof(stfs_meta_ledger_ext_t) == 288,
                   "v5 扩展记录必须为 288 字节");

/* 尺寸用**字面量**锁定：这是 README 里对外的数字，两点必须一致（防漂移）。 */
STFS_STATIC_ASSERT(sizeof(stfs_meta_object_head_t) == 72,
                   "元数据对象头必须为 72 字节");
STFS_STATIC_ASSERT(STFS_META_OBJECT_HEAD_BYTES == 72,
                   "对象头字节数常量必须与 README 一致");
STFS_STATIC_ASSERT(offsetof(stfs_meta_object_head_t, crc32c) == 68,
                   "对象头 crc32c 偏移必须为 68（覆盖 [0, 68)）");
STFS_STATIC_ASSERT(sizeof(stfs_meta_table_head_t) == 48, "表容器头必须为 48 字节");
STFS_STATIC_ASSERT(STFS_META_TABLE_HEAD_BYTES == 48u,
                   "表容器头字节数常量必须与 README 一致");

STFS_STATIC_ASSERT(sizeof(stfs_meta_subject_entry_t) == 128, "主体表条目必须为 128 字节");
STFS_STATIC_ASSERT(STFS_META_SUBJECT_ENTRY_BYTES == 128,
                   "主体表条目字节数常量必须与 README 一致");
STFS_STATIC_ASSERT(sizeof(stfs_meta_snapshot_entry_t) == 320, "快照表条目必须为 320 字节（名字 255 B）");
STFS_STATIC_ASSERT(STFS_META_SNAPSHOT_ENTRY_BYTES == 320,
                   "快照表条目字节数常量必须与 README 一致");
STFS_STATIC_ASSERT(sizeof(stfs_meta_subvol_entry_t) == 312, "子卷表条目必须为 312 字节（名字 255 B）");
STFS_STATIC_ASSERT(STFS_META_SUBVOL_ENTRY_BYTES == 312,
                   "子卷表条目字节数常量必须与 README 一致");

/* 两表容量回到 16 后**必须**是 2 簇对象（单簇载荷 4088 = 4096 − 8 簇头）：
 * 16×320+48=5168 / 16×312+48=5040，均 > 4088 且 ≤ 2×4088 ⇒ 走既有多簇 object core，
 * 不新增盘上字段（簇数由总账的 cluster 计数表达）。 */
STFS_STATIC_ASSERT(STFS_META_TABLE_HEAD_BYTES +
                       STFS_META_SNAPSHOT_CAPACITY * STFS_META_SNAPSHOT_ENTRY_BYTES <=
                   2u * 4088u,
                   "快照表 16 条必须装进 2 簇载荷");
STFS_STATIC_ASSERT(STFS_META_TABLE_HEAD_BYTES +
                       STFS_META_SUBVOL_CAPACITY * STFS_META_SUBVOL_ENTRY_BYTES <=
                   2u * 4088u,
                   "子卷表 16 条必须装进 2 簇载荷");

/* 快照表 / 子卷表：名字 32→255 B 后条目 96→320 / 88→312，容量保持 16 ⇒ 表是 **2 簇对象**
 * （5168 / 5040 B ≤ 2×4088），走既有多簇 object core；不再要求"单簇"。 */
STFS_STATIC_ASSERT(sizeof(stfs_meta_snapshot_table_t) <= 2u * 4088u,
                   "快照表（16 条）必须放得进 2 簇载荷");
STFS_STATIC_ASSERT(sizeof(stfs_meta_subvol_table_t) <= 2u * 4088u,
                   "子卷表（16 条）必须放得进 2 簇载荷");
/* ==========================================================================
 * 9. 引用计数表（F1.1b / task-164，方案 B：盘上持久 side table）
 * ==========================================================================
 *
 * 记账单元 = extent（first + clusters），计数 = 指向它的**入边条数**（见 refcount.c 头注释）。
 * 为什么落盘而不是纯内存派生（方案 C）：人类 2026-12-15 裁定 Q1 选 B —— 计数要能**事后查**
 * （诊断/repair 不必重走全卷遍历），代价是它自己也要 CoW、也要有回收纪律。
 *
 * 结构（与主体表 C-46 同一形状，理由同构：空间随用量增长、每片独立 CoW）：
 *   总账扩展 `refcount_table_cluster/clusters` → **根索引对象**（1 簇）
 *     载荷 = 容器头 48 B + total_rows/reserved0 8 B + 分片首簇数组（每片 1 条 stfs_cluster_t）
 *   → 每个**数据分片**对象（1 簇）
 *     载荷 = 容器头 48 B + N 条 stfs_meta_refcount_entry_t（16 B/条；4 KiB 簇 = 255 条/片）
 *
 * ★ 自举口径（必须写清，否则"表自己的簇谁来记账"会变成循环论证）：
 *   **引用计数表自己的 extent 不进这张表**。它的旧版本由提交路径通用的 `old_cluster`
 *   回收（阶段 E 的既有机制），不参与 refs 判定。代价是表本身不可被 COW 共享（它也确实
 *   从不被快照引用：快照记的是主体表根，不记引用计数表）。
 *
 * 角色记在对象头 owner_a（与主体表的 ROOT/SHARD 同义）。
 */
#define STFS_META_REFCOUNT_ENTRY_BYTES 16u
STFS_STATIC_ASSERT(STFS_META_REFCOUNT_ENTRY_BYTES == STFS_REFCOUNT_ENTRY_BYTES,
                   "40 的引用计数条目宽度必须等于契约 STFS_REFCOUNT_ENTRY_BYTES");
/** 引用计数表对象的角色（对象头 owner_a）。 */
#define STFS_META_REFCOUNT_ROLE_ROOT  1u
#define STFS_META_REFCOUNT_ROLE_SHARD 2u

/** 盘上条目（与内存形态 stfs_meta_refc_entry_t **同形同宽**，传输即拷贝）。 */
typedef struct stfs_meta_refcount_entry {
    stfs_cluster_t first;     /* 首簇 */
    uint32_t       clusters;  /* 簇数（> 0） */
    uint32_t       refs;      /* 入边条数（0 = 僵尸项，待回收） */
} STFS_ALIGN8 stfs_meta_refcount_entry_t;

/** 每个数据分片最多容纳的条目数（按簇载荷推导；不含对象头 72 B）。 */
#define STFS_META_REFCOUNT_SHARD_ROWS(payload_bytes)                            \
    (((payload_bytes) > STFS_META_TABLE_HEAD_BYTES)                             \
         ? (((payload_bytes) - STFS_META_TABLE_HEAD_BYTES) /                     \
            STFS_META_REFCOUNT_ENTRY_BYTES)                                     \
         : 0u)

/** 根索引对象可容纳的分片指针条数（容器头 48 B + total_rows/reserved 8 B）。 */
#define STFS_META_REFCOUNT_INDEX_SLOTS(payload_bytes)                           \
    (((payload_bytes) > (STFS_META_TABLE_HEAD_BYTES + 8u))                      \
         ? (((payload_bytes) - STFS_META_TABLE_HEAD_BYTES - 8u) /                 \
            sizeof(stfs_cluster_t))                                             \
         : 0u)

/** 数据分片（1 簇对象）：容器头 + 条目数组。 */
typedef struct stfs_meta_refcount_shard {
    stfs_meta_table_head_t head;   /* kind = STFS_META_OBJ_REFCOUNT_TABLE */
    stfs_meta_refcount_entry_t rows[1];
} STFS_ALIGN8 stfs_meta_refcount_shard_t;

/** 根索引（1 簇对象）：容器头 + 总条目数 + 分片首簇数组。 */
typedef struct stfs_meta_refcount_root {
    stfs_meta_table_head_t head;   /* kind = STFS_META_OBJ_REFCOUNT_TABLE；count = 分片数 */
    uint32_t total_rows;           /* 跨片条目总数（权威；与各片 count 之和交叉校验） */
    uint32_t reserved0;            /* 必须为 0 */
    stfs_cluster_t shard[1];
} STFS_ALIGN8 stfs_meta_refcount_root_t;

STFS_STATIC_ASSERT(sizeof(stfs_meta_refcount_entry_t) == STFS_META_REFCOUNT_ENTRY_BYTES,
                   "引用计数条目必须 16 B（盘上与内存同形同宽）");
/* 2026-12-17：verify_freeze 的 struct_sizes 检查只认字面量（「sizeof(X) == 16」）——
 *   上面那条锚宏的保留（纪律：尺寸锚定规范常量），这条补齐判据的字面量形态。 */
STFS_STATIC_ASSERT(sizeof(stfs_meta_refcount_entry_t) == 16,
                   "引用计数条目（盘上与内存同形）尺寸 == 16");
STFS_STATIC_ASSERT(offsetof(stfs_meta_refcount_shard_t, rows) == STFS_META_TABLE_HEAD_BYTES,
                   "引用计数分片的条目区必须紧跟容器头（48 B）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_refcount_root_t, shard) == 56u,
                   "引用计数根索引的分片指针区偏移必须为 56 B");
STFS_STATIC_ASSERT(STFS_META_TABLE_HEAD_BYTES + 2u * STFS_META_REFCOUNT_ENTRY_BYTES <= 4088u,
                   "一个引用计数分片（容器头 + 至少 2 条）必须放得进 4 KiB 簇的载荷");

/* ==========================================================================
 * 10. 静态断言的收尾区（新增断言请加在上面各自的小节旁）
 * ========================================================================== */
/* 分片 / 根索引都必须是"1 簇对象"——否则"每片独立 CoW ⇒ 空间随用量增长"就不成立。 */
STFS_STATIC_ASSERT(offsetof(stfs_meta_subject_shard_t, rows) == 48u,
                   "主体表分片的行区必须紧跟容器头（48 B）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_subject_root_t, shard) == 56u,
                   "主体表根索引的分片指针区偏移必须为 56 B");
STFS_STATIC_ASSERT(48u + STFS_META_SUBJECT_ENTRY_BYTES <= 4088u,
                   "一个分片（容器头 + 至少 1 行）必须放得进 4 KiB 簇的载荷");
STFS_STATIC_ASSERT(STFS_META_SUBJECT_TABLE_CLUSTERS == 1u,
                   "空主体表的根索引对象必须恰好 1 簇");

/* 常量之间的一致性（防止两处各写一个字面量而漂移）。 */
STFS_STATIC_ASSERT(STFS_META_LEDGER_EXT_BYTES <= STFS_ST_SECTOR_BYTES,
                   "总账扩展记录必须落在单个 512 B 扇区内（原子提交点）");
STFS_STATIC_ASSERT(STFS_META_LEDGER_EXT_SECTOR_OFFSET + STFS_META_LEDGER_EXT_SLOTS <
                       (uint32_t)STFS_LAYOUT_LEDGER_SECTORS,
                   "扩展槽必须落在总账区内且避开 v1 前缀所在扇区");
STFS_STATIC_ASSERT(STFS_META_JOURNAL_LIMIT_PERMYRIAD < STFS_META_PERMYRIAD_BASE,
                   "日志量上限比例必须小于 100%（万分比）");
STFS_STATIC_ASSERT(STFS_META_SUBJECT_TABLE_CLUSTERS <= STFS_META_OBJECT_MAX_CLUSTERS,
                   "主体表簇数不得超过单对象簇数上限");

/* ==========================================================================
 * 10. 已用簇位图快照（v5 / task-226）—— 单对象，载荷 = 头 + 位图字节
 * ==========================================================================
 * 用途：把「挂载期 40 的已用簇集合」持久化下来（alloc_walk 的占用集），
 *   让下一次挂载的 alloc_walk 快路径只读它（1 对象）而不必逐个主体行走对象图。
 * 位置：数据区普通元数据对象（kind = STFS_META_OBJ_USED_BITMAP，kind 8），
 *   指针在总账扩展尾追加字段 used_bitmap_cluster/clusters（§2）。
 * 位序：bit c = (bits[c >> 3] >> (c & 7)) & 1；c ∈ [0, cluster_count)。
 * 校验（读方任何一条不过 ⇒ **回退全表**，绝不用脏快照）：
 *   · 对象头 CRC / kind / 簇数由通用对象读校验；头字段 magic/struct_size/version/reserved0；
 *   · cluster_count == 几何簇数、cluster_size == 总账簇大小、bitmap_bytes == ceil(cc/8)；
 *   · bits_crc32c == crc32c(bits, bitmap_bytes)   ← 手工改坏位图 ⇒ 回退（负对照）；
 *   · crc32c == crc32c(头 [0, crc32c))            ← 手工改坏头 ⇒ 回退；
 *   · ledger_txn_id == 当前总账 txn_id、epoch == 当前 epoch —— **快照必须与实况同代**；
 *   · 位图必须把**快照对象自己的簇**标成已用（自含）。
 * 自举：位图对象自己的 extent 不从对象图可达，但 alloc_walk 的两个慢遍历都把
 *   总账扩展的 used_bitmap_cluster 当成一段 TABLE_ROOT 报出去（保护它不被复用）。
 *
 * ★task-237（去掉 >128 簇上限）：两种**布局**（head.reserved0 = layout 码）：
 *   · layout=0 INLINE：单对象，载荷 = 头 + 位图字节（原位图格式，旧快照照读）；
 *     仅当 头+位图 ≤ 一个簇载荷 时新写用这一种（小卷）。
 *   · layout=1 CHUNKED：根对象载荷 = 头 + nchunks×16 的分块表（cluster/clusters/reserved0），
 *     位图切成 nchunks 个**分块对象**（kind = STFS_META_OBJ_USED_BITMAP_CHUNK=9，载荷 = 位图字节
 *     切片，每块 ≤ 单对象上限 128 簇）。对 128 MiB 卷（位图 4096 B）就是 2 块（各 2048 B）。
 *     覆盖上限从「位图 ≤128 簇（≈16 GiB@4 KiB）」抬到 STFS_META_UB_MAX_CHUNKS(64) × 128 簇 ≈ 1 TiB@4 KiB
 *     （4.29e9 簇的 u32 全范围还要 1025 块 ⇒ 超出 64 块的部分仍跳过不写、慢路径照旧）。
 *   · 分块表由 head.bits_crc32c 保护（CRC 覆盖**表字节**）；分块数据由对象层每簇 CRC + 载荷长度/簇数核对守住。
 *   · 旧读者（只认 inline）遇 chunked 根头 ⇒ 头字段校验不过 ⇒ 回退慢路径（安全降级，不判死卷）。
 */

/** 位图布局码（head.reserved0）：0 = 单对象 inline（旧 v5 形态）；1 = 分块对象表（task-237）。 */
#define STFS_META_UB_LAYOUT_INLINE  0u
#define STFS_META_UB_LAYOUT_CHUNKED 1u
/** 分块快照的分块数上限（表 64×16=1024 B；64×128 簇位图 ≈ 1 TiB@4 KiB 卷）。 */
#define STFS_META_UB_MAX_CHUNKS 64u

/** 已用簇位图快照头魔数（小端 8 字节）。 */
#define STFS_META_USED_BITMAP_MAGIC UINT64_C(0x31564253465453)
/** 位图快照对象头之后的容器头（盘上格式，56 B）。 */
typedef struct stfs_meta_used_bitmap_head {
    uint64_t magic;          /* = STFS_META_USED_BITMAP_MAGIC */
    uint32_t struct_size;    /* = sizeof(stfs_meta_used_bitmap_head_t) = 56 */
    uint32_t version;        /* = STFS_META_FORMAT_VERSION */
    uint64_t ledger_txn_id;  /* 写下它的那一笔提交的 txn_id（与当前总账相等才可信） */
    uint64_t epoch;          /* 写下它时的总账 epoch */
    uint32_t cluster_count;  /* 位图覆盖的簇数（必须 == 几何簇数） */
    uint32_t cluster_size;   /* 簇大小（交叉校验） */
    uint32_t bitmap_bytes;   /* = ceil(cluster_count / 8) */
    uint32_t reserved0;      /* task-237：布局码 STFS_META_UB_LAYOUT_*（0=inline / 1=chunked） */
    uint32_t bits_crc32c;    /* inline：crc32c(bits)；chunked：crc32c(分块表字节) */
    uint32_t crc32c;         /* crc32c(头 [0, offsetof(crc32c)) = [0, 52)) */
} STFS_ALIGN8 stfs_meta_used_bitmap_head_t;
STFS_STATIC_ASSERT(sizeof(stfs_meta_used_bitmap_head_t) == 56,
                   "已用簇位图快照头必须为 56 字节");
/** 分块快照表条目（根对象载荷 [头之后] 的连续数组；16 B/条）。 */
typedef struct stfs_meta_used_bitmap_chunk {
    stfs_cluster_t cluster;   /* 分块对象首簇 */
    uint32_t clusters;        /* 分块对象簇数（1..128；校验后按它 object_load） */
    uint32_t reserved0;       /* task-237：= crc32c(该块位图字节, 该块字节数)（块数据完整性，不靠盘上簇 CRC 之外的东西） */
} STFS_ALIGN8 stfs_meta_used_bitmap_chunk_t;
STFS_STATIC_ASSERT(sizeof(stfs_meta_used_bitmap_chunk_t) == 16,
                   "位图分块表条目必须为 16 字节");
STFS_STATIC_ASSERT(offsetof(stfs_meta_used_bitmap_head_t, crc32c) == 52,
                   "位图快照头 crc32c 偏移必须为 52（覆盖 [0,52)）");

#ifdef __cplusplus
}
#endif

#endif /* STFS_META_LAYOUT_H */
