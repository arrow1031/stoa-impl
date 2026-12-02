/*
 * meta.h — StFS 开发包 40（元数据引擎）包内公共头
 * ============================================================================
 *
 * 分层位置：本层在包 30（存储抽象层）**之上**、包 50/60/70/80 之下：
 *
 *     ┌ 50 日志 / 60 跨文件区 / 70 分配 / 80 翻译层 ── 消费本包的主体与事务语义
 *     ├ **40 元数据引擎（本包）** ── 总账、事务、CoW、快照、子卷、责任主体
 *     └ 30 存储抽象层 ── 簇 ↔ LBA、簇头 CRC32C、坏道位图、设备管理
 *
 * 依赖面（冻结，只引用、不复制）：
 *   - `stfs.h`（API 仓）：类型、错误码、能力/卷属性位、主体与事务结构体；
 *   - 包 20 `stfs_disk_layout.h`：总账 v1 前缀、引导文件表、固定偏移常量；
 *   - 包 20 `safepath.h` + `stfs_sp_get_safepath_v1()`：**总账的扇区 IO 入口**
 *     （总账在固定 LBA、不在簇空间，属 L4 域——开发包 40 关键设计点 1 要求
 *     "必须能在 20 的零分配、固定偏移路径下解析"）；
 *   - 包 30 `storage.h`：**簇读写**（簇/字节范围 IO）、几何接口、坏道位图与
 *     `needs_rescan` 契约、紧急保留闸门、批量提交序号。
 *
 * 纪律（与包 20/30 同级，见 10-公共约定 §5 / §9）：
 *   - 零动态分配：上下文、暂存区、读缓冲全部**由调用方提供**（INV-2）；
 *   - 状态在调用方：句柄 = 上下文地址，本层无注册表、无全局状态（INV-3）；
 *   - 不解释簇内容之外的东西：本层定义并解释**元数据对象**（那是它的职责），
 *     但绝不解释文件夹日志/文件映射的载荷语义（属 70/90）；
 *   - 单线程无锁（10-公共约定 §10 的安全默认；并发模型未定，本层不发明）。
 *
 * 调用方需要提供的内存（零分配纪律的显式代价，全部由调用方按宏算好）：
 *
 *     ctx.stage_memory : STFS_META_STAGE_BYTES(payload_bytes)
 *     ctx.obj_scratch  : STFS_META_OBJ_SCRATCH_BYTES(payload_bytes)
 *     ctx.storage      : 其 cluster_scratch / cache_memory 由包 30 要求提供
 *
 *   4 KiB 簇（payload_bytes = 4088）时：暂存区 `STFS_META_STAGE_BYTES` = 640 簇 ≈ 2.5 MB；读缓冲 = 128 簇 ≈ 511 KB。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_META_H
#define STFS_META_H

#include "stfs.h"
#include "safepath.h"
#include "stfs_disk_layout.h"
#include "stfs_storage_layout.h"
#include "storage.h"
#include "stfs_meta_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 标志、状态与容量
 * ========================================================================== */

/** 上下文魔数（open 写入；用于识别过期/未初始化的句柄）。 */
#define STFS_META_CONTEXT_MAGIC UINT64_C(0x3143544D53465453) /* "STFSMTC1" LE */

/** 挂载标志（`stfs_meta_context_t::flags`）。 */
#define STFS_META_OPEN_RESCAN_BITMAP (1u << 0)
/** 允许在读写挂载时创建缺失的元数据表（空卷首次挂载用；只读挂载下忽略）。 */
#define STFS_META_OPEN_INIT_TABLES   (1u << 1)
/**
 * 关掉**提交链屏障**（B9：隐患清理 · 提交点顺序保证）。
 *
 * 默认**开**（不设本位）：`stfs_meta_edit_commit()` 在写提交点记录**之前**下发一次
 * 持久化屏障，钉住"新对象先落地、提交点后落地"的顺序——设备可以自由重排两次屏障
 * 之间的写，若提交点记录先到介质，崩在提交点就会暴露出**指向未落盘对象**的提交
 * （提交可见、内容为空洞）。每次提交恰好一次屏障，**不随对象数增长**。
 *
 * 只在"派生数据可重建 / 基准测量"这类场合才设本位；设了就在可重排设备上**失去**
 * 该顺序保证——这是显式开关，不是静默降级（无屏障原语的设备由 `stfs_st_flush`
 * 如实回报 `device_barrier = 0`，见包 30 README §四）。
 *
 * 本开关是**包内挂载标志**（顶层 ABI 没有对应位：顶层只用 `txn_commit` 的 `sync`
 * 表达"屏障力度"）。
 */
#define STFS_META_OPEN_NO_COMMIT_BARRIER (1u << 2)
/**
 * **不启用坏道位图**（加性透传位；2026-11-11 设计裁定）。
 *
 * 为什么需要：包 30 有 `STFS_ST_OPEN_NO_BITMAP`（`storage.h:67`），但 40 此前**不转发**它
 * ⇒ 从 40 侧根本挂不出"位图未启用"的卷 ⇒ `status.bitmap_trusted` 与 30 判词分叉的
 * 第一种情形（位图未启用：30 的 `trusted = 0`，而旧公式 `!needs_rescan` 会给 1）
 * **在测试里构造不出来**，那条负对照就没有牙。
 *
 * 语义：置位 ⇒ 40 在 `stfs_st_open` 时或进 `STFS_ST_OPEN_NO_BITMAP`；默认 **0 = 行为逐字不变**。
 * 后果如实：位图不启用 ⇒ 30 的 `trusted = 0` ⇒ `status.bitmap_trusted = 0`
 * （"没有知识"不许被当成"没有坏道"）。
 */
#define STFS_META_OPEN_NO_BITMAP     (1u << 3)

/** 上下文状态。 */
#define STFS_META_STATE_CLOSED 0u
#define STFS_META_STATE_OPEN   1u

/** 事务状态机。 */
#define STFS_META_TXN_IDLE      0u /* 无进行中的事务 */
#define STFS_META_TXN_BEGUN     1u /* 已开始：变更只进暂存区，对外不可见 */
#define STFS_META_TXN_COMMITTED 2u /* 已提交：新的版本成为唯一可见版本 */
#define STFS_META_TXN_ABORTED   3u /* 已回滚：暂存内容全部丢弃 */
/** 提交写下但完整性不确定：**不可重试**（再试会制造第二次不确定）。 */
#define STFS_META_TXN_UNCERTAIN 4u

/** 检查点判定结果（判定在本包，执行在包 50）。 */
#define STFS_META_CP_NOT_NEEDED 0u
#define STFS_META_CP_OVER_LIMIT 1u /* 日志量超分区容量 1%：**强制**检查点 */
#define STFS_META_CP_INTERVAL   2u /* 间隔到达 30–60 min 窗口 */

/** 总账副本选择。 */
#define STFS_META_LEDGER_PRIMARY   0u
#define STFS_META_LEDGER_SECONDARY 1u

/** 事务同时触及的主体上限（超出即 TXN_TOO_LARGE：不静默丢主体）。 */
#define STFS_META_TXN_MAX_SUBJECTS 16u
/** 单个事务可暂存的对象数。 */
#define STFS_META_TXN_SLOTS 2u
/**
 * 暂存槽总数 = 用户槽 + 内部槽（主体表 / 快照表 / 子卷表各一个）。
 *
 * 为什么内部表也要占暂存槽：提交要**原子地**换掉"主体 → 对象"的指针与世代，
 * 那三张表本身就是 CoW 对象。让它们和用户对象走同一条"先写数据、后换指针"的路，
 * 就不必为它们另开一套特殊路径（少一套路径 = 少一处漂移点）。
 */
#define STFS_META_STAGE_SLOTS (STFS_META_TXN_SLOTS + 3u)
/** 三张内部表各自的暂存槽（互不重叠：重叠就会互相覆盖内容）。 */
#define STFS_META_STAGE_SLOT_SUBJECT  (STFS_META_TXN_SLOTS + 0u)
#define STFS_META_STAGE_SLOT_SNAPSHOT (STFS_META_TXN_SLOTS + 1u)
#define STFS_META_STAGE_SLOT_SUBVOL   (STFS_META_TXN_SLOTS + 2u)
/** 暂存区簇数 = 槽数 × 单对象簇数上限。 */
#define STFS_META_STAGE_CLUSTERS (STFS_META_STAGE_SLOTS * STFS_META_OBJECT_MAX_CLUSTERS)
/** 独立工作区：在事务槽之后，不与暂存对象、主体镜像或 pack 镜像重叠。
 * 调用方仍按 STFS_META_STAGE_BYTES 提供内存；共享库自身不动态分配。
 * 单线程上下文内按调用栈 mark/rewind 管理，嵌套调用不覆盖调用者。 */
#define STFS_META_WORK_BYTES 131072u
#define STFS_META_WORK_OFFSET(payload_bytes) \
    ((STFS_META_STAGE_CLUSTERS * (payload_bytes) + 7u) & ~7u)
/** 调用方需提供的暂存区（含独立工作区）字节数。 */
#define STFS_META_STAGE_BYTES(payload_bytes) \
    (STFS_META_WORK_OFFSET(payload_bytes) + STFS_META_WORK_BYTES)
/** 调用方需提供的对象读缓冲字节数。 */
#define STFS_META_OBJ_SCRATCH_BYTES(payload_bytes) \
    (STFS_META_OBJECT_MAX_CLUSTERS * (payload_bytes))
/* ------------------------------------------------------------------ */
/* ★ 批 1-①（2026-12-02，加性）：映射校验的**范围模式**                       */
/* ------------------------------------------------------------------ */
/**
 * 映射校验范围（ctx.map_validate_scope）。
 *
 * 病因：file_map_validate() 原先**无条件校验整条链**（读每个块、逐簇验 CRC），
 *   代价 ∝ 文件大小而与本次请求长度无关 —— 实测 64 MiB 文件读 4 KiB 要读 67.7 MB。
 * 语义是「成本 ∝ 本次操作涉及的范围」，不是「跳过远处的」：远离本次读的块本来就不在
 *   这次操作的范围里；且保留**最小比例**（STFS_META_MAP_MIN_BLOCKS_DEFAULT），
 *   读 1 字节也要覆盖下限块数 ⇒ **简化 ≠ 删掉校验**。
 */
#define STFS_META_MAP_SCOPE_RANGE   0u   /* 默认：按本次读的块范围（+ 最小比例） */
#define STFS_META_MAP_SCOPE_FULL    1u   /* 整图：与批 1-① 之前逐字一致（自检/verify/scrub） */
/** range 模式的最小比例（块）；ctx 里给 0 时用这个默认值。 */
#define STFS_META_MAP_MIN_BLOCKS_DEFAULT 8u

/** 移交窗口内最多回传的变更主体数。 */
#define STFS_META_HANDOVER_MAX_MUTATIONS 8u
/** 快照名 / 子卷名的字节上限（含 NUL，UTF-8）。 */
#define STFS_META_MAX_NAME_BYTES STFS_META_DIRENT_NAME_BYTES   /* 目录项名字上限（765 B） */

/* 本实现的能力位（`stfs_volume_info_t::impl_caps` 的组成）。
 * 刻意**不含** `STFS_CAP_BOOT`（引导驱动属包 B0，未实现）与
 * `STFS_CAP_NAND_CACHE`（二期冻结）——能力位是"实现属性"，不能声称做不到的事。 */
#define STFS_META_IMPL_CAPS_BASE (STFS_CAP_SNAPSHOTS | STFS_CAP_SUBVOLUMES | \
                                  STFS_CAP_SAFEPATH | STFS_CAP_BAD_SECTOR_BITMAP | \
                                  STFS_CAP_SNAPSHOT_CLONE | STFS_CAP_INTEGRITY_CHECKSUMS | \
                                  STFS_CAP_DEFERRED_EVENT_LOG)
/** 本实现**不**认领任何可设定特性（请求的位全部如实回报为 ignored，纪律三）。 */
#define STFS_META_SUPPORTED_FEATURES UINT64_C(0)

/* ==========================================================================
 * 2. 宿主胶水（分配 / 时钟 / 用量回报）
 *
 *    分配与回收归包 70；本层**不发明分配器**，只声明需要它的三件事：
 *    "要一段连续簇"、"归还一段连续簇"、"现在是多少纳秒"。
 *    这与包 30 把 S.M.A.R.T. 与设备屏障交给宿主回调是同一分工。
 * ========================================================================== */

/* ── B2 步骤 5-γ：pack 整包归还走的**冷却闸门**（40 侧镜像包 70 的同名结构）───────
 * 为什么**镜像**而不是 include 包 70 的头：40 不 include 70（提案 §17.1-6 已登记；与
 *   `query_states` 用 `uint8_t` 表达 `stfs_cluster_state_t` 是**同一条分工**）——
 *   两边尺寸 / 偏移 / 取值口径逐项同形，由 **05 装配层**做**编译期对拍**（认识两边的唯一一层）。
 * 谁给阈值、谁做比较：
 *   · 阈值与实测值由**调用方**经 `stfs_meta_context_t.cooling_gate` 给 ——
 *     40 **不发明**阈值、**不测量**空置时长、**不做比较**；
 *   · 比较只有**一处**实现（包 70 的 `stfs_cooling_gate_eval()`），由宿主回调执行：
 *     冷透才把整段簇归到空闲；没冷透就留在延迟释放里（可查、后续再放）；
 *   · 阈值缺省（0）**不是**"冷却期 0"：70 的闸门如实报 `BADARG` ⇒ 一个簇都不放（fail-closed）。
 * 时间值是**同机相对**量（只与同一次调用里的阈值比，**不可跨机比较**）。
 */
typedef struct stfs_meta_cooling_gate {
    uint64_t idle_ms;                  /* [0..7]   实测空置时长（同机相对量） */
    uint64_t idle_threshold_ms;        /* [8..15]  冷却期阈值（>= 1；0 = 未给定 ⇒ BADARG） */
    uint64_t usage_ratio_permille;     /* [16..23] 实测占用率（千分比整数） */
    uint64_t usage_threshold_permille; /* [24..31] 水位阈值（>= 1；0 = 未给定 ⇒ BADARG） */
    uint8_t  require_both;             /* [32]     1 = 时间 ∧ 水位；0 = 或（负对照入口） */
    uint8_t  pad[7];                   /* [33..39] 显式填充（必须为 0；与 70 逐字节同形） */
} STFS_ALIGN8 stfs_meta_cooling_gate_t;

STFS_STATIC_ASSERT(sizeof(stfs_meta_cooling_gate_t) == 40u,
                   "冷却闸门必须为 40 字节（与包 70 的 stfs_cooling_gate_t 同形）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_cooling_gate_t, idle_threshold_ms) == 8u,
                   "闸门 idle_threshold_ms 偏移必须为 8");
STFS_STATIC_ASSERT(offsetof(stfs_meta_cooling_gate_t, usage_ratio_permille) == 16u,
                   "闸门 usage_ratio_permille 偏移必须为 16");
STFS_STATIC_ASSERT(offsetof(stfs_meta_cooling_gate_t, usage_threshold_permille) == 24u,
                   "闸门 usage_threshold_permille 偏移必须为 24");
STFS_STATIC_ASSERT(offsetof(stfs_meta_cooling_gate_t, require_both) == 32u,
                   "闸门 require_both 偏移必须为 32");
STFS_STATIC_ASSERT(offsetof(stfs_meta_cooling_gate_t, pad) == 33u,
                   "闸门 pad 偏移必须为 33");

/* 归还请求的**类别**（宿主据此判"记哪种账 / 要不要落脚印"；本步只发射第一种）。
 * 为什么用具名枚举而不是"魔法 0"：类别要能被宿主与对拍面**按名**判，别处再补值也不会漂。 */
typedef enum stfs_meta_release_kind {
    /** 整包**死包**：没有任何头再引用它 ⇒ 32 簇整段归还（5-γ 的唯一实物）。 */
    STFS_META_RELEASE_KIND_DEAD_PACK = 0,
    /**
     * **已删除文件**：回收站清扫 / 真删把该文件的对象簇整段归还（B10 的「归还」面）。
     *
     * 为什么必须与死包分开记：死包是**优化**（pack 容器没人引用了），删除是**语义事件**
     * （用户的东西被抹掉了）。同一个回调里混成一种账，事后就分不清"这段簇为什么被放"——
     * 而 B10 要的正是"抹掉也能回溯到是哪一次删除"。
     */
    STFS_META_RELEASE_KIND_DELETED_FILE = 1
} stfs_meta_release_kind_t;

typedef struct stfs_meta_host_fns {
    uint32_t struct_size;   /* = sizeof(stfs_meta_host_fns_t) */
    uint32_t reserved0;
    void *cookie;
    /**
     * 分配**连续** `count` 个簇（count ≥ 1）。
     *
     * 为什么要求连续：元数据对象 = 起始簇 + 簇数（对象头不带簇链），
     * 且机械盘上顺序落盘优于跳写（开发包 30 关键设计点 6 同一取向）。
     * `purpose` 取 `STFS_ST_PURPOSE_NORMAL` / `STFS_ST_PURPOSE_EMERGENCY`。
     */
    stfs_status_t (*alloc_clusters)(void *cookie, uint32_t count, uint32_t purpose,
                                    stfs_cluster_t *out_cluster);
    stfs_status_t (*free_clusters)(void *cookie, stfs_cluster_t cluster, uint32_t count);
    /** 当前时间（纳秒，Unix epoch）；NULL → 时间字段记 0（不猜）。 */
    int64_t (*now_ns)(void *cookie);
    /**
     * 已用量回报（包 30 的 `stfs_st_space_set_used` 入参来源）。
     * NULL → 本层不问、如实留 0（"不知道"与"零已用"不是一回事，故另有
     * `space_reported` 字段回报是否真的问到了）。
     */
    stfs_status_t (*space_used)(void *cookie, uint64_t *out_used_bytes,
                                uint64_t *out_emergency_used_bytes);

    /**
     * **可选**：查询**簇占用状态**（`0 = FREE / 1 = DELAYED / 2 = USED`，与包 `70` 的
     * `stfs_cluster_state_t` **同值**；本包不 include 包 70 的头，故此处用 `uint8_t` 表达）。
     *
     * 为什么需要它：`reclaim` / `compact` / `defrag` 三个对外面要按卷的**簇状态表**决策，
     * 而状态只有**分配器自己**知道；本回调是唯一能把它读出来的通道（本层不持位图）。
     * `NULL` 或返回 `NOT_SUPPORTED` ⇒ `stfs_meta_alloc_query_states()` **如实报错**，
     * 不猜成「全空闲」、也不猜成「全占用」。
     */
    stfs_status_t (*query_states)(void *cookie, uint64_t first_cluster, uint32_t count,
                                  uint8_t *out_states);

    /**
     * **可选**：把一段**连续簇**交给"冷却面"归还（B2 步骤 5-γ 的通道；pack 死包整段归还走它）。
     *
     * 为什么必须由宿主提供：归还的执行者只能是**状态表的所有者**（本层不持位图，也不许自建
     * 分配器），而"什么时候才可复用"的判定在包 70 的**唯一**闸门 `stfs_cooling_gate_eval()` 上
     * ——本层既不做第二份比较、也不发明阈值，只把调用方给的闸门**原样转交**。
     *
     * 契约（**NULL = 未接线**，而"没接线就不回收"是唯一诚实的出口）：
     *   · NULL ⇒ 调用方一律收 `STFS_ERR_NOT_SUPPORTED`，且**一个簇都不放** —— 绝不静默改走
     *     `stfs_meta_object_free()` 的直释放（那正是提案 §7 点名禁止的"绕过 B10 的旁路"）；
     *   · 非 NULL ⇒ 宿主按 70 的闸门口径判定并执行，`*out_reusable` 如实回填
     *     `1 = 已归到空闲` / `0 = 留在延迟释放`（**没冷透不是错误**，本层如实返回 OK）；
     *   · 失败（闸门入参非法 / 未持有 / 状态表不符…）⇒ **一个簇都不放**，错误码原样上浮，
     *     且失败时**不许**写 `*out_reusable`（不给一个"看起来像判定结果"的值）。
     *
     * @param cookie       宿主自己的上下文（本层原样透传）
     * @param cluster      待归还区间的首簇
     * @param count        簇数（pack 死包 = `STFS_META_PACK_CLUSTERS` = 32）
     * @param file_id      触发归还的那个成员身份（诊断 / 脚印归属；本层取**刚撤出**的成员）
     * @param kind         `stfs_meta_release_kind_t`
     * @param gate         冷却闸门（40 侧镜像；宿主按 70 的同名结构解读）
     * @param out_reusable 冷透了吗（1/0；失败时不许写）
     */
    stfs_status_t (*release_cooled)(void *cookie, stfs_cluster_t cluster, uint32_t count,
                                    uint64_t file_id, uint32_t kind,
                                    const stfs_meta_cooling_gate_t *gate, uint8_t *out_reusable);
} STFS_ALIGN8 stfs_meta_host_fns_t;

/* ==========================================================================
 * 3. 总账视图（v1 前缀 + v2 扩展的合并视图）
 * ========================================================================== */

