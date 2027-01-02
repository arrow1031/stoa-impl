/*
 * storage.h — StFS 开发包 30（存储抽象层）包内公共头
 * ============================================================================
 *
 * 分层位置：本层在包 20（兼容层与安全路径，L4）**之上**、包 40/50/70 之下：
 *
 *     ┌ 40 元数据引擎 / 50 日志 / 70 分配 ── 只按簇号寻址，不碰 LBA 与校验和
 *     ├ **30 存储抽象层（本包）** ── 簇 ↔ LBA 换算、簇头 CRC32C、坏道位图、
 *     │                              设备管理、批量提交、S.M.A.R.T. 归一化
 *     └ 20 兼容层与安全路径（L4）── 扇区读写（硬性超时 + 快速重试 + 两段式失败）
 *
 * 依赖面（冻结，不得复制或改写）：
 *   - `stfs.h`（API 仓）：类型、错误码、`stfs_device_health_t`、`stfs_subject_t`；
 *   - 包 20 `safepath.h`：`stfs_sp_device_t`（容量/只读探测）、`stfs_sp_crc32c()`；
 *   - 包 20 `stfs_disk_layout.h`：分区固定偏移常量（本层不重复定义）；
 *   - 包 20 `stfs_sp_get_safepath_v1()`：**本层的扇区 IO 入口**
 *     （超时、快速重试、两段式写失败模型全部由它提供，本层不重造）。
 *
 * 纪律（与包 20 同级，见 10-公共约定 §5 / §9）：
 *   - `INV-2` 零动态分配：所有缓冲区、位图缓存、上下文内存**由调用方提供**；
 *   - `INV-3` 状态在调用方：句柄就是调用方给的上下文地址，本层无注册表、无全局状态；
 *   - `INV-4` 只搬簇、不解释簇内容：本层算/验簇头 CRC32C，绝不解析载荷语义；
 *   - `INV-8` 紧急保留空间不被常规写入占用：检查在**分配之前**（不是失败后回滚）；
 *   - 五条禁令：零分配 / 零阻塞（硬性 100 ms 超时）/ 零递归 / 零断言 / 零复杂状态机。
 *
 * 本包**不做**的事（避免各自解释）：
 *   - ❌ 不做分配：空闲空间与 extent 归包 70；本层只提供"分配前水位闸门"
 *     （`stfs_st_space_check`），已用量由分配器回报（`stfs_st_space_set_used`）；
 *   - ❌ 不做卷级布局权威：簇空间的几何由调用方给出（`stfs_st_geometry_t`），
 *     包 40 从总账读出来后填入；`stfs_st_geometry_default()` 只是**引导默认**；
 *   - ❌ 不解析 ring 载荷：批量入口由**调用方提供的解码回调**把槽位载荷翻成操作，
 *     opcode 表属 L3（包 80），本层不发明（分层不变量 INV-1 的同构做法）；
 *   - ⛔ **混合加速（NAND / SLC 缓存）：禁止**（人类裁定 2026-11-11，"做了要出事"）——
 *     本层只留恒返回"不可用"的探测点（AC-30.9），**没有"二期解冻"这回事**。
 *   - ✅ **SSD 本体及其优化（S2 / discard / TRIM / 写放大）在范围内**（"优化后可用"）：
 *     未接 = 做了但没接上 ⇒ 必须修（优化项优先级），**不得**登记为"明确排除"。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_STORAGE_H
#define STFS_STORAGE_H

#include "stfs.h"
#include "safepath.h"
#include "stfs_disk_layout.h"
#include "stfs_storage_layout.h"

/*
 * 字节操作函数（memcpy / memset）的依赖来源由 `safepath.h` 统一处置：
 * `<string.h>` 不是编译器内建头，freestanding（UEFI）下可能不存在，
 * 故那里按 `__STDC_HOSTED__` 分派（hosted 用 <string.h>，否则自行声明）。
 * 本头不再重复判一次——同一件事写两遍就是两处漂移点。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 标志与枚举
 * ========================================================================== */

/** 打开标志（`stfs_st_context_t::flags`）。 */
#define STFS_ST_OPEN_READ_ONLY        (1u << 0) /* 以只读挂载：任何写路径返回 READ_ONLY */
#define STFS_ST_OPEN_RESCAN_ON_REBUILD (1u << 1) /* 位图重建后立刻全盘重扫（AC-30.4） */
#define STFS_ST_OPEN_NO_BITMAP        (1u << 2) /* 显式禁用坏道位图（登记类操作返回 NOT_SUPPORTED） */
#define STFS_ST_OPEN_DEVICE_WRITE_PROTECTED (1u << 3) /* 宿主已探测到介质写保护 */
/*
 * S2：显式关闭 discard / TRIM（等价于工具的 `--no-discard`）。
 * 置位后本层所有 discard 入口一律**空操作**（`noop_reason == STFS_ST_DISCARD_NOOP_DISABLED`），
 * 且**一次设备 I/O 都不发**——这是"行为与未接本能力时逐字相同"的开关。
 */
#define STFS_ST_OPEN_NO_DISCARD       (1u << 4)

/** 写入目的：常规 / 紧急借用（`INV-8` 的闸门，见 `stfs_st_space_check`）。 */
#define STFS_ST_PURPOSE_NORMAL    0u  /* 常规写入：不得占用紧急保留空间 */
#define STFS_ST_PURPOSE_EMERGENCY 1u  /* 仅"避免缺口不可见"类用途可借用 */

/** 批量标志。 */
#define STFS_ST_BATCH_CONTINUE (1u << 0) /* 单条失败后继续后续条目（默认遇错即止） */

/** 批量操作类型。 */
#define STFS_ST_OP_READ  0u
#define STFS_ST_OP_WRITE 1u
#define STFS_ST_OP_FLUSH 2u

/** 簇号"无"的哨兵（`stfs_st_io_result_t::bad_cluster`）。
 *
 * B7：随 `stfs_cluster_t` 宽化。旧值 `0xFFFFFFFF` 在 64 位地址下**不再安全**——
 * 簇号 4294967295 是一个**合法**地址（4 KiB 簇、约 16 TiB 处起），旧哨兵会与真实
 * 簇号撞车，把"读到了 16 TiB 之后的簇"误报成"没有坏簇"。
 * 改用全 1（`UINT64_MAX`）：真实卷到不了这个簇号，哨兵重新成为不可能值。
 * 该哨兵只出现在**运行时**结果结构里，不落盘；`(uint32_t)` 截断处语义不变
 * （`(uint32_t)UINT64_MAX == 0xFFFFFFFF`）。 */
#define STFS_ST_CLUSTER_NONE ((stfs_cluster_t)UINT64_MAX)

/** 上下文魔数（open 写入；用于识别过期/未初始化的句柄）。 */
#define STFS_ST_CONTEXT_MAGIC UINT64_C(0x314354584653584E) /* "NXF SXTC 1" LE */

/** 位图缓存槽上限（固定数组，零分配；调用方按需给出内存）。 */
#define STFS_ST_BITMAP_CACHE_SLOTS 8u

/** S.M.A.R.T. 周期采集默认间隔（毫秒；宿主驱动调用 `stfs_st_smart_poll`）。 */
#define STFS_ST_SMART_DEFAULT_POLL_INTERVAL_MS 300000u

/*
 * 恶化阈值默认值。**计数**不是比例（10-公共约定 §2 的万分比规则只约束比例），
 * 因此这里是"个数"。宿主应覆盖为与盘型相称的值——本层不硬编码厂商语义。
 * 取值理由：重新分配扇区 > 16 表示明确恶化；待处理/不可纠正**只要出现**
 * 就意味着已有数据处于风险中，故阈值为 1。
 */
#define STFS_ST_SMART_DEFAULT_REALLOCATED_THRESHOLD   16u
#define STFS_ST_SMART_DEFAULT_PENDING_THRESHOLD        1u
#define STFS_ST_SMART_DEFAULT_UNCORRECTABLE_THRESHOLD  1u

/**
 * S.M.A.R.T. 属性的**归一化语义**标签。
 *
 * 为什么需要标签而不是"按属性 ID 硬编码"（开发包 30 关键设计点 4）：
 * ATA 属性 ID 只是**事实上的惯例**，不同厂商把同一语义放在不同 ID 上。
 * 宿主（平台胶水）能用标签直接声明语义；声明为 `UNKNOWN` 时，
 * 本层才退回按 ATA 惯例 ID 映射。上层只读归一化字段，永不接触厂商 ID。
 */
typedef enum stfs_st_smart_sem {
    STFS_ST_SMART_SEM_UNKNOWN               = 0, /* 由本层按 ATA 惯例 ID 映射 */
    STFS_ST_SMART_SEM_REALLOCATED_SECTORS   = 1, /* 已重映射扇区数 */
    STFS_ST_SMART_SEM_PENDING_SECTORS       = 2, /* 待处理（等待重映射）扇区数 */
    STFS_ST_SMART_SEM_UNCORRECTABLE_SECTORS = 3, /* 不可纠正扇区数 */
    STFS_ST_SMART_SEM_HEALTH_PERCENT        = 4, /* 健康度 0..100（厂商自定义） */
    STFS_ST_SMART_SEM_POWER_ON_HOURS        = 5,
    STFS_ST_SMART_SEM_TEMPERATURE_CELSIUS   = 6
} stfs_st_smart_sem_t;

/** 一条厂商原始属性（由宿主填好，本层只归一化）。 */
typedef struct stfs_st_smart_attr {
    uint32_t id;   /* 厂商/ATA 属性 ID（如 5 / 187 / 197 / 198） */
    uint32_t sem;  /* stfs_st_smart_sem_t；UNKNOWN = 由本层按 ID 映射 */
    uint64_t raw;  /* 原始 6 字节属性值的低 48 位 */
} STFS_ALIGN8 stfs_st_smart_attr_t;

/* ==========================================================================
 * 2. 几何（簇空间 ↔ 介质 LBA）
 *
 * 为什么几何由调用方给出：
 *   卷级布局（数据区从哪开始、有多少簇）的权威在总账（包 40）与分配（包 70）。
 *   本层若自行"发明"布局，就会与 40/70 各说各话——那正是设计稿要避免的。
 *   故本层接受几何、校验它、按它换算；`stfs_st_geometry_default()` 只是
 *   还没有总账可读时的**引导默认**（并用于本包测试）。
 *
 * 为什么可以有**多段**：默认几何必须绕开冻结布局里的副总账区（分区中部），
 *   于是数据区天然分成"副总账前"与"副总账后"两段。单段几何会让一半分区不可用。
 * ========================================================================== */

/** 一段连续介质区间（LBA 单位 = 512 B 扇区，相对分区起始）。 */
typedef struct stfs_st_segment {
    uint64_t start_lba;
    uint64_t sectors;
} STFS_ALIGN8 stfs_st_segment_t;

/** 簇空间几何。`segment_count == 0` 时 `stfs_st_open` 用默认几何推导。 */
typedef struct stfs_st_geometry {
    uint32_t struct_size;      /* = sizeof(stfs_st_geometry_t) */
    uint32_t cluster_size;     /* 0 = STFS_STORAGE_DEFAULT_CLUSTER_SIZE */
    uint32_t segment_count;    /* 1..STFS_STORAGE_MAX_SEGMENTS */
    uint32_t bitmap_sectors;   /* 位图区扇区数；0 = 不启用持久位图 */
    stfs_st_segment_t segments[STFS_STORAGE_MAX_SEGMENTS];
    uint64_t bitmap_lba;       /* 位图区起始 LBA；0 = 不启用持久位图 */
    uint64_t partition_sectors; /* 被描述的分区总扇区数（0 = 由调用方 ctx 指定） */
} STFS_ALIGN8 stfs_st_geometry_t;

/**
 * 默认几何推导（引导默认；权威仍在包 40 读出的总账）。
 *
 * 布局（全部相对分区起始，单位 512 B 扇区）：
 *   段 A = [67393, secondary - 1024)                       ← 冻结元数据之后
 *   副总账 + 副总账引导表（各 512 / 1 扇区，位于分区中部，**必须避开**）
 *   段 B = [secondary + 513 + 1024, bitmap_lba - 1024)
 *   位图区 = [partition - bitmap_sectors, partition)        ← 分区尾部
 * 其中 secondary = (partition/2) & ~1023（与包 20 的容量推导规则一字不差），
 * bitmap_sectors = 1 + ceil(partition / 4096) * 2。
 *
 * @return STFS_ERR_INVALID_ARG  分区过小（< STFS_LAYOUT_MIN_PARTITION_SECTORS）或簇大小非法
 *         STFS_ERR_NO_SPACE      可用簇数为 0
 */
stfs_status_t stfs_st_geometry_default(uint64_t partition_sectors,
                                       uint32_t cluster_size,
                                       stfs_st_geometry_t *out);

/**
 * 盘面物理区域（外/中/内圈）划分 —— **本包是这条规则的唯一所有者**。
 *
 * 设计稿 §3.5 / §11.1 要求"物理距离尽量远（外/中/内圈分布）"且"恢复时按物理区域分片扫描"，
 * 却没指派实现者；而 50 的 `journal.h` 明写"本包不发明第二份区域划分"⇒ 划分必须由
 * 持有**几何、簇 ↔ LBA 换算与设备自述权责**的一层给出（`COORDINATION.md` §5.9 判据 3）。
 * 类型与划分依据见 `stfs_storage_layout.h` §5。
 *
 * 规则（可复算）：
 *   1. **等簇数切分**：数据区（全部段的簇空间）按 `zone_count` 等分，余数进前面的区；
 *      边界一律落在**簇边界**上，区在簇空间里**连续且互不重叠**、合起来恰好覆盖整个数据区。
 *   2. **区数由调用方给**：`STFS_STORAGE_ZONE_DEFAULT_COUNT`（= 3）对应设计稿的
 *      外圈 / 中圈 / 内圈三档；取值区间 `[STFS_STORAGE_ZONE_MIN_COUNT, STFS_STORAGE_ZONE_MAX]`。
 *   3. **区域边界不得被当成可写区域**：任何几何段若与冻结布局的元数据区
 *      （兼容区 / 主总账 / 引导表 / 事件区 / 借用区 / 副总账及其隔离带）重叠，**拒绝划分**
 *      （`STFS_ERR_INVALID_ARG`）——不返回一个"差不多"的划分，也不静默夹取。段之间重叠同样拒绝。
 *
 * @param geometry    几何（须已由调用方填好；`cluster_size` 为 0 时取默认档）
 * @param zone_count  区数
 * @param out_zones   输出数组（调用方提供，容量 ≥ `zone_count`）
 * @param capacity    `out_zones` 的容量（< `zone_count` ⇒ `STFS_ERR_BUFFER_TOO_SMALL`）
 * @param out_count   成功时回填实际区数（= `zone_count`）；失败时置 0
 *
 * @return STFS_OK / STFS_ERR_INVALID_ARG（参数、几何、元数据重叠）/ STFS_ERR_NO_SPACE
 *         （可用簇数 < 区数，即凑不出每区 ≥ 1 簇）/ STFS_ERR_BUFFER_TOO_SMALL
 */
stfs_status_t stfs_st_zone_plan(const stfs_st_geometry_t *geometry, uint32_t zone_count,
                                stfs_st_zone_t *out_zones, uint32_t capacity,
                                uint32_t *out_count);

/* ==========================================================================
 * 3. 宿主胶水（可选；本层不碰 OS API，与包 20 的平台包装同一分工）
 * ========================================================================== */

/** S.M.A.R.T. 属性读取（平台相关：ATA PASS THROUGH / SG_IO / 厂商接口）。 */
typedef stfs_status_t (*stfs_st_smart_read_fn)(void *cookie,
                                               stfs_st_smart_attr_t *attrs,
                                               uint32_t capacity,
                                               uint32_t *count);

/** 设备持久化屏障（如 ATA FLUSH CACHE / fsync）。NULL = 设备无屏障原语。 */
typedef stfs_status_t (*stfs_st_barrier_fn)(void *cookie, uint32_t sync,
                                            uint32_t timeout_ms);

/**
 * 低优先事件登记回调。
 *
 * **为什么不经 L4 登记**（本包开发期查实的跨包边界，见 README 决策 R-2）：
 * 包 20 的 `event_append` 只登记**高优先**事件（`STFS_EVENT_IS_HIGH_PRIORITY`），
 * 而 `STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING = 10` 是低优先——
 * 低优先事件的排队与调度属上层策略（INV-1），进 L4 会被
 * `STFS_ERR_SAFEPATH_FORBIDDEN` 挡下。故本层把它交给宿主/上层回调；
 * 未提供回调时在 out 里回报 `event_notified = 0`（**可见地未登记，不静默**）。
 */
typedef stfs_status_t (*stfs_st_event_notify_fn)(void *cookie, uint32_t kind,
                                                 const stfs_subject_t *subject,
                                                 uint64_t offset, uint64_t length);

/*
 * ★task-100（TRIM）：告知设备 [lba, lba+sectors) 已不再使用（TRIM/UNMAP 的 30 层宿主落点）。
 * 与 `barrier` 同级：都是「本层不碰 OS API，平台胶水必须替它说话」的回调。
 * 契约（全部是安全约束，不是建议）：
 *   · `lba` 是**分区相对**的 512 B 扇区号，与 `stfs_st_cluster_lba()` 的输出同口径；
 *   · 本回调是**可选优化**，失败绝不能让写路径失败（调用方一律忽略返回值并记账）；
 *   · 设备不支持 / 开关关闭 ⇒ 返回 `STFS_ERR_NOT_SUPPORTED`（可见降级，不静默）；
 *   · 回调可以同步等待，也可以攒批；但**不得**在它返回 OK 之后仍把该 LBA 当作可安全重写
 *     —— 顺序不变量的责任在宿主（延迟复用/屏障 epoch，见 windows-driver 的 pending-trim）。
 */
typedef stfs_status_t (*stfs_st_deallocate_fn)(void *cookie, uint64_t lba, uint64_t sectors);

typedef struct stfs_st_host_fns {
    uint32_t struct_size;   /* = sizeof(stfs_st_host_fns_t) */
    uint32_t reserved0;
    void *cookie;
    stfs_st_smart_read_fn    smart_read;    /* NULL = 无 S.M.A.R.T.（AC-30.7） */
    stfs_st_barrier_fn       barrier;       /* NULL = 无设备屏障原语（可见地降级） */
    stfs_st_event_notify_fn  event_notify;  /* NULL = 低优先事件不上报 */
    uint64_t reserved1;
    stfs_st_deallocate_fn    deallocate;    /* NULL = 无 TRIM/UNMAP；**尾部追加** */
} STFS_ALIGN8 stfs_st_host_fns_t;

/*
 * ★task-100：`deallocate` 的**字段末端**（offsetof + sizeof）。旧宿主按旧 `sizeof` 自述
 * （48 B）⇒ `struct_size < 本宏` ⇒ 30 层**不读**该字段，按「无该回调」处理（安全降级）。
 * 30 层读 `host.deallocate` **之前必须先过这道门** —— 不许直接解引用（旧结构外的字节
 * 会被当成函数指针调用）。这条是「加性扩展不破坏旧宿主」的唯一落点，测试钉住。
 */
#define STFS_ST_HOST_FNS_DEALLOCATE_BYTES                                        \
    ((uint32_t)(offsetof(stfs_st_host_fns_t, deallocate) +                       \
                sizeof(((stfs_st_host_fns_t *)0)->deallocate)))

/* ==========================================================================
 * 4. S.M.A.R.T. 归一化状态与策略
 * ========================================================================== */