/**
 * 总账视图。
 *
 * 三个"降级可见性"字段是本结构存在的理由（纪律三：降级必须可见）：
 *   `from_secondary`   —— 数据取自副总账（主总账不可用）；
 *   `primary_corrupt`  —— 主总账的 v1 前缀或扩展记录不可信；
 *   `secondary_differ` —— 副总账与主总账的 txn_id 不一致（上次提交只写全了一份）。
 */
typedef struct stfs_meta_ledger_view {
    uint32_t struct_size;
    uint32_t valid;               /* 至少一份副本可用 */
    uint32_t from_secondary;      /* 数据取自副总账 */
    uint32_t primary_corrupt;     /* 主总账不可用（v1 或扩展） */
    uint32_t secondary_corrupt;   /* 副总账不可用 */
    uint32_t secondary_differ;    /* 副总账 txn_id 与主总账不一致 */
    uint32_t ext_valid;           /* 扩展记录有效（表指针可信） */
    /**
     * R9：盘上总账的 `format_minor`（`STFS_DISK_FORMAT_MINOR_*`）。
     * **这是「主体表行含反向指针」的唯一判据** —— `>= REVERSE_PTR` 才认
     * `stfs_meta_subject_entry_t::parent_folder_id / attrs_slot`；旧卷读到 0（= LEGACY）是
     * **确定答案**，不是「没读到」。
     * 为什么不用卷属性（`vol_attrs`）：那是**挂载时探测**出来的副本，探测路径一有分支
     * （只读挂载 / 降级 / 旧卷探测失败）就可能拿不到它 ⇒ 会引入「标记可能丢」的不可判失败。
     */
    uint32_t format_minor;
    uint32_t reserved0;
    /* —— v1 前缀（包 20 冻结结构）—— */
    uint32_t version;
    uint32_t cluster_size;
    uint32_t boot_entry_count;
    stfs_txn_id_t txn_id;
    stfs_cluster_t checkpoint_cluster;      /* B7：地址域 u64（与盘上 v1 前缀同宽） */
    stfs_cluster_t crossfile_start_cluster; /* B7：地址域 u64 */
    uint32_t crossfile_clusters;            /* 计数域：保持 u32（B7 §1） */
    stfs_cluster_t root_log_cluster;        /* B7：地址域 u64 */
    uint64_t journal_total_bytes;
    uint64_t secondary_lba;
    uint64_t boot_table_lba;
    uint64_t boot_table_backup_lba;
    /* —— v2 扩展 —— */
    uint64_t vol_attrs;
    uint64_t features;
    uint64_t features_ignored;
    uint32_t boot_stage;
    uint32_t snapshot_count;
    uint32_t subvol_count;
    uint32_t journal_limit_permyriad;
    stfs_cluster_t subject_table_cluster;   /* B7：地址域 u64 */
    uint32_t subject_table_clusters;        /* 计数域：保持 u32 */
    stfs_cluster_t snapshot_table_cluster;  /* B7：地址域 u64 */
    uint32_t snapshot_table_clusters;
    stfs_cluster_t subvol_table_cluster;    /* B7：地址域 u64 */
    uint32_t subvol_table_clusters;
    /* 簇空间几何**不在这里**：它只有一份推导（包 30 的 `stfs_st_geometry_default()`），
     * 本包按它解释总账里的簇号，绝不在总账里放第二份几何权威（见 stfs_meta_layout.h）。 */
    uint8_t uuid[16];
    uint8_t fs_type_guid[16];
    char label[STFS_META_LABEL_BYTES];
    uint64_t epoch;
    uint64_t created_ns;
    uint64_t next_obj_id;   /* v3：下一可分配对象身份 ID（FILE/FOLDER_LOG 的 subject.a） */
} STFS_ALIGN8 stfs_meta_ledger_view_t;

/* ── 只读降级原因（REV:2026-12-02-2）──────────────────────────────────────
 *
 * 「版本/特性不认识 ⇒ **降级到只读挂载**，绝不把整卷拒掉」的落点。依据是维护者总纲：
 *   **不要因为"不够完美"就拒绝挂载（那是把用户数据锁死）**。
 *
 * 与 `read_only`（"这一次是不是只读挂载"）的分工：
 *   · `read_only != 0` 也可能是**调用方本来就要求只读**（正常形态，不是降级）；
 *   · `degrade_reason != 0` 才是"**本来可以写，因为不认识而退到只读**" ⇒ 上层可据此提示
 *     "该卷需要更新版本才能写"，而不是把它当成"用户自己挂成只读"。
 *
 * 0 = 未降级。**新增原因一律追加常量，不复用已有数值**（数值会进日志/测试断言）。 */
#define STFS_META_DEGRADE_NONE                  0u
/** 【保留但今天打不出来】旧 `format_minor` ⇒ 只读降级（原来 8246d99 的规则）。
 *  REV:2026-12-02-3 撤：V1 兼容允许撤 ⇒ 旧 minor 现在在装载时直接 `NOT_SUPPORTED`，
 *  不再"降级到只读"。**常量保留不复用编号**（数值会进日志/历史证据），新原因往后追加。 */
#define STFS_META_DEGRADE_FORMAT_MINOR_LEGACY   1u
/** 可写首开的"建表"这一步失败，返回码属**版本/特性类**（`NOT_SUPPORTED` /
 *  `VERSION_MISMATCH`）⇒ 自动退成显式只读重开一次并**挂载成功**（见 ledger.c 的
 *  `stfs_meta_volume_open`）。整卷仍然可读，写由只读闸门拒（`STFS_ERR_READ_ONLY`）。 */
#define STFS_META_DEGRADE_INIT_TABLES_FAILED    2u
/** 盘上总账版本**比本实现新**（`led.version > STFS_DISK_FORMAT_VERSION`）⇒ 只读挂载。
 *  REV:2026-12-02-4 **已接线**（原来只在枚举里占位）：包 20 的 `stfs_sp_ledger_from_sector`
 *  只拒 `version == 0`、**没有上界**，所以这种卷一直能到 40；40 原来把它判 CORRUPT（= 说盘坏了），
 *  现在改成"结构照读 + 强制只读 + 记本位"。这是今天唯一的**向后预留**。 */
#define STFS_META_DEGRADE_VERSION_UNKNOWN       3u

/** 挂载期状态（可观测，不静默）。 */
typedef struct stfs_meta_volume_status {
    uint32_t struct_size;
    uint32_t mounted;
    uint32_t read_only;
    uint32_t degraded;             /* 主总账不可用：以副总账挂载 */
    uint32_t primary_corrupt;
    uint32_t copies_differ;        /* 两份副本 txn_id 不一致（半写窗口的观测面） */
    uint32_t bitmap_needs_rescan;  /* 包 30 契约：为 1 时位图**不可信** */
    uint32_t bitmap_trusted;       /* = !bitmap_needs_rescan；分配决策的前置条件 */
    uint32_t bitmap_rebuilt;       /* 本次挂载重建过的位图分片数（包 30 回报） */
    uint32_t tables_present;       /* 总账指向元数据表 */
    uint32_t tables_created;       /* 本次挂载创建了元数据表（整卷结构变更） */
    uint32_t volume_gen_bumped;    /* 本次挂载递增了 VOLUME 世代（仅整卷结构变更可用） */
    uint32_t needs_recovery;       /* 上次提交留下"完整性不确定"的终局状态 */
    uint32_t space_reported;       /* 是否从宿主问到了已用量 */
    /* REV:2026-12-02-2 复用原 `reserved0`（**布局不变**：仍是同一偏移的 u32）：
     * **只读降级原因** `STFS_META_DEGRADE_*`；0 = 未降级。
     * 复用保留位而不是尾部追加的理由与上面 `secondary_corrupt` 同源：追加会让
     * "读得早的消费者少读 4 字节"变成又一次布局押注，而这一位本来就是留给这种用途的。 */
    uint32_t degrade_reason;
    /* 2026-11-13（A2 ②）：复用原 `reserved1` —— **副总账整块不可用**（v1 前缀读不到/CRC 不符）。
     * 与 `copies_differ`（落后）并列：前者=坏了，后者=旧了。二者任一为 1 且主副本可信时，
     * 挂载路径会用主副本重建副副本（`ledger.c` 5c 段），重建成功则两位一起清 0。 */
    uint32_t secondary_corrupt;
    uint64_t allocated_clusters;
    uint64_t freed_clusters;
    uint64_t orphan_clusters;      /* 旧版本簇：有快照引用，留给包 70 回收 */
} STFS_ALIGN8 stfs_meta_volume_status_t;

/** 观测计数。 */
typedef struct stfs_meta_stats {
    uint32_t struct_size;
    uint32_t reserved0;
    uint64_t ledger_commits;
    uint64_t ledger_repairs;
    uint64_t ledger_degraded_reads;
    uint64_t txn_commits;
    uint64_t txn_aborts;
    uint64_t txn_uncertain;
    uint64_t objects_read;
    uint64_t objects_written;
    uint64_t clusters_allocated;
    uint64_t clusters_freed;
    uint64_t orphan_clusters;
    uint64_t head_crc_failures;
    uint64_t table_writes;
    uint64_t bitmap_rescans;
    uint64_t forced_checkpoint_decisions;
    /**
     * **没有走冷却面就直落的簇数**（B10 的可见回退计数）。
     *
     * 为什么需要这个数：`host.release_cooled` 未接线时，删除路径**不能**拒绝归还
     * （拒绝 = 空间永不回收 = 卷被填满），只能直落 `host.free_clusters`；但"直落"必须
     * **可见**，否则就是静默旁路。这个计数就是那条"可见"。它恒 0 才说明每个删除都留了痕。
     */
    uint64_t clusters_freed_uncooled;
    /* 释放类操作借用紧急保留线的可见计数（维护者 2026-11-13 批）： */
    uint64_t emergency_allocs_for_release;      /* 借用发生的次数 */
    uint64_t emergency_clusters_for_release;    /* 借用的簇数合计 */
    uint64_t degraded_release_unprofitable;     /* freed ≤ borrowed 的次数（**只记账，不判红**） */
    uint64_t release_exit_underflow;            /* exit 时 depth 已为 0 的次数（窗口成对性错误，必须可见） */
} STFS_ALIGN8 stfs_meta_stats_t;

/* ==========================================================================
 * 4. 事务
 * ========================================================================== */

/** 一个暂存槽：一次"把某主体的对象整体换成新版本"的待提交计划。 */
typedef struct stfs_meta_txn_slot {
    uint32_t active;
    uint32_t kind;            /* STFS_META_OBJ_* */
    uint64_t id;
    uint32_t owner_a;
    uint32_t owner_b;
    int32_t subject_index;    /* 解析后的主体表条目下标（-1 = 新主体） */
    uint32_t subject_mode;    /* STFS_META_SUBJ_*（内部枚举，见 meta_internal.h） */
    stfs_subject_t subject;   /* 关联主体（含**提交后**的世代） */
    uint32_t payload_len;
    uint32_t object_clusters; /* 新版本簇数 */
    stfs_cluster_t new_cluster; /* 新版本首簇（提交时分配；重试复用，不重复分配） */
    uint32_t written;         /* 1 = 新版本簇已写入 */
    uint32_t content_off;     /* 对象内容在暂存区内的字节偏移 */
    uint32_t reserved0;
} STFS_ALIGN8 stfs_meta_txn_slot_t;

typedef struct stfs_meta_txn {
    uint32_t state;           /* STFS_META_TXN_* */
    uint32_t scope;           /* stfs_txn_scope_t */
    stfs_txn_id_t id;
    uint64_t max_bytes;
    uint64_t staged_bytes;
    uint32_t slot_count;
    uint32_t touched_count;
    uint32_t structural;      /* 1 = 结构变更范围：提交时递增 VOLUME 世代 */
    uint32_t reserved0;
    stfs_meta_txn_slot_t slots[STFS_META_TXN_SLOTS];
    stfs_subject_t touched[STFS_META_TXN_MAX_SUBJECTS];
} STFS_ALIGN8 stfs_meta_txn_t;

/** `txn_begin` 的说明性结果：四个范围的差异必须在接口上可见，不在实现里抹平。 */
typedef struct stfs_meta_txn_info {
    uint32_t struct_size;
    uint32_t scope;
    uint32_t crossfile_possible; /* MULTI_FILE：可能进入跨文件区（60），延迟高于 FILE */
    uint32_t structural;         /* STRUCTURAL：允许 VOLUME 主体，提交时递增其世代 */
    uint32_t allowed_kinds;      /* 允许的主体种类位图（1 << kind） */
    uint32_t reserved0;
    stfs_txn_id_t txn;
    uint64_t max_bytes;
} STFS_ALIGN8 stfs_meta_txn_info_t;

/** 提交结果（含三类失败的**可区分**事实链）。 */
typedef struct stfs_meta_commit_result {
    uint32_t struct_size;
    uint32_t committed;          /* 1 = 新状态已落盘成为可见版本 */
    uint32_t retryable;          /* 1 = "数据未写入"类失败：可重试（事务仍 BEGUN） */
    uint32_t ledger_degraded;    /* 主总账未能同步（提交已生效，降级可见） */
    uint32_t secondary_behind;   /* 副总账落后（下次挂载可见，可由 ledger_repair 修复） */
    uint32_t objects_written;
    uint32_t clusters_allocated;
    uint32_t affected_count;
    uint32_t retired_clusters;   /* 旧版本簇：已交由宿主回收 */
    uint32_t orphan_clusters;    /* 旧版本簇：因存在快照而暂不回收 */
    uint32_t reserved0;
    uint32_t reserved1;
    stfs_txn_id_t txn_id;
    stfs_seq_t commit_seq;
} STFS_ALIGN8 stfs_meta_commit_result_t;

/* ==========================================================================
 * 5. 总账写入 / 核验 / 判定
 * ========================================================================== */

/** 总账写入请求（只描述"要改成什么"，写入顺序与降级由本层决定）。 */
typedef struct stfs_meta_ledger_commit {
    uint32_t struct_size;
    uint32_t boot_entry_count;
    stfs_txn_id_t txn_id;            /* 0 = 自动取当前 +1 */
    stfs_cluster_t checkpoint_cluster;      /* B7：地址域 u64（原 uint32_t ⇒ 高簇号静默截断） */
    stfs_cluster_t root_log_cluster;        /* B7：地址域 u64 */
    stfs_cluster_t crossfile_start_cluster; /* B7：地址域 u64 */
    uint32_t crossfile_clusters;            /* 计数域：保持 u32 */
    stfs_cluster_t subject_table_cluster;   /* B7：地址域 u64 */
    uint32_t subject_table_clusters;
    stfs_cluster_t snapshot_table_cluster;  /* B7：地址域 u64 */
    uint32_t snapshot_table_clusters;
    stfs_cluster_t subvol_table_cluster;    /* B7：地址域 u64 */
    uint32_t subvol_table_clusters;
    uint32_t snapshot_count;
    uint32_t subvol_count;
    uint64_t journal_total_bytes;
    uint64_t epoch;                  /* 0 = 自动 +1 */
    uint64_t next_obj_id;            /* v3：0 = 沿用当前值；否则写入（提交时与行同原子） */
} STFS_ALIGN8 stfs_meta_ledger_commit_t;

/** 总账核验结果（`stfs_check_level_t` 全部档次共用；不涉及的字段留 0）。 */
typedef struct stfs_meta_ledger_verify_result {
    uint32_t struct_size;
    uint32_t level;
    uint32_t primary_ok;
    uint32_t secondary_ok;
    uint32_t ext_primary_ok;
    uint32_t ext_secondary_ok;
    uint32_t txn_id_match;         /* 主总账 v1 与扩展一致 */
    uint32_t copies_differ;        /* 两份副本的 txn_id 不一致（半写窗口的观测面） */
    uint32_t subject_table_ok;
    uint32_t snapshot_table_ok;
    uint32_t subvol_table_ok;
    uint32_t reserved0;
    stfs_txn_id_t primary_txn_id;
    stfs_txn_id_t secondary_txn_id;
} STFS_ALIGN8 stfs_meta_ledger_verify_result_t;

/** 引导属性探测结果（供 `vol_attrs` 与 INV-7 的"卷属性"一侧）。 */
typedef struct stfs_meta_boot_probe_result {
    uint32_t struct_size;
    uint32_t bootable;             /* 1 = 存在有效内核条目（卷属性，非实现能力） */
    uint32_t entry_count;
    uint32_t from_secondary;
    uint32_t kernel_entries;
    uint32_t reserved0;
    stfs_safe_boot_entry_t entries[4];
} STFS_ALIGN8 stfs_meta_boot_probe_result_t;

/**
 * defrag 闸门结果（`INV-6`）。
 *
 * `STFS_VOLATTR_BOOTABLE` 卷上，引导文件表所指文件豁免物理迁移——这是**卷级不变量**，
 * 不是调用方可选项。故本层把 `allow_kernel_file_move` **强制为 0**，并如实回报
 * 被强制过（`kernel_move_forced_off = 1`）与其因何被强制（`protected_entries`）。
 */
typedef struct stfs_meta_defrag_gate_result {
    uint32_t struct_size;
    uint32_t bootable;
    uint32_t kernel_move_forced_off;
    uint32_t protected_entries;
    uint32_t entry_count;
    uint32_t reserved0;
    stfs_safe_boot_entry_t entries[4];
} STFS_ALIGN8 stfs_meta_defrag_gate_result_t;

/** 检查点判定（**只判定，不执行**——执行在包 50）。 */
typedef struct stfs_meta_checkpoint_decision {
    uint32_t struct_size;
    uint32_t decision;            /* STFS_META_CP_* */
    uint32_t forced;              /* 1 = 超上限强制（其余为常规触发） */
    uint32_t interval_elapsed;
    uint32_t limit_permyriad;
    uint32_t reserved0;
    uint64_t journal_total_bytes;
    uint64_t partition_bytes;
    uint64_t journal_limit_bytes;
    uint64_t elapsed_ns;
} STFS_ALIGN8 stfs_meta_checkpoint_decision_t;

/** 空卷格式化请求（写入总账 v1 + v2 扩展 + 引导表；不建立元数据表）。 */
typedef struct stfs_meta_format_request {
    uint32_t struct_size;
    uint32_t cluster_size;
    uint32_t boot_entry_count;
    uint32_t reserved0;
    stfs_cluster_t root_log_cluster;        /* B7：地址域 u64 */
    stfs_cluster_t checkpoint_cluster;      /* B7：地址域 u64 */
    stfs_cluster_t crossfile_start_cluster; /* B7：地址域 u64 */
    uint32_t crossfile_clusters;            /* 计数域：保持 u32 */
    uint64_t journal_total_bytes;
    uint64_t vol_attrs;
    uint64_t features;
    uint64_t features_ignored;
    uint8_t uuid[16];
    uint8_t fs_type_guid[16];
    char label[STFS_META_LABEL_BYTES];
    /** 引导文件表内容（固定 4 条；`boot_entry_count` 之外的条目应为全 0）。 */
    stfs_safe_boot_entry_t boot_entries[4];
} STFS_ALIGN8 stfs_meta_format_request_t;

/* ==========================================================================
 * 6. 对象与写时复制
 * ========================================================================== */

typedef struct stfs_meta_object_desc {
    uint32_t kind;
    uint32_t flags;
    uint64_t id;
    stfs_gen_t gen;
    uint64_t epoch;
    uint32_t owner_a;
    uint32_t owner_b;
} STFS_ALIGN8 stfs_meta_object_desc_t;

/* ==========================================================================
 * 7. 主体转换 / 移交 / 快照结果
 * ========================================================================== */

typedef struct stfs_meta_subject_convert_result {
    uint32_t struct_size;
    uint32_t done;                /* 1 = 转换完成（目标世代已递增） */
    uint32_t converted_clusters;  /* 本次就位的簇数 */
    uint32_t deferred_clusters;   /* 留待下次的簇数（支持中断续作） */
    uint32_t discarded;           /* 1 = 无法转换：只能整体丢弃（DEAD） */
    uint32_t reserved0;
    uint64_t cursor;
    uint64_t total_clusters;
    stfs_subject_map_t map;       /* old → next 映射（含断点 cursor） */
} STFS_ALIGN8 stfs_meta_subject_convert_result_t;

typedef struct stfs_meta_handover_result {
    uint32_t struct_size;
    uint32_t empty_window;        /* 1 = 空窗口：**完全无操作** */
    uint32_t handed_over_count;
    uint32_t mutated_count;
    uint32_t reserved0;
    uint32_t reserved1;
    stfs_subject_t mutated[STFS_META_HANDOVER_MAX_MUTATIONS];
} STFS_ALIGN8 stfs_meta_handover_result_t;

typedef struct stfs_meta_snapshot_result {
    uint32_t struct_size;
    uint32_t copied_bytes;        /* 恒 0：创建快照**不复制数据** */
    uint32_t metadata_bytes;      /* 增量：元数据表对象字节数 */
    uint32_t clusters_allocated;
    stfs_snapshot_id_t id;
    stfs_snapshot_id_t parent;
    stfs_cluster_t root_cluster;   /* B7：地址域 u64（快照表条目已在 M2 宽化） */
    uint32_t root_clusters;        /* 计数域：保持 u32 */
    uint32_t writable;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_meta_snapshot_result_t;

typedef struct stfs_meta_clone_result {
    uint32_t struct_size;
    uint32_t mode;                /* stfs_clone_mode_t */
    uint32_t shared_clusters;     /* COW：共享的簇（不复制） */
    uint32_t copied_clusters;     /* FULL：全量拷贝的簇 */
    uint32_t copied_bytes;
    uint32_t clusters_allocated;
    stfs_subvol_id_t subvol;
    stfs_subvol_id_t source_subvol;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_meta_clone_result_t;

typedef struct stfs_meta_subvol_result {
    uint32_t struct_size;
    uint32_t copied_clusters;
    uint32_t metadata_bytes;
    stfs_subvol_id_t id;
    stfs_subvol_id_t parent;
    stfs_cluster_t root_cluster;   /* B7：地址域 u64（子卷表条目已在 M2 宽化） */
    uint32_t reserved0;
} STFS_ALIGN8 stfs_meta_subvol_result_t;

/* ==========================================================================
 * 8. 上下文（调用方提供内存；open 填充内部状态）
 * ========================================================================== */

/* --- E2（§5.14）文件对象：`file_open` / `file_close`（数据路径后续批次）--------- */
#define STFS_META_FILE_MAGIC   0x314C4946u   /* 'F','I','L','1' */
#define STFS_META_FILE_VERSION 1u
/*
 * ★ B8（统一放宽）：文件层**地址域 u32→u64**。
 *   全库口径 =「**簇号** `stfs_cluster_t`(u64) / **簇数·字节计数** u32」——这正是元数据面
 *   既有的口径（`stfs_meta_subject_chain_t::cluster` u64 + `::clusters` u32；
 *   `stfs_meta_snapshot_entry_t::root_cluster` u64 + `::root_clusters` u32；
 *   宿主回调 `free_clusters(cookie, stfs_cluster_t, uint32_t count)`）⇒ 本层照抄；
 *   不再保留「元数据面 u64 / 文件层仍 u32」的混用（旧登记见 FREEZE §8.3）。
 *
 * 为什么头从 32 B 涨到 40 B：`first_blk`（簇号）与 `map_blk`（簇号）各占 8 B，而盘上字段
 *   是逐字段定长排布 ⇒ 只加高半字不够，必须重排。`block_count` 是**簇数**（不是地址）
 *   ⇒ 按全库口径仍为 u32。
 *
 * 盘上逐字节（小端，40 B；**本结构与之一一对应** ⇒ 见紧随其后的 offsetof/sizeof 静态断言）：
 *   [0..3] magic  [4..7] version  [8..11] flags  [12..15] block_kind
 *   [16..23] first_blk(u64)  [24..27] block_count(u32)
 *   [28..31] map_version(u32)  [32..39] map_blk(u64)
 * ★ 只接受本宽度：旧 32 B 头镜像**无静默误读路径**（"旧宽度症状"见 FREEZE §8.3）。
 */
#define STFS_META_FILEHEAD_BYTES 40u

typedef struct stfs_meta_file_head {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
    uint32_t block_kind;
    stfs_cluster_t first_blk;   /* B8：簇号（u32→u64）；0 = 载荷内布局 */
    /**
     * **数据块数**（= 该文件占用的数据簇数；计数域 u32，不随地址域放宽）。
     *
     * ★ 口径（可判的一句话，2026-11-12 实测锚定）：
     *   `block_count == ceil(size_bytes / file_block_cap())`，其中
     *   `file_block_cap() == 簇载荷 − STFS_META_FILE_BLOCKHEAD_BYTES(16)`
     *   —— 每块**簇内**先放 16 B 块头，故每块有效载荷**小于**簇大小。
     *   ⇒ `block_count × cluster_size ≥ size_bytes` 是**设计使然**，不是多算：
     *     实测 4096 B 文件 ⇒ 2 块（8192 B 分配）、8192 B 文件 ⇒ 3 块（12288 B 分配）。
     *   ⇒ 消费方**不得**用 `block_count × cluster_size` 反推文件大小；
     *     文件大小只认属性记录的 `size_bytes`，分配量认 `alloc_bytes`（= `block_count × cluster_size`）。
     *   ⇒ 段视图（`stfs_meta_file_extent_query`）必须把末段按 `size_bytes` 截断。
     */
    uint32_t block_count;
    uint32_t map_version;       /* 原 reserved1：0 = v1（无映射）/ 1 = 独立映射块 */
    stfs_cluster_t map_blk;     /* 原 reserved0：映射块簇号（B8：u32→u64）；0 = 无 */
} STFS_ALIGN8 stfs_meta_file_head_t;

/* B8：结构与盘上布局**逐字段镜像** ⇒ 用字面量锁死（判据只增不减；防"改一处漏一处"）。 */
STFS_STATIC_ASSERT(sizeof(stfs_meta_file_head_t) == STFS_META_FILEHEAD_BYTES,
                   "文件头结构必须与盘上头长一致（B8：40 B）");
STFS_STATIC_ASSERT(STFS_META_FILEHEAD_BYTES == 40u, "文件头必须为 40 字节（B8 放宽后）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_file_head_t, first_blk) == 16u,
                   "文件头 first_blk 偏移必须为 16（B8：u64）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_file_head_t, block_count) == 24u,
                   "文件头 block_count 偏移必须为 24（B8 重排后）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_file_head_t, map_version) == 28u,
                   "文件头 map_version 偏移必须为 28（R1 以来未动）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_file_head_t, map_blk) == 32u,
                   "文件头 map_blk 偏移必须为 32（B8：u64）");
STFS_STATIC_ASSERT(sizeof(stfs_cluster_t) == 8u, "文件层地址域必须是 64 位（B8）");

/**
 * 校验并**如实解析**文件载荷头（B8：40 B；地址域 u64，含 `first_blk` / `map_blk` / `block_count`）。
 *
 * 这里**只校验、不覆盖**：`first_blk` 与 `block_count` 是块链的入口，把它们清零等于
 * "把多块文件静默读成空文件" —— 那种"顺手填 0"的假实现已被本函数显式拒绝。
 * 逐条判据：魔数/版本；`block_kind` 只能取 0（无数据）或 1（常规数据块）；
 * `block_kind == 0` ⇒ `first_blk == 0` 且 `block_count == 0`；
 * `block_kind == 1` ⇒ （载荷内布局 `first_blk == 0`，`block_count == 1`）
 * 或（独立簇块链 `first_blk != 0`，`block_count >= 1`）。
 * 返回 `STFS_ERR_CORRUPT`（结构自相矛盾）/ `STFS_ERR_INVALID_ARG`（入参或长度不足）。
 */
stfs_status_t stfs_meta_filehead_validate(const uint8_t *payload, uint32_t payload_len,
                                         stfs_meta_file_head_t *out);

/* --- B 类 #extent_query（维护者 2026-11-12 批准）：40 实现，05 一行别名 --------------
 *
 * 签名与 API 的 `stfs_api_v1_t::extent_query` **逐字一致**（同参同返）⇒ 05 只需
 *   `.extent_query = stfs_meta_file_extent_query`，不需要任何适配代码。
 *
 * 分页：`opts->start_offset` 是**字节偏移**；`out->next_offset` = 第一个**没返回**的段的起点
 *   （= 本页末段的 `file_offset + byte_length`），0 = 已走完；消费方**只能原样回传**。
 * `out->entry_count` 恒等于**实际写入** `opts->entries` 的段数（不截断、不虚报）；
 *   段表链装不下 ⇒ `BUFFER_TOO_SMALL` 且 `entry_count = 0`、`next_offset = start_offset`。
 * 洞：`first == STFS_CLUSTER_NONE` ⇒ `STFS_EXTENT_HOLE`（`cluster_count = 0`）。
 *   **稀疏洞的盘上形态尚未实现（债务 D-5）** ⇒ 今天不会出现洞，分支等稀疏落地自动生效。
 */
stfs_status_t stfs_meta_file_extent_query(stfs_handle_t volume,
                                          const stfs_extent_query_options_t *opts,
                                          stfs_extent_query_result_t *out);
/**
 * ★ R9：按 **file_id** 查属性（`file_query` 的 40 侧**唯一**入口；05 只做结构转换）。
 *
 * 与 `stfs_meta_file_get_attr` 的分工：后者按**句柄槽**查（要开句柄），本函数按 **file_id** 查
 *   （不需要句柄）。两者读的是**同一份**属性记录（父目录属性区），故判据是「逐字段相同」。
 *
 * 错误码（R9 纪律，**不许混**）：
 *   `STFS_ERR_NOT_SUPPORTED` = 这个卷**查不了**（`format_minor` 早于反向指针，**先于一切查找**判）；
 *   `STFS_ERR_NOT_FOUND`     = 没有这个文件（行不存在 / 父目录里找不到该条目）。
 *
 * @param out_parent  可空：父目录主体（根目录 = `{FOLDER_LOG,0,0}`，`a == 0` 是合法值）
 * @param out_dirent  必填：目录项；其中 `name` 指向**调用方的** `name_buf`（借用规则见该类型注释）
 * @param name_buf    必填：名字落点（UTF-8，NUL 由本函数补）；`name_cap` 不足 ⇒ `BUFFER_TOO_SMALL`
 * @param out_attrs   必填：属性记录（**不 memset**：查不到就返回错误码，绝不返回一份假的 attrs）
 */
stfs_status_t stfs_meta_file_get_attr(stfs_handle_t volume, stfs_handle_t handle,
                                        uint32_t bypass_cache, stfs_file_attrs_t *out);
stfs_status_t stfs_meta_file_set_attr(stfs_handle_t volume, stfs_handle_t handle,
                                     const stfs_file_attrs_patch_t *patch,
                                     stfs_subject_t *affected, uint32_t *affected_count);
/** 定位（§5.14 第③步）：**无状态**纯计算，成功返回新的绝对偏移；失败返回 `STFS_ERR_*` 负值。 */
int64_t stfs_meta_file_seek(stfs_handle_t volume, stfs_handle_t handle, int64_t offset,
                            uint32_t whence);
/** 本包**私有 ioctl code 段**（0x4D46xxxx = 'F','M' 段，避免与将来 API 定义的 code 冲突）。 */
#define STFS_META_IOCTL_FILE_HEAD  0x4D460001u   /* out: STFS_META_FILEHEAD_BYTES（B8：40 B）；in_len 必须为 0 */
/*
 * 物理连续性度量（开发包《工作指令 · 大文件分块存储》追加要求"物理连续性优先"的可度量口径）。
 *
 * 为什么需要它：该指令要求给出"物理连续段数（runs per file）"的**实测数字**，而段数是
 * 块链的**拓扑属性** —— 只有本层（唯一走链的地方）能算，调用方按 `next_blk` 自己走一遍
 * 等于把链语义抄第二遍（正是本项目反复禁止的"第二套实现"）。故开放一个**只读**度量面。
 *
 * out: 8 B 小端 u32 对 `[runs][block_count]`：
 *   · `runs` = 物理连续段数（相邻块满足 `next_blk == cluster + 1` 即算同一段）；1 = 完美连续；
 *   · `block_count` = 链上块数（载荷内布局为 1，空文件为 0）。
 * in_len 必须为 0；`runs == 0` ⇒ 空文件。**只读，不改任何盘上状态。**
 */
#define STFS_META_IOCTL_FILE_EXTENTS 0x4D460002u
stfs_status_t stfs_meta_file_ioctl(stfs_handle_t volume, stfs_handle_t handle, uint32_t code,
                                   const uint8_t *in_buf, uint32_t in_len,
                                   uint8_t *out_buf, uint32_t *out_len);
stfs_status_t stfs_meta_file_read(stfs_handle_t volume,
                                   const stfs_read_options_t *opts,
                                   stfs_read_result_t *out);
stfs_status_t stfs_meta_file_truncate(stfs_handle_t volume, stfs_handle_t handle,
                                       uint64_t size, stfs_subject_t *affected,
                                       uint32_t *affected_count);
#define STFS_META_FILE_PAYLOAD_BYTES 2048u   /* 文件对象载荷上限（§5.14.1：数据在载荷内） */
#define STFS_META_FILE_BLOCKHEAD_BYTES 16u   /* [40 B 头（B8）][16 B 块头][数据…] */

/* --- E2：**文件数据块链**（§5.14 / §5.14.1）—— 盘上布局的逐字节定义 -------------
 *
 * 文件头（**B8：40 B**）= **小端逐字段序列化**（地址域 u64；§5.14 的"6 个 u32"形制已按
 *   统一放宽重排 ⇒ 逐字节表见 `STFS_META_FILEHEAD_BYTES` 定义处）：
 *   [0..3] magic('F','I','L','1')  [4..7] version=1  [8..11] flags  [12..15] block_kind
 *   [16..23] first_blk(u64)  [24..27] block_count(u32)  [28..31] map_version(u32)
 *   [32..39] map_blk(u64)
 * 数据块头（16 B，每块一份；块 = **一个独立簇的载荷**）——★ T12：**布局由文件头的
 *   `map_version` 分派**（同一份 16 B，两种解释；几何同宽 ⇒ 容量/偏移域一字不变 ✓）：
 *   · v1（`map_version == 0`，链是唯一真相）：
 *       [0..3] next_blk(0 = 末块)  [4..7] used  [8..11] flags(bit0 = 末块)  [12..15] reserved
 *   · v2（`map_version == 1`，位置映射是唯一真相 = P1）——**没有 `next` 字段** ✗：
 *       [0..3] used  [4..7] flags(bit0 = 末块，v2 下**不是**判据)  [8..11] crc32c  [12..15] reserved
 *       `crc32c` **覆盖 `[used][flags][reserved]` 这 12 B**（不含 crc 槽自身；`reserved` 必须为 0）：
 *       v1 的块头自洽靠"`next` 与 `block_count`/链交叉校验"，v2 没有 `next` ⇒ 那条校验不存在了，
 *       于是用**块头自校验 CRC32C** 顶上（判据只增不减 ✓；包 30 的簇头 CRC 仍覆盖整簇 ✓）。
 *
 * 两种布局由 `first_blk` 区分（§5.14.1 第 1/2 条，**不是本实现自创**）：
 *   · first_blk == 0 ⇒ **载荷内布局**（**v1 块头**：数据紧跟对象载荷里的块头，数据 ≤ 载荷上限）；
 *   · first_blk != 0 ⇒ 数据在**独立簇**上；块序由**位置映射**给出（`map_version == 1`）；`block_count` 记块数；
 *     REV:2026-12-02-3 旧 '顺着 `next_blk` 走链' 那条**不是读路径**（V1 兼容已撤）：
 *     `map_version == 0` 且 `first_blk != 0` 的字节按 CORRUPT 拒（见 `file.c` 的文件头闸门）；
 *     每簇数据容量 = 该簇载荷 − 块头（= cluster_size − 8 − 16）。
 * 本包只**解释**这两个结构；簇头 CRC32C 由包 30 封（INV-4，本层不碰簇头）。 */
#define STFS_META_FILE_OFF_FLAGS        8u
#define STFS_META_FILE_OFF_BLOCK_KIND   12u
#define STFS_META_FILE_OFF_FIRST_BLK    16u   /* B8：u64 簇号（8 B） */
#define STFS_META_FILE_OFF_BLOCK_COUNT  24u   /* 簇数 u32（B8 重排；计数域不随地址域放宽） */
/*
 * ★ R1 v2：文件头的**布局版本**（复用原 `reserved1`，offset 28 ⇒ 后向兼容 ✓：
 *   v1 镜像该字段为 0，天然读作"无映射" ✓，无需迁移旧盘 ✓）。
 *   0 = v1：数据由**簇块链**描述（`first_blk`/`block_count`/块头 `next`）；
 *   1 = v2-inline：数据由**头内位置映射**描述（映射为权威 ✓，链仍保留作交叉校验 ✓）。
 *   未知值 ⇒ 读路径**明确拒绝**（`NOT_SUPPORTED`），绝不静默当 v1 ✗。
 */
#define STFS_META_FILE_OFF_MAP_BLK       32u   /* 原 reserved0：映射块**簇号**（B8：u64；0 = 无） */
#define STFS_META_FILE_OFF_MAP_VERSION   28u   /* 原 reserved1：0 = v1（链）；1 = v2（独立映射块） */
#define STFS_META_FILE_MAP_VERSION_NONE      0u
#define STFS_META_FILE_MAP_VERSION_BLOCK     1u
/*
 * ★ B2 步骤 3b-ii（**成员档**）：2 = pack 成员。
 *   语义：数据在**共享的 pack 对象**里（`first_blk` = pack 首簇、`block_count` = 成员在 pack 里占的块数）；
 *   位置映射**不在**这 40 B 里，而在 pack 的行表（每行 48 B：file_id/gen/slot_off/data_len/blocks）⇒
 *   `map_blk` 必须为 0 —— "映射为权威"的**位置**换了地方，不是取消了 ✓。
 *   读写：读 = 步骤 4（经行表定位 → 槽内拷贝）；写 = 步骤 5 之前**一律 NOT_SUPPORTED**（见 file.c 守卫）。
 *   为什么不能就地改：成员没有自己的地址（地址在 pack 里）⇒ 就地改会**穿过邻居成员** ✗。
 */
#define STFS_META_FILE_MAP_VERSION_PACK      2u
/* 独立映射块记录（B8）：magic u32 + run_count u32 + 每段 {first 簇号 u64, len 簇数 u32} ⇒ 8 + 12n */
#define STFS_META_FILE_MAP_MAGIC   UINT32_C(0x4E55524E)
#define STFS_META_FILE_MAP_RUN_BYTES 12u
#define STFS_META_MAP_MAX_RUNS     128u
#define STFS_META_FILE_MAP_BYTES   (8u + STFS_META_FILE_MAP_RUN_BYTES * STFS_META_MAP_MAX_RUNS)
/*
 * ★ 静态断言（恢复“有牙”的那条）：映射块盘上缓冲必须**恰好**容纳**一个分片**的上限。
 *   2026-10 的 128/256 错配正是“盘上单块 128、上层按 256 装载”；把 MAP_MAX_RUNS 改大而
 *   不同步改公式（或把装载 cap 调到 256）⇒ 这里编译失败，错配没有机会静默进二进制。
 */
STFS_STATIC_ASSERT(STFS_META_MAP_MAX_RUNS == 128u,
                   "映射块单块容量是盘上格式（128）：改它必须同时改格式版本/装载器/兼容，不许静默改数");
/*
 * ★ 演进注（2026-10-10，段数墙同步收口批）：上一行的值由 `32u` 改为 `128u`（原为 32），
 * 再上一行的**公式一字未改**（`8u + 12u * n`）⇒ `STFS_META_FILE_MAP_BYTES` 由 `392` 变为 `1544`。
 * 同一处只改这一个 n，**不静默改数**：本条演进注就是它的留档。
 *
 * 为什么取 128（设计裁定 = 最小充分值，而非容器算术上限 337/336）：
 *   · ★ B1 段表链化后（同批续作）：128 是**一个映射块**的容量 = **切片粒度**，不再是文件级
 *     段数上限 —— 装不下的段由 `file_map_chain_emit` 放进下一个映射块（trailer 串链）。故本常数
 *     **不必**再 ≥ 上游段数上界；耦合改为反向的
 *     `STFS_STATIC_ASSERT(FILE_CHAIN_MAX_SEGS >= STFS_META_MAP_MAX_RUNS, …)`（`file.c`）——
 *     上游上界（现 **256u** = 2 片）至少要覆盖**一个分片**，否则"≤128 段恰好 1 块"这一档
 *     与"非末片恰 128 段"的切片规则都没有可落地的输入。
 *   · 取 128 而非 336：336 只会留下"看着可达、其实不可达"的缝，并白费 3 倍栈（本常数给
 *     `file.c` 的 21 处**单分片**数组定尺寸：128 时最坏一组帧增长 ≈ 3.75 KiB，336 时 ≈ 11.9 KiB）。
 *   · 盘上格式**不是**判别分支：本宏不是盘上字段（映射块的 `run_count` 本就是 u32、
 *     记录长度由 `8 + 12n` **精确**判定）⇒ n ≤ 32 的老卷**编码逐字节不变、仍合法可读**；
 *     只有 33..128 段的卷是**单向**的（旧二进制按 `n > cap` 判 `CORRUPT` 拒绝 ⇒
 *     "降级二进制约等于丢文件"，须写进发布说明）。
 */
/**
 * ★ T12：读一个 v2 文件的**位置映射块**并解出段表（`first[0..*out_n)` / `len[0..*out_n)`）。
 *
 * 为什么公开：v2 的块头**没有 `next`**（物理删除）⇒ "按盘上结构独立走一遍数据"的调用方
 * （工具侧 `disk_read_payload_data` 的独立校验）**只能**拿映射当块序；而映射的盘上格式
 * （NRUN 记录 + 映射块自己的块头 CRC）必须只有**一份**解释代码 ✓ ⇒ 直接调本函数，
 * **不要**在调用方复刻格式、也不要自己重算块头 CRC ✗。
 * 返回 `STFS_OK` 时 `*out_n ≥ 1`、每段长度 > 0、`Σlen == 文件头 block_count`（结构自洽 ✓）；
 * 任何一处不符 ⇒ `CORRUPT`（**绝不**返回半份映射 ✓）。
 */
stfs_status_t stfs_meta_file_map_load(stfs_handle_t volume, stfs_cluster_t map_blk,
                                      stfs_cluster_t *first, uint32_t *len, uint32_t *out_n);
/**
 * ★ B1（段表链化）读侧（2026-10-11，add-only）：**带容量的整链装载**。
 *
 * 与上面那个的区别：上面那个是"**一个映射块**"这一档（128 项缓冲面，链更长时如实
 *   `BUFFER_TOO_SMALL`）；本面沿**整条链**装载，最多 `cap` 项，`block_count` 传文件头的权威
 *   块数 ⇒ 途中过判据 C/D/E/F ✓。装不下整条链 ⇒ 如实 `BUFFER_TOO_SMALL`（**绝不**只给前
 *   `cap` 项 = 静默截断 ✗）。
 *
 * 谁需要它：**必须拿到整条段表**的消费者 —— 例如挂载期 alloc-truth 的逐行分配核对
 *   （`tools/stfs_use.c`），它对 >128 段的文件也要能核对完 ✓。
 */
/**
 * ★ P0（2026-11-12）：交还一个对象拥有的**全部**簇（对象头 + 文件映射分片 + 数据游程），
 * 全部经 B10 通道（stfs_meta_object_release_deleted）。删除/回收路径的**唯一**归还入口。
 *
 * 为什么必须有它：只交还对象头会让文件映射与数据簇在主体行置零后**无指针可达**
 * ⇒ 永久泄漏，且 alloc_walk 少报（incomplete == 0 ⇒ 消费侧无信号）。
 * 实测证据：verify/evidence/r1-reclaim-2026-11-12.txt。
 *
 * @return 实际交给释放通道的簇数（PACK 档与读不出的片按「宁可泄漏不瞎猜」处理，见实现头注释）。
 */
/* ★ 表面收窄（2026-11-13，FREEZE §S-1）：本符号的**声明已移入 `meta_internal.h`**
 *   —— 库外零真实消费者（tools 命中全是注释），实现一行未改。 */

stfs_status_t stfs_meta_file_map_load_cap(stfs_handle_t volume, stfs_cluster_t map_blk,
                                          uint64_t block_count, stfs_cluster_t *first,
                                          uint32_t *len, uint32_t cap, uint32_t *out_n);
/** ★ B1（段表链化）：链上段表的**容量上界**（= 2 × 单个映射块的 128 段）。
 *  公开出来是给工具侧定缓冲用 —— **不要**在调用方硬编码 128/256 ✗。 */
#define STFS_META_FILE_MAP_MAX_CHAIN_RUNS 256u
/** 文件头 flags 位（§5.14：bit0 稀疏、bit1 大文件）。 */
#define STFS_META_FILE_FLAG_SPARSE      0x1u
#define STFS_META_FILE_FLAG_LARGE       0x2u
#define STFS_META_FILE_BLOCK_OFF_NEXT   0u
#define STFS_META_FILE_BLOCK_OFF_USED   4u
#define STFS_META_FILE_BLOCK_OFF_FLAGS  8u
/*
 * ★ T12：**v2 块头**字段偏移（`[used][flags][crc][reserved]`，16 B —— 与 v1 **同宽** ✓）。
 *   为什么 v2 与 v1 的 `used`/`flags` 偏移**不同**（0/4 vs 4/8）：因为 v2 **物理删除了 `next`
 *   槽**（设计《批次任务书-R1块层位置映射》§2："块头 v2 = `[used][flags][crc]` ⇒ 删除 `next_blk`"），
 *   字段整体前移，空出来的第 4 个 u32 留给 `crc`/`reserved` ✓。
 *   `crc` 的覆盖范围 = `[used][flags][reserved]`（见上方块头格式注释 ✓）；`reserved` 必须为 0。
 *   所以"读一个块头"必须先按**文件头的 `map_version`**决定用哪一组偏移 —— **不嗅探、不猜** ✓。
 */
#define STFS_META_FILE_BLOCK_V2_OFF_USED   0u
#define STFS_META_FILE_BLOCK_V2_OFF_FLAGS  4u
#define STFS_META_FILE_BLOCK_V2_OFF_CRC    8u
#define STFS_META_FILE_BLOCK_V2_OFF_RSV   12u
/** 块头 flags 位（§5.14：bit0 = 末块）。 */
#define STFS_META_FILE_BLOCK_FLAG_LAST  0x1u
/** 载荷内布局的数据容量 = 2048 − 40 − 16 = 1992 B（B8 头宽化后；超此值 ⇒ 必须走独立簇块链）。 */
#define STFS_META_FILE_PAYLOAD_DATA_BYTES \
    (STFS_META_FILE_PAYLOAD_BYTES - STFS_META_FILEHEAD_BYTES - STFS_META_FILE_BLOCKHEAD_BYTES)

/* ==========================================================================
 * ★ B2（小文件合并）· **pack**：盘上几何 + 成员表行 + 唯一折算/定位点
 *
 * 口径（**已定稿**）：`40-元数据引擎/小文件合并-设计说明.md`；推导与全部数字见仓库根
 *   `PROPOSAL-小文件合并-B2.md`（层级事实 §1、收益推导 §2、定稿 §12）。
 *
 * **为什么 pack 是"簇的上游单位"**：本仓代码里**没有**固定大小的上游单位 —— 簇（`payload_bytes`
 *   载荷）之上只有**变长 extent**（`70/stfs_block_alloc.h:215`），文件层的"块"**== 1 簇**
 *   （`file_block_cap()`）。故 B2 **新引入** `pack = 32 个连续簇 = 128 KiB`（已批准），
 *   它本身**就是一个元数据对象**（`cluster_count = 32` ≤ `STFS_META_OBJECT_MAX_CLUSTERS` 128）
 *   ⇒ 对象头 CRC32C + 包 30 每簇簇头 CRC32C + CoW + 回收**全部既有纪律**照旧适用。
 *
 * **载荷空间（"容量 ≠ 移位"）**：每簇 8 B 簇头**不在**载荷空间内 ⇒ pack 载荷空间 = `32 × payload_bytes`
 *   **首尾相接拼起来**（4 KiB 簇 = 32 × 4088 = **130,816 B**）。`4088` **不是 2 的幂**
 *   ⇒ 偏移 ↔（簇下标, 簇内偏移）**绝不能用移位**：`stfs_meta_pack_*_to_*()` 是**唯一**折算点。
 *
 * **成员表区**（`R = 1` 簇）：`[0..72)` 对象头、`[72..120)` 容器头（复用 `stfs_meta_table_head_t`
 *   的 48 B 形制）、`[120 .. 120+82×48)` 行数组、`[4056..4088)` 表内残余（恒 0）；槽区自第 1 簇起。
 * ========================================================================== */
#define STFS_META_PACK_CLUSTERS 32u
/** pack 对象/成员表容器头的魔数：ASCII `MSTFPACK`（小端 u64，形制同 `STFS_META_FILE_MAP_MAGIC`）。 */
#define STFS_META_PACK_MAGIC UINT64_C(0x4B4341504654534D)
/** pack 载荷空间字节数（**不含**每簇 8 B 簇头；不是 2 的幂 ⇒ 不是移位）。 */
#define STFS_META_PACK_SPACE_BYTES(payload_bytes) \
    ((uint64_t)(payload_bytes) * (uint64_t)STFS_META_PACK_CLUSTERS)
/** 判据「**槽 ≤ 半包**」的界（半包 = 载荷空间的一半；见设计说明 §判据）。 */
#define STFS_META_PACK_HALF_SPACE_BYTES(payload_bytes) \
    (STFS_META_PACK_SPACE_BYTES(payload_bytes) / 2u)
/** 成员表行字节数（**定稿**，逐字节表见 `stfs_meta_pack_row_t`）。 */
#define STFS_META_PACK_ROW_BYTES 48u
/** 行数组起始偏移 = 对象头 + 容器头（行数组**不**跨簇头：R=1 时全在第 0 簇内）。 */
#define STFS_META_PACK_ROW0_OFF \
    (STFS_META_OBJECT_HEAD_BYTES + STFS_META_TABLE_HEAD_BYTES)
/** 表区 `R` 簇可容纳的行数（`payload_bytes` = 单簇载荷；4 KiB ⇒ R=1 得 **82** 行）。 */
#define STFS_META_PACK_ROW_CAP(payload_bytes)                                  \
    (((payload_bytes) > STFS_META_PACK_ROW0_OFF)                              \
         ? (((payload_bytes) - STFS_META_PACK_ROW0_OFF) /                      \
            STFS_META_PACK_ROW_BYTES)                                          \
         : 0u)

/**
 * pack 对象的**恒定载荷长度**（B2 定稿）：`STFS_META_PACK_CLUSTERS × payload_bytes − 72`。
 *
 * 为什么是**定长**（与"表按已用前缀编码"刻意不同）：pack 是**容器**，不是表。
 * "装了多少成员"由容器头 `count` 与各行回答；对象头 `payload_len` **只表示几何**
 * ⇒ 装载侧因此能用一条**机械判据**认出一个完整的 pack（"32 簇 + 长度恰好 = 满载荷空间 − 对象头"，
 * 错一个字节就不认）。4 KiB 簇 ⇒ `32 × 4088 − 72 = 130744`，且
 * `clusters_for(130744, 4088) == 32`（等式成立 ⇒ 与 `head_check` 的上界不冲突）。
 */
#define STFS_META_PACK_PAYLOAD_LEN(payload_bytes)                              \
    ((uint32_t)((uint64_t)STFS_META_PACK_CLUSTERS * (uint64_t)(payload_bytes) - \
                (uint64_t)STFS_META_OBJECT_HEAD_BYTES))
/**
 * pack **行表区的规范长度** = 容器头 + `ROW_CAP` 行（4 KiB 簇 = `48 + 82 × 48 = 3984`）。
 *
 * ★ 这是传给 `stfs_meta_table_head_check_magic()` 的 `payload_len`：那条核的上界是
 *   "长度 ≤ 容器头 + capacity × 条目宽"（**只增不减** —— 它是"表不可能比它的容量还长"
 *   的唯一防线）。行数组只占第 0 簇内的 `[120, 4056)` ⇒ 规范长度 = `48 + 82 × 48 = 3984`
 *   （上界与下界**同时**取等 ⇒ 零松弛）。
 *   **不要**传"载荷区 4088"：`4088 > 3984` 会被（正确地）判 `CORRUPT`。
 *   第 0 簇剩下的 `[4056, 4088)` 残余**恒 0**，由容器头校验单独把住。
 */
#define STFS_META_PACK_TABLE_BYTES(payload_bytes)                              \
    (STFS_META_TABLE_HEAD_BYTES +                                              \
     STFS_META_PACK_ROW_CAP(payload_bytes) * STFS_META_PACK_ROW_BYTES)

/** 行 `flags` 的**唯一**在用位；其余位必须为 0（在位宽统一批前先由本层把住）。 */
#define STFS_META_PACK_ROW_FLAG_USED 0x1u

/** 成员表行（**盘上逐字节**；小端；**本结构与盘上布局一一对应** ⇒ 见紧随其后的静态断言）。 */
typedef struct stfs_meta_pack_row {
    uint64_t file_id;    /* [0..7]   成员身份（= 该文件对象头的 `id`） */
    uint32_t slot_off;   /* [8..11]  pack **载荷空间**内字节偏移（簇头已折算） */
    uint32_t slot_bytes; /* [12..15] 槽总长（含空隙）；判据 = 16 + data_len + gap_bytes */
    uint32_t data_len;   /* [16..19] 成员数据字节数（≥ 1993 ⇒ 内联档已被资格排除） */
    uint32_t blocks;     /* [20..23] 块数 = ceil(data_len / cap)；必须 == 文件头 block_count */
    uint32_t gap_bytes;  /* [24..27] 槽末**增长空隙**（追加写先吃它 ⇒ 不搬家） */
    uint32_t gen;        /* [28..31] 成员世代（跨校验：= 文件对象头 `gen`） */
    uint32_t flags;      /* [32..35] bit0 = 在用；其余位必须为 0 */
    uint32_t reserved0;  /* [36..39] 必须为 0（**在 CRC 覆盖内** ⇒ 藏不住野数据） */
    uint32_t reserved1;  /* [40..43] 必须为 0（同上） */
    uint32_t crc32c;     /* [44..47] 覆盖 `[0, 44)` —— 同对象头/块头 v2 的既有纪律 */
} STFS_ALIGN8 stfs_meta_pack_row_t;

STFS_STATIC_ASSERT(sizeof(stfs_meta_pack_row_t) == STFS_META_PACK_ROW_BYTES,
                   "pack 成员表行必须为 48 字节（B2 定稿）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_pack_row_t, slot_off) == 8u, "行 slot_off 偏移必须为 8");
STFS_STATIC_ASSERT(offsetof(stfs_meta_pack_row_t, slot_bytes) == 12u, "行 slot_bytes 偏移必须为 12");
STFS_STATIC_ASSERT(offsetof(stfs_meta_pack_row_t, data_len) == 16u, "行 data_len 偏移必须为 16");
STFS_STATIC_ASSERT(offsetof(stfs_meta_pack_row_t, blocks) == 20u, "行 blocks 偏移必须为 20");
STFS_STATIC_ASSERT(offsetof(stfs_meta_pack_row_t, gap_bytes) == 24u, "行 gap_bytes 偏移必须为 24");
STFS_STATIC_ASSERT(offsetof(stfs_meta_pack_row_t, gen) == 28u, "行 gen 偏移必须为 28");
STFS_STATIC_ASSERT(offsetof(stfs_meta_pack_row_t, flags) == 32u, "行 flags 偏移必须为 32");
STFS_STATIC_ASSERT(offsetof(stfs_meta_pack_row_t, reserved0) == 36u, "行 reserved0 偏移必须为 36");
STFS_STATIC_ASSERT(offsetof(stfs_meta_pack_row_t, reserved1) == 40u, "行 reserved1 偏移必须为 40");
STFS_STATIC_ASSERT(offsetof(stfs_meta_pack_row_t, crc32c) == 44u, "行 crc32c 偏移必须为 44");
STFS_STATIC_ASSERT(STFS_META_PACK_ROW_BYTES == 48u, "pack 行宽必须为 48（B2 定稿）");
STFS_STATIC_ASSERT(STFS_META_PACK_CLUSTERS == 32u, "pack 必须为 32 簇 = 128 KiB（已批准）");
/* pack 必须装得进**一个**元数据对象（否则"pack 是对象"这条前提不成立）。 */
STFS_STATIC_ASSERT(STFS_META_PACK_CLUSTERS <= STFS_META_OBJECT_MAX_CLUSTERS,
                   "pack 簇数不得超过单对象簇数上限");
/* 表区必须放得下**至少 2 行**，否则「M ≥ 2」与「槽 ≤ 半包」两条判据自相矛盾。 */
STFS_STATIC_ASSERT(((STFS_META_FILE_PAYLOAD_BYTES - STFS_META_PACK_ROW0_OFF) /
                    STFS_META_PACK_ROW_BYTES) >= 2u,
                   "pack 成员表至少要有 2 行（M ≥ 2 的前提）");

/*
 * 容器头是**复用**的 48 B 形制（`stfs_meta_table_head_t`），而 pack 的 put/get 是
 * **逐字段显式序列化**（不靠结构体布局直接落盘）⇒ 这里把用到的每个字段偏移钉死：
 * 一旦有人给该结构插字段/换顺序，**编译期**就失败，而不是让 pack 静默错位。
 */
STFS_STATIC_ASSERT(offsetof(stfs_meta_table_head_t, struct_size) == 8u, "容器头 struct_size 偏移必须为 8");
STFS_STATIC_ASSERT(offsetof(stfs_meta_table_head_t, version) == 12u, "容器头 version 偏移必须为 12");
STFS_STATIC_ASSERT(offsetof(stfs_meta_table_head_t, kind) == 16u, "容器头 kind 偏移必须为 16");
STFS_STATIC_ASSERT(offsetof(stfs_meta_table_head_t, count) == 20u, "容器头 count 偏移必须为 20");
STFS_STATIC_ASSERT(offsetof(stfs_meta_table_head_t, capacity) == 24u, "容器头 capacity 偏移必须为 24");
STFS_STATIC_ASSERT(offsetof(stfs_meta_table_head_t, reserved0) == 28u, "容器头 reserved0 偏移必须为 28");
STFS_STATIC_ASSERT(offsetof(stfs_meta_table_head_t, epoch) == 32u, "容器头 epoch 偏移必须为 32");
STFS_STATIC_ASSERT(offsetof(stfs_meta_table_head_t, next_id) == 40u, "容器头 next_id 偏移必须为 40");

/** 收纳/组装用的**成员输入**：身份 + 世代 + 数据长度（数据本身由回调提供，本层不读盘）。 */
typedef struct stfs_meta_pack_in {
    stfs_subject_t subject;   /* 成员主体；编码进行 `file_id` 的是 `subject.a` */
    uint32_t       gen;       /* 成员世代：行 `gen` 必须 == 该文件对象头的 `gen`（跨校验） */
    uint32_t       data_len;  /* 成员数据字节数（必须过成员资格判据，见包内头） */
} stfs_meta_pack_in_t;

/**
 * 成员数据的**唯一**填充回调：把该成员的整份数据（恰好 `data_len` 字节）写进 `dst`。
 * 成功必须**写满** `dst[0, data_len)`；失败即整体失败（组装器不校验逐字节，也不补零覆盖）。
 */
typedef stfs_status_t (*stfs_meta_pack_fill_fn)(void *user, const stfs_subject_t *subject,
                                                uint32_t data_len, uint8_t *dst);
/**
 * ★ **收纳执行器**（B2 步骤 3b-ii-b）：把 `dir_subject` 目录里的**合格小文件成员**收进**一个** pack。
 *
 * 相 A（一次）：枚举合格成员 → 组装整包镜像 → 申请 32 连续簇 → 一次整对象写；此前 pack 尚无
 *   **任何成员引用** ⇒ 失败可直释放。相 B（**每个成员一个事务**）：目录块（属性记录 `alloc_bytes = 0`）
 *   + 成员档（`map_version = 2`、`first_blk` = pack 首簇、`map_blk` = 0、`block_count` = 行 `blocks`），
 *   **提交成功之后**才释放该成员旧的映射链与旧数据簇。
 *
 * 为什么"一个成员一个事务"：`STFS_META_TXN_SLOTS = 2u`（冻结值）—— 一次换版恰好用满两个用户槽
 *   （目录块 + 成员档）⇒ "M 个成员一次事务"在 v1 **不可能**；`M >= 2` 是**每个 pack 的容量判据**
 *   （镜像组装那条），**不是**每事务成员数。
 *
 * 失败口径（宁可留痕，绝不瞎猜）：相 A 之前/之中失败 ⇒ **零盘上副作用**；相 B 中途失败 ⇒
 *   **绝不回收 pack**（已提交的成员已指向它 —— 回收 = 数据丢失），未换版的成员原样留着。
 *   成员世代/尺寸在"枚举 → 换版"之间变了 ⇒ `TXN_CONFLICT`（如实报冲突，绝不装上旧内容）。
 *
 * @param dir_subject 目标目录主体（**按主体**而非句柄：关闭时的自动收纳没有目录句柄可用）；
 * @param image       整包镜像缓冲（**调用方提供**，容量 ≥ `STFS_META_PACK_SPACE_BYTES(payload)`）；
 *                    为什么不能住 `ctx->obj_scratch`：收纳期间每读一个成员都会冲掉它（对象读缓冲）⇒
 *                    镜像住在里面必被冲成别人的字节（INV-2 的同一取向）。
 * @param max_members 本次最多收几个成员（0 = 只受几何约束）。**不是**功能上限：没被收的成员仍是
 *                    合格候选，下一次调用接着收（"零持久游标"因此不需要任何记账）。
 * @param out_members 实际收纳的成员数；**成功但够不上 `M >= 2`** ⇒ 0（正常结果，不是错误）。
 *   失败（含入参不合法）⇒ 只要 `out_members != NULL` 就**归 0**（绝不夹带半成品、也绝不留下残值）。
 *
 * 如实不支持（不将就）：`ROW_CAP(payload_bytes) > 82`（几何大于 4 KiB 的簇，本步未实现）、
 *   `ROW_CAP < 2`（该几何装不下两个成员）⇒ `STFS_ERR_NOT_SUPPORTED`。
 */
/* ★ 表面收窄（2026-11-13，FREEZE §S-1）：本符号的**声明已移入 `meta_internal.h`**
 *   —— 库外零真实消费者（tools 命中全是注释），实现一行未改。 */
stfs_status_t stfs_meta_file_write(stfs_handle_t volume,
                                   const stfs_write_options_t *opts,
                                   stfs_write_result_t *out);
stfs_status_t stfs_meta_file_open(stfs_handle_t volume,
                                  const stfs_file_open_options_t *opts,
                                  stfs_handle_t *out_handle, stfs_file_attrs_t *out_attrs,
                                  uint32_t *out_created);
/**
 * 关闭文件句柄。**加性行为（B2 §16.4「关闭时自动收纳」）**：
 *   若 `ctx->pack_scratch` 非 NULL（容量 `>= STFS_META_PACK_SPACE_BYTES(payload)`）、卷可写、
 *   且当前**无进行中的事务**，则本函数在释放句柄**之前**对该文件所在目录尝试一次
 *   `stfs_meta_pack_absorb()`（把够格的小文件收进一个 pack）。
 *   收纳失败只意味着"这次没合并"，**已提交的数据一字未变**；错误码如实上浮（不静默）。
 *   未提供缓冲（NULL，默认）⇒ 行为与接入前**逐字相同**（收纳是优化，不是正确性前提）。
 */
stfs_status_t stfs_meta_file_close(stfs_handle_t handle);

/* --- E2：目录/文件对象层（第一个落地面：`dir_create`）--------------------------
 * 约定：**卷句柄即根目录句柄**；根目录主体 = `{STFS_SUBJECT_FOLDER_LOG, 0, 0}`，
 * 首次写入按 CoW 建立（与 `subvol_create` 的"首次写入时按 CoW 建立"一致）。
 * 实现要点：父目录载荷借用 `ctx->obj_scratch`（40 既有惯例）；父/子两个主体在**同一事务**
 * 里暂存并一次提交 ⇒ 不存在"建了子目录但条目没写成"的中间态。
 */
stfs_status_t stfs_meta_dir_remove(stfs_handle_t volume, stfs_handle_t parent,
                                   const char *name, uint32_t recursive,
                                   uint32_t mark_only, stfs_subject_t *affected,
                                   uint32_t *affected_count);
/**
 * 按**主体**删除目录项（库层身份权威）：全库扫描根 + 主体表全部 FOLDER_LOG 行（无 64/4096
 * 上限、名字按 name_len 全量比较不截断），找到该 subject 当前真实的 (parent, name) 后走既有
 * 删除路径。跨目录 rename 后，旧 parent+旧名可能已被 replacement 占用 —— 本函数只删该 subject
 * 当前所在条目，不会误删同名 replacement。`recursive`/`mark_only`/`affected*` 语义同
 * `stfs_meta_dir_remove`。
 */
/**
 * 关闭**目录句柄**（对称 `stfs_meta_file_close`）。只释放槽，**不改盘**。
 *
 * 为什么需要（外部证据，不是内部感觉）：API 的 `dir_close` 在 `stfs.h` 里明写
 * 「目录关闭：`file_close` 明确拒目录，而公开面没有 dir_close ⇒ 长驻挂载慢性槽泄漏」；
 * `linux-driver/stfs_linux_inode.c:13` 的注释就是「目录句柄归还走 file_close / dir_close」。
 *
 * 语义：对**文件槽 / 卷句柄 / 无效句柄** ⇒ `STFS_ERR_INVALID_HANDLE`（**不静默接受**，与 file_close 同一纪律）。
 */
stfs_status_t stfs_meta_dir_close(stfs_handle_t volume, stfs_handle_t dir);
stfs_status_t stfs_meta_dir_remove_subject(stfs_handle_t volume, const stfs_subject_t *subject,
                                           uint32_t recursive, uint32_t mark_only,
                                           stfs_subject_t *affected, uint32_t *affected_count);
stfs_status_t stfs_meta_dir_rename(stfs_handle_t volume,
                                   const stfs_rename_options_t *opts,
                                   stfs_subject_t *affected, uint32_t *affected_count);
stfs_status_t stfs_meta_dir_link(stfs_handle_t volume, stfs_handle_t target,
                                 stfs_handle_t parent, const char *name, uint32_t symbolic);
stfs_status_t stfs_meta_dir_set_program_folder(stfs_handle_t volume, stfs_handle_t handle,
                                                uint32_t is_program, uint32_t propagate,
                                                stfs_subject_t *affected,
                                                uint32_t *affected_count);
/**
 * 枚举目录条目（**块链**目录：一次调用只返回**一个块**的条目，见 R-15）。
 *
 * `stfs_dir_entry_t::name` 是**借用指针**，指向本块的载荷缓冲；
 * 因此本调用只读一块、返回后名字仍有效，而跨块续读由 `out->cursor.more` 交给调用方
 * （下一次同卷调用会覆盖名字，调用方须在续读前用完）。
 * `max_entries` 是**本页上限**，不是"一次调用的总量"：块边界处会提前返回并置 `more = 1`。
 */
stfs_status_t stfs_meta_dir_enum(stfs_handle_t volume,
                                   const stfs_dir_enum_options_t *opts,
                                   stfs_dir_enum_result_t *out);
stfs_status_t stfs_meta_dir_create(stfs_handle_t volume, stfs_handle_t parent,
                                   const char *name, uint32_t program_folder_set,
                                   uint32_t program_folder, stfs_handle_t *out_handle,
                                   stfs_file_attrs_t *out_attrs);

/* --- E2（task-8）：**只读**路径解析 —— 把 STFS_ERR_NOT_FOUND 拆成「叶缺失 / 中间目录缺失」
 *
 * 为什么要有它：Windows 对"名字不存在"给两个码 —— 叶不存在 = STATUS_OBJECT_NAME_NOT_FOUND(2)，
 * 路径中间的目录不存在 = STATUS_OBJECT_PATH_NOT_FOUND(3)。而本库对两种情况都只回
 * STFS_ERR_NOT_FOUND，上层无从区分、只能一律回 2；B6 现场（C3 create 报 3）恰好说明这类
 * 信息在库与驱动两侧都丢了：驱动里没有任何一处会回 3。
 *
 * 本函数**只读**：不建、不删、不改，不占句柄，不开事务；借用 `ctx->obj_scratch`
 * （与 `dir_enum` 同一惯例），返回后不保留任何借用指针。
 * 分隔符 `/`；重复分隔符、首尾分隔符忽略；`.` / `..` 如实 INVALID_PATH（本层无父链，不猜）。
 *
 * 返回：
 *   STFS_OK                 全部分量都存在（`out->components` = 分量个数）
 *   STFS_ERR_NOT_FOUND      `out->missing_index`（0 起）+ `out->missing_is_leaf` 说明缺在哪：
 *                           is_leaf=1 ⇒ 末分量不存在（上层回 2）；0 ⇒ 中间目录缺失（上层回 3）
 *   STFS_ERR_NOT_DIR        中间分量存在但不是目录
 *   STFS_ERR_INVALID_PATH   `.` / `..`
 *   STFS_ERR_NAME_INVALID   某个分量超过 STFS_META_MAX_NAME_BYTES
 *   STFS_ERR_INVALID_HANDLE / INVALID_ARG / NO_SPACE   入参或暂存区不满足
 */
typedef struct stfs_path_resolve_result {
    uint32_t struct_size;      /* = sizeof(stfs_path_resolve_result_t)；0 也接受（按本版解释） */
    uint32_t components;       /* 路径分量个数（0 = 根/空路径） */
    uint32_t missing_index;    /* 第一个不存在的分量下标（0 起）；非 NOT_FOUND 时置 0（无意义） */
    uint32_t missing_is_leaf;  /* 1 = 缺的就是末分量；0 = 中间目录缺失 */
} STFS_ALIGN8 stfs_path_resolve_result_t;

stfs_status_t stfs_meta_path_resolve(stfs_handle_t volume, stfs_handle_t base,
                                     const char *path, stfs_path_resolve_result_t *out);

/* --- E2（§5.11 补记）目录对象**载荷头**：头 + 条目区 + 属性槽区（纯函数）---------
 * 载荷布局（全部小端、逐字段序列化）：
 *     [32 B 头][条目区 entry_cap 字节][属性槽区 attrs_cap 字节]
 * 头字段：magic / version / entry_bytes（已用）/ entry_cap / attrs_off / attrs_cap / flags / 保留。
 * 校验逐项查边界（越界一律 `STFS_ERR_CORRUPT`，**绝不按越界读**）。
 */
#define STFS_META_DIR_MAGIC    0x31524944u   /* 'D','I','R','1'（小端拼写 "DIR1"） */
#define STFS_META_DIR_VERSION  1u
#define STFS_META_DIRHEAD_BYTES 32u
/** 目录对象**初始载荷**尺寸（32 B 头 + 1408 B 条目区 + 608 B = 4 个属性槽）。
 * 为什么不用整簇：事务暂存区每槽有上限（`stage_stride`）⇒ 过大的载荷会
 * 如实返回 `STFS_ERR_TXN_TOO_LARGE`（本轮实测踩到）。 */
#define STFS_META_DIR_INIT_BYTES 2048u

typedef struct stfs_meta_dir_head {
    uint32_t magic;
    uint32_t version;
    uint32_t entry_bytes;
    uint32_t entry_cap;
    uint32_t attrs_off;
    uint32_t attrs_cap;
    uint32_t flags;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_meta_dir_head_t;

/** 校验并取头。magic/version/边界任一不符 ⇒ `STFS_ERR_CORRUPT`。 */
stfs_status_t stfs_meta_dirhead_validate(const uint8_t *payload, uint32_t payload_cap,
                                        stfs_meta_dir_head_t *out);

/* --- E2（§5.12）属性记录与属性槽区：编解码 + 槽区（纯函数）--------------------
 * 属性记录固定 **152 字节**（= API 的 `stfs_file_attrs_t` 尺寸），逐字段线格式序列化。
 * 存储形态：目录对象载荷里的**属性槽区**（下标即 `attrs_slot`）；记录用
 * `struct_size == STFS_META_ATTR_REC_BYTES` 兼作**占用标记**（0 = 空闲）。
 */
#define STFS_META_ATTR_REC_BYTES 152u

/** 读槽（越界 ⇒ `STFS_ERR_INVALID_ARG`；空槽 ⇒ `STFS_ERR_NOT_FOUND`）。 */
stfs_status_t stfs_meta_attrs_area_get(const uint8_t *buf, uint32_t cap, uint32_t slot,
                                      stfs_file_attrs_t *out);

/* --- E2（§5.11 草案）目录名字条目：编解码 + 折叠/哈希 -------------------------
 * 盘上布局（修正草案里的算术错误：头不是 32 B）：
 *   name_len(2) + flags(2) + name_hash(4) + object_cluster(8) + attrs_slot(4) = 20
 *   + stfs_subject_t(40) = **60 B 头**，其后为名字字节（UTF-8，无 NUL），整体 4 字节对齐。
 *   B7：object_cluster 由 u32 宽化为 u64（地址域）⇒ 头部 56→60 B，见 40/FREEZE.md 追加节。
 * 大小写折叠**只用于比较与哈希**，不改变存储的原始字节（AC-40 已要求"保留名不分大小写"）。
 * 折叠仅处理 ASCII A-Z（UTF-8 多字节原样保留）—— 这是**明确的范围限定**，不是遗漏。
 */
#define STFS_META_DIRENT_HEAD_BYTES  60u
/* ★B7-A8：**字面量锁定**（与包 20 §6 同一手法）。盘上目录项头是 60 B（B7 收口：56→60），
 *   字节级序列化在 `names.c`（头 60 B + 名字 + 4 字节对齐），本行只锁"这个数字不许悄悄变"。
 *   注意：它**不是**结构体尺寸断言 —— `stfs_meta_dirent_t` 是内存态（尾部带 name 缓冲），
 *   盘面宽度与 sizeof 无关；真正的布局证明是 names.c 的逐字节写 + 用例。 */
STFS_STATIC_ASSERT(STFS_META_DIRENT_HEAD_BYTES == 60u,
                   "目录项磁盘头必须为 60 字节（B7 收口：56→60；改它要同步 40/README 与 FREEZE §10）");
#define STFS_META_DIRENT_FLAG_TOMB   0x0001u   /* 墓碑：名/对象已删，槽位待整理 */
#define STFS_META_DIRENT_FLAG_DIR    0x0002u   /* 目标是目录 */
#define STFS_META_DIRENT_FLAG_PROG   0x0004u   /* 程序文件夹标记 */
/**
 * B4-②：**回收站标记**（加性，bit 3）。
 *
 * 与 `FLAG_TOMB` 的区别是本次补全的核心：
 *   · `TOMB` = 空洞：名字被清、只能等目录整理收走，**不可恢复**；
 *   · `RECYCLE` = 墓碑：名字、主体、属性槽**全部保留**，只把它从所有"活条目"查询里
 *     摘出去；删除时刻（epoch 秒）记在条目的 `object_cluster` 字段里（该字段对
 *     已删条目本就是"对象缓存提示"，0 = 未知；用 u32 秒足够到 2106 年）。
 * 于是 `undelete` = 清掉本位并恢复提示字段；`purge` = 真正走 `TOMB`。
 */
#define STFS_META_DIRENT_FLAG_RECYCLE 0x0008u   /* 回收站：名字仍在，可恢复 */
/** 整树删除标记（裁定 1，2026-11-12）：**子树已被标记删除、等待空闲向下渗透**。
 * 语义：名字/主体/属性槽全保留（渗透要靠它们往下走），但对**所有活查询不可见**
 * （与 TOMB/RECYCLE 同一张过滤掩码）⇒ 一次条目写入就让整棵子树从命名空间消失。
 * 与 RECYCLE 的区别：RECYCLE 可恢复、只藏一个条目；TREE 藏**整棵子树**且不可恢复。 */
#define STFS_META_DIRENT_FLAG_TREE    0x0010u

/* ==========================================================================
 * B4-②：回收站语义（设计裁定 2026-10-22）
 *
 * 「回收站语义默认开启、30 天默认宽限（参数可调、0=立即回收），期满或手动清空才
 *   真正落盘回收。」
 *
 * 参数怎么给：`struct_size == 0` 的配置 = **默认值**（开启 + 30 天）——与
 * `cooling_gate` / `pack_scratch` 同一条"全 0 = 没给 ⇒ 用默认"的既有纪律；
 * 想表达"0 = 立即回收"就必须显式填 `struct_size` 且 `grace_seconds = 0`
 * （否则"没给"与"立即"无法区分，那才会变成静默口径）。
 * ========================================================================== */
#define STFS_META_RECYCLE_DEFAULT_GRACE_SECONDS UINT64_C(2592000)  /* 30 天 */

typedef struct stfs_meta_recycle_config {
    uint32_t struct_size;     /* = sizeof(stfs_meta_recycle_config_t)；0 = 用默认 */
    uint32_t enabled;         /* 1 = 删除进回收站；0 = 恢复"删了就删"的旧语义 */
    uint64_t grace_seconds;   /* 宽限秒数；0 = 立即回收（此时 undelete 必失败） */
    uint32_t reserved0;       /* 必须为 0 */
} STFS_ALIGN8 stfs_meta_recycle_config_t;

/** 回收站里的一条（列表/恢复的出入参）。 */
typedef struct stfs_meta_recycle_entry {
    uint32_t struct_size;
    uint32_t is_dir;                 /* 1 = 目录（空目录才可能进回收站） */
    stfs_subject_t subject;          /* 原对象主体 */
    stfs_subject_t parent;           /* 原父目录主体（undelete 落回这里） */
    uint64_t deleted_at_ns;
    int64_t  grace_remaining_ns;     /* <0 = 已过期（只能清空，不能恢复） */
    uint64_t file_id;                /* 原 file_id（按 id 恢复用；0 = 未知） */
    uint32_t flags;                  /* STFS_META_DIRENT_FLAG_* */
    uint32_t reserved0;
    char     name[STFS_META_MAX_NAME_BYTES + 1u];  /* 内存态：含 NUL */
} STFS_ALIGN8 stfs_meta_recycle_entry_t;

/** 清扫结果（**任何返回值下都有效**：如实回报做了什么、释放了多少）。 */
typedef struct stfs_meta_recycle_result {
    uint32_t struct_size;
    uint32_t considered;      /* 扫到的回收项数 */
    uint32_t restored;        /* 本次恢复的条数 */
    uint32_t purged;          /* 本次真正回收（落盘删除 + 还簇）的条数 */
    uint32_t expired;         /* 其中因过期被回收的条数 */
    uint32_t reserved0;
    uint64_t clusters_released;
} STFS_ALIGN8 stfs_meta_recycle_result_t;

typedef struct stfs_meta_dirent {
    uint16_t       name_len;       /* 0 = 墓碑/空洞 */
    uint16_t       flags;          /* STFS_META_DIRENT_FLAG_* */
    uint32_t       name_hash;      /* 折叠后 FNV-1a 32（快速筛选） */
    stfs_cluster_t object_cluster; /* 目标对象簇（B7：地址域 u64）；0 = 无 */
    uint32_t       attrs_slot;     /* 属性槽 */
    stfs_subject_t subject;        /* 目标对象主体 */
    const char    *name;           /* **借用**：指向**调用方存储**的名字字节（不保证 NUL 结尾）。
                                    * 生命周期契约：本结构存续期间，name 指向的存储
                                    * **不得释放、不得挪作他用/覆写**；比较一律用
                                    * 带长度的折叠比较 + `name_len`。 */
} STFS_ALIGN8 stfs_meta_dirent_t;

/**
 * ★ R9：按 **file_id** 查属性（`file_query` 的 40 侧**唯一**入口；05 只做结构转换）。
 *
 * 与 `stfs_meta_file_get_attr` 的分工：后者按**句柄槽**查（要开句柄），本函数按 **file_id** 查
 *   （不需要句柄）。两者读的是**同一份**属性记录（父目录属性区），故判据是「逐字段相同」。
 *
 * 错误码（R9 纪律，**不许混**）：
 *   `STFS_ERR_NOT_SUPPORTED` = 这个卷**查不了**（`format_minor` 早于反向指针，**先于一切查找**判）；
 *   `STFS_ERR_NOT_FOUND`     = 没有这个文件（行不存在 / 父目录里找不到该条目）。
 *
 * 为什么带 `name_buf`：本类型的 `name` 是**借用指针**（见上面 `stfs_meta_dirent_t` 的契约），
 *   载荷缓冲返回后即被复用 ⇒ 名字必须拷进调用方缓冲，出参的 `name` 指向它。
 *
 * @param out_parent  可空：父目录主体（根目录 = `{FOLDER_LOG,0,0}`，`a == 0` 是合法值）
 * @param out_dirent  必填：目录项；`name` 指向调用方的 `name_buf`
 * @param name_buf    必填：名字落点（UTF-8，NUL 由本函数补）；`name_cap` 不足 ⇒ `BUFFER_TOO_SMALL`
 * @param out_attrs   必填：属性记录（**不 memset**：查不到就返回错误码，绝不返回一份假的 attrs）
 */
stfs_status_t stfs_meta_file_query_by_id(stfs_handle_t volume, uint64_t file_id,
                                         stfs_subject_t *out_parent,
                                         stfs_meta_dirent_t *out_dirent,
                                         char *name_buf, uint32_t name_cap,
                                         stfs_file_attrs_t *out_attrs);

/* 目录视图：把 `FOLDER_LOG` 对象的载荷当作条目序列来查/改（纯函数，作用于调用方给的缓冲）。
 * 不改盘、不做提交 —— 提交由上层（事务/主体机制）负责，本层只保证"字节层面正确"。 */
typedef struct stfs_meta_dirview {
    uint8_t *buf;    /* 条目区（调用方提供） */
    uint32_t used;   /* 已用字节（必为条目边界） */
    uint32_t cap;    /* 缓冲容量 */
} stfs_meta_dirview_t;


/** 折叠后的 FNV-1a 32（ASCII 大小写折叠，UTF-8 多字节原样参与）。 */
uint32_t stfs_meta_name_hash(const char *name);
/** 折叠比较（1 = 相同）。长度不同直接不同。 */
uint32_t stfs_meta_name_fold_eq(const char *a, const char *b);

/* --- E2（§5.9）**对象句柄空间**：存储由调用方提供（零动态分配）-------------------
 * 句柄编码 = **指向槽的指针**（与卷句柄同风格）；槽用**与卷上下文不同的魔数**，
 * 以便 `stfs_meta_slot_of()` 与 `stfs_meta_ctx_of()` 互相分辨（判错即拒，绝不硬解引用）。
 * 释放即 `generation++` ⇒ 旧句柄因代数不符被拒（防悬垂复用）。
 */
#define STFS_META_SLOT_MAGIC   UINT64_C(0x53544653534C4F54)  /* "STFSSLOT" */
#define STFS_META_SLOT_NONE    0u
#define STFS_META_SLOT_FILE    1u
#define STFS_META_SLOT_DIR     2u
#define STFS_META_SLOT_MAX     8u

typedef struct stfs_meta_handle_slot {
    uint64_t        magic;        /* = STFS_META_SLOT_MAGIC */
    uint32_t        kind;         /* STFS_META_SLOT_*；0 = 空闲 */
    uint32_t        flags;
    stfs_handle_t   volume;       /* 所属卷（防跨卷误用） */
    stfs_subject_t  subject;      /* 对象归属主体 */
    stfs_cluster_t  cluster;      /* 对象所在簇（B7：地址域 u64） */
    uint32_t        reserved0;
    uint64_t        generation;   /* 释放即自增 */

    /* --- E2（§5.14）：所在目录与属性槽（加性）-------------------------------------
     * 为什么需要：属性记录存在**父目录**的属性区里，而 dirent 没有反向指针 ⇒ 没有这两项，
     * `file_get_attr`/`file_set_attr`（以及将来的 `dir_set_program_folder`）**无法定位**属性记录。
     * 由"打开/创建该条目"的那次调用顺手填上（它本来就知道父目录与槽号）。 */
    stfs_subject_t  parent;       /* 所在目录主体 */
    uint32_t        attrs_slot;   /* 本条目在父目录属性区里的槽号 */
    uint32_t        has_parent;   /* 1 = 上面两项有效 */
} STFS_ALIGN8 stfs_meta_handle_slot_t;

/** E2（§5.15）：卷内事件环容量（编译期常量；必须在上下文结构体**之前**定义）*/
#define STFS_META_EVENT_RING 64u

/**
 * R-b：**提交点事实**（40 → 50 日志桥的入参；只读 POD）。
 *
 * 为什么要有它：`stfs_meta_edit_commit()` 是全包**唯一**的元数据落盘路径（cow.c §0），
 * 而日志的归属层语义（"这条记录是什么意图"）**只能由 40 解释**（journal.h §3c：50 只认结构）。
 * 故 40 在提交点把这一小段事实交给装配层注册的桥。
 *
 * `struct_size` 必须等于 `sizeof(stfs_meta_commit_fact_t)`（两侧同头 ⇒ 版本漂移即拒绝）。
 */
typedef struct stfs_meta_commit_fact {
    uint32_t struct_size;       /* = sizeof(stfs_meta_commit_fact_t) */
    uint32_t objects_written;   /* 本次提交写下的对象数（0 = 只动世代/无对象） */
    uint64_t txn_id;            /* 本次提交所属事务号（ctx->ledger.txn_id） */
    uint64_t commit_seq;        /* 提交点序号；**提交前**未知 ⇒ 0（不猜） */
    uint32_t retired_clusters;  /* 本次提交回收的旧簇数（0 = 无） */
    uint32_t reserved0;
} stfs_meta_commit_fact_t;

/**
 * R-b：**日志桥回调**（由装配层/集成层注册）。
 *
 * 依赖方向是 50 -> 40（meta.h:987）⇒ 40 **不 include 50 的头、也不链接 50**：
 * `journal` 是 `stfs_meta_journal_bind()` 交进来的**不透明指针**，具体实现由 50 侧提供
 * （`stfs_journal_wire_meta_commit()`）。`out_slot` 回填落位槽位（可 NULL）。
 * 返回非 `STFS_OK` ⇒ 本次提交**不落提交点**（WAL 顺序：日志先于提交点，见 cow.c 阶段 C2）。
 */
typedef stfs_status_t (*stfs_meta_journal_hook_t)(void *journal, void *user,
                                                  const stfs_meta_commit_fact_t *fact,
                                                  uint32_t *out_slot);

typedef struct stfs_meta_context {
    /* —— 调用方填充 —— */
    uint32_t struct_size;            /* = sizeof(stfs_meta_context_t) */
    uint32_t flags;                  /* STFS_META_OPEN_* */
    stfs_st_context_t storage;       /* 包 30 上下文：safe / scratch / flags 由调用方填 */
    stfs_meta_host_fns_t host;       /* 分配 / 时钟 / 用量回报 */
    uint8_t *stage_memory;           /* 暂存区（STFS_META_STAGE_BYTES(payload)） */
    uint32_t stage_bytes;
    uint32_t reserved0;
    uint8_t *obj_scratch;            /* 对象读缓冲（STFS_META_OBJ_SCRATCH_BYTES(payload)） */
    uint32_t obj_scratch_bytes;
    uint32_t reserved1;

    /* —— open 填充（之后只读） —— */
    stfs_safepath_v1_t safepath;     /* L4 入口表（总账的固定偏移路径） */
    stfs_handle_t storage_handle;    /* 包 30 句柄 */
    uint64_t magic;                  /* = STFS_META_CONTEXT_MAGIC */
    uint32_t state;                  /* STFS_META_STATE_* */
    uint32_t read_only;
    uint32_t flags_effective;        /* open 时实际生效的 STFS_META_OPEN_* */
    /* --- B4-①：本次挂载落到哪个**视图**上（0/0 = 活动层）---------------------------
     * 在 `stfs_meta_volume_open()` 里由 `opts->snapshot` / `opts->subvol` 解析得出：
     * 非 0 表示读面（主体表根）已经换到该快照/子卷冻结的根对象上，且本挂载为只读。
     * 为什么要落成上下文事实：否则"挂的是谁"只能靠调用方记住入参，排查时无从观察。 */
    stfs_snapshot_id_t view_snapshot;
    stfs_subvol_id_t   view_subvol;

    /* --- B4-②：回收站参数（调用方在挂载前填；`struct_size == 0` = 默认 开启+30 天）---
     * 为什么放上下文而不是挂载选项：`stfs_volume_open_options_t` 在冻结的设计仓里
     * （本包不得改），而本包的既有做法（`pack_scratch` / `cooling_gate`）就是
     * "调用方填上下文里的参数面"。 */
    stfs_meta_recycle_config_t recycle;
    uint32_t payload_bytes;          /* = cluster_size − 簇头 */
    uint32_t tables_present;
    uint32_t stage_stride;           /* 每个暂存槽占用的字节数 */
    uint32_t work_used;              /* 独立工作区当前栈顶（字节，8 B 对齐） */
    /*
     * ★ 释放类操作的窗口深度（rm / purge / sweep / truncate 会进入）。
     *   为什么需要它：这些操作的**事务对象本身也要分配**，而分配前必过 INV-8 空间闸门；
     *   卷接近满时那条闸门会让「删除」也 NO_SPACE ⇒ 删不掉 ⇒ 永远腾不出空间（死锁形态）。
     *   有了这个深度，闸门才能**只在释放窗口内**允许借用紧急保留线（见 cow.c 的 alloc 闸门）。
     *   深度而非布尔：删除期间可能嵌套 purge / sweep，布尔会互相踩。
     * 惰性：没有任何窗口调用 enter 时它恒为 0 ⇒ 闸门行为与引入前逐字相同。
     */
    uint32_t release_op_depth;
    uint32_t ext_slot;               /* 当前有效的扩展槽（装载时判定；写入用另一槽） */
    uint32_t reserved2;
    uint64_t mounted_at_seq;
    uint64_t partition_sectors;
    stfs_meta_ledger_view_t ledger;
    stfs_meta_volume_status_t status;
    stfs_meta_txn_t txn;
    stfs_meta_subject_table_t subject_table;
    /**
     * C-46（B1 镜像外置）：主体表**行镜像的内存由调用方给**。
     *
     * NULL（默认）⇒ 取暂存区的**主体槽**（`stage_memory + STFS_META_STAGE_SLOT_SUBJECT *
     * stage_stride`），故既有调用方**不需要改动**即可工作；
     * 非 NULL ⇒ 用调用方缓冲，容量由字节数推导。
     * 布局 = `STFS_META_SUBJECT_MIRROR_BYTES(n)`：前 120 B 是对象头 72 B + 容器头 48 B
     * 的预留区（同一个缓冲既是读镜像、又是 CoW 对象的内容缓冲），其后是 n 行条目。
     *
     * 于是"整卷能有多少主体"不再由格式常量决定，而由**盘空间 + 调用方内存**决定
     * （裁定《容量上限-彻底拆除》§1 的 ① ②）。
     */
    void    *subject_row_memory;
    uint32_t subject_row_bytes;
    uint32_t reserved3;
    /*
     * 主体表分片链的运行时索引。**宿主必读**：`slots[0 .. shard_count)` 是**盘上仍在用**
     * 的分片对象（每片 1 簇），而它们**不在行镜像里**（行镜像只有行数据）。
     * 宿主若按"总账 + 行镜像"重建分配位图，必须把 `slots[].cluster` 也算进在用集，
     * 否则会把仍在用的分片簇发出去（详见 `stfs_meta_layout.h` 的 C-46 宿主契约）。
     */
    stfs_meta_subject_chain_t subject_chain;
    stfs_meta_snapshot_table_t snapshot_table;
    stfs_meta_subvol_table_t subvol_table;
    stfs_meta_stats_t stats;

    /* --- E2（§5.9）：对象句柄空间（存储由**调用方**提供；NULL = 不支持打开对象）----- */
    stfs_meta_handle_slot_t *handle_slots;
    uint32_t                 handle_capacity;
    uint32_t                 reserved4;
    /* --- E2：`progress_query` 的"最近一次作业进度记录"（加性；v1 无异步引擎）--------- */
    stfs_progress_t last_progress;
    uint32_t        has_last_progress;

    /* --- E2（§5.15）：卷内**事件队列**（加性；未来事件生产者的落点）------------------ */
    stfs_deferred_event_t events[STFS_META_EVENT_RING];
    uint32_t        ev_count;      /* 当前队列条数 */
    uint32_t        ev_dropped;    /* 因环满被丢弃的累计条数（如实上报，不假装没丢） */
    uint64_t        ev_next_seq;   /* 单调事件序号 */

    /* --- E2（§5.15）：卷绑定的日志/检查点状态（50 的类型；checkpoint 面随后接入）---- */
    uint32_t        journal_ready;

    /* --- E4（§5.15.1）：**卷绑定的日志上下文**（50 的类型；由调用方/装配层接线）---------
     * 为什么是指针而非内嵌：50 的 `stfs_journal_context_t` 是「**调用方提供内存**」
     * （journal.h:153），其体量随日志区数增长；内嵌会把 40 的上下文尺寸绑死到 50 的实现细节上。
     * 调用方（集成层/装配层）在挂载后调用 `stfs_meta_journal_bind()` 交进来；未绑定时
     * `checkpoint` 面**如实报** `STFS_ERR_NOT_SUPPORTED`（不假装"已检查点"）。
     * 本包**不 include 50 的头**：依赖方向是 50 -> 40（journal.h:173 的 `meta_handle`）。
     */
    void            *journal;
    uint32_t         journal_bytes;

    /* --- R-b：提交点 → 日志桥（装配层注册；**未注册 = 零行为变化**）-------------------
     * 只对 `stfs_meta_edit_commit()` 生效：在阶段 C（写新对象）之后、提交点（阶段 D）
     * 之前调用一次；返回非 OK 则**不落提交点**（与"屏障失败不落提交点"同一条纪律：
     * 日志先于提交点，崩在中间只留不可见条目）。 */
    stfs_meta_journal_hook_t journal_hook;
    void            *journal_hook_user;

    /* --- B2（§16.4）：**关闭时收纳**用的 pack 镜像缓冲（调用方填充；加性、可空）----------
     * 为什么必须由**调用方**提供，而不是内嵌/复用现成缓冲：
     *   · 关闭路径没有 128 KiB 现成缓冲；几何 = `STFS_META_PACK_SPACE_BYTES(payload)`
     *     （4 KiB 簇 = `32 × 4088 = 130,816` 字节）；
     *   · `obj_scratch` 会被**任何一次对象再读**冲掉（INV-2，`file.c` 的实测教训）⇒ 拿它当镜像
     *     缓冲会读到"半份 pack"（**静默错数据**，最坏的一种错）；
     *   · `stage_memory` 是事务暂存区（收纳的相 B 要逐成员开事务）⇒ 同样不能借；
     *   · 内嵌 128 KiB 会把每个调用方的上下文尺寸绑死到 pack 几何上（与 `journal` 同一条理由）。
     * 语义（**加性**：NULL 即"本卷不收纳"，不是错误）：
     *   · `pack_scratch == NULL`（默认）⇒ 关闭文件时**不收纳**：接入前行为逐字不变
     *     （收纳是**优化**，不是正确性前提 ⇒ 关掉它不影响任何数据语义）；
     *   · 非 NULL ⇒ `stfs_meta_file_close()` 在释放句柄**之前**尝试一次
     *     `stfs_meta_pack_absorb(volume, &slot->parent, pack_scratch, pack_scratch_bytes, 0, &n)`；
     *   · `pack_scratch_bytes` 必须 `>= STFS_META_PACK_SPACE_BYTES(ctx->payload_bytes)`，
     *     否则收纳如实返回 `STFS_ERR_BUFFER_TOO_SMALL`（**不半用**、不静默降级）；
     *   · 只读挂载（`read_only`）或**事务进行中**（`ctx->txn.state == STFS_META_TXN_BEGUN`）⇒
     *     **不收纳**（绝不嵌套事务、绝不假装能写）；
     *     ——判据是 `BEGUN`，不是 `IDLE`：提交后状态停在 `STFS_META_TXN_COMMITTED(2)`（`txn.c`），
     *     所以「刚写完就关」落在 `COMMITTED` 上；`close` 接受 `IDLE || COMMITTED`，只把 `BEGUN`
     *     视为「有进行中的事务」（`UNCERTAIN` 同样不放行，留给恢复流程）；
     *   · 缓冲只在 `close` 内部使用，返回后调用方即可复用。
     * 记账：收纳失败不改关闭语义（成员数据早已提交），但错误码由 `close` **如实上浮** —— 盘满 /
     *   分配不到 32 连续簇 / 世代冲突这些真实故障不许被静默吞掉（本项目纪律：不静默）。
     */
    uint8_t         *pack_scratch;
    uint32_t         pack_scratch_bytes;
    uint32_t         reserved5;

    /* 批读 staging（加性、默认 NULL）：调用方给缓冲；NULL ⇒ 退回逐块读。 */
    uint8_t         *io_scratch;
    uint32_t         io_scratch_bytes;
    /* 批大小预算（字节；0 = 用包的保守默认）。调用方可按**实测速率 × 预算 × 安全系数**填，
     * 不用固定簇数 + 固定超时假设（慢速设备上仍可能超 100ms）。 */
    uint32_t         io_batch_bytes;

    /* --- B2（§17.3 5-γ）：pack 整包归还用的**冷却闸门**（调用方填充；加性）-------
     * 语义与 `pack_scratch` 同一条"加性、默认关"的纪律：
     *   · 全 0（默认）⇒ 视作**没给阈值**：宿主侧（70 的闸门）如实 `BADARG` ⇒ 一个簇都不放。
     *     0 **不是**"冷却期 0"——不许把"没给"当成"冷透了"（那是假绿）；
     *   · 唯一的落点是 `host.release_cooled`：未接线 ⇒ 本层如实 `STFS_ERR_NOT_SUPPORTED`
     *     （见该回调），**不静默直释放**；
     *   · 40 不测量、不比较：本字段只是把**调用方的政策**原样转交给宿主（比较只有 70 一处）。
     * 时间值是**同机相对**量（只与同一次调用里的阈值比，不可跨机比较）。
     * 前提与其余加性字段一致：调用方给出的上下文必须**先清零**。
     */
    stfs_meta_cooling_gate_t cooling_gate;

    /* --- 多进程 L2：卷头 owner 租约（加性；见 stfs_meta_layout.h §8）------------------
     * `lease_owner` 由调用方**可选**填（16 B 稳定身份）；全 0 ⇒ 挂载时由 40 从
     * `ledger.uuid` + 宿主时钟派生一个（同一次挂载内不变）。
     * `lease_held` = 1 表示本次挂载持有租约 ⇒ `volume_close` 会释放它。 */
    uint8_t         lease_owner[STFS_META_LEASE_OWNER_BYTES];
    uint32_t        lease_held;
    uint32_t        reserved6;

    /* --- 批 1-①（2026-12-02，尾部加性）：映射校验范围 -------------------------------
     * 0 = STFS_META_MAP_SCOPE_RANGE（默认）、1 = STFS_META_MAP_SCOPE_FULL（改前行为）。
     * 只决定「校验/装载哪些块」，**不改任何返回码语义**：被读到的块照样逐簇验 CRC、查分配位。
     * map_validate_min_blocks = range 模式的最小比例；0 ⇒ STFS_META_MAP_MIN_BLOCKS_DEFAULT。
     * 前提与其余加性字段一致：调用方给出的上下文必须**先清零**（0 即默认 = range）。
     */
    uint8_t         map_validate_scope;
    uint8_t         map_scope_reserved[3];
    uint32_t        map_validate_min_blocks;
} STFS_ALIGN8 stfs_meta_context_t;

/* ==========================================================================
 * 9. API（本包实现面；`stfs_api_v1_t` 的装配由集成层负责）
 * ========================================================================== */

/* --- 卷（ledger.c：挂载 = 读总账 + 探测 + 打开存储层） --- */
/**
 * 卷身份**三态**探测（设计裁定 2026-11-12：`volume_identify` 归 40，入参用 30 的上下文）。
 *
 * 为什么不建卷上下文：API 明写「不建卷上下文、不分配、不取句柄」；
 * 而 `stfs_st_context_t` 里已有 device + safepath ⇒ 直接拿它当"裸设备上下文"，**不新建类型**。
 * 为什么不归 20：「读总账副本 + CRC + 交叉校验 + 降级链」已经在 40，重写就是第二个实现点。
 *
 * 三态（`stfs_volume_identity_t` 的语义）：
 *   · 是我的卷       ⇒ `STFS_OK` + `is_stfs = 1`（uuid / 各层版本 / 簇大小如实填）；
 *   · **不是**我的卷 ⇒ `STFS_OK` + `is_stfs = 0`（**不是错误码**）；
 *   · 是我的但坏了   ⇒ `STFS_ERR_CORRUPT`（第三态必须是错误，不许混进「不是我的」）。
 */
stfs_status_t stfs_meta_identify_probe(const stfs_st_context_t *st,
                                       stfs_volume_identity_t *out);

stfs_status_t stfs_meta_volume_open(stfs_meta_context_t *ctx,
                                    const stfs_volume_open_options_t *opts,
                                    stfs_handle_t *out_volume,
                                    stfs_volume_info_t *out_info);
stfs_status_t stfs_meta_volume_close(stfs_handle_t volume);
stfs_status_t stfs_meta_volume_query(stfs_handle_t volume, stfs_volume_info_t *out);
/* --- 卷头 owner 租约（多进程 L2：一写多读；布局见 stfs_meta_layout.h §8）------------
 * 设计裁定 2026-11-12（裁定 8-L2）：**读路径零改动**（只读挂载不读也不写租约）；
 * 读写挂载做一次 CAS；第二个写者拿不到租约 ⇒ 返回**可区分**的错误码。
 */
#define STFS_META_LEASE_DEFAULT_TTL_MS 60000u   /* 60 s；崩溃后最多这么久可抢 */
/**
 * 取/续租约（CAS）。`owner16` 全 0 ⇒ INVALID_ARG。
 *
 * 返回：
 *   `STFS_OK`                       拿到（或续到）租约；`*out_epoch` 是本次的 epoch（单调 +1）；
 *   `STFS_ERR_ALREADY_MOUNTED`      另一个写者持有未过期租约（**可区分、非权限类**，不要当 ACCESS_DENIED 重试）。
 *                                  ⚠️ **临时码**：v1.20.0 起换成 `STFS_ERR_VOLUME_LEASED`（设计裁定 2026-11-12，
 *                                  与 A-5/A-6 打包抬一次 MINOR）；换的时候只改返回值，不动布局与 CAS；
 *   `STFS_ERR_CORRUPT`              盘上租约块 CRC/魔数坏（盘上事实，不猜成"无租约"）；
 *   `STFS_ERR_INVALID_ARG`          ctx/owner 非法。
 */
/* ★ 表面收窄（2026-11-13，FREEZE §S-1）：本符号的**声明已移入 `meta_internal.h`**
 *   —— 库外零真实消费者（tools 命中全是注释），实现一行未改。 */
/** 释放租约（owner 清零，**epoch 保留**以保单调）。不是我的租约 ⇒ 什么都不做。 */
/* ★ 表面收窄（2026-11-13，FREEZE §S-1）：本符号的**声明已移入 `meta_internal.h`**
 *   —— 库外零真实消费者（tools 命中全是注释），实现一行未改。 */
/** 读当前租约（诊断/门禁用）。全 0 owner = 无租约。 */
stfs_status_t stfs_meta_lease_query(stfs_meta_context_t *ctx,
                                    uint8_t out_owner16[STFS_META_LEASE_OWNER_BYTES],
                                    uint64_t *out_epoch, uint64_t *out_expires_ns);

stfs_status_t stfs_meta_volume_status(stfs_handle_t volume,
                                      stfs_meta_volume_status_t *out);
stfs_status_t stfs_meta_volume_flush(stfs_handle_t volume, uint32_t sync,
                                     stfs_st_flush_result_t *out);
/* --- E2-A：**卷作用域包装面**（审计 §5.7 裁定一）-----------------------------
 * 下级（30/50）的面对应**存储/日志句柄**，而 API 成员是**卷作用域**；把卷句柄直接下传
 * 属作用域错误 ⇒ 由卷的所有者（本包）取出下级句柄再转发。 */
/* --- E2：维护面（`fs_check`）-------------------------------------------------
 * 卷作用域化：40 已有 `stfs_meta_ledger_verify(ctx, ...)`（真引擎），本面把 `volume`
 * 句柄换成 `ctx` 并**如实**回报进度（一次性判定 ⇒ done = total = 1）。 */
/** 进度查询（§5.14 之外的最小诚实实现）：命中"最近一次作业的记录"则返回，否则 `NOT_FOUND`。 */
/* ★ 2026-11-11 收窄：事件**入队**（包内挂点）已移入 `meta_internal.h`（内测）。
 * 理由与"收窄前谁在调 / 收窄后谁能调"的清单见
 * `STFS-COORD/03-交接记录-lib-40.md` 的 23:2x 条 —— 那里也写了 grep 判据。
 * 本注释**刻意不写出那个符号名**：判据是「`meta.h` 里 grep 该名字 = 0 命中」，
 * 写在这里会让判据自己失效（一个字的注释就能把机械判据骗过去，那不是判据）。 */
stfs_status_t stfs_meta_event_drain(stfs_handle_t volume,
                                   const stfs_event_drain_options_t *opts,
                                   stfs_event_drain_result_t *out);
stfs_status_t stfs_meta_event_ack(stfs_handle_t volume, const stfs_seq_t *seqs, uint32_t count);
/* --- E4（§5.15.1）：卷作用域的**日志上下文绑定**（类型归 50，故此处用 `void *`）----------- */
stfs_status_t stfs_meta_journal_bind(stfs_handle_t volume, void *journal, uint32_t journal_bytes);
void         *stfs_meta_journal_of(stfs_handle_t volume);
/* --- R-b：注册提交点日志桥（add-only；不注册 ⇒ `stfs_meta_edit_commit` 行为逐字不变）--- */
stfs_status_t stfs_meta_journal_set_commit_hook(stfs_handle_t volume,
                                                stfs_meta_journal_hook_t hook, void *user);
/* --- E4（簇状态通道）：卷作用域的簇占用状态查询与容量换算 -------------------------------
 * 值域 **0 = FREE / 1 = DELAYED / 2 = USED**，与包 `70` 的 `stfs_cluster_state_t` **同值**
 * （本包不 include 70 的头）；未装 `host.query_states` 回调 ⇒ `STFS_ERR_NOT_SUPPORTED`（不猜）。
 */
stfs_status_t stfs_meta_alloc_query_states(stfs_handle_t volume, uint64_t first_cluster,
                                           uint32_t count, uint8_t *out_states);
stfs_status_t stfs_meta_alloc_capacity_clusters(stfs_handle_t volume, uint64_t *out_clusters);

/* --- B6 写路径：盘上已用簇唯一枚举面 -------------------------------------------
 * 40 是盘上对象布局的唯一解释者；调用方（70/工具/驱动）不得复刻表根、主体行或
 * 文件映射的遍历。回调收到的区间是半开区间 [first, first + count)，允许多个
 * 逻辑对象共享同一物理区间（调用方负责按用途去重）。
 */
typedef enum stfs_meta_used_extent_kind {
    STFS_META_USED_RESERVED = 0,
    STFS_META_USED_TABLE_ROOT = 1,
    STFS_META_USED_TABLE_SHARD = 2,
    STFS_META_USED_SUBJECT_OBJECT = 3,
    STFS_META_USED_SNAPSHOT_ROOT = 4,
    STFS_META_USED_SUBVOL_ROOT = 5,
    STFS_META_USED_FILE_MAP = 6,
    STFS_META_USED_FILE_DATA = 7,
    STFS_META_USED_PACK = 8
} stfs_meta_used_extent_kind_t;

typedef stfs_status_t (*stfs_meta_used_extent_fn)(void *cookie,
                                                   stfs_cluster_t first,
                                                   uint32_t count,
                                                   uint32_t kind);

typedef struct stfs_meta_used_extent_stats {
    uint32_t struct_size;
    uint32_t extents;
    /**
     * 各次回调 `count` 之和 —— **含重叠，不是去重后的已用簇数**（维护者 2026-11-11 裁定）。
     *
     * 多个逻辑对象可以共享同一物理区间（快照与活卷共用旧对象、pack 成员共用 32 簇容器）
     * ⇒ 直接把它当"卷已用簇数"会**偏大**。去重是消费方责任（按区间合并）；
     * 需要去重后的已用簇数时，用包 70 的分配器诊断或自己合并，**不得**直接当 `used_clusters`。
     */
    uint64_t clusters;
    /**
     * **本次枚举不完整**（维护者 2026-11-11 裁定 A：跳过可以，但必须可观察）。
     *
     * 置 1 的唯一原因：冻结视图（快照/子卷）里有区间**读不出来被跳过**。这是本面**按设计**
     * 的宽容（`ledger.c` 的 `led_walk_frozen_root` 头注释：冻结视图已损坏时，拒绝整卷的
     * 占用集计算只会把仍可读的卷判死），但"少报"必须能被外部看见 ——
     * 因为少报的簇会被分配器当**空闲**发出去，那是不可恢复的覆盖。
     *
     * ★ **消费侧纪律（契约，不是建议）**：`incomplete != 0` ⇒ 调用方**不得**据此
     * seal 分配器 / 做 defrag / 做回收，只能把这份枚举当**只读参考**用。
     */
    uint32_t incomplete;
    /** 被跳过的区间条数（>0 ⇔ `incomplete != 0`；用来区分"少了一点点"与"少了一大片"）。 */
    uint32_t skipped_ranges;
} STFS_ALIGN8 stfs_meta_used_extent_stats_t;

stfs_status_t stfs_meta_alloc_walk_used(stfs_handle_t volume,
                                        stfs_meta_used_extent_fn fn,
                                        void *cookie,
                                        stfs_meta_used_extent_stats_t *out);
/**
 * **分页续扫**（维护者 2026-11-11 裁定：选项 1 —— 不透明令牌；理由见 `ledger.c` 该实现头注释）。
 *
 * 为什么需要它：宿主（驱动/工具）不能在大卷上一次走完（栈 / 时间 / 锁都可能爆）。
 * 为什么游标不是簇号：本面的发射顺序是**对象图顺序**，簇号不单调（CoW 把旧对象搬到更高簇），
 * 按簇号过滤会**永久漏报**，而漏报的簇会被分配器当空闲发出去。
 *
 * @param cursor          0 = 从头；否则是上一次返回的 `*out_next_cursor`（**不透明**，只有本层解释）
 * @param max_extents     本页最多发多少条 extent（0 = 不限）。注意：粒度是**项**，
 *                        故一页可能**超出**该值最多一个项的 extent 数（一个主体行可能带
 *                        N 段数据）。要严格不超过，调用方按 `out->extents` 自行截断。
 * @param out             本次统计；`incomplete`/`skipped_ranges` 如实（#19 裁定 A）
 * @param out_next_cursor 0 = 走完；否则传回来续扫
 *
 * 判据（不重复不遗漏）：`max_extents = 1` 连续续扫拼起来的序列 == 一次遍历的序列（有用例）。
 */
stfs_status_t stfs_meta_alloc_walk_paged(stfs_handle_t volume, uint64_t cursor,
                                         stfs_meta_used_extent_fn fn, void *cookie,
                                         uint32_t max_extents,
                                         stfs_meta_used_extent_stats_t *out,
                                         uint64_t *out_next_cursor);
/**
 * 分页续扫的**稳定名**（`_paged` 的同签名别名，一行转发）。
 *
 * ⚠️ **不是 API 成员 `alloc_walk` 的同签名实现面**（2026-11-11 更正，drv-win 抓出）：
 *   · API：`stfs_status_t (*alloc_walk)(stfs_handle_t, const stfs_alloc_walk_options_t *,
 *     stfs_alloc_walk_result_t *)`（`fs-api-design/stfs.h:2212-2214`），发的是
 *     `stfs_alloc_entry_t` **记录数组**（`stfs.h:1374-1385`，64 B/条，含
 *     `owner_file`/`owner_folder`/`owner_generation`/`owner_log_cluster`/`flags`）；
 *   · 本层：**回调形态** `(cookie, first, count, kind)`。
 *   ⇒ 05 需要的是**适配器**（`ea_alloc_walk`），**不是**一行别名。别名叫 `stfs_meta_alloc_walk`
 *     只是给"分页续扫"这件事一个稳定名字，**不要**把它当 API 成员的直绑目标。
 *
 * 字段可得性（适配器要用，如实登记）：
 *   · `owner_file` / `owner_folder` / `owner_generation` —— 主体行里有
 *     （`stfs_meta_subject_entry_t.subject` = `{kind,a,b,gen}`，见 `stfs_meta_layout.h:360-378`；
 *     按 `kind` 取 `a`，`gen` 即 `owner_generation`）⇒ **本版可填**；
 *   · `owner_log_cluster` —— 40 **不持有**"某目录的父日志区簇"这个事实（日志区归包 50）
 *     ⇒ 本版只能填 **0 = 无父日志区**，属**已登记缺口**，不是遗漏。
 *   · 回调形态当前**不携带** owner 三字段 ⇒ 要让适配器填得准，需要**加性**的 `_ex` 回调
 *     （带 owner 结构）或记录填充面；这一步**尚未做**（见 handoff-2026-11-11/blocks/lib-40.md）。
 *
 * ★ 与 `stfs_meta_alloc_walk_used`（**一次遍历**，不进 API）的分工：
 *   老的是库内/工具面的一次性全量枚举；新的是分页枚举。**两个都保留**（铁律 2：只增不减）。
 */
stfs_status_t stfs_meta_alloc_walk(stfs_handle_t volume, uint64_t cursor,
                                   stfs_meta_used_extent_fn fn, void *cookie,
                                   uint32_t max_extents,
                                   stfs_meta_used_extent_stats_t *out,
                                   uint64_t *out_next_cursor);
/**
 * **带 owner 的 extent 回调**（加性；2026-11-11 设计裁定：05 的 `ea_alloc_walk` 依赖它）。
 *
 * 为什么需要：API 的 `alloc_walk` 发的是 `stfs_alloc_entry_t` 记录，里面有
 * `owner_file` / `owner_folder` / `owner_generation`；而 `stfs_meta_used_extent_fn` 只带
 * `(first, count, kind)` ⇒ 适配器填不出这三个字段，只能编（那是"猜"）。
 *
 * 字段来源（**逐条是事实，不是推测**）：
 *   · `subject` = 主体行里的 `stfs_meta_subject_entry_t.subject` = `{kind,a,b,gen}`
 *     （`stfs_meta_layout.h:360-378`）。`gen` 即 `owner_generation`；按 `kind` 取 `a`。
 *   · 保留区 / 表根 / 主体表分片 / 冻结视图的**根簇**本身没有 owner ⇒ `a/b/gen` 全 0。
 *   · `owner_log_cluster` **恒 0**：40 不持有"某目录的父日志区簇"这个事实（日志区归包 50），
 *     按 设计裁定「0 = 无父日志区 / 未知」，消费侧（defrag）在 0 时**必须**自己走树或拒绝搬动。
 */
typedef struct stfs_meta_used_extent_owner {
    uint32_t       struct_size;
    uint32_t       kind;                /* 与 `stfs_meta_used_extent_kind_t` 同值 */
    stfs_subject_t subject;             /* a/b/gen 全 0 = 该区间没有 owner */
    stfs_cluster_t owner_log_cluster;   /* 恒 0（见上） */
} STFS_ALIGN8 stfs_meta_used_extent_owner_t;

typedef stfs_status_t (*stfs_meta_used_extent_ex_fn)(
    void *cookie, stfs_cluster_t first, uint32_t count,
    const stfs_meta_used_extent_owner_t *owner);

/**
 * `stfs_meta_alloc_walk` 的**带 owner 变体**（同游标 / 同页粒度 / 同 incomplete 语义）。
 * 05 的 `ea_alloc_walk` 用这个填 `stfs_alloc_entry_t`。
 */
stfs_status_t stfs_meta_alloc_walk_ex(stfs_handle_t volume, uint64_t cursor,
                                      stfs_meta_used_extent_ex_fn fn, void *cookie,
                                      uint32_t max_extents,
                                      stfs_meta_used_extent_stats_t *out,
                                      uint64_t *out_next_cursor);

stfs_status_t stfs_meta_progress_query(stfs_handle_t volume, uint32_t opcode,
                                       stfs_progress_t *out);
stfs_status_t stfs_meta_fs_check(stfs_handle_t volume,
                                 const stfs_fscheck_options_t *opts,
                                 stfs_progress_t *out);

stfs_status_t stfs_meta_device_health(stfs_handle_t volume, stfs_device_health_t *out);
stfs_status_t stfs_meta_bad_sector_report(stfs_handle_t volume, uint64_t lba,
                                          uint32_t count, uint32_t action);

/* --- E2（§5.9）对象句柄空间：四个面（实现在 handles.c）-------------------------
 * `slots` 由**调用方**提供（可为 NULL ⇒ 表示本卷不支持打开对象）；
 * `slot_of` 只认槽句柄（卷句柄、未对齐地址、魔数不符、跨卷一律返回 NULL）。
 */
void stfs_meta_slots_attach(stfs_meta_context_t *ctx, stfs_meta_handle_slot_t *slots,
                            uint32_t capacity);
stfs_meta_handle_slot_t *stfs_meta_slot_of(stfs_handle_t handle, stfs_handle_t volume);
stfs_meta_handle_slot_t *stfs_meta_slot_alloc(stfs_handle_t volume, uint32_t kind,
                                              const stfs_subject_t *subject,
                                              stfs_cluster_t cluster);
void stfs_meta_slot_free(stfs_meta_handle_slot_t *slot);

/** 句柄 → 上下文；未 open / 已 close / 魔数不符时返回 NULL。 */
stfs_meta_context_t *stfs_meta_ctx_of(stfs_handle_t handle);

/*
 * 释放类操作的窗口（rm / purge / sweep / truncate 进入；单出口退出）。
 * 惰性基础设施：没有调用者时 depth 恒 0，分配闸门行为与引入前逐字相同。
 *
 * ★ 2026-11-13（维护者）：`enter/exit` 的**声明已移到 `meta_internal.h`** —— 它们是包内辅助，
 *   不是公开 API（公开头里的未接符号会被 `wired_consumer` / `header_surface` 棘轮抓红，
 *   而这两条判据是对的：**公开面只放有消费者的东西**）。
 */
#define STFS_META_RELEASE_BORROW_MAX 32u   /* 允许借用的上限（簇）。
                                            * 实测一个删除事务的对象分配 ≈ 几簇；32 是给
                                            * 「主体行 + 父目录载荷 + 回收记录」留的余量。
                                            * 超了 ⇒ fail-closed（不发放 EMERGENCY），
                                            * 否则病态循环能把保留线吃空 —— 那只是把
                                            * “删不掉”换成“保留线被删空”。 */
/** 本实现能力位（含包 30 的能力位；不含 NAND 与 BOOT）。 */
stfs_status_t stfs_meta_impl_caps(uint64_t *out_caps);
/** 观测计数（借用上下文内部存储；句柄失效即失效）。 */
const stfs_meta_stats_t *stfs_meta_stats(stfs_handle_t volume);

/* --- 总账 --- */
/**
 * 装载总账（主 → 副降级链）。
 *
 * 返回值语义（本函数是"out 在错误下仍有效"的**显式例外**之一）：
 *   `STFS_OK`                           主总账可用；
 *   `STFS_ERR_LEDGER_PRIMARY_CORRUPT`   主总账不可用、**已降级**到副总账（out 有效）；
 *   `STFS_ERR_LEDGER_SECONDARY_CORRUPT` 两份皆不可信（终局，out 无效）。
 * 降级必须可见（纪律三）：包 20 的 `ledger_parse` 是自愈式降级（返回 OK + from_secondary），
 * 本层把它**显式化**为上面第二个返回值，避免"静默降级"。
 */
stfs_status_t stfs_meta_ledger_load(stfs_meta_context_t *ctx,
                                    stfs_meta_ledger_view_t *out);
/** 用可信副本修复指定副本（降级后的回归路径）。 */
stfs_status_t stfs_meta_ledger_repair(stfs_meta_context_t *ctx, uint32_t target,
                                      uint32_t *out_repaired);
/** 总账核验（含扩展、交叉校验、元数据表可读性）。 */
stfs_status_t stfs_meta_ledger_verify(stfs_meta_context_t *ctx, uint32_t level,
                                      stfs_meta_ledger_verify_result_t *out);
/** 空卷格式化（写总账两份 + 引导表；不建立元数据表）。 */
stfs_status_t stfs_meta_ledger_format(stfs_meta_context_t *ctx,
                                      const stfs_meta_format_request_t *req,
                                      stfs_meta_commit_result_t *out);
/** 引导文件表探测 → 卷属性（`INV-7` 的"卷属性"一侧）。 */
stfs_status_t stfs_meta_boot_probe(stfs_meta_context_t *ctx,
                                   stfs_meta_boot_probe_result_t *out);
/** defrag 闸门：可引导卷上强制 `allow_kernel_file_move = 0`（`INV-6`）。 */
stfs_status_t stfs_meta_defrag_gate(stfs_handle_t volume, stfs_defrag_options_t *in_out,
                                    stfs_meta_defrag_gate_result_t *out);
/** 日志量核算 → 检查点判定（**不执行**检查点，执行在包 50）。 */
stfs_status_t stfs_meta_checkpoint_decision(stfs_handle_t volume, uint64_t elapsed_ns,
                                            stfs_meta_checkpoint_decision_t *out);


/** 归还对象占用的连续簇（宿主回调；未提供回收回调时返回 NOT_SUPPORTED）。 */
/* ★ 表面收窄（2026-11-13，FREEZE §S-1）：本符号的**声明已移入 `meta_internal.h`**
 *   —— 库外零真实消费者（tools 命中全是注释），实现一行未改。 */
/**
 * **删除面**的对象归还：走 B10 的冷却/脚印通道（`host.release_cooled`），不直落
 * `host.free_clusters`。
 *
 * 与 `stfs_meta_object_free()` 的分工（**这条分工是判据，不是注释**）：
 *   · `object_free` = 内部旧像归还（CoW 提交后退役的旧对象、失败路径清理）。
 *     这些不是"用户抹掉了东西"，走直释放是对的（它们由提交点保证已被替换）。
 *   · `object_release_deleted` = **用户可见的删除**（回收站清扫 / 真删）落成墓碑**之后**的归还。
 *     它必须留痕：`release_cooled` 已接线 ⇒ 交宿主（脚印 + 冷却）；未接线 ⇒ 直落**但计数**
 *     （`stats.clusters_freed_uncooled`）⇒ 旁路可见，不是静默。
 *
 * 为什么不学 pack 死包那样"未接线就一律 NOT_SUPPORTED、一个簇都不放"：
 *   死包是**优化路径**（不放只是不省空间）；删除是**正确性路径**（不放 = 空间永不回收）。
 *   在 `release_cooled == NULL` 的宿主（今天的 Windows 驱动，`stfs_win.c` 显式不接线）上
 *   拒绝归还，会把每个被删文件的空间永久锁死。故本路径的回退是**可见的尽力留痕**，
 *   而不是拒绝——这与维护者 2026-11-11 裁定「抢占可以、抹除不行、留痕尽力」一致。
 *
 * @param out_released 可空：`1` = 已归到空闲；`0` = 留在延迟释放（没冷透，不是错误）。
 */
/* ★ 表面收窄（2026-11-13，FREEZE §S-1）：本符号的**声明已移入 `meta_internal.h`**
 *   —— 库外零真实消费者（tools 命中全是注释），实现一行未改。 */

/* --- 事务（txn.c） --- */
stfs_status_t stfs_meta_txn_begin(stfs_handle_t volume, uint32_t scope,
                                  uint64_t max_bytes, stfs_txn_id_t *out_txn,
                                  stfs_meta_txn_info_t *out);
/**
 * 提交事务。
 *
 * **本包接口比顶层 ABI 多一个卷句柄**：`stfs_api_v1_t::txn_commit` 只接收
 * `stfs_txn_id_t`（无卷句柄），要按 id 反查上下文就需要一个全局的 id → 卷 登记表；
 * 而那属于**未定**的会话/并发模型（`10-公共约定` §10），且 `INV-3` 明确禁止
 * 分层内部持有注册表。故包内接口显式带卷句柄——装配层（80/A0）补一张登记即可，
 * 本包不发明全局状态。
 *
 * `affected` / `affected_count` 为调用方数组与容量（入参），返回时 `*affected_count`
 * 为**实际变更的主体数**。容量不足时如实返回 `STFS_ERR_BUFFER_TOO_SMALL` 并置
 * `out->committed`（**提交已生效**，失败的只是回报）；不因回报失败而谎报提交失败。
 */
stfs_status_t stfs_meta_txn_commit(stfs_handle_t volume, stfs_txn_id_t txn,
                                   uint32_t sync, stfs_seq_t *out_commit_seq,
                                   stfs_subject_t *affected, uint32_t *affected_count,
                                   stfs_meta_commit_result_t *out);
stfs_status_t stfs_meta_txn_abort(stfs_handle_t volume, stfs_txn_id_t txn);
/**
 * txn 属于哪个卷（设计裁定 2026-11-12，A 类 #1/#2 的落点）。
 *
 * 为什么公开：API 的 txn_commit(txn) / txn_abort(txn) **只给序号不给卷**，而本包实现面必须按卷；
 *   05 的适配器需要这一步才能装配那两个成员。不选"把无卷形态标废弃"：那会让实现继续 NULL，
 *   正好撞第九节「API 不能指空实现」。
 *
 * 返回：**进行中**事务所属的卷句柄；txn == 0 / 查不到 / 该事务已提交、已 abort 或不确定
 *   ⇒ STFS_HANDLE_INVALID（**不猜**——绝不允许拿一个蒙对的卷去写）。
 */
stfs_handle_t stfs_meta_txn_volume(stfs_txn_id_t txn);
/** 当前事务状态（STFS_META_TXN_*）。 */
stfs_status_t stfs_meta_txn_state(stfs_handle_t volume, uint32_t *out_state);
/**
 * 暂存一次「对象整体换版」：只进暂存区，**对外不可见**（提交前）。
 *
 * ★ **公开面的理由（2026-11-11 设计裁定，本轮教训）**：它是「**从包外构造一个事务内容**」的
 *   **唯一入口**。包 50 的恢复测试（`50-日志体系与恢复/test/test_main.c`）用
 *   「开事务 → 暂存元数据对象 → 提交」给日志提交点钩子造事实，**3 处调用**；
 *   而 50 的公开头**禁用** `meta_internal.h` ⇒ 把它收进包内头会让 50 整套编不过。
 *   **让下游改测试迁就 = 把判据改弱**，所以它必须留在公开面。
 *
 * ⚠️ 教训（已进 `01-铁则.md`）：**可见性变更的判据必须包含全仓编译**（所有包 + 工具 + 驱动），
 *   只跑本包测试看不见另一个包 —— 40 当时 2779/0 全绿，却打断了 50。
 */
stfs_status_t stfs_meta_txn_stage_write(stfs_handle_t volume,
                                        const stfs_subject_t *subject,
                                        uint32_t kind, uint64_t id,
                                        uint32_t owner_a, uint32_t owner_b,
                                        const uint8_t *payload, uint32_t payload_len);

/* --- 责任主体（subject.c） --- */
stfs_status_t stfs_meta_subject_query(stfs_handle_t volume,
                                      const stfs_subject_t *subject,
                                      stfs_subject_query_result_t *out);
/** 冻结主体：此后新写入必须返回 `SUBJECT_FROZEN`，**不得静默接受**。 */
stfs_status_t stfs_meta_subject_freeze(stfs_handle_t volume,
                                       const stfs_subject_t *subject,
                                       const stfs_subject_t *target);
/** 冻结主体的 old → next 映射（含断点），供缓存按映射转换或丢弃。 */
stfs_status_t stfs_meta_subject_gen_map(stfs_handle_t volume, stfs_seq_t since_seq,
                                        stfs_subject_map_t *maps, uint32_t *count);
/**
 * 移交：**空窗口完全无操作**（不递增任何世代、不产生失效）；
 * 世代号在移交**完成**时递增（不在越线时）。
 */
stfs_status_t stfs_meta_subject_handover(stfs_handle_t volume,
                                         const stfs_subject_t *subject,
                                         const stfs_subject_t *target,
                                         stfs_meta_handover_result_t *out);
/** 读主体当前对象载荷（提交前读到旧版本——可见性边界是提交）。 */
stfs_status_t stfs_meta_subject_read(stfs_handle_t volume,
                                     const stfs_subject_t *subject,
                                     uint8_t *out, uint32_t cap, uint32_t *out_len,
                                     stfs_gen_t *out_gen);

/* --- 快照 / 子卷 --- */
/* --- B4-②：回收站（墓碑 / 宽限 / 恢复 / 清空）---------------------------------
 * 语义（设计裁定 2026-10-22 原文）：默认开启、30 天默认宽限（可调、0=立即回收），
 * 期满或手动清空才真正落盘回收。
 * 关系：`stfs_meta_dir_remove` 在开启回收站时改为"打 RECYCLE 标记 + 记删除时刻"
 * （旧语义 = 打 TOMB 空洞，名字当场丢），因此 **`rm` 的 API 与错误码一字未改**。
 */
/** 设置本卷回收站参数（必须在挂载**前**填，或直接写 `ctx->recycle`）。 */
stfs_status_t stfs_meta_recycle_configure(stfs_meta_context_t *ctx,
                                          const stfs_meta_recycle_config_t *cfg);
/** 取生效值（`struct_size == 0` ⇒ 开启 + 30 天）。 */
void stfs_meta_recycle_effective(const stfs_meta_context_t *ctx, uint32_t *enabled,
                                 uint64_t *grace_seconds);
/**
 * 按名字或 file_id 恢复（二者给其一；都非 0 ⇒ 优先名字）。
 * 宽限外/不存在/非回收条目 ⇒ `STFS_ERR_NOT_FOUND`（**绝不静默成功**）。
 */
stfs_status_t stfs_meta_dir_undelete(stfs_handle_t volume, stfs_handle_t parent,
                                     const char *name, uint64_t file_id,
                                     stfs_meta_recycle_entry_t *out);
/** 列出本卷所有回收项（`cap` 不足 ⇒ `STFS_ERR_BUFFER_TOO_SMALL`，`*count` 给真值）。 */
stfs_status_t stfs_meta_recycle_list(stfs_handle_t volume, stfs_meta_recycle_entry_t *out,
                                     uint32_t cap, uint32_t *count);
/**
 * 清扫：`force == 0` 只回收**已过期**项；`force != 0` 清空全部（手动清空）。
 * 回收 = 条目落成 TOMB（名字消失）+ 对象簇交还宿主分配器（`host.free_clusters`）
 * + 主体行转 `DEAD`。**物理回收只发生在这里**（以及目录整理收走 TOMB 空洞时）。
 */
stfs_status_t stfs_meta_recycle_sweep(stfs_handle_t volume, uint32_t force,
                                      stfs_meta_recycle_result_t *out);

/* --- 裁定 1（2026-11-12）：整树删除标记 + 空闲向下渗透 + 整块蒸发 ----------------
 *
 * 原文（四、删除与回收）：「删哪个文件夹直接标记哪个文件夹这一颗树删除，然后回报系统，
 * 并选择空闲向下渗透删除标记……这样能极度显著的提升类似于『QQ缓存』这种屎山的移除速度。」
 *
 * 三段的分工（**每段都必须是生产路径可调的**，不是给测试看的）：
 *   ① stfs_meta_tree_delete  —— **只写一条目录项**：把该子树根在父目录里的条目打上
 *      STFS_META_DIRENT_FLAG_TREE。名字/主体/属性槽**全部保留**（渗透要靠它们往下走），
 *      但该标记与 TOMB/RECYCLE 同属「活查询不可见」掩码 ⇒ **一次提交就让整棵子树从命名空间消失**，
 *      代价与子树大小**无关**（判据：tree_delete 的盘写次数在 3 节点树与数百节点树上相等）。
 *   ② stfs_meta_tree_percolate —— 空闲时**向下渗透**：从被标记的根开始 DFS，逐节点落成
 *      真墓碑并交还簇。**每次调用有界预算**（budget 个节点），返回后可直接再来一次。
 *      渗透状态**不落盘**：一切进度都是「盘上已经没有了的东西」，重入时重新扫描被标记的根、
 *      跳过已回收的条目 ⇒ **断电/卸载后重进自然接着做**（幂等，无游标可损坏）。
 *   ③ 整块蒸发 —— 渗透到某层目录空掉时，把该层连同其对象簇一并交还，走
 *      stfs_meta_object_release_deleted()（**B10 脚印/冷却通道**）。绝不直落
 *      host.free_clusters：否则「蒸发」就是一批无痕释放，alloc_walk 事后无从回答
 *      「这些簇去哪儿了」（裁定 1 的核心判据，负对照即在此）。
 *
 * 与 stfs_meta_dir_remove(recursive=1) 的关系：后者只墓碑**父目录那一条**，子树对象
 * 今天无人回收（本轮审计的事实）。整树删除是它的**正确替代**；recursive=1 保留原语义不动
 * （加性，不改既有行为）。
 */
typedef struct stfs_meta_tree_delete_result {
    uint32_t struct_size;    /* = sizeof(stfs_meta_tree_delete_result_t) */
    uint32_t marked;         /* 1 = 已标记（调用成功时恒 1） */
    uint32_t pending;        /* 1 = 有节点待渗透（交给空闲调度） */
    uint32_t reserved0;
    stfs_subject_t root;     /* 被标记子树的根主体（渗透入口；也是「回报系统」的那一句） */
} STFS_ALIGN8 stfs_meta_tree_delete_result_t;

typedef struct stfs_meta_tree_percolate_result {
    uint32_t struct_size;       /* = sizeof(stfs_meta_tree_percolate_result_t) */
    uint32_t roots_evaporated;  /* 本次**彻底蒸发**掉的子树数（根条目已消失） */
    uint32_t nodes_reclaimed;   /* 本次回收的节点数（文件 + 目录） */
    uint32_t pending_roots;     /* 本次之后仍未蒸发完的子树数（>0 ⇒ 调度方应再来一次） */
    uint64_t clusters_released; /* 经 B10 脚印通道交还的簇数（不含直落计数的部分） */
} STFS_ALIGN8 stfs_meta_tree_percolate_result_t;

/**
 * 标记整棵子树删除。**只写父目录那一条条目**（一次事务提交）。
 *
 * 错误：INVALID_ARG（name NULL）/ INVALID_HANDLE / NOT_FOUND（没有这个条目）/
 * NOT_DIR（目标是文件：整树删除只对目录有意义）/ READ_ONLY / RECOVERY_REQUIRED /
 * CORRUPT（条目区不自洽）。
 */
stfs_status_t stfs_meta_tree_delete(stfs_handle_t volume, stfs_handle_t parent,
                                    const char *name, stfs_meta_tree_delete_result_t *out);

/**
 * 空闲向下渗透一次。budget == 0 ⇒ 什么都不做（进度全 0，返回 OK）——调度方可以放心地
 * 每轮都调。返回值 STFS_OK 不代表「全部蒸发完」，要看 out->pending_roots。
 */
stfs_status_t stfs_meta_tree_percolate(stfs_handle_t volume, uint32_t budget,
                                       stfs_meta_tree_percolate_result_t *out);

/** 当前还有几棵子树被标记但未蒸发完（空闲调度方的「要不要做」依据）。 */
stfs_status_t stfs_meta_tree_pending(stfs_handle_t volume, uint32_t *out_pending);

/* --- 裁定 §1 后半句（2026-11-13 设计裁定「消费者未建？不等，该做就做」）：**渗透调度器** ----
 *
 * 分工（裁定原文：调度归 40，留痕归 50）：
 *   · 40 —— 决定「这一轮扫哪、批次号是几、还要不要再来」（本入口）；
 *   · 50 —— 把「渗透做到哪一批」变成**盘上事实**（回读与留痕的契约见 journal.h「裁定 §1 另半句」）。
 *
 * 为什么 40 不直接调 50：**依赖方向是 50 -> 40**（meta.h:1526），40 的构建清单里也没有 50 的
 * `-I` ⇒ 直接 include 编都编不过。故 50 的两个调用由装配层（05）以**回调**形态交进来 ——
 * 与 `journal_hook` 同一手法。未注册时调度器**如实** `STFS_ERR_NOT_SUPPORTED`，
 * 绝不"先跑一轮再说"：那样"空闲时做"就等于"没做"（裁定原文），比不接更坏。
 *
 * 续做口径：**从盘上回读的 `max_batch_id + 1` 接着做**。`gaps > 0` 只如实转出，
 * 40 **不替调用方猜**「断层算不算没做」——那是 50 契约（journal.h）明确交给上层解释的。
 */
typedef struct stfs_meta_penetrate_progress {
    uint32_t struct_size;       /* 必填 = sizeof(本结构) */
    uint64_t max_batch_id;      /* 盘上已留痕的最大批次号；0 = 一次都没留 ⇒ 从 1 开始 */
    uint64_t clusters_total;    /* 盘上已留痕的簇数之和 */
    uint32_t notes;             /* 盘上留痕条数 */
    uint32_t gaps;              /* 盘上相邻批次号差 > 1 的次数（如实报断层） */
} STFS_ALIGN8 stfs_meta_penetrate_progress_t;

/** 回读盘上进度（装配层实现：转调 50 的主张回读面）。`out` 已由本层清零并置好 `struct_size`。 */
typedef stfs_status_t (*stfs_meta_penetrate_read_fn)(void *user,
                                                     stfs_meta_penetrate_progress_t *out);
/** 记一批"渗透已完成"（装配层实现：转调 50 的留痕面）。非 OK ⇒ 本层不许当"做过了"。 */
typedef stfs_status_t (*stfs_meta_penetrate_note_fn)(void *user, uint64_t batch_id,
                                                     uint32_t clusters);

typedef struct stfs_meta_tree_schedule_result {
    uint32_t struct_size;         /* = sizeof(stfs_meta_tree_schedule_result_t) */
    uint32_t pending_before;      /* 本轮开始前待渗透子树数（0 ⇒ 本轮什么都没做） */
    uint32_t pending_after;       /* 本轮之后仍未蒸发完的子树数（>0 ⇒ 调度方应再来一次） */
    uint32_t resumed_from_disk;   /* 1 = 批次号来自盘上回读（真续做）；0 = 盘上没留过痕 */
    uint32_t batch_recorded;      /* 1 = 本轮留痕成功；0 = 本轮没交还簇（0 个簇不是事实）*/
    uint32_t gaps;                /* 盘上断层数（原样转出，40 不解释） */
    uint32_t notes;               /* 盘上留痕条数（本轮之前） */
    uint32_t nodes_reclaimed;     /* 本轮回收的节点数（文件 + 目录） */
    uint32_t roots_evaporated;    /* 本轮彻底蒸发掉的子树数 */
    uint32_t reserved0;
    uint64_t batch_id;            /* 本轮批次号 = 盘上 max_batch_id + 1（pending==0 时 0） */
    uint64_t clusters_released;   /* 本轮经 B10 脚印通道交还的簇数 */
    uint64_t disk_clusters_total; /* 盘上已留痕簇数（本轮之前；回读值，不猜） */
} STFS_ALIGN8 stfs_meta_tree_schedule_result_t;

/**
 * 空闲向下渗透的**调度一跳**：回读盘上进度 → 定本轮批次号 → 跑一轮有界渗透 → 成功则留痕。
 *
 * 每一条语义都对应一个会红的判据：
 *   · 待渗透子树为 0 或 `budget == 0` ⇒ 直接 OK 且**不读盘**（调度方可以每轮都调）；
 *   · 有待渗透子树但 `read_fn`/`note_fn` 为 NULL ⇒ `STFS_ERR_NOT_SUPPORTED`，
 *     且**没有发生任何渗透**（调用方看到的 pending 不变）；
 *   · 本轮交还簇数为 0 ⇒ **不留痕**（"渗透了 0 个簇"不是事实），`batch_recorded = 0`、批次号不前进；
 *   · 留痕失败 ⇒ 原样返回该错误且 `batch_recorded = 0`（不做成"做过了"）。
 * 返回 `STFS_OK` **不代表**全部蒸发完，要看 `out->pending_after`。
 */
stfs_status_t stfs_meta_tree_penetrate_schedule(stfs_handle_t volume, uint32_t budget,
                                                stfs_meta_penetrate_read_fn read_fn,
                                                stfs_meta_penetrate_note_fn note_fn, void *user,
                                                stfs_meta_tree_schedule_result_t *out);

stfs_status_t stfs_meta_snapshot_create(stfs_handle_t volume, const char *name,
                                        stfs_subvol_id_t subvol, uint32_t writable,
                                        stfs_snapshot_id_t parent,
                                        stfs_snapshot_id_t *out_id,
                                        stfs_meta_snapshot_result_t *out);
stfs_status_t stfs_meta_snapshot_destroy(stfs_handle_t volume, stfs_snapshot_id_t id);
stfs_status_t stfs_meta_snapshot_list(stfs_handle_t volume, stfs_snapshot_id_t *ids,
                                      uint32_t *count);
stfs_status_t stfs_meta_snapshot_info(stfs_handle_t volume, stfs_snapshot_id_t id,
                                      stfs_meta_snapshot_entry_t *out);
stfs_status_t stfs_meta_snapshot_clone(stfs_handle_t volume, stfs_snapshot_id_t source,
                                       const char *target_subvol, uint32_t mode,
                                       stfs_progress_t *out_progress,
                                       stfs_meta_clone_result_t *out);

stfs_status_t stfs_meta_subvol_create(stfs_handle_t volume, const char *name,
                                      stfs_subvol_id_t parent,
                                      stfs_subvol_id_t *out_id,
                                      stfs_meta_subvol_result_t *out);
stfs_status_t stfs_meta_subvol_destroy(stfs_handle_t volume, stfs_subvol_id_t id);
stfs_status_t stfs_meta_subvol_list(stfs_handle_t volume, stfs_subvol_id_t *ids,
                                    uint32_t *count);

/* ==========================================================================
 * 10. 【本批追加】目录容量扩展（**加性**：不改上文中任何既有定义）
 *
 * 问题（实测）：`STFS_META_DIR_INIT_BYTES = 2048` 的目录载荷只容得下
 * **4 个属性槽**（§5.12：152 B/文件），第 5 个条目即 `STFS_ERR_NO_SPACE`。
 *
 * 依据（非本实现自创）：`交接报告/API缺口审计与裁定.md`
 *   · §5.11 B 末条：「单簇放不下 ⇒ 目录对象支持**"链式扩展块"**（同
 *     `STFS_META_OBJ_*` 既有的扩展约定，实现时对齐）」；
 *   · §5.11 补记：载荷 = `[32 B 头][条目区][属性槽区]`，头里写明两区偏移与容量。
 *
 * 落法（最小化推导，文档未定之处在此写明并锁定）：
 *   · 一个目录 = **初始簇**（既有 `STFS_META_DIR_MAGIC`，原样可读）+ 若干**扩展块簇**；
 *   · 扩展块是**独立元数据对象**（`STFS_META_OBJ_FOLDER_LOG`），不是"一个对象多簇"——
 *     每块自身的载荷仍受单对象簇数上限约束（`STFS_META_OBJECT_MAX_CLUSTERS`），
 *     但**链长本身没有固定上限**：簇数只由"还能在盘上分配出多少元数据对象"决定；
 *   · 链指针落在目录头**第 28 字节**（`stfs_meta_dir_head_t::reserved0`，v1 恒为 0）：
 *     初始簇的 `reserved0` 为 0 时，v1 与 v2 **逐字节同构** ⇒ 旧读者/旧镜像不受影响；
 *   · 扩展块用**不同魔数** `STFS_META_DIR_EXT_MAGIC` 表态：旧读者遇到它**明确拒收**
 *     （`STFS_ERR_CORRUPT`），**不会**把"链接簇"误读成"一个只有几个条目的空目录"；
 *   · 阈值是负载决定的：只有**需要第 5 个属性槽**时才建扩展块 ⇒ 既有的
 *     "初始载荷 2048 / 读回长度 == STFS_META_DIR_INIT_BYTES"这条老契约**保持不变**
 *     （那条断言在 `test/test_main.c` 里，本批不动它）。
 * ========================================================================== */

/** 一个目录**簇**（初始簇或扩展块）的目标载荷字节数 = 4 KiB 簇的载荷（4088 B）。 */
#define STFS_META_DIR_CAP_BYTES (STFS_META_DIR_INIT_BYTES + 2040u)
/** 每个目录簇自带的属性槽数（§5.12：152 B/槽 ⇒ 608 B/簇）。 */
#define STFS_META_DIR_ATTRS_PER_CLUSTER 4u
/*
 * 单目录**没有固定簇数上限**（容量裁决 RULING-容量上限-彻底拆除：不得有固定行/块上限）。
 * 链按需增长：末块属性槽用满就再挂一块（`stfs_meta_dir_ensure_room`），因此目录容量
 * 随盘上可用元数据对象线性增长；唯一的"防呆"界限是**卷的总簇数**（链长不可能超过它），
 * 该界限由 `dir_chain_manifest` 用 `ctx->storage.cluster_count` 现场取值，不是编译期常量。
 * 链指针严格递增（回环/自环判 `STFS_ERR_CORRUPT`），旧读者遇到 `DIR2` 明确拒收。
 */
/** 扩展块簇的魔数（'D','I','R','2'）：与初始簇区分，便于旧读者**明确拒收**。 */
#define STFS_META_DIR_EXT_MAGIC 0x32524944u
/** 作为"续建子项主体"的 FOLDER_LOG 主体 a 分量偏移（远端子项 = a + 该偏移）。 */
#define STFS_META_DIR_EXT_SUBJECT_BASE UINT64_C(0x4000000000000000)

/** 目录头里的"链指针"（下一簇的 chunk 下标 + 1；0 = 无下一簇）。 */
uint32_t stfs_meta_dirhead_next_chunk(const uint8_t *payload);
/** 该目录簇是否需要扩展（属性槽用满 / 条目区放不下）；1 = 需要。 */
uint32_t stfs_meta_dirhead_needs_ext(const uint8_t *payload, uint32_t payload_cap,
                                     uint32_t name_len);

#ifdef __cplusplus
}
#endif

#endif /* STFS_META_H */