/** 归一化后的设备健康状态（本层内部状态；对外经 `stfs_device_health_t` 汇报）。 */
typedef struct stfs_st_smart_state {
    uint32_t available;
    uint32_t health_percent;   /* 0..100；0 = 不可用 */
    uint32_t degraded;
    uint32_t attr_count;
    uint64_t reallocated_sectors;
    uint64_t pending_sectors;
    uint64_t uncorrectable_sectors;
    uint64_t migrations_triggered;
    uint64_t power_on_hours;
    uint32_t temperature_celsius;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_st_smart_state_t;

typedef struct stfs_st_smart_policy {
    uint32_t struct_size;   /* = sizeof(stfs_st_smart_policy_t) */
    uint32_t reallocated_threshold;
    uint32_t pending_threshold;
    uint32_t uncorrectable_threshold;
    uint32_t poll_interval_ms;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_st_smart_policy_t;

/* ==========================================================================
 * 5. 可观测统计（只读；测试与运维的断言面）
 * ========================================================================== */

typedef struct stfs_st_stats {
    uint64_t sectors_read;
    uint64_t sectors_written;
    /*
     * ⚠️ **口径（2026-11-13 补注，必须紧贴字段）**：
     *   `cluster_reads` / `cluster_writes` 是**历史计数**，覆盖范围**不统一**：
     *     · 范围读写（`stfs_st_read` / `stfs_st_write` 的字节区间）**按簇** +1 ——
     *       一次覆盖 N 簇的范围写会是 **+N**（不是 +1）；
     *     · 单簇入口（`stfs_st_cluster_read`）也 +1，但**单簇写**（`stfs_st_cluster_write`）
     *       与**批量写/读**（`stfs_st_write_clusters_headed` / `stfs_st_read_clusters`）历史上
     *       **不计数**（批量读是 `+= n`）。
     *   ⇒ 所以它们**不能**当成"簇数"，也**不能**当成"I/O 调用次数"来算放大倍数。
     *   **要按簇（跨所有路径一致）请用下面两个 `clusters_*_total`**。
     *   这条注释之所以必须写在字段旁边：一次排障里它们被当成簇数，得出一整套错误结论
     *   （名字会骗下一个读代码的人）。
     */
    uint64_t cluster_reads;
    uint64_t cluster_writes;
    uint64_t crc_failures;
    uint64_t read_errors;
    uint64_t write_errors;
    uint64_t repairs_attempted;
    uint64_t repairs_succeeded;
    uint64_t bad_reports;
    uint64_t bitmap_persists;
    uint64_t bitmap_rebuilds;
    /*
     * 因"无写权限"而未能落盘、但仍然被淘汰的脏缓存槽计数。
     *
     * 位图是**派生数据**，不是权威：只读挂载下没有任何分片可能新变脏
     * （mark 属写路径，只读卷上必然被拒），因此被淘汰的"脏"槽只可能是
     * "空片"——它承载的事实就是"没有已知坏道"。若此处因落盘被拒而让查询
     * 失败，等于把"介质不许写"误报成"位图不可信"，用户侧只能看到
     * "查不到任何簇是否坏"（不可判定），这违反了 R2 要求的如实回答。
     * 故：**只读拒绝**（READ_ONLY / DEVICE_WRITE_PROTECTED）时照常淘汰，
     * 并把 bitmap_needs_rescan 置 1，让"本次事实未经持久化"对人可见。
     * 真实 I/O 错误（超时、CRC、设备错误）仍然向外传播，绝不被掩盖。
     */
    uint64_t bitmap_evict_unpersisted;
    uint64_t events_notified;
    uint64_t batches_committed;
    /*
     * **真正的按簇计数**（2026-11-13 加性追加；尾部追加，不动既有字段偏移）。
     * 覆盖**所有**路径：范围读/写按簇累加、单簇入口 +1、批量入口 += n。
     * 要算"写了多少簇 / 读了多少簇"一律用这两个 —— 不要用 `cluster_reads/cluster_writes`
     * （它们的覆盖范围不统一，见上方口径注释）。
     */
    uint64_t clusters_read_total;
    uint64_t clusters_written_total;
} STFS_ALIGN8 stfs_st_stats_t;

/* ==========================================================================
 * 6. 上下文（调用方提供内存；open 填充内部状态）
 * ========================================================================== */
/**
 * 存储层上下文。
 *
 * 内存归调用方（`INV-2`）：本层不分配、不持有注册表（`INV-3`）。
 * 句柄 = 本结构地址（与包 20 "指针即句柄"一致）。
 *
 * 使用顺序：清零 → 填"调用方填充"段（`safe` / `geometry` / `cache_memory` 等）
 * → `stfs_st_open` → 用句柄调用各入口 → `stfs_st_close`。
 * `open` 之后的字段仅供读取，调用方不得改写。
 */
typedef struct stfs_st_context {
    /* —— 调用方填充 —— */
    uint32_t struct_size;          /* = sizeof(stfs_st_context_t) */
    uint32_t flags;                /* STFS_ST_OPEN_* */
    stfs_safe_context_t safe;      /* L4 上下文；device 必须已绑定分区设备 */
    stfs_st_geometry_t geometry;   /* segment_count == 0 → 默认几何 */
    stfs_st_host_fns_t host;       /* 可选宿主胶水 */
    uint32_t cache_slots;          /* 位图缓存槽数；0 = STFS_ST_BITMAP_CACHE_SLOTS */
    uint32_t reserved0;
    /*
     * 位图分片缓存（调用方提供：cache_slots * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES 字节）。
     * **必须 8 字节对齐**：槽内存就是盘上记录本身，本层按结构体访问它
     * （对齐不足时 open 返回 INVALID_ARG，不做"偷偷拷到内部缓冲"的兜底——
     * 那等于分配）。NULL = 不启用位图缓存（须同时置 STFS_ST_OPEN_NO_BITMAP）。
     */
    uint8_t *cache_memory;
    /*
     * 簇工作区（调用方提供，≥ cluster_size 字节）。为什么需要它：
     * 簇头 8 B 不是扇区对齐的，因此"读整簇"必须先把 [头+载荷] 读进一个
     * cluster_size 的缓冲，再验 CRC、再取载荷；部分簇写同理（读-改-写）。
     * 让本层自备缓冲就等于偷偷分配（INV-2 禁止），故由调用方给。
     */
    uint8_t *cluster_scratch;
    uint32_t cluster_scratch_bytes;
    uint32_t reserved1;
    uint64_t partition_sectors;    /* 0 → 取 geometry.partition_sectors → 再向设备探测 */
    uint32_t reserved2;
    uint32_t reserved3;

    /* —— open 填充（之后只读） —— */
    stfs_safepath_v1_t safepath;   /* L4 入口表副本；调用方可预填以注入替身 */
    uint64_t magic;                /* = STFS_ST_CONTEXT_MAGIC（未 open 则为 0） */
    uint64_t cluster_count;
    uint64_t cluster_sectors;      /* 每簇扇区数 */
    uint64_t payload_bytes;        /* 每簇载荷字节数 = cluster_size - 8 */
    uint64_t capacity_bytes;       /* 数据区容量（载荷字节） */
    uint64_t reserved_bytes;       /* 紧急保留（5%，INV-8） */
    uint64_t used_bytes;           /* 由分配器回报（本层不猜） */
    uint64_t emergency_used_bytes; /* 已借用的紧急保留量 */
    stfs_seq_t commit_seq;         /* 批量提交序号（单调递增） */
    uint64_t segment_cluster_base[STFS_STORAGE_MAX_SEGMENTS];
    uint64_t segment_cluster_count[STFS_STORAGE_MAX_SEGMENTS];
    uint32_t segment_count;
    uint32_t read_only;            /* 以 READ_ONLY 打开 */
    uint32_t write_protected;      /* 设备/宿主声明写保护 */
    uint32_t bitmap_enabled;
    uint32_t bitmap_rebuilt;       /* 重建过的分片数；整区重置记为 shard_count（0 = 完好） */
    uint32_t bitmap_needs_rescan;
    uint32_t bitmap_reset;         /* 1 = 本次挂载重置过整区位图（状态位，不决定分片可信性） */
    uint64_t bitmap_epoch;         /* 本代位图代次：分片 epoch 与它一致才被采信（R-8） */
    uint32_t shard_count;
    uint32_t slot_count;           /* 实际启用的位图缓存槽数 */
    uint32_t slot_shard[STFS_ST_BITMAP_CACHE_SLOTS];
    uint32_t slot_valid[STFS_ST_BITMAP_CACHE_SLOTS];
    uint32_t slot_dirty[STFS_ST_BITMAP_CACHE_SLOTS];
    uint64_t slot_age[STFS_ST_BITMAP_CACHE_SLOTS];
    uint64_t slot_gen[STFS_ST_BITMAP_CACHE_SLOTS];
    uint64_t clock;                /* 缓存 LRU 时钟 */
    stfs_st_smart_state_t smart;
    stfs_st_smart_policy_t policy;
    uint32_t smart_degraded_reported; /* 已上报过恶化（避免事件风暴） */
    uint32_t last_status;          /* 最近一次失败的状态码（诊断） */
    stfs_st_stats_t stats;
    stfs_subject_t last_subject;   /* 最近一次变动的主体（借用；调用方需自行复制） */
    uint32_t last_subject_valid;
    uint32_t reserved4;
    /*
     * ★ **未写窗口**（R2 / P1：位置自带定义 —— "已定义但空"是合法状态）：
     *   新分配的簇由上层登记为"未写"；读它 = **逻辑零**，对它做**部分写** = 无需先读盘。
     *   有界表 + 相邻合并；表满时退化为"写实前写零"（并打印一行 ⇒ 透明 ✓，不静默 ✗）。
     */
#define STFS_ST_UNWRITTEN_MAX 64u
    struct {
        uint64_t first;      /* 起始簇 */
        uint64_t count;      /* 连续簇数（>0 才有效） */
    } unwritten[STFS_ST_UNWRITTEN_MAX];
    uint32_t unwritten_n;                 /* 已用条目数 */
    uint32_t unwritten_fallback_zero;     /* 因表满而退化"按需写零"的次数（可观测 ✓） */
    /*
     * R1a observable surface (task book section 7): count every device write and its bytes,
     * so we can tell WHERE a slow append spends its time (relayout? commit growth? media?).
     * Read-only counters; never affect behaviour.
     */
    uint64_t io_write_calls;
    uint64_t io_write_bytes;
    uint64_t io_read_calls;
    uint64_t io_read_bytes;
    /*
     * **位图缓存的事实大小**（2026-11-20 加性追加；既有字段偏移不变）。
     *
     * 为什么必须有它：缓存槽的跨步是**磁盘格式常量**
     * （`STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES`，`st_slot_mem()` 按它跨步），
     * 而这块内存由**调用方**分配。此前本层只拿到指针 + 槽数、**拿不到字节数** ⇒
     * 调用方一旦算错（典型：把 slots × stride 算成 0）就是**静默越界写**，
     * 库侧没有任何判据会红 —— 只能等驱动/堆检测器炸。
     *
     * 语义（唯一一种说法，不兼容"0 当没给"）：
     *   · `cache_memory != NULL` ⇒ 本字段**必须** ≥ `slot_count ×
     *     STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES`，否则 `stfs_st_open` 返回
     *     `STFS_ERR_BUFFER_TOO_SMALL`（**专用码**，不复用 `INVALID_ARG`）；
     *   · `cache_memory != NULL && cache_bytes == 0` ⇒ **拒绝**（这正是"调用方算成 0"的形态，
     *     老 ctx 传 0 也走这条 —— **不许**当成"没给"而静默启用默认 8 槽）；
     *   · `cache_memory == NULL` ⇒ 本字段必须为 0（有长度没指针是两个互相矛盾的事实）；
     *   · 未启用位图（`STFS_ST_OPEN_NO_BITMAP`）时本字段不参与判定。
     */
    uint32_t cache_bytes;
    uint32_t reserved5;
} STFS_ALIGN8 stfs_st_context_t;

STFS_STATIC_ASSERT(sizeof(stfs_st_context_t) % 8u == 0,
                   "上下文大小必须是 8 的倍数（STFS_ALIGN8 的结构体不得有隐式尾部填充差异）");

/**
 * 打开存储层：绑定 L4 上下文与几何，探测容量/只读/写保护，载入（或重建）位图。
 *
 * @param ctx        调用方提供并填好的上下文（见上面各字段说明）
 * @param handle_out 成功时写入句柄（= ctx 地址，与包 20 "指针即句柄"一致）
 *
 * 失败语义：**位图损坏不会导致失败**（派生数据，重建即可，见 AC-30.4）；
 * 几何非法、端序不支持、簇工作区缺失等**确定性**问题才返回错误。
 */
stfs_status_t stfs_st_open(stfs_st_context_t *ctx, stfs_handle_t *handle_out);

/* ==========================================================================
 * 7. IO：字节范围（载荷空间）与整簇
 * ========================================================================== */

/**
 * 字节范围 IO 选项。
 *
 * `offset` 是**载荷空间**字节偏移：`cluster = offset / payload_bytes`，
 * 簇内偏移 `= offset % payload_bytes`。载荷空间连续，因此上层（40/70）
 * 既可按簇寻址，也可做任意字节范围的读写（含跨簇、非 4 KB 对齐）。
 */
typedef struct stfs_st_io_options {
    uint32_t struct_size;   /* = sizeof(stfs_st_io_options_t) */
    uint32_t verify;        /* 读：stfs_verify_mode_t；写：忽略 */
    uint32_t purpose;       /* 写：STFS_ST_PURPOSE_* */
    uint32_t flags;         /* 保留，必须为 0 */
    uint64_t offset;        /* 载荷空间字节偏移 */
    uint32_t length;        /* 字节数（> 0） */
    uint32_t reserved0;
    uint8_t *buf;           /* 读：输出；写：输入（调用方提供） */
    uint32_t buf_len;       /* ≥ length */
    uint32_t reserved1;
    uint64_t account_bytes; /* 写：本次请求伴随的**新分配**字节数（0 = 原地写） */
} STFS_ALIGN8 stfs_st_io_options_t;

/**
 * IO 结果。
 *
 * **本结构的 out 在任何返回值下都有效**——与包 20 `sector_write` 同一例外，
 * 理由相同：错误路径同样承载事实链（哪个簇校验不过、期望/实际 CRC 各是多少、
 * 修复写是否发起、是否留下未登记的完整性缺口）。
 */
typedef struct stfs_st_io_result {
    uint32_t struct_size;
    uint32_t bytes_done;
    uint32_t clusters_touched;
    uint32_t reserved_pad0;    /* B7：显式空位，把 `bad_cluster` 顶到 8 字节边界（不隐式填充） */
    stfs_cluster_t bad_cluster; /* 首个校验失败的簇号；STFS_ST_CLUSTER_NONE = 无（B7：随地址宽度宽到 64 位） */
    uint64_t bad_lba;          /* 该簇的起始 LBA（**具体位置**，AC-30.2） */
    uint32_t crc_expected;
    uint32_t crc_actual;
    uint32_t repair_attempted; /* 读错误触发了写修复（是**写**操作） */
    uint32_t repair_succeeded;
    uint32_t integrity_gap;    /* 写已生效但补充登记缺失（20 包 supplement_registered == 0） */
    uint32_t quick_retry;      /* 走了快速重试（**写已生效**，禁止重发） */
    stfs_subject_t affected_bitmap; /* 本次坏道登记触及的分片主体（若 affected_valid） */
    uint32_t affected_valid;
    uint32_t bad_sector_reported;   /* 读失败已登记进位图的扇区数 */
    uint32_t reserved0;
    uint32_t reserved1;
} STFS_ALIGN8 stfs_st_io_result_t;

/*
 * B7：`bad_cluster` u32→`stfs_cluster_t`（u64）。本结构此前**没有**宽度断言，
 * 本次一并锁死，避免以后有人"顺手"再挪字段却不知道把它挪到了隐式填充上。
 *
 * 形变：104 B → **112 B**（`bad_cluster` 8 B + 显式空位 `reserved_pad0` 4 B），
 * 自然对齐、**零隐式填充**（56 是 8 的倍数，`stfs_subject_t` 40 B ⇒ 96 处收尾）。
 * 该结构是**运行时**结果（caller 分配、`struct_size` 自描述），不落盘；
 * 但 ABI 上是**破坏性**变更——旧调用方按 104 B 分配会越界写 8 B，故必须重新编译链接，
 * 见交接报告"ABI 变更清单"与裁定项 R1（本批不自行抬 `STFS_ABI_MAJOR/MINOR`）。
 */
STFS_STATIC_ASSERT(sizeof(stfs_st_io_result_t) == 112u,
                   "stfs_st_io_result_t 必须恰为 112 字节（B7 地址宽度宽化后的锁定值）");
STFS_STATIC_ASSERT(offsetof(stfs_st_io_result_t, bad_cluster) == 16u,
                   "bad_cluster 必须在偏移 16（8 字节对齐、无隐式填充）");
STFS_STATIC_ASSERT(offsetof(stfs_st_io_result_t, bad_lba) == 24u,
                   "bad_lba 必须在偏移 24");
STFS_STATIC_ASSERT(offsetof(stfs_st_io_result_t, affected_bitmap) == 56u,
                   "affected_bitmap 必须在偏移 56");
STFS_STATIC_ASSERT(offsetof(stfs_st_io_result_t, affected_valid) == 96u,
                   "affected_valid 必须在偏移 96（位图 40 字节收尾处）");
STFS_STATIC_ASSERT(sizeof(stfs_st_io_result_t) % 8u == 0u,
                   "stfs_st_io_result_t 必须 8 字节对齐可整除");

/** 读：任意字节范围（`verify` 决定是否校验簇头 CRC32C）。 */
stfs_status_t stfs_st_read(stfs_handle_t handle, const stfs_st_io_options_t *opts,
                           stfs_st_io_result_t *out);
/**
 * 写：任意字节范围。
 *
 * - `account_bytes > 0` 时先过保留空间闸门（`INV-8`，在**任何设备写之前**）；
 * - 部分簇写走读-改-写，**目标簇必须先可信**：校验通过，或整簇全 0（视为未写入、
 *   借这次写初始化）；非 0 且校验不符一律返回 `CORRUPT`——这与 `opts->verify`
 *   无关，不允许在损坏内容上重算 CRC 把"损坏"静默变成"有效"（README R-3）。
 */
stfs_status_t stfs_st_write(stfs_handle_t handle, const stfs_st_io_options_t *opts,
                            stfs_st_io_result_t *out);
/*
 * ★判据② 的**调用方侧**配套（加性；2026-12-09）：一次合并请求最多承载多少**载荷**字节。
 *
 * 这是"窗口"的**唯一事实源**：30 内部的合并循环用它，调用方也用它算簇工作区够不够
 * （见下面的 `STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE`）。窗口取 128 KiB 而不是刚好
 * 64 KiB 的理由见 `storage.c` 的合并实现注释（载荷 4088 B 不整除 64 KiB ⇒ 16 簇/次要 17 次，
 * 33 簇/次只要 8 次，仍然每次 ≥64 KiB）。
 */
#define STFS_ST_REQMERGE_WINDOW_BYTES (128u * 1024u)

/**
 * 覆盖合并窗口所需的**调用方簇工作区字节数**（`cluster_scratch_bytes` 的充分值）。
 *
 * 组成 = 1 簇基础（逐簇整簇读 / 部分簇写的读-改-写仍用 `cluster_scratch[0, cluster_size)`）
 *      + ceil(窗口 / 每簇载荷) 个**整簇镜像**（写合并的 staging 与读合并的尾部暂存都在这段）。
 * 4 KiB 簇 ⇒ 1 + ceil(131072/4088) = 34 簇 = **139,264 B**（比"只给 1 簇"多 135,168 B）。
 *
 * 为什么按**载荷**、却按 `cluster_size` 折算 staging：窗口是按"一次请求承载的用户数据"
 * 定的（判据是 ≥64 KiB 的用户数据），故簇数 = ceil(窗口/载荷)；而 staging 里每个簇镜像
 * 是**整簇**（簇头 8 B 不能省），所以要乘 `cluster_size`。
 *
 * 给 **1 簇**（旧行为 / 两个平台驱动当前取值）⇒ staging = 0 ⇒ 写合并自动退回逐簇，
 * 读数与旧路径**逐字不变**；读合并的尾部暂存同样退回。故本宏是**纯调用方内存预算**，
 * 不改任何结构体、不改 ABI、不改关掉开关时的行为。
 */
#define STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(cluster_size)                     \
    ((uint32_t)((uint64_t)(cluster_size) *                                           \
                (1ull + ((uint64_t)STFS_ST_REQMERGE_WINDOW_BYTES +                    \
                         (uint64_t)STFS_STORAGE_CLUSTER_PAYLOAD_BYTES((uint64_t)(cluster_size)) - 1ull) / \
                        (uint64_t)STFS_STORAGE_CLUSTER_PAYLOAD_BYTES((uint64_t)(cluster_size)))))

/**
 * ★判据②：**顺序请求合并**开关（默认 0 = 逐簇旧路径，行为与读数逐字不变）。
 *
 * 打开后，`stfs_st_read` / `stfs_st_write` 对"整簇对齐的连续段"把多簇合成一次设备
 * 请求（窗口 `STFS_ST_REQMERGE_WINDOW_BYTES` = 128 KiB；到段尾/请求尾提前收口）：
 *   · 读：批量入口 `stfs_st_read_clusters`，暂存用**调用方的目的缓冲**（不新增内存）；
 *   · 写：把 n 个已封簇拼进**调用方簇工作区中超出 1 簇的那部分**再整段写
 *     （`cluster_scratch_bytes > cluster_size` 才有 staging；只给 1 簇的调用方自动退回逐簇）。
 *     调用方要"真吃到合并"就按 `STFS_ST_CLUSTER_SCRATCH_BYTES_FOR_REQMERGE(cluster_size)` 给。
 *
 * **消费面（2026-12-09 查死；别再按"驱动数据读写的地基"理解）**——一条三环链，缺最后一环：
 *   ① 本开关**唯一形状正确的消费者 = 40 的整对象范围写**：`cow.c:304` 的
 *      `stfs_meta_object_write_prepared()`（n 簇连续、簇对齐、整载荷长）；K=32 的形态就是 pack 镜像。
 *      `cow.c` 自己的注释原文："要再往下压，需要包 30 提供'连续多簇一次设备写'的公开入口" —— 就是本开关。
 *   ② 两平台驱动**不直接**用它：驱动经 05 → 40，40 的数据面走 `stfs_st_read_clusters` /
 *      `stfs_st_write_clusters_headed`（显式批量入口，自带 staging）⇒ 文件/分页读写与它无关。
 *   ③ ①那个消费者要活，得先有 pack；而 `pack_scratch` 只存在于 40 的包内头（`meta.h:1778`），
 *      `fs-api-design/stfs.h` 零命中 ⇒ 05 的 `stfs_volume_meta_mem_t` 没有该字段 ⇒ **驱动今天给不出来**
 *      （不是性能/正确性否决，是接线口在冻结面）⇒ **生产（两驱动）0 收益**。
 *   实测（`--pack on`、4×4000 B、**收纳那一次关闭**）：设备写 **55 → 24**（Δ=−31，写字节不变）——
 *   这是本开关今天唯一可复现的收益，也是它存在的理由；**不要**把它当成驱动数据读写的地基。
 *   ⚠ 而 pack 自身在真实负载下有 **P1 设计缺陷**（逐对收纳 ⇒ 半空包：空间 4.36× / 写 2.45×，
 *   见 `docs/PACK-PAIRWISE-2026-12-09.md`）⇒ 在 pack 修好之前，本开关的收益只出现在一个**本身待修**的
 *   形态里，仍算**纸面收益**。
 *
 * 契约不变：读仍逐簇验 CRC32C；写仍由 `stfs_st_cluster_seal` 封簇；错误码/部分成功语义不变。
 * 这是**全局**开关（与包 40 的 reader 开关同一形态），不是每卷设置。
 */
void stfs_st_reqmerge_set(int on);

/**
 * ★task-127（判据② 第二半）：**提交窗口写合并**开关（默认 0 = 关，读数与今天逐字相同）。
 *
 * 打开后，调用方在"一次逻辑提交"的对象写区间外包一层 begin/end：
 *   · begin：把本上下文设为窗口（全局单例，另一个上下文开着窗 ⇒ BUSY）；
 *   · 窗口内**整簇、簇对齐**的写不立即下发，而是按 LBA 升序攒进**调用方簇工作区中超出
 *     1 簇的那段 staging**（与 `stfs_st_reqmerge_set` 同一块内存，不新增分配、不改结构体）；
 *   · end：按 LBA 升序把**相邻簇拼成一次设备写**，失败原样上浮（调用方据此作废本次提交）。
 *
 * 为什么安全（顺序不变，只合并"同侧"的写）：
 *   · 任何读（`stfs_st_sector_read`）、任何非整簇/非对齐/重复簇的写、任何 `stfs_st_flush`
 *     与 `stfs_st_close` 都会**先把窗口排空**再继续 ⇒ 没有"读到还没落盘的内容"的窗口；
 *   · 生产侧唯一调用点是 40 的**阶段 C**（写新对象：此刻没有任何已提交指针指向它们），
 *     end 在日志桥（C1b）与提交前屏障（C2）**之前** ⇒ 顺序与今天同一条，只会更强；
 *   · 累计统计 `sum(分桶 bytes) == io_write_bytes` 仍恒成立（合并段的字节按各簇自己的
 *     站点分摊；`calls` 记在段首站点上 —— 合并会改变站点归属，但不会让两笔账对不上）。
 *
 * 两个诚实的局限：
 *   ① 缓冲中的写**先返回成功**，真失败在 end/flush 时暴露（40 把它当"阶段 C 失败"⇒ 本次
 *      提交作废；不会出现"提交点已落、对象没写"）；合并段的 integrity_gap/quick_retry
 *      汇总到 end 的出参，40 今天不消费这两个标志；
 *   ② 全局单例：并发提交拿到 BUSY（今天两个驱动的 `cluster_scratch_bytes` 都是 1 簇 ⇒
 *      `begin` 直接返回 OK 且不生效 —— 驱动侧**未接线**，收益只在宿主工具与将来的调用方）。
 */
void stfs_st_write_window_set(int on);
int  stfs_st_write_window_on(void);

/** 开窗（幂等；开关关/工作区只有 1 簇 ⇒ 不开窗、返回 OK，`active()` 回报 0）。 */
stfs_status_t stfs_st_write_window_begin(stfs_handle_t handle);

/** 关窗并落盘。`out_*` 收合并段的完整性缺口/快速重试汇总（可为 NULL = 不关心）。 */
stfs_status_t stfs_st_write_window_end(stfs_handle_t handle, uint32_t *out_integrity_gap,
                                       uint32_t *out_quick_retry);

/** 1 = 本上下文正开窗（写真的会被缓冲）；0 = 没开（逐簇旧路径）。 */
int stfs_st_write_window_active(stfs_handle_t handle);

/* 窗口自证计数（诊断/取证；关着时恒 0）。buffered = 被缓冲的簇次数，
 * flushed = 窗口落盘发出的设备写次数，runs = 其中合并段（≥2 簇）的段数。 */
extern unsigned long long g_stfs_st_wcwin_buffered;
extern unsigned long long g_stfs_st_wcwin_flushed;
extern unsigned long long g_stfs_st_wcwin_runs;
/* 开关/闸门自证：begin 被调了几次、成功几次、每种拒收原因各几次
 * （0=没槽位 1=非整簇 2=保留 3=源就是缓冲 4=本窗口内重复簇 5=窗口满）。
 * 驱动侧把它们接成诊断键 WcBeginCall/WcBeginOk/WcRej*，客机一轮就能判读。 */
extern unsigned long long g_stfs_st_wcwin_begin_calls;
extern unsigned long long g_stfs_st_wcwin_begin_ok;
extern unsigned long long g_stfs_st_wcwin_rej[6];


/** 读整簇载荷（`buf_len ≥ payload_bytes`）。 */
/**
 * ★批量簇读（加法式；默认按调用方给的缓冲）：一次设备读 n 个**连续**簇，
 *   在内存里逐簇校验簇头 CRC，然后**原地压缩**成 n 段 payload（每段 payload_bytes）。
 *
 * 错误语义与 `stfs_st_cluster_read` 一致，并额外如实给出**部分成功**：
 *   · 设备读失败 ⇒ 返回原错误、`bytes_done=0`（批量层无法知道已经落了多少簇，不猜）；
 *   · 第 i 簇 CRC 失败 ⇒ `STFS_ERR_CORRUPT`，`out->bad_cluster = first+i`、
 *     `out->bad_lba = 该簇起始 LBA`、`bytes_done = i*payload_bytes`（前 i 簇**仍有效**）；
 *   · 全成功 ⇒ `bytes_done = n*payload_bytes`、`clusters_touched = n`。
 *
 * @param buf     容量必须 ≥ n*cluster_bytes（读整簇镜像；返回时按 payload 紧凑排列）。
 * @param verify  STFS_VERIFY_NONE / STFS_VERIFY_CRC32C（AND_REPAIR 需要逐簇 scratch，批量不做）。
 */
stfs_status_t stfs_st_read_clusters(stfs_handle_t handle, stfs_cluster_t first,
                                    uint32_t n, uint8_t *buf, uint32_t buf_len,
                                    uint32_t verify, stfs_st_io_result_t *out);
stfs_status_t stfs_st_cluster_read(stfs_handle_t handle, stfs_cluster_t cluster,
                                   uint8_t *buf, uint32_t buf_len, uint32_t verify,
                                   stfs_st_io_result_t *out);
/** 写整簇载荷（`buf_len ≥ payload_bytes`；整簇写无需读-改-写）。 */
/**
 * **分配即初始化**：把一簇写成「全 0 载荷」（簇头 CRC 由本层封）。
 * 用途：新分配的簇在**真实介质**上可能残留旧数据（CRC 无效且非全 0），
 * 而本层的读-改-写前置检查会拒绝这种簇（见 st_write_cluster_span 的注释）⇒
 * 先把簇初始化成合法状态，后续的任何部分写才成立。
 * 走的是 `len == payload_bytes` 快路 ⇒ **不读、不做 RMW**。
 */
/**
 * **R2：登记"已分配未写"窗口**（P1：位置自带定义 —— 已定义但空是合法状态）。
 * 读该窗口内的簇 = **逻辑零**；对它做**部分写** = 无需先读盘（杜绝"靠盘上恰好是 0"的假设 ✗）。
 * 表满（STFS_ST_UNWRITTEN_MAX，先做相邻合并）⇒ 返回 STFS_ERR_NO_SPACE 并打印一行：
 * 调用方应退化为"先写零再写实"的保守路径（**显式、可见** ✓，不静默 ✗）。
 */
/**
 * **整簇一次写**：把 [头 head_len 字节][数据 data_len 字节] 组合成一整簇后**一次**写出 ✓
 * （每块 1 次介质 IO；替代"块头 + 载荷"两次 ✗）。
 * 未写簇（见 `stfs_st_mark_unwritten`）⇒ 未覆盖部分视为零、**无需读盘** ✓；
 * 已写簇 ⇒ 未覆盖部分必须保留 ⇒ 内部读-改-写（诚实 ✓）。要求 head_len + data_len ≤ 8 + payload。
 */
stfs_status_t stfs_st_cluster_write_headed(stfs_handle_t handle, stfs_cluster_t cluster,
                                           const uint8_t *head, uint32_t head_len,
                                           const uint8_t *data, uint32_t data_len,
                                           uint32_t purpose, stfs_st_io_result_t *out);

/* ── Step D0（2026-12-31，W1B Step D）：可重入簇写/读（调用方私有 scratch） ──────
 * 旧入口（上）保持原语义（共享 ctx->cluster_scratch / 写窗口 / unwritten 表 / 坏道登记 / 统计）。
 * 以下入口供无锁数据面（40 prepare_data）并发调用：
 *   · 只用调用方 scratch（>= cluster_size），不读写 ctx->cluster_scratch / ctx->unwritten[] /
 *     写窗口（g_st_wc*）；不更新 ctx->stats、全局诊断计数/数组、坏道位图（不登记坏道）；
 *   · 写模式由调用方显式指定：FRESH = 新/预留簇（未覆盖部分按逻辑零，不读盘）；
 *     EXISTING = 已写簇（读入 scratch、验 CRC 后 RMW；原内容非零且 CRC 不符 ⇒ CORRUPT）；
 *   · 写直接经 safepath 下发（不进写窗口），失败返回码与 out 的缺口/快速重试/bad_cluster/
 *     bad_lba 口径与旧 headed 入口一致；预留簇的归还/回退由调用方负责；
 *   · 读只支持 NONE / CRC32C（AND_REPAIR 需要写修复，返回 INVALID_ARG），不登记坏道。
 * 并发：同卷多线程可同时调用（各自 scratch + 宿主设备回调可并发）；
 * stfs_st_unwritten_consume_range 例外——它改共享 unwritten 表，须在既有串行化（40 lib_lock）内调用。 */
#define STFS_ST_REENT_HEADED_FRESH    1u  /* 新/预留簇：未覆盖部分 = 逻辑零，零读盘 */
#define STFS_ST_REENT_HEADED_EXISTING 2u  /* 已写簇：先读入 scratch 验 CRC，再 RMW 保留未覆盖部分 */

stfs_status_t stfs_st_cluster_write_headed_ex(stfs_handle_t handle, stfs_cluster_t cluster,
                                              uint8_t *scratch, uint32_t scratch_bytes,
                                              const uint8_t *head, uint32_t head_len,
                                              const uint8_t *data, uint32_t data_len,
                                              uint32_t purpose, uint32_t mode,
                                              stfs_st_io_result_t *out);

stfs_status_t stfs_st_cluster_read_ex(stfs_handle_t handle, stfs_cluster_t cluster,
                                      uint8_t *scratch, uint32_t scratch_bytes,
                                      uint8_t *buf, uint32_t buf_len, uint32_t verify,
                                      stfs_st_io_result_t *out);

/** 从共享未写表中消去 [first, first+count)（commit/abort 等持锁短路径调用；改共享状态）。 */
stfs_status_t stfs_st_unwritten_consume_range(stfs_handle_t handle, stfs_cluster_t first,
                                              uint32_t count);

stfs_status_t stfs_st_mark_unwritten(stfs_handle_t handle, stfs_cluster_t first,
                                     uint32_t count);

stfs_status_t stfs_st_cluster_init(stfs_handle_t handle, stfs_cluster_t cluster,
                                   uint32_t purpose, stfs_st_io_result_t *out);

/**
 * ★批量簇写（加法式）：一次设备写 n 个**连续**簇，每簇 = [16 B 块头][cap 字节数据][零填充]。
 *   · 每簇的簇头/CRC 仍由 30 的唯一实现（stfs_st_cluster_seal）生成；
 *   · staging 由调用方给（40 的 io_scratch，容量必须 ≥ n*cluster_bytes）；取不到就由调用方退回逐簇；
 *   · 超时/只读/io_stuck 判据全部复用带站点入口 `stfs_st_sector_write_site`（不另写一套）；
 *   · 不跨段：调用方只对同一连续段、且整块被完整覆盖的块调用。
 */
stfs_status_t stfs_st_write_clusters_headed(stfs_handle_t handle, stfs_cluster_t first,
                                            uint32_t n, const uint8_t *heads, uint32_t head_len,
                                            const uint8_t *datas, uint32_t data_len,
                                            uint8_t *staging, uint32_t staging_len,
                                            uint32_t purpose, stfs_st_io_result_t *out);
stfs_status_t stfs_st_cluster_write(stfs_handle_t handle, stfs_cluster_t cluster,
                                    const uint8_t *buf, uint32_t buf_len,
                                    uint32_t purpose, stfs_st_io_result_t *out);

/* ==========================================================================
 * 8. 批量提交（与 L3 数据面 ring 对接）
 * ========================================================================== */

/** 一条批量操作。 */
typedef struct stfs_st_batch_op {
    uint32_t struct_size;   /* = sizeof(stfs_st_batch_op_t) */
    uint32_t kind;          /* STFS_ST_OP_* */
    uint32_t verify;        /* 读：stfs_verify_mode_t */
    uint32_t purpose;       /* 写：STFS_ST_PURPOSE_* */
    uint64_t offset;        /* 载荷空间字节偏移 */
    uint32_t length;
    uint32_t reserved0;
    uint8_t *buf;
    uint64_t account_bytes;
} STFS_ALIGN8 stfs_st_batch_op_t;

typedef struct stfs_st_batch_result {
    uint32_t struct_size;
    uint32_t ops_done;
    uint32_t ops_failed;
    uint32_t first_failed_index;
    stfs_status_t first_error;
    uint32_t writes_issued;   /* 实际落盘的写条目数（顺序可断言，AC-30.8） */
    stfs_seq_t commit_seq;    /* 本批提交序号；0 = 未提交 */
    stfs_seq_t acked_seq;     /* ring 适配：已确认最高序号；**可跳跃** */
    uint32_t slots_acked;
    uint32_t slots_skipped;
    uint32_t crc_mismatch;    /* 载荷 CRC 不符、被拒绝执行的槽位（不得执行未校验载荷） */
    uint32_t reserved0;
} STFS_ALIGN8 stfs_st_batch_result_t;

/*
 * **表面收窄（2026-11-13）**：批量原语的两个入口已挪至**包内 SPI 头**
 * `storage_internal.h`（不进公开 ABI）：
 *   · `stfs_st_batch_run()` —— 只被本包的 S2 主入口与 ring 变体复用，库外消费者 0；
 *   · `stfs_st_batch_run_ring()` + `stfs_st_slot_decode_fn` —— 数据面 ring 接线未落地，
 *     库外消费者 0。
 * 判据与举证：`STFS-COORD/15-C债务裁定-lib-20-30.md`（含"库外写路径各自持有提交点"
 * 的实测）。**上层要批量提交，请用本节的公开入口 `stfs_st_batch_run_and_discard()`**
 * ——顺序由函数体钉死（先落盘 → 推进 commit_seq → 再丢），不靠调用方自觉。
 */

/* ==========================================================================
 * 8b. 提交后丢弃（TRIM / UNMAP）—— SSD 小优化 S2（**加性**、缺省空操作）
 *
 * 定位：本层只做"**怎么和盘说话**"，不改变任何盘上结构，也不参与正确性
 * （被 discard 的簇本来就已声明为不再使用）。三条硬约束：
 *
 *   ① **可选能力**：设备（包 20 的 `stfs_sp_device_t`）没有 discard 回调 ⇒
 *      全部入口降级为**空操作**（`noop_reason == NOOP_UNSUPPORTED`、零设备 I/O）⇒
 *      老 HDD 上的行为与未接本能力时**逐字相同**。另可用
 *      `STFS_ST_OPEN_NO_DISCARD` 在卷层无条件关掉（= 工具的 `--no-discard`）。
 *   ② **只在提交之后丢**：被 discard 的数据不可读回；若在提交之前丢，崩溃后
 *      回滚/重放会撞上"已变未定义内容"的簇 ⇒ 崩溃一致性语义被破坏。
 *      因此本层提供 `stfs_st_batch_run_and_discard()`：**批内写入与提交序号推进
 *      全部完成后**才下发 discard——顺序由函数体固定，不靠调用方自觉。
 *      （`stfs_st_discard_clusters()` 是**已提交之后**才能用的低级入口，
 *      调用方对"是否已提交"负责；两条入口的文档各写明这一点。）
 *   ③ **不许擦到元数据**：`stfs_st_discard_range()` 只接受**落在某一个几何段
 *      （数据区）之内**的整段范围。冻结布局的元数据区（兼容区/主总账/引导表/
 *      事件区/借用区/副总账及其隔离带）在分区中部——越过它的 discard 会**真的
 *      擦掉**那些区。越界一律 `STFS_ERR_INVALID_ARG`，**拒绝而不是夹取**。
 *
 * 对齐：本层只按**簇**发 discard（`cluster → LBA × 簇扇区数`），因此段永远是
 * 簇对齐的；合并按"LBA 连续"判定，跨几何段不会被误合（段间 LBA 不连续）。
 * ========================================================================== */

/** 一次 discard 请求的单次下发上限（扇区）＝ 32 MiB，与包 20 的单次 I/O 上限同口径。 */
#define STFS_ST_DISCARD_CHUNK_SECTORS 65536u

/** `stfs_st_discard_result_t::noop_reason` 的取值。 */
#define STFS_ST_DISCARD_NOOP_NONE         0u /* 正常：确实下发了 discard */
#define STFS_ST_DISCARD_NOOP_DISABLED     1u /* 卷层开关 STFS_ST_OPEN_NO_DISCARD */
#define STFS_ST_DISCARD_NOOP_UNSUPPORTED  2u /* 设备不支持（老 HDD 常见） */
#define STFS_ST_DISCARD_NOOP_EMPTY        3u /* 没有待丢弃的簇（入参为空） */
#define STFS_ST_DISCARD_NOOP_BATCH_FAILED 4u /* 批内有失败 ⇒ 放弃丢弃（见入口文档） */

/**
 * discard 结果。**任何返回值下都有效**（与 `stfs_st_io_result_t` 同一例外）：
 * 尤其是"空操作"必须能被人一眼看出**为什么**没丢（`supported` + `noop_reason`），
 * 不许静默。
 */
typedef struct stfs_st_discard_result {
    uint32_t struct_size;
    uint32_t supported;   /* 1 = 设备声明支持 discard（与本次是否真的下发无关） */
    uint32_t noop_reason; /* STFS_ST_DISCARD_NOOP_* */
    uint32_t runs;        /* 实际下发的 discard 段数（连续簇已合并；0 = 未下发） */
    /* **成功完成**丢弃的簇数。口径（Lead 2026-11-12 裁定，如实性优先）：
     *   · 越界/无法换算而跳过的簇 ⇒ 计入 `skipped`，**不计入本字段**；
     *   · **失败的段既不计入本字段、也不计入 `skipped`** —— 它是"没做成"，
     *     硬凑 `clusters + skipped == count` 等于把失败藏进两个计数之一；
     *   · 失败返回时本字段 = **已真正成功的那部分**（不是"计划丢弃的全部"）。
     * 为什么要写这么细：本字段原先在错误路径上报 `count - skipped`（把失败段也算成
     * 已丢弃），调用方只看它会以为"全丢完了" —— 那是会骗人的字段。 */
    uint64_t clusters;
    uint64_t sectors;     /* 实际下达 discard 的扇区数（**簇对齐**） */
    uint64_t skipped;     /* 越界/无法换算而被跳过的簇数（可见降级，不静默） */
    uint64_t reserved0;
} STFS_ALIGN8 stfs_st_discard_result_t;

/**
 * 卷当前是否**会**下发 discard（设备支持 ∧ 未置 `STFS_ST_OPEN_NO_DISCARD`
 * ∧ 非只读 ∧ 非写保护）。**只读查询，不发任何 I/O**——供工具打印
 * "默认行为"与做"降级路径"取证。
 */
int stfs_st_discard_capable(stfs_handle_t handle);

/**
 * ★task-100：对一段**连续簇** [first, first+count) 告知设备「可用 TRIM 回收」
 * （`host.deallocate` 的 30 层入口；簇→LBA 换算归本层唯一实现 `stfs_st_cluster_lba`）。
 *
 * 契约（与旧 discard 族同一立场，但**不复用** spdev 的 discard 通道）：
 *   · **可选优化**：宿主没给 `deallocate`、旧宿主 `struct_size` 不够、置了
 *     `STFS_ST_OPEN_NO_DISCARD`、设备不支持 ⇒ 返回 `STFS_ERR_NOT_SUPPORTED` 且零回调；
 *   · 只读 / 写保护 ⇒ `STFS_ERR_READ_ONLY` / `STFS_ERR_DEVICE_WRITE_PROTECTED`；
 *   · 调用方契约：该范围的数据**必须已经归还/不再被引用**（本层没有空闲簇位图，
 *     结构上无法回答「这簇现在空闲吗」）；在活数据上调它 = 静默数据损坏；
 *   · **调用必须发生在 `host.free_clusters` 返回 OK 之后**（40 的 cow.c 唯一挂点），
 *     而且宿主必须保证「被 deallocate 的 LBA 在 TRIM 完成前不被重新分配并写入」
 *     （顺序不变量；driver 的 pending-trim 队列 + 分配闸门负责）；
 *   · 失败不回滚、不影响写路径：返回码只作诊断，调用方忽略即可。
 *
 * 连续簇在簇空间里相邻，但跨几何段时 LBA 不连续 ⇒ 本层按段拆成多个连续 LBA 区间
 * 逐个回调（与 `stfs_st_discard_clusters` 的合并判据同一形状）。
 */
stfs_status_t stfs_st_deallocate_clusters(stfs_handle_t handle, stfs_cluster_t first,
                                          uint32_t count);

/**
 * 对 LBA 范围 [lba, lba+sectors) 下发 discard（**低级入口**）。
 *
 * **调用方契约（必须满足，本层结构上无法校验）**：
 *   1. 该范围所属的数据**已由 70/40 归还**（分配状态已经改了），且**相应事务已提交**；
 *   2. 本函数只负责"告知介质这些扇区可丢弃"，**不改变任何分配状态** —— 本层没有空闲
 *      簇位图（本包的位图是**坏道**位图，不是空闲位图），结构上无法回答"这簇现在空闲吗"。
 *
 * ⚠️ **错误调用的后果（必须让人看见）**：在**活数据**上下发 discard 会把介质内容
 * 变成未定义（TRIM 是设备侧提示，不保证可读回原值）⇒ **静默数据损坏**，而且
 * **没有任何一层能发现**：盘上不留"这里被 TRIM 过"的记录，CRC 校验也不会红
 * （扇区读回来可能是全 0/全 0xFF，而校验只对"有内容的簇头"生效）。
 * ⇒ 这条闸门只能由**调用方的纪律**守住；本层能做的是：越界/跨元数据段一律拒、
 * 失败如实回报"丢到哪儿为止"（`clusters` / `skipped` / `sectors`）。
 *
 * 本函数不替调用方判"是否已提交"（它无从知道提交点）。
 *
 * 闸门（任一不中即 `STFS_ERR_INVALID_ARG`，一次 I/O 都不发）：
 *   · `sectors == 0`；`read_only` / `write_protected` ⇒ 分别返回
 *     `STFS_ERR_READ_ONLY` / `STFS_ERR_DEVICE_WRITE_PROTECTED`（discard 是**写类**操作，
 *     AC-30.10 的闸门照旧适用）；
 *   · 范围**必须整体落在某一个几何段之内**（见本节 ③）；
 *   · 设备不支持 / 开关关闭 ⇒ **空操作** `STFS_OK` + `noop_reason`（不是错误）。
 */
stfs_status_t stfs_st_discard_range(stfs_handle_t handle, uint64_t lba, uint64_t sectors,
                                    stfs_st_discard_result_t *out);

/*
 * **表面收窄（2026-11-13）**：按簇丢弃的低级入口 `stfs_st_discard_clusters()` 已挪至
 * **包内 SPI 头** `storage_internal.h`（不进公开 ABI）——它是 S2 主入口
 * `stfs_st_batch_run_and_discard()` 的**内部实现**，库外唯一合理消费者（70 的回收路径）
 * 必须走主入口以取得顺序保证；05 的 `ea_discard` 走的是上面的扇区级
 * `stfs_st_discard_range()`。公开它会鼓励"先提交、后手工按簇丢"的两步分离。
 */

/**
 * **提交** 一批操作，然后对"该事务已释放的簇"成批 discard（**S2 的主入口**）。
 *
 * 顺序由函数体固定，不可能被调用方弄反：
 *   1. 先 `stfs_st_batch_run()` 逐条落盘（严格按数组顺序，不重排）；
 *   2. 有落盘成功 ⇒ 推进 `commit_seq`（**这一步之后**才允许丢）；
 *   3. 再对 `freed_clusters` 做合并 + 对齐 discard。
 *
 * 批内有失败（`out->ops_failed != 0`）⇒ **放弃丢弃**：此时"哪些写入真的提交了"
 * 与调用方给的"已释放簇"不再一一对应，**丢错/丢早比不丢危险**，故宁可不丢
 * （`noop_reason == STFS_ST_DISCARD_NOOP_BATCH_FAILED`）。
 *
 * `freed_clusters == NULL || freed_count == 0` ⇒ 等价于一次普通 `stfs_st_batch_run()`
 * （`noop_reason == NOOP_EMPTY`）——**既有调用方零改动即可继续用 `stfs_st_batch_run`**。
 */
stfs_status_t stfs_st_batch_run_and_discard(stfs_handle_t handle,
                                            const stfs_st_batch_op_t *ops, uint32_t count,
                                            uint32_t flags,
                                            const stfs_cluster_t *freed_clusters,
                                            uint32_t freed_count,
                                            stfs_st_batch_result_t *out,
                                            stfs_st_discard_result_t *discard_out);

/* ==========================================================================
 * 9. 持久化屏障
 * ========================================================================== */

typedef struct stfs_st_flush_result {
    uint32_t struct_size;
    uint32_t shards_written;   /* 落盘的脏位图分片数 */
    uint32_t device_barrier;   /* 1 = 设备屏障已通过宿主回调下发；0 = 无屏障原语 */
    uint32_t reserved0;
    /* **加性追加在尾部**（§14.3：不许插到既有字段之间，否则旧调用方按旧偏移读）。
     *
     * 为什么必须有这个字段：API 的 `stfs_flush_result_t` 有 `bytes_flushed`，而本层
     * 此前不报 ⇒ 装配层只能填**恒 0** —— 调用方读 0 会得出"这次刷盘写了 0 字节"，
     * 那是**会骗人的字段**（与"接口永远返回非 NULL"同族：没有判据会红）。
     *
     * 口径（可复算）：`shards_written * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES`。
     * 为什么这是**精确值**而不是估算：每个脏分片落盘就是**一条整记录**
     * （`st_slot_persist` 写 `STFS_STORAGE_BITMAP_SHARD_SECTORS` 个扇区，而布局头有
     * `STFS_STATIC_ASSERT(sizeof(stfs_storage_bitmap_shard_t) == 1024)` 把
     * "2 扇区 == 一条记录 == 1024 B"钉死）；写失败的分片不会计入 `shards_written`
     * （`st_slot_persist` 失败即整体返回错误，不返回"写了一半"的字节数）。
     *
     * **0 是合法事实**（没有脏分片 = 这次真没写字节），不是"没测"。 */
    uint64_t bytes_flushed;
} STFS_ALIGN8 stfs_st_flush_result_t;

/** 落盘脏位图分片；（若有）下发设备屏障。`sync != 0` 表示同步等待。 */
stfs_status_t stfs_st_flush(stfs_handle_t handle, uint32_t sync,
                            stfs_st_flush_result_t *out);

/* ==========================================================================
 * 10. 坏道位图（分片式责任主体）
 * ========================================================================== */

typedef struct stfs_st_shard_info {
    uint32_t struct_size;
    uint32_t shard_index;
    uint32_t valid;
    uint32_t bad_count;
    stfs_gen_t generation;
    uint64_t covered_from_lba;
    uint32_t covered_sectors;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_st_shard_info_t;

typedef struct stfs_st_bad_cluster_bitset_result {
    uint32_t struct_size;
    uint32_t shards_total;
    uint32_t shards_ok;
    uint32_t shards_bad;      /* 非空但校验失败（真正不可信） */
    uint32_t needs_rescan;   /* 1 = 有非空分片校验失败/读失败：位图知识不完整 */
    uint32_t shards_empty;   /* 从未写过的空分片（magic==0；与旧 st_shard_load 重建空片同义） */
    uint32_t shards_stale;   /* 旧世代分片（magic/shape/index 对但 epoch 不同；同旧语义=重建空片） */
    uint32_t shards_garbage; /* 非本格式的旧盘内容（magic 不符；format 不清位图区；同旧语义=空片） */
    uint32_t bad_clusters;   /* 置位的簇数（去重） */
    uint32_t reserved0;
    uint64_t bits_bytes;
} STFS_ALIGN8 stfs_st_bad_cluster_bitset_result_t;

/**
 * 批量扫描坏道位图，输出每簇 1 bit 的坏簇位图（2026-12-22：1TB 挂载根治）。
 * 顺序读完位图区每片 1024 B 记录，校验魔数/struct_size/shard_index/epoch/bad_count/crc32c；
 * 坏扇区 LBA 按本层分段映射折叠为卷内簇号（簇内任一扇区坏 ⇒ 该簇置位）。
 * bits_bytes >= ceil(cluster_count/8)；scratch_bytes >= 2048（>=2 片/批，越大批越大）。
 * 位图未启用 ⇒ NOT_SUPPORTED；校验失败的分片只置 needs_rescan 并跳过（不猜成好）。
 */
stfs_status_t stfs_st_bad_cluster_bitset(stfs_handle_t handle,
                                         uint8_t *bits, uint64_t bits_bytes,
                                         uint8_t *scratch, uint32_t scratch_bytes,
                                         stfs_st_bad_cluster_bitset_result_t *out);

/** 查询某扇区是否已登记为坏。 */
stfs_status_t stfs_st_is_bad_sector(stfs_handle_t handle, uint64_t lba,
                                    uint32_t *out_bad);

/**
 * 查询**某簇**是否已知坏（`AC-50.11` 的"输入侧"：让上层**提前**知道哪些簇坏，
 * 而不必等一次真读失败才知道）。
 *
 * **簇 → LBA 的换算归本包**（`stfs_st_cluster_lba`，第 15 节）——调用方（50/70/40）
 * 一律用本入口，**不得**自己换算 LBA（`10-公共约定` §14.4「一个规则只有一个实现点」）。
 *
 * 语义：簇内**任一**512 B 扇区被登记为坏 ⇒ 该簇不可用（`*out_bad = 1`）。
 * 位图粒度是扇区（`stfs_storage_layout.h:102-104`），粒度在这里**收敛为簇**：
 * 上层按簇寻址，一个坏扇区就足以让整个簇的读不可靠。
 *
 * 位图不可用时**不猜**（如实回报，纪律三）：
 *   · `STFS_ST_OPEN_NO_BITMAP` 打开、或几何里没给位图区 ⇒ `STFS_ERR_NOT_SUPPORTED`；
 *   · 簇号越界 / 扇区越界 ⇒ `STFS_ERR_INVALID_ARG`；
 *   · 句柄无效 ⇒ `STFS_ERR_INVALID_HANDLE`。
 * 调用方把这几种结果一律当"**查不到**"处理（退回反应式路径），**不得**当成"不坏"。
 */
stfs_status_t stfs_st_cluster_is_bad(stfs_handle_t handle, stfs_cluster_t cluster,
                                     uint32_t *out_bad);
/** 取分片信息（按需从介质载入；世代号取自权威记录）。 */
stfs_status_t stfs_st_shard_info(stfs_handle_t handle, uint32_t shard_index,
                                 stfs_st_shard_info_t *out);
/** 取分片的责任主体（`BAD_SECTOR_SHARD`，`a` = 分片号，`b` = 0，含当前世代）。 */
stfs_status_t stfs_st_shard_subject(stfs_handle_t handle, uint32_t shard_index,
                                    stfs_subject_t *out);

typedef struct stfs_st_report_result {
    uint32_t struct_size;
    uint32_t marked;             /* 本次置位的扇区数 */
    uint32_t already_marked;     /* 本来就已置位的扇区数 */
    uint32_t shards_changed;
    uint32_t written_to_repair;  /* 发起的修复写次数（action = WRITE_TO_REPAIR） */
    uint32_t migration_pending;
    uint32_t event_notified;
    /* 动作结果。契约：**`rc != STFS_OK` 时 == rc**；`rc == STFS_OK` 时它才是
     * MIGRATE / WRITE_TO_REPAIR 的真实结果（降级必须可见，见 AC-30.18）。 */
    stfs_status_t action_status;
    stfs_subject_t affected_shard;
    uint32_t affected_valid;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_st_report_result_t;

/**
 * 上报坏道并按 `action`（`stfs_bad_sector_action_t`）处置。
 *
 * | action | 语义 | 关键点 |
 * | :--- | :--- | :--- |
 * | `MARK_ONLY` | 只登记位图（分配器跳过） | 写穿落盘；只读设备返回 READ_ONLY |
 * | `WRITE_TO_REPAIR` | 登记 + 主动写一次触发固件重映射，然后重读 | 本质是**写**操作 |
 * | `MIGRATE` | 登记 + 数据迁移（低优先事件上报宿主） | 事件登记走宿主回调 |
 *
 * 只读设备上**任何** action 都返回 READ_ONLY / DEVICE_WRITE_PROTECTED：
 * 位图虽是派生数据，但必须跨挂载存续，本层不静默"只改内存"。
 */
stfs_status_t stfs_st_bad_sector_report(stfs_handle_t handle, uint64_t lba,
                                        uint32_t count, uint32_t action,
                                        stfs_st_report_result_t *out);

typedef struct stfs_st_scan_options {
    uint32_t struct_size;   /* = sizeof(stfs_st_scan_options_t) */
    uint32_t stop_after_bad; /* > 0：发现坏道即停止 */
    uint64_t from_lba;
    uint64_t sectors;
    uint8_t *scratch;       /* 调用方提供：批读缓冲 */
    uint32_t scratch_len;   /* 建议 ≥ 64 * 512 */
    uint32_t flags;         /* STFS_ST_SCAN_* */
} STFS_ALIGN8 stfs_st_scan_options_t;

/** 扫描标志：隔离确认坏道后主动写一次，触发固件重映射（设计稿 §11.2）。 */
#define STFS_ST_SCAN_REPAIR (1u << 0)

typedef struct stfs_st_scan_result {
    uint32_t struct_size;
    uint32_t scanned;
    uint32_t newly_bad;
    uint32_t read_errors;
    uint64_t first_bad_lba;
    uint32_t repaired;
    uint32_t affected_valid;
    stfs_subject_t affected_shard;
    uint32_t truncated;   /* 1 = 因 stop_after_bad / 错误提前结束 */
    uint32_t reserved0;
} STFS_ALIGN8 stfs_st_scan_result_t;

/**
 * 扫描介质并重建/补齐位图（AC-30.4 的"从扫描重建"）。
 *
 * 策略：按 `scratch` 容量分批读；批读失败再把该批逐扇区隔离定位
 * （坏道是扇区级事实，批读只告诉我们"这一带有问题"）。扫描读到的
 * 坏扇区登记进位图并落盘。
 */
stfs_status_t stfs_st_bad_sector_scan(stfs_handle_t handle,
                                      const stfs_st_scan_options_t *opts,
                                      stfs_st_scan_result_t *out);

/* ---------------------------------------------------------------- 位图"可用性"（加性，2026-11-11）
 * 为什么要有这个入口：位图是**派生数据**，它有三种"知识缺失"形态。调用方若只看
 * `stfs_st_cluster_is_bad() == 0`，会把"**没有已知坏道**"误读成"**这一簇是好的**"：
 *   ① 本次挂载**没启用位图**（`STFS_ST_OPEN_NO_BITMAP`，或几何里没给位图区）；
 *   ② 位图被**重建过且尚未跑完一轮扫描**（`needs_rescan == 1`）；
 *   ③ 有脏分片**未经持久化就被淘汰**（`evict_unpersisted > 0` —— 只读挂载下的 R-9 路径，
 *      本次会话刚发现的坏道知识丢了）。
 * `trusted == 1` 才允许把"BAD 类条目为空"当成"介质没有已知坏道"。
 *
 * 与 `STFS_ALLOC_FLAG_BITMAP_UNTRUSTED`（`stfs.h` 分配器条目 flags）的关系：
 * `trusted == 0` 时，分配器**必须**给条目置该位（"BAD 类条目不可信，不得据此丢弃/复用簇"）。
 * 本入口只是**事实源**，不替分配器做决定（本层不做分配）。
 *
 * 只读、零设备 I/O、无副作用。
 */
typedef struct stfs_st_bitmap_status {
    uint32_t struct_size;         /* = sizeof(stfs_st_bitmap_status_t)；0 = 不检查 */
    uint32_t enabled;             /* 1 = 本次挂载启用了位图 */
    uint32_t needs_rescan;        /* 1 = 必须先跑完一轮 stfs_st_bad_sector_scan() */
    uint32_t evict_unpersisted;   /* >0 = 有脏片未经持久化就被丢弃（知识可能缺失） */
    uint32_t trusted;             /* 1 = enabled ∧ !needs_rescan ∧ evict_unpersisted == 0 */
    uint32_t reserved0;           /* 必须为 0 */
    uint64_t shard_count;         /* 本次几何下的分片总数（0 = 位图未启用） */
    uint64_t persisted;           /* 本次挂载位图落盘次数（= stats.bitmap_persists 快照） */
} STFS_ALIGN8 stfs_st_bitmap_status_t;

/** 查询位图可用性（只读）。句柄非法 ⇒ INVALID_HANDLE；out 声明尺寸过小 ⇒ STRUCT_SIZE_INVALID。 */
stfs_status_t stfs_st_bitmap_status(stfs_handle_t handle, stfs_st_bitmap_status_t *out);

/* ==========================================================================
 * 11. 空间与紧急保留（INV-8 的闸门）
 * ========================================================================== */

typedef struct stfs_st_space {
    uint32_t struct_size;
    uint32_t reserve_permyriad;      /* = STFS_STORAGE_EMERGENCY_RESERVE_PERMYRIAD */
    uint64_t capacity_bytes;
    uint64_t reserved_bytes;         /* 紧急保留总量（5%） */
    uint64_t used_bytes;
    uint64_t free_bytes;             /* capacity - used（物理空闲） */
    uint64_t allocatable_free_bytes; /* 常规写入上限 = free - reserved（INV-8） */
    uint64_t emergency_used_bytes;   /* 已借出的保留量（由分配器回报） */
} STFS_ALIGN8 stfs_st_space_t;

stfs_status_t stfs_st_space_query(stfs_handle_t handle, stfs_st_space_t *out);
/**
 * 分配器回报已用量（本层不猜空闲空间——那是包 70 的权威）。
 *
 * `emergency_used_bytes` 是"已用量中来自紧急保留的部分"，必须 ≤ `reserved_bytes`
 * 且 ≤ `used_bytes`；违反即入参错误（不是空间不足）。
 */
stfs_status_t stfs_st_space_set_used(stfs_handle_t handle, uint64_t used_bytes,
                                     uint64_t emergency_used_bytes);

/**
 * 分配前的保留空间闸门（`INV-8` 的落法）。
 *
 * ```
 * 物理上限：    bytes ≤ capacity - used                   否则 NO_SPACE
 * 常规：        bytes ≤ free - reserved                  否则 NO_SPACE
 * 紧急借用：    bytes ≤ (free - reserved) + (reserved - emergency_used)
 *                                                        否则 EMERGENCY_RESERVE_CONSUMED
 * ```
 * **必须在分配之前调用**（开发包 30 常见坑 4：不是写入失败之后再回滚）。
 * 通过后由调用方在写入成功时自行回报新水位（本层不替分配器记账）。
 */
stfs_status_t stfs_st_space_check(stfs_handle_t handle, uint64_t bytes_needed,
                                  uint32_t purpose);

/* ==========================================================================
 * 12. 设备健康 / S.M.A.R.T. / 能力探查
 * ========================================================================== */

/** 采集并归一化（无 S.M.A.R.T. 的宿主返回 OK 且 `smart_available == 0`）。 */
stfs_status_t stfs_st_smart_poll(stfs_handle_t handle,
                                 const stfs_st_smart_policy_t *policy,
                                 stfs_device_health_t *out);
/** 对外健康查询（`stfs_api_v1_t::device_health` 的实现面；不重采）。 */
stfs_status_t stfs_st_device_health(stfs_handle_t handle, stfs_device_health_t *out);

/** 纯归一化（无副作用，供测试与宿主预演）。`attrs` 的 `sem` 优先于 ID 惯例表。 */
stfs_status_t stfs_st_smart_normalize(const stfs_st_smart_attr_t *attrs,
                                      uint32_t count,
                                      stfs_st_smart_state_t *out);

/** 本实现的能力位（`STFS_CAP_*`）；**不含** `STFS_CAP_NAND_CACHE`（AC-30.9）。 */
stfs_status_t stfs_st_impl_caps(uint64_t *out_caps);

typedef struct stfs_st_nand_probe_result {
    uint32_t struct_size;
    uint32_t available;   /* 恒 0：混合加速（NAND/SLC 缓存）禁止 ⇒ 恒不可用 */
    uint32_t frozen;      /* 恒 1 */
    uint32_t reserved0;
    uint64_t impl_caps;
} STFS_ALIGN8 stfs_st_nand_probe_result_t;

/**
 * NAND 缓存能力探测点（AC-30.9）。
 *
 * 设计稿 §一.1 把"NAND 缓存管理"列在存储层职责里，但人类裁定（2026-11-11）
 * **混合加速（NAND/SLC 缓存）禁止**（"做了要出事"；`原始设计语言.txt:12` 的疑虑
 * 说的正是这一层）：本包只留这个恒返回"不可用"的判断点，
 * 不产生任何 NAND 相关调用、不暴露任何 NAND 能力位。
 * **解冻前提不存在**——不是"二期再做"，别把它读成待办。
 * 返回 `STFS_OK` + `available = 0` + `frozen = 1`（**可见地**不可用，
 * 不是静默忽略——纪律三：能力位请求后若不支持必须回报）。
 */
stfs_status_t stfs_st_nand_cache_probe(stfs_handle_t handle,
                                       stfs_st_nand_probe_result_t *out);

/* ==========================================================================
 * 13. 观测与诊断
 * ========================================================================== */

/** 统计快照（借用 ctx 内部存储；句柄失效即失效）。 */
const stfs_st_stats_t *stfs_st_stats(stfs_handle_t handle);

/**
 * 关闭：先**尽力**把脏位图分片落盘，然后清魔数（**无论落盘成败，句柄都已关闭**）。
 *
 *   `STFS_OK`                     落盘成功（或无需落盘）；
 *   `STFS_ERR_INVALID_HANDLE`     句柄非法（此时什么都没做）；
 *   ＜位图落盘的真实错误＞         如 `NOT_READY` / `TIMEOUT` / `DEVICE_WRITE_PROTECTED`：
 *                                 **已关闭**（旧句柄立即失效），但本次**未完成落盘**。
 *
 * 只读打开、或主机已声明写保护：不尝试落盘（无操作）。
 * **不承诺 durable**：返回错误时未落盘的脏分片已随上下文丢弃，盘上分片保持旧内容；
 * 调用方不得把「已关闭」当作「已持久化」。
 */
stfs_status_t stfs_st_close(stfs_handle_t handle);

/* ==========================================================================
 * 14. 簇头 / 位图记录的校验和（storage_crc.c）
 *
 * CRC32C 本体复用包 20 `stfs_sp_crc32c()`：**本包不另写多项式**。
 * 本文件只负责"覆盖哪一段、放在哪"的格式纪律。
 * ========================================================================== */

/** 宿主端序检查：v1 只支持小端（与包 20 同规则，大端明确报错而非静默错读）。 */
int stfs_st_host_is_little_endian(void);

/** 小端读写（不依赖宿主端序，也不用类型双关——避免对齐与别名 UB）。 */
uint32_t stfs_st_read_u32le(const uint8_t *p);
void     stfs_st_write_u32le(uint8_t *p, uint32_t v);

/** 簇载荷的 CRC32C（cluster_size < 头部大小时返回 0）。 */
uint32_t stfs_st_cluster_crc(const uint8_t *cluster, uint32_t cluster_size);
/** 就地写入簇头 CRC32C（flags 置 0）。 */
void     stfs_st_cluster_seal(uint8_t *cluster, uint32_t cluster_size);
/** 校验簇头：1 = 一致；0 = 不一致或长度非法。 */
int      stfs_st_cluster_verify(const uint8_t *cluster, uint32_t cluster_size);

/** 位图头部 CRC32C（覆盖 [0, 68)：头部字段，crc32c 之前的所有字节）。 */
uint32_t stfs_st_bitmap_header_crc(const stfs_storage_bitmap_header_t *h);
/** 位图分片 CRC32C（覆盖 [0, 560) = 头部 48 B + 位数据 512 B）。 */
uint32_t stfs_st_bitmap_shard_crc(const stfs_storage_bitmap_shard_t *s);

/* ==========================================================================
 * 15. 包内共享（storage.c ↔ storage_badsector.c ↔ storage_smart.c）
 *
 *     与包 20 把 `stfs_sp_crc32c` / `stfs_sp_check_depth` 放进包内公共头是
 *     同一做法：这些符号**不是对外契约**，但跨文件共享，以免同一件事被写两遍
 *     而各自漂移。外部调用方（40/50/70）应只用上面第 1~14 节的接口。
 * ========================================================================== */

/** 句柄 → 上下文；未 open / 已 close / 魔数不符时返回 NULL。 */
stfs_st_context_t *stfs_st_ctx_of(stfs_handle_t handle);

/** 簇号 → 分区内起始 LBA（按几何分段换算；越界返回 INVALID_ARG）。 */
stfs_status_t stfs_st_cluster_lba(stfs_st_context_t *ctx, stfs_cluster_t cluster,
                                  uint64_t *out_lba);

/** 写路径闸门：只读 → READ_ONLY；宿主声明写保护 → DEVICE_WRITE_PROTECTED。 */
stfs_status_t stfs_st_write_allowed(stfs_st_context_t *ctx);

/** 经 L4 读扇区（硬性超时由 L4 保证；失败计入统计）。 */
stfs_status_t stfs_st_sector_read(stfs_st_context_t *ctx, uint64_t lba,
                                  uint32_t count, uint8_t *buf);
/* ---- 诊断（2026-12-08）：按调用站点分桶的写字节统计 ----------------------
 * 为什么需要它：③a 附录 A 实测到 64 MiB 写里仍有 446,464 B（恰好 109 个簇）落在
 * stfs_meta_txn_commit 之外，补完全部提交点也不归零 ⇒ 必须知道是哪个调用者写的。
 * **开关 `STFS_DBG_WB_SITES`（编译期，与 `STFS_DBG_IO_BANDS` 同族）**：
 *   · 默认**不定义** ⇒ 写路径零自增、零分支（生产不再付"每次写一次判空 + 两次 64 位
 *     自增"）；数组仍定义（恒 0），只因为诊断构建方（`tools/stfs_use.c`）在默认构建下
 *     也 extern 读它 —— 随宏消失会让默认构建**链接失败**；
 *   · 定义后 ⇒ 按**设备实际收到的写**记账，且 `sum(分桶 bytes) == ctx->io_write_bytes`
 *     恒成立：基写 count 扇区；首写失败被包 20 快速重试 ⇒ 再记一次 count；
 *     重试成功 ⇒ 包 20 在事件区补写 1 扇区（补充事件登记）⇒ 也记到**触发它的那个站点**
 *     （它是本次写引起的设备写）。为什么不做成第 9 个独立站点：读取方 `tools/stfs_use.c`
 *     已 include 本头并写死 `[8]`，单方面加第 9 站点会让 tools **编译期报红**（票 #2 的
 *     前置），故本层不擅自扩数组。
 *   · 任何开关下**只记不改**：写语义、返回值、重试/防双写策略一字不动。
 *
 * 站点号是**顺序契约**（就是数组下标）：新增站点只能往后加，不得插队或改号 ——
 * 外部读取方（tools）按它给行命名。数组定义在 storage.c。
 */
#define STFS_ST_WB_SITE_RANGE_REPAIR   0u  /* st_repair_read_error         */
#define STFS_ST_WB_SITE_CLUSTER_SPAN   1u  /* st_write_cluster_span（单簇） */
#define STFS_ST_WB_SITE_CLUSTER_HEADED 2u  /* stfs_st_cluster_write_headed */
#define STFS_ST_WB_SITE_CLUSTER_INIT   3u  /* stfs_st_cluster_init         */
#define STFS_ST_WB_SITE_RUN_HEADED     4u  /* stfs_st_write_clusters_headed */
#define STFS_ST_WB_SITE_SLOT_PERSIST   5u  /* st_slot_persist              */
#define STFS_ST_WB_SITE_BITMAP_HEADER  6u  /* st_bitmap_write_header       */
#define STFS_ST_WB_SITE_REPAIR_WRITE   7u  /* st_report_repair_write       */
#define STFS_ST_WB_SITE_SITE_LESS      8u  /* ★2026-12-11：无站点入口的兜底桶（site 越界/未分配落到这里） */
#define STFS_ST_WB_SITE_COUNT          9u

extern unsigned long long g_stfs_st_wb_site_calls[STFS_ST_WB_SITE_COUNT];
extern unsigned long long g_stfs_st_wb_site_bytes[STFS_ST_WB_SITE_COUNT];

/**
 * 带站点号的写扇区：记账后转调同一个写核心（语义逐字相同）。
 *
 * 开关打开时记的是**设备实际收到的写**（含快速重试的第二次、以及事件区那 1 扇区），
 * 故 `sum(本站点 bytes) == ctx->io_write_bytes`；开关关闭时什么都不记。
 */
stfs_status_t stfs_st_sector_write_site(stfs_st_context_t *ctx, uint64_t lba,
                                        uint32_t count, const uint8_t *buf,
                                        uint32_t *out_integrity_gap,
                                        uint32_t *out_quick_retry,
                                        uint32_t site);

/** 低优先事件上报（宿主回调；未提供回调时 `*out_notified = 0`，不静默成功）。 */
stfs_status_t stfs_st_notify_event(stfs_st_context_t *ctx, uint32_t kind,
                                   const stfs_subject_t *subject,
                                   uint64_t offset, uint64_t length,
                                   uint32_t *out_notified);

/** 位图：载入/重建（open 调用）。 */
stfs_status_t stfs_st_bitmap_open(stfs_st_context_t *ctx);
/** 位图：把头部按当前状态写回（重建/重扫后同步 flags；只读设备上为无操作）。 */
stfs_status_t stfs_st_bitmap_sync_header(stfs_st_context_t *ctx);
/** 位图：落盘脏分片，回报写入的扇区数。 */
stfs_status_t stfs_st_bitmap_flush(stfs_st_context_t *ctx, uint32_t *out_shards_written);
/** 位图：置位 [lba, lba+count) 并写穿落盘；回报变动的最后一个分片主体。 */
stfs_status_t stfs_st_bitmap_mark(stfs_st_context_t *ctx, uint64_t lba, uint32_t count,
                                  uint32_t *out_marked, uint32_t *out_already,
                                  uint32_t *out_shards_changed,
                                  stfs_subject_t *out_subject,
                                  uint32_t *out_subject_valid);
/** 位图：重扫介质并补齐位图（open 的"重建后立刻重扫"与公开入口共用）。 */
stfs_status_t stfs_st_bitmap_rescan(stfs_st_context_t *ctx,
                                    const stfs_st_scan_options_t *opts,
                                    stfs_st_scan_result_t *out);

#ifdef __cplusplus
}
#endif

#endif /* STFS_STORAGE_H */
