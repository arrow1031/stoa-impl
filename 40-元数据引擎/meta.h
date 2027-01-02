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
 * **不启用坏道位图**（加性透传位；2026-11-11 Lead 裁定）。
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
/* ★2026-12-02（判据②：请求合并）：对象读缓冲按**含簇头的原始簇布局**给，
 *   因为一次对象加载现在用批量读（一次读 n 簇）。注意：30 的 stfs_st_read_clusters
 *   读回来后**自己就压缩成 payload 紧密排布**，40 层**不要再去头**
 *   （第一次实现时又去了一遍，对象头被搬成垃圾 ⇒ 挂载 -6 CORRUPT）。 */
#define STFS_META_OBJ_SCRATCH_BYTES(payload_bytes) \
    (STFS_META_OBJECT_MAX_CLUSTERS * ((payload_bytes) + STFS_STORAGE_CLUSTER_HEAD_BYTES))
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
/**
 * 一个窗口最多能装的主体数（= 50 的窗口容量 `subject_count <= 16`，`journal.c` 的
 * `stfs_journal_window_begin` 闸门）。`stfs_meta_subject_window_set` 超此数报
 * `STFS_ERR_BUFFER_TOO_SMALL`，不悄悄截断（截断 = 漏掉待移交主体）。
 */
#define STFS_META_WINDOW_SET_MAX 16u

/* 本实现的能力位（`stfs_volume_info_t::impl_caps` 的组成）。
 * 刻意**不含** `STFS_CAP_BOOT`（引导驱动属包 B0，未实现）与
 * `STFS_CAP_NAND_CACHE`（二期冻结）——能力位是"实现属性"，不能声称做不到的事。
 *
 * 2026-12-09（工单 #17「位与实际必须一致」）补了两位，**每位的依据都是行为证据**，
 * 二十七位的逐位对照表在 `verify/capability-bits.md`（门禁 `verify/capability_bits.py` 卡住）：
 *   · `STFS_CAP_CASE_PRESERVING`（22）：名字按**调用方给的原始字节**落盘/读回
 *     （`names.c` 的折叠只用于比较与哈希，从不改写存储的名字）。用例
 *     `test_cap_case_preserving()`（建 `AbC.txt` ⇒ 枚举读回逐字节相同）。
 *   · `STFS_CAP_CASE_INSENSITIVE`（21，D5/task-32 起宣称）：折叠已扩到 **Unicode 15.0.0
 *     Simple Case Folding**（CaseFolding.txt C+S 1:1 码点映射，参照 NTFS `$UpCase` 思路；
 *     ß≠ss / İ≠i / 全角≠ASCII 为明确边界），ASCII 与非 ASCII 名字都大小写不敏感比较/哈希；
 *     落盘格式与旧 `name_hash`（ASCII-fold 旧算法）不变，旧卷兼容。用例 `test_casefold_unicode`。
 *   · `STFS_CAP_PROGRAM_FOLDERS`（14）：本位覆盖**标记面**——`dir_set_program_folder()`
 *     置/清目录项 PROG 标志与属性槽 `in_program_folder`，且经 `dir_enum` 可读回
 *     （用例 `test_dir_program_folder()`）。此前位=0 而对外接口在 ⇒ 调用者把"支持"
 *     读成"不支持"走错分支（**易用性缺陷**）。
 *     **不在本位承诺内**：90 包的自动检测/程序区放置策略（`stfs_prog_*` 在产品路径零接线）。
 *     谁把放置接了线，应补一条"位⇒行为"的用例，而不是只改这段注释。
 *   · 位 13 `CROSSFILE_REGION` 维持 0：60 的引擎 12/12 AC 已冻结、经 `tools/vm` 与 30
 *     接通，但**产品路径零调用** ⇒ 产品上不可达，如实不宣称（仅测试可用）。 */
#define STFS_META_IMPL_CAPS_BASE (STFS_CAP_SNAPSHOTS | STFS_CAP_SUBVOLUMES | \
                                  STFS_CAP_SAFEPATH | STFS_CAP_BAD_SECTOR_BITMAP | \
                                  STFS_CAP_INTEGRITY_CHECKSUMS | \
                                  STFS_CAP_DEFERRED_EVENT_LOG | STFS_CAP_CASE_PRESERVING | \
                                  STFS_CAP_CASE_INSENSITIVE | \
                                  STFS_CAP_PROGRAM_FOLDERS | STFS_CAP_SPARSE_FILES)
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
    /**
     * **可选**：带**放置偏好**的分配（`place_hint` 的宿主侧通道，2026-12-16；**尾追加**、不抬 MINOR）。
     *
     * 为什么需要它：`alloc_clusters` 只说"要连续 count 簇"，没有任何表达"尽量靠近某簇"的位置 ——
     * 于是 `place_hint` 即使登记了偏好，也**透传不到**分配器（这正是"装配完成 ≠ 有产品路径消费者"
     * 的那条缝）。本成员就是缝上的一段：把偏好原样交给宿主，由它去问分配器（70 的
     * `stfs_blk_alloc_reserve_place()`）。
     *
     * 契约（**NULL = 宿主没有近放置能力**，而"没有能力就不许装成功"是唯一诚实的出口）：
     *   · NULL ⇒ 本层**不采纳**偏好：走既有的 `alloc_clusters`，并把这次记成"未采纳"
     *     （`stfs_meta_place_diag()` 的 `rejected`）；**分配照常成功** ——
     *     "建议没被满足"与"分配失败"是两件事；
     *   · 非 NULL ⇒ 宿主必须回填 `*out_adopted`（1 = 就落在参照簇附近；0 = 偏好没满足，
     *     但簇已经发出）。**不许**把"没采纳"报成 1：本层按这个值分别记 adopted / rejected；
     *   · 宿主不支持近放置（例如分配器没有近邻搜索）⇒ 回 `STFS_ERR_NOT_SUPPORTED`，
     *     本层**据此退回** `alloc_clusters` 并记成 rejected（一次都没发出更不装成功）。
     */
    stfs_status_t (*alloc_clusters_near)(void *cookie, uint32_t count, uint32_t purpose,
                                         stfs_cluster_t near_cluster, uint64_t max_distance,
                                         stfs_cluster_t *out_cluster, uint8_t *out_adopted);
} STFS_ALIGN8 stfs_meta_host_fns_t;

/* ==========================================================================
 * 2b. 放置偏好表（`place_hint` 在 40 侧的唯一落点）
 * ==========================================================================
 * 语义：**按主体**登记"这个主体的后续分配尽量靠近 `near_cluster`"。
 *   · `subject_id == 0` = **卷级**（没有具体主体时用这一条；`place_hint` 的"下一次分配"
 *     语义就落在这里）；
 *   · 容量固定 `STFS_META_PLACE_SLOTS`（无动态分配）；满了 ⇒ `STFS_ERR_NO_SPACE`
 *     （**如实拒**，不覆盖别人的偏好、也不静默丢）；
 *   · 空表 ⇒ 分配路径与今天**逐项相同**（闸门只在"查到条目"时才走近放置通道）。
 */
#define STFS_META_PLACE_SLOTS 8u

typedef struct stfs_meta_place_entry {
    uint64_t        subject_id;    /* 0 = 卷级；否则为该文件/目录的身份 */
    stfs_cluster_t  near_cluster;  /* 参照簇（绝对簇号） */
    uint64_t        max_distance;  /* 采纳上界（簇）；0 = 不限 */
    uint32_t        set;           /* 1 = 在用 */
    uint32_t        reserved0;     /* 必须为 0 */
} STFS_ALIGN8 stfs_meta_place_entry_t;

typedef struct stfs_meta_place_table {
    stfs_meta_place_entry_t entries[STFS_META_PLACE_SLOTS];
    uint32_t used;            /* 在用条数（只由 set/clear 改） */
    uint32_t reserved0;
    uint64_t adopted;         /* 采纳次数（分配时宿主回 adopted = 1） */
    uint64_t rejected;        /* 未采纳次数（无通道 / 通道说没采纳 / 通道缺席） */
    uint64_t dist_sum;        /* 采纳时的距离累加（诊断键 PlaceDistSum 的来源） */
} stfs_meta_place_table_t;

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
    /* v4（F1.1b）：引用计数表根索引指针。0 = 该卷没有表（v3 旧卷 / 引用计数关闭）。 */
    stfs_cluster_t refcount_table_cluster;
    uint32_t refcount_table_clusters;
    uint32_t refcount_view_reserved0;
    /* v5（task-226）：已用簇位图快照对象指针（0 = 未建立）。 */
    stfs_cluster_t used_bitmap_cluster;
    uint32_t used_bitmap_clusters;
    uint32_t used_bitmap_view_reserved0;
} STFS_ALIGN8 stfs_meta_ledger_view_t;

/* ── 只读降级原因（REV:2026-12-02-2）──────────────────────────────────────
 *
 * 「版本/特性不认识 ⇒ **降级到只读挂载**，绝不把整卷拒掉」的落点。依据是人类总纲：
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
/** SELFHEAL 2（task-212）：**② 态无账只读挂载**（身份明、内容坏：总账不可解析/两副本皆坏）。
 *  只在挂载标志带 STFS_META_OPEN_DAMAGED_RO + 只读时出现；tables_present=0，
 *  dirty=FROM_CRASH —— 绝不能把这种挂载读成「已确认」。 */
#define STFS_META_DEGRADE_DAMAGED_NO_LEDGER     4u

/* ── 卷脏位查询（2026-12-14 人类裁定：**判断只在库**，驱动只转发）────────────────
 * `FSCTL_IS_VOLUME_DIRTY` 只问一件事（OS 的词汇）："这卷要不要检查"。它背后是两问：
 *   ① 上次是否异常退出（提交链是否完整）—— 暗示"检查"；
 *   ② 是否有未重放的日志 —— 同样暗示"检查"。
 * 两问的**唯一实现点在本包**：挂载期它已经把主备总账、扩展记录、恢复契约全看过一遍
 * （`stfs_meta_ledger_load()` 的判词就在手边），驱动侧没有第二次观测能力。
 *
 * **三态**而不是二值：OS 那条 FSCTL 只有二值，但库里必须把"读不到判据/没做恢复"
 * 与"读到了、是干净的"分开。把 UNKNOWN 压成 CLEAN 正是今晚要修的那种假绿。
 * 驱动侧口径（`stfs_win.c` 的 FSCTL 分支，逐字）：CLEAN ⇒ 0；FROM_CRASH ⇒ 1；
 * UNKNOWN ⇒ **STATUS_DEVICE_NOT_READY**（"答不出来"就说答不出来，绝不当 0）。
 *
 * ⚠️ 本判定**不落盘**（不写进 `vol_attrs`）。理由：写进去之后没有任何产品路径会做一次
 * 足以"清位"的检查（40 的完整 fs_check 今天没有生产调用者；50 的重放是只读的、不记账）
 * ⇒ 一次误判就会把卷永久标脏、每次开机都提示。判定的**持久性**由磁盘本身给：
 * 盘坏了每次挂载都能重新判出来；盘修好了自然回 CLEAN。没有"需要被清掉的标记"。 */
#define STFS_META_DIRTY_CLEAN       0u   /* 有正面证据：两份总账同代且可读、扩展可读、未跳过恢复 */
#define STFS_META_DIRTY_FROM_CRASH  1u   /* 客观证据：上次的提交序列没跑完（或副本已坏） */
#define STFS_META_DIRTY_UNKNOWN     2u   /* 判据不全：调用方要求跳过恢复 ⇒ 不许声称干净 */

/* `dirty_reasons` 位（证据，诊断用）。**不是** verdict 的重复：verdict 是结论，位是依据。 */
#define STFS_META_DIRTY_R_PRIMARY_CORRUPT   (1u << 0)
#define STFS_META_DIRTY_R_COPIES_DIFFER     (1u << 1)
#define STFS_META_DIRTY_R_SECONDARY_CORRUPT (1u << 2)
#define STFS_META_DIRTY_R_EXT_UNREADABLE    (1u << 3)
#define STFS_META_DIRTY_R_REPLAY_SKIPPED    (1u << 4)
/** SELFHEAL 2（task-212）：② 态（无账只读）——总账两副本不可解析/皆坏。 */
#define STFS_META_DIRTY_R_LEDGER_UNUSABLE   (1u << 5)
/** task-133 / B-01：盘上 vol_attrs 带有 DIRTY_FROM_CRASH 或 NEEDS_REPLAY 标记。 */
#define STFS_META_DIRTY_R_VOLATTR_MARK      (1u << 6)

/** 表指针/对象校验的判据细分（2026-12-16 崩溃排查；"干净拒绝"与"其它 CORRUPT"必须可分）。 */
typedef enum stfs_meta_table_bad_kind {
    STFS_META_TABLE_BAD_NONE        = 0,
    STFS_META_TABLE_BAD_MAGIC       = 1,
    STFS_META_TABLE_BAD_STRUCT_SIZE = 2,
    STFS_META_TABLE_BAD_CRC         = 3,
    STFS_META_TABLE_BAD_GEOMETRY    = 4,
    STFS_META_TABLE_BAD_CLUSTER     = 5    /* 簇号/簇数越界（与设备容量不符） */
} stfs_meta_table_bad_kind_t;

typedef enum stfs_meta_table_which {
    STFS_META_TABLE_WHICH_NONE     = 0,
    STFS_META_TABLE_WHICH_SUBJECT  = 1,
    STFS_META_TABLE_WHICH_SNAPSHOT = 2,
    STFS_META_TABLE_WHICH_SUBVOL   = 3,
    STFS_META_TABLE_WHICH_REFCOUNT = 4
} stfs_meta_table_which_t;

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
    /* ── 2026-12-14 尾部追加：卷脏位三态（契约见上方宏块）────────────────────
     * 为什么**加在这里**而不是新开一个查询结构/新开一个内核表成员：
     *   · 判据全部在挂载期已经算出，这里只是把结论摆出来（挂载后不会变）；
     *   · 新增内核表成员要动 ABI 布局 + 驱动那张 44 成员校验单，而这一问的本质
     *     是"读一次卷的当前状态"，与 `volume_state` 同一类；
     *   · 追加在尾部 + `struct_size` 自述 ⇒ 旧调用方少读 4 个字段，不破布局。 */
    uint32_t dirty;                /* 0/1：给 OS 的最终答案（CLEAN ⇒ 0；其余 ⇒ 1） */
    uint32_t dirty_verdict;        /* STFS_META_DIRTY_*（UNKNOWN 时 `dirty` 仍为 1：安全方向） */
    uint32_t dirty_reasons;        /* STFS_META_DIRTY_R_* 位（证据） */
    uint32_t needs_replay;         /* 0 本挂载没跳过恢复 / 1 未重放（跳过恢复）/ 2 未知 */
    /* 2026-12-16 尾部追加：表指针校验的结论（0 = 无异常）。 */
    uint32_t table_bad_kind;       /* STFS_META_TABLE_BAD_* */
    uint32_t table_bad_which;      /* STFS_META_TABLE_WHICH_* */
} STFS_ALIGN8 stfs_meta_volume_status_t;

/** 观测计数。 */
/** ★2026-12-02（性能开关，C3）：目录枚举是否退回"每页走整链"的旧路径。
 *  0 = 新路径（默认，分页 O(1) 次块读）；1 = 旧路径（逐字旧行为）。
 *  为什么要暴露：新路径必须能证明"关掉后旧读数逐字复现"，否则不算可回退。 */
void stfs_meta_dir_enum_set_legacy(int on);

/** ★2026-12-02（性能开关，C3）：目录链长/校验结果缓存。1=开（默认）0=关（逐字旧行为）。 */
void stfs_meta_dir_chain_cache_set(int on);

/** ★2026-12-02（判据②开关，C3）：对象批量读。1=开（默认）0=关（逐簇读，逐字旧行为）。 */
void stfs_meta_object_batch_set(int on);

/**
 * ★2026-12-03（判据②，C3 可关）：文件读路径**推导块内有效字节数**，不再为拿 used 单独读一次块头。
 *
 * 为什么能推导：位置映射的校验（file_map_validate，读路径每次都会跑）已经保证
 *   「非末块 = 满块（used == cap）」且「Σused == size」；末块仍是按文件头 size 推出的部分块。
 * 为什么安全：块头字节在簇内、受**整簇 CRC32C** 保护，所以"改坏 used 不读它"并不会让我们
 *   静默读到错数据——读载荷时 CRC 会先把它抓住；Σused 那一条仍由映射校验守。
 * 收益：每个非末块省一次整簇读（16 MiB 读约 4,121 块 ⇒ 省约 4,120 次读）。
 * 关掉（0）⇒ 逐字回到"每块先读头"，用于对拍与回退。
 */
void stfs_meta_file_derive_used_set(int on);

/**
 * ★2026-12-14（按需表达 · 读路径合并）：**读路径唯一开关** —— 取代原来两个默认方向相反的开关
 * （`stfs_meta_file_batch_read_set` 管挂缓冲 / 默认 1，`stfs_meta_reader_batch_set` 管交付粒度 / 默认 0）。
 *   0 = 逐块：不挂批缓冲，每块一次设备请求（旧 `STFS_NO_FILE_BATCH` 形态）。
 *   1 = 整段：挂批缓冲，一段一次搬到调用方缓冲（旧 `STFS_READER_BATCH=1` 形态）。
 *   2 = 自动（**默认**）：缓冲闸门成立 ⇒ 整段，不成立 ⇒ 逐块。
 * 两种模式的返回切分与设备 I/O 序列逐字相同（同一条循环、同一 take 计算），差别只有设备请求粒度
 * （4 KiB 一块 vs 8~32 块一次 = 32~128 KiB）；关小只用于对拍与回退，不改变调用方可见结果。
 */
void stfs_meta_read_mode_set(int mode);

/* ★task-10（P1）：预测机与统一缓存（docs/PREDICTION-DESIGN-2026-12-30.md）。
 * 全局开关默认 0（P9 后翻 1）；flags 子功能位见 predict_internal.h。
 * stats 键（STFS_PRED_STAT_*）供 40 测试/驱动 diag 读取；全部只读观测。 */
#define STFS_PRED_STAT_ON 0u
#define STFS_PRED_STAT_FLAGS 1u
#define STFS_PRED_STAT_MOUNT_SEQ 2u
#define STFS_PRED_STAT_EPOCH 3u
#define STFS_PRED_STAT_STREAMS 4u
#define STFS_PRED_STAT_REQ 5u
#define STFS_PRED_STAT_HIT 6u
#define STFS_PRED_STAT_MISS 7u
#define STFS_PRED_STAT_BYTES 8u
#define STFS_PRED_STAT_USED_BYTES 9u
#define STFS_PRED_STAT_BUDGET_SKIP 10u
#define STFS_PRED_STAT_QUIET_SKIP 11u
#define STFS_PRED_STAT_THROTTLE 12u
#define STFS_PRED_STAT_STAGE_ISSUED 13u
#define STFS_PRED_STAT_STAGE_USED 14u
#define STFS_PRED_STAT_STAGE_DROP 15u
#define STFS_PRED_STAT_EPOCH_BUMP 16u
#define STFS_PRED_STAT_DIR_HIT 17u
#define STFS_PRED_STAT_DIR_MISS 18u
#define STFS_PRED_STAT_NAME_HIT 19u
#define STFS_PRED_STAT_NAME_MISS 20u
#define STFS_PRED_STAT_NAME_BAD 21u
#define STFS_PRED_STAT_NEXTWIN_HIT 22u
#define STFS_PRED_STAT_NEXTWIN_FILL 23u
#define STFS_PRED_STAT_NEXTWIN_DROP 24u
#define STFS_PRED_STAT_WRPRED_LOC 25u
#define STFS_PRED_STAT_WRPRED_WIN 26u
#define STFS_PRED_STAT_ALIAS 27u
#define STFS_PRED_STAT_APP_HIT 28u
#define STFS_PRED_STAT_APP_MISS 29u
#define STFS_PRED_STAT_APP_FILES_PREF 30u
#define STFS_PRED_STAT_APP_PREF_BYTES 31u
#define STFS_PRED_STAT_APP_PREF_WASTED 32u
#define STFS_PRED_STAT_ROLE_APPEND 33u
#define STFS_PRED_STAT_ROLE_REWRITE 34u
#define STFS_PRED_STAT_ROLE_CACHE 35u
#define STFS_PRED_STAT_ROLE_ASSET 36u
#define STFS_PRED_STAT_ROLE_CONFIG 37u
#define STFS_PRED_STAT_ROLE_CLASS 38u
#define STFS_PRED_STAT_ZERO_HIT 39u
#define STFS_PRED_STAT_ZERO_INS 40u
#define STFS_PRED_STAT_ALIAS_HIT 41u
#define STFS_PRED_STAT_ALIAS_INS 42u
#define STFS_PRED_STAT_APP_IMG 43u
#define STFS_PRED_STAT_MAX 43u
void stfs_meta_pred_set(int on);
void stfs_meta_pred_flags_set(uint32_t flags);
uint32_t stfs_meta_pred_flags(void);
stfs_status_t stfs_meta_pred_stats(stfs_handle_t volume, uint32_t key, uint64_t *out);

/**
 * ★2026-12-03（判据③，C3 可关）：读路径**按映射直接定位**目标块，不再从块 0 逐块前进。
 * 1 = 开（默认，新行为）；0 = 关（逐字旧行为：每次读都从块 0 前进到目标位置）。
 * 实测（`docs/SWITCHES-2026-12-03.md` §2）：`hdr_skipped` 1,087,733 → 65,953（−94%），
 * 设备 I/O 与 sha 完全不变。关回去用于对拍与回退 —— 这正是它必须是公开面的理由：
 * 调用方要能自己选回旧路径，不能靠「我知道 40 里那个全局变量叫什么」。
 */
void stfs_meta_reader_seek_set(int on);

/**
 * ★2026-12-03（判据③d，C3 可关）：读前是否**把整段读上来逐块验块头**。
 * 1 = 逐块验证（旧行为）；0 = 跳过（默认，新行为）。
 * 跳过的只有「再读一遍验块头」这一遍：分配状态检查（`file_cluster_ok` / `file_cluster_allocated`，
 * 门禁 [AC-40.11] 守着）与映射结构校验**仍然保留**，交付路径自带 CRC32C
 * （`docs/SWITCHES-2026-12-03.md` §1；漂移登记见 `docs/CRITERIA-3a-AUDIT-2026-12-08.md:91`）。
 * 必须可关回去：跳过验证的安全性由「交付路径自带校验」这个前提给，前提变了要能对拍。
 */
void stfs_meta_read_validate_blocks_set(int on);

/**
 * ★2026-12-20（v5 / task-226+232）：已用簇位图快照的**写开关**（进程级，默认 0 = 关）。
 *   0 = 关：干净卸载（volume_close）不写快照、总账尾追加指针恒 0；快路径因无快照回落慢路径
 *       ⇒ 与引入前逐字相同（零行为零 I/O）。
 *   1 = 开：干净卸载写一份位图对象（kind=8）+ 一次总账提交换指针（读侧见 meta.h 的 `_ex_fast`）。
 * 为什么是全局而不是 per-ctx：写点在 `volume_close`，那时没有「本次挂载的选项」可用；
 *   开关的唯一写者是宿主（05 的 `stfs_ea_used_bitmap_set` ← 驱动 `Parameters\UsedBitmapSnap`）。
 * `*_enabled()` 是它的只读观测面（给接线判据/诊断用）。
 */
void stfs_meta_used_bitmap_set(int on);
uint32_t stfs_meta_used_bitmap_enabled(void);

/* ==========================================================================
 * ★2026-12-03（读数纪律）：目录块装载的**调用点清单**（单一事实源）。
 * ==========================================================================
 * 为什么是一条 X 宏而不是两处各自维护的名字表：
 *   本包同一天里连续四次把「块装载大头是谁」归错（PERF §9.3/§19.4/§30.2）——
 *   根因都是「一个总数 + 一句推测」。于是把每个调用点变成**独立计数**，
 *   并把名字与下标顺序收进这一条宏：dir.c 用它生成枚举，tools/stfs_use.c
 *   用它生成打印用的名字数组 ⇒ 两边不可能漂移。
 * 加调用点时：在这条宏里加一个名字，再到对应的 dir_chunk_load 调用点传该枚举值。
 */
#define STFS_META_DIR_LOAD_SITE_LIST(X) \
    X(OTHER)        /* 未分桶（防御：任何新调用点没分桶都会显式落在这里） */ \
    X(BUILD)        /* dir_index_build：建表走一遍链（每挂载一次，O(链长)） */ \
    X(NAME_SCAN)    /* dir_chain_find_scan：名字查找的全链扫描（索引不可用时） */ \
    X(NAME_HIT)     /* 名字索引命中：只读 1 块 */ \
    X(SUBJ_SCAN)    /* dir_chain_find_subject_scan：属性查找的全链扫描 */ \
    X(SUBJ_HIT)     /* 属性索引命中：只读 1 块 */ \
    X(ENSURE_ROOM)  /* 扩块前读末块 */ \
    X(CREATE_TAIL)  /* create / file create 读落点块 */ \
    X(ENUM)         /* dir_enum 分页读块 */ \
    X(REMOVE)       /* dir_remove_entry 读条目所在块 */ \
    X(RECYCLE)      /* 回收站定位 */ \
    X(WALK_ENTRIES) /* 目录全量遍历（清扫/列举回收项） */ \
    X(PURGE)        /* 回收站真正回收 */ \
    X(LOAD_CHUNK)   /* stfs_meta_dir_load_chunk（按块下标读） */ \
    X(LOAD_EX)      /* stfs_meta_dir_load_ex（读末块 + 头/视图） */ \
    X(SCAN_ONE)     /* dir_scan_one_for_subject（按主体找条目） */ \
    X(TREE_KILL)    /* 整树删除：逐条回收 */ \
    X(TREE_SWEEP)   /* 整树删除：向下渗透 */ \
    X(TREE_DELETE)  /* 整树删除入口 */ \
    X(COUNT)        /* 桶数（不是桶） */

#define STFS_META_DIR_LOAD_SITE_ENUM(name) STFS_DIR_LOAD_##name,
enum { STFS_META_DIR_LOAD_SITE_LIST(STFS_META_DIR_LOAD_SITE_ENUM) };
#undef STFS_META_DIR_LOAD_SITE_ENUM

/** 分桶数（含 OTHER；不含 COUNT 自身）。 */
#define STFS_META_DIR_LOAD_SITES ((uint32_t)STFS_DIR_LOAD_COUNT)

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
    /* 释放类操作借用紧急保留线的可见计数（Lead 2026-11-13 批）： */
    uint64_t emergency_allocs_for_release;      /* 借用发生的次数 */
    uint64_t emergency_clusters_for_release;    /* 借用的簇数合计 */
    uint64_t degraded_release_unprofitable;     /* freed ≤ borrowed 的次数（**只记账，不判红**） */
    uint64_t release_exit_underflow;            /* exit 时 depth 已为 0 的次数（窗口成对性错误，必须可见） */
    /* ★2026-12-02（观测）：目录走链的调用次数与块装载次数。
     *   为什么需要：实测一次名字 miss 会加载 6,000+ 个对象（≈2 次设备读/对象），
     *   而"链长"与"走链次数"必须分开量——前者是盘上事实，后者是重复劳动。
     *   两者相除才是"同一批块被重走几遍"。 */
    uint64_t dir_manifest_calls;                /* dir_chain_manifest 被调用次数 */
    uint64_t dir_chunk_loads;                   /* dir_chunk_load 被调用次数（总数） */
    /* ★2026-12-03（读数纪律）：**按调用点分桶**。为什么必须有它：
     *   一个总数计数器 + 一句"大头是 X"的推测，已经在同一天里连续四次把归因搞错
     *   （PERF 报告 §9.3 / §19.4 / §30.2）。计数必须与判据一一对应：
     *   想知道"剩下的块装载是谁干的"，就让每个调用点自己报数，而不是从总数里猜。
     *   下标顺序 = STFS_META_DIR_LOAD_SITE_LIST 的展开顺序（单一事实源，dir.c 与
     *   tools/stfs_use.c 都从这条宏取名字，不各写一份）。 */
    uint64_t dir_chunk_loads_by_site[STFS_META_DIR_LOAD_SITES];
    /* ★2026-12-02（观测）：对象加载**按对象类别**分桶（下标 = 对象头 kind，≥16 归 15）。
     *   为什么需要：一次 miss 有 6,022 次对象加载，而目录走链只解释 154 次 ⇒
     *   必须知道剩下那 5,868 次是**哪一类对象**，否则修的地方一定错。 */
    uint64_t obj_loads_by_kind[16];
    uint64_t dir_chain_cache_hits;   /* 链长缓存命中次数（C3 对拍：关缓存后必须为 0） */
    uint64_t obj_batch_reads;        /* 走批量读的对象加载次数（0 = 全部退回逐簇） */
    uint64_t block_hdr_skipped;      /* 因推导 used 而省掉的块头读次数（C3 对拍：关掉必须为 0） */
    uint64_t file_batch_reads;       /* 数据块批量读次数（C3 对拍：关掉必须为 0） */
    /* ★2026-12-03：目录名内存索引（**不改盘上格式**，只改内存查找路径）。
     *   为什么先落计数：索引的全部风险在"失效点漏一个 ⇒ 查不到刚建的文件"，
     *   所以第一件事是让"钩子真的在改目录的地方被调用"变成可判读的数字，
     *   而不是靠代码走查说服自己。五个数各自的判据：
     *     · invalidations —— 空壳阶段证明 9 个提交点都在跑（关掉索引也照常计数）；
     *     · builds        —— 建表次数；容量不足**不建**（C2），故它 ≤ 被查过的目录数；
     *     · hits          —— 命中并只读 1 块就返回的次数；
     *     · misses        —— 未建/未启用/名字确实不在表里（退回扫描或直接 NOT_FOUND）；
     *     · mismatch      —— 命中后交叉校验不符 ⇒ 退回扫描（**绝不用错结果**，§4.1）。
     *   关掉开关（C3）后 hits/builds 必须为 0，行为与引入前逐字相同。 */
    uint64_t dir_idx_invalidations;  /* 目录索引被失效的次数（含全局刷新） */
    uint64_t dir_idx_builds;         /* 完整走链建表次数 */
    uint64_t dir_idx_hits;           /* 命中索引并只读 1 块返回的次数 */
    uint64_t dir_idx_misses;         /* 未命中次数（未建/未启用/名字不在表里） */
    uint64_t dir_idx_mismatch;       /* 命中但交叉校验不符 ⇒ 退回扫描的次数 */
    /* ★2026-12-03（第二条查找线）：(主体, 属性槽) 查找的同一组计数。
     *   为什么单独记：它是**另一条**查找（属性记录在父目录属性区里，靠 (主体, 槽号) 定位），
     *   与“名字”无关；两条线共用同一份表，但命中/退回的原因不同，混在一起就分不清账。 */
    uint64_t dir_subj_hits;          /* (主体, 属性槽) 命中索引并只读 1 块 */
    uint64_t dir_subj_misses;        /* (主体, 属性槽) 未命中（未建/未启用/表里没有） */
    uint64_t dir_subj_mismatch;      /* (主体, 属性槽) 命中但交叉校验不符 ⇒ 退回扫描 */
    /* 影子对照（-DSTFS_DIR_IDX_SHADOW 的测试构建才会计数；发布构建恒 0）。
     * 每次索引结论后再全链扫一遍做对照，bad > 0 = 索引正在撒谎（必须红）。 */
    uint64_t dir_idx_shadow_checks;
    uint64_t dir_idx_shadow_bad;
    /* ★2026-12-14（批 5-①）：**提交点后置屏障**的观测面（开关 = `ctx->commit_flush`）。
     *
     * 为什么必须先有计数：这条屏障的风险全在"以为加了、其实没下发"（与 C2 屏障同族），
     * 而它的默认值是**关**（逐字旧行为）⇒ 没有计数就分不清"关着"与"坏了"。
     * 四个数各自只服务一条判据（R-22 的读数纪律）：
     *   · commit_flush_n          —— 下发次数（开关=0 ⇒ 恒 0；开关=1 ⇒ 每次提交 +1）；
     *   · commit_flush_fail_n     —— 其中**失败**的次数（提交仍生效，只是 durable 未证）；
     *   · commit_flush_no_barrier_n —— 其中"设备没有屏障原语"的次数（脏位图分片已落盘，
     *       但介质顺序**没有**保证；与 C2 的 `device_barrier == 0` 同一条"不假装"纪律）；
     *   · commit_flush_last_error —— 最近一次失败的原始错误码（按 int64 解释即
     *       `stfs_status_t`，负值为错误）；0 = 至今没有失败。 */
    uint64_t commit_flush_n;
    uint64_t commit_flush_fail_n;
    uint64_t commit_flush_no_barrier_n;
    uint64_t commit_flush_last_error;
    /* ★2026-12-20（隐式写普查 A2/A3/A4）：L4 补充登记/快速重试 与 盘上事件日志 的观测面。
     * 为什么在这里：此前 quick-retry 的 out_retry/out_gap 在 40 被丢弃、盘上事件区无人排空也
     * 无容量计数 —— "重试过 / 登记失败 / 事件区满"全部不可见（tools/test_selfheal_1a 的幂等
     * flake 就是这条隐式写通道撞出来的）。每个数守一条事实（R-22 读数纪律）：
     *   · write_retry_events —— 走快速重试且重试成功的写次数（补登成功）；
     *   · write_gap_events —— 重试成功但**补充登记未成**（事件区满/追加不确定）的写次数（完整性缺口）；
     *   · l4_events_drained —— 挂载（RW、非视图）从 L4 盘上事件区排空并入 40 事件环的条数；
     *   · l4_event_consume_fail / l4_event_scan_fail —— 排空时清槽失败 / 扫描或容量读取失败次数；
     *   · l4_event_slots_used / l4_event_slots_torn / l4_event_log_full —— 排空后事件区占用/撕裂/满
     *       （used == total ⇔ 满：下一次首写重试将登记不上；撕裂槽可被 append 复用）；
     *   · events_dropped —— 40 事件环满丢最旧的累计条数（原 `ctx->ev_dropped` 从不外露 ⇒ 移进 stats）；
     *   · l4_drain_state —— 0 未执行（RO/视图）/ 1 已执行 / 2 跳过（分区装不下事件区）。 */
    uint64_t write_retry_events;
    uint64_t write_gap_events;
    uint64_t l4_events_drained;
    uint64_t l4_event_consume_fail;
    uint64_t l4_event_scan_fail;
    uint64_t l4_event_slots_used;
    uint64_t l4_event_slots_torn;
    uint64_t events_dropped;
    /* 30 低优先事件回调（宿主 event_notify）未上报的坏道登记次数：30 的 out.event_notified==0 且登记成功。
     * 工具宿主未绑回调 ⇒ 恒 +1；驱动绑 WinEventNotify ⇒ 不增（隐式写普查 A7，2026-12-20）。 */
    uint64_t event_notify_missed;
    uint32_t l4_event_log_full;
    uint32_t l4_drain_state;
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
    /* v4（F1.1b）：引用计数表根索引指针（0 = 本次不动这张表）。 */
    stfs_cluster_t refcount_table_cluster;
    uint32_t refcount_table_clusters;
    uint32_t refcount_commit_reserved0;
    /* v5（task-226）：已用簇位图快照对象指针（0 = 本次不动它）。 */
    stfs_cluster_t used_bitmap_cluster;
    uint32_t used_bitmap_clusters;
    uint32_t used_bitmap_commit_reserved0;
    /* task-133 / B-01：vol_attrs 位增量通道（set/clear 位掩码；随本次总账提交落盘，
     *   与 txn_id/表指针同一个原子点）。0 = 不改。 */
    uint64_t vol_attrs_set;
    uint64_t vol_attrs_clear;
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

/* --- B 类 #extent_query（Lead 2026-11-12 批准）：40 实现，05 一行别名 --------------
 *
 * 签名与 API 的 `stfs_api_v1_t::extent_query` **逐字一致**（同参同返）⇒ 05 只需
 *   `.extent_query = stfs_meta_file_extent_query`，不需要任何适配代码。
 *
 * 分页：`opts->start_offset` 是**字节偏移**；`out->next_offset` = 第一个**没返回**的段的起点
 *   （= 本页末段的 `file_offset + byte_length`），0 = 已走完；消费方**只能原样回传**。
 * `out->entry_count` 恒等于**实际写入** `opts->entries` 的段数（不截断、不虚报）；
 *   段表链装不下 ⇒ `BUFFER_TOO_SMALL` 且 `entry_count = 0`、`next_offset = start_offset`。
 * 洞：`first == STFS_CLUSTER_NONE` ⇒ `STFS_EXTENT_HOLE`（`cluster_count = 0`）。
 *   **2026-12-15 起洞真的有盘上形态**（债务 D-5 已落地）：位置映射里的**洞段**就是
 *   `first == STFS_CLUSTER_NONE` 的那一段（`len` 仍是簇数），文件头置
 *   `STFS_META_FILE_FLAG_SPARSE`（与段表里有没有洞段双向一致，判据在 `file_map_validate`）。
 *   洞段的块读出为 0、不占簇（`alloc_bytes` 不含洞）、不参与释放；
 *   块 0 是洞时文件头的 `first_blk` 就等于 `STFS_CLUSTER_NONE`（头与段表首段同值）。
 * ★task-236a map3（压缩页）语义（**新口径**，不沿用 BLOCK 的偏移↔簇一一对应）:
 *   每逻辑页（4096 B；尾页 = size − page×4096）发一段 `STFS_EXTENT_DATA`：`file_offset = page×4096`、
 *   `byte_length = 该页逻辑字节`、`first_cluster = data_first + ⌊(data_off+poff)/4088⌋`、`cluster_count` = 该页
 *   存储区间 `[data_off+poff,+plen)` 覆盖的簇数（**1..K**，页可跨簇；poff/plen 来自该 chunk 的 CIX4 条目）。
 *   相邻页可共享同一簇；每段只描述本页的存储字节 ⇒ 不保证 `cluster_count×cluster_size == byte_length`、
 *   也不保证物理段互不重叠；分页/`start_offset`/`max_entries`/到文件尾归 0 与 BLOCK 同（页满不切段）。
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
/** 改属性（`stfs_file_attrs_patch_t` 的增量补丁：**只改** mask 中置位的字段）。
 *
 * 错误码（★2026-12-14 起，I3 语义缺陷修复）：
 *   `STFS_ERR_INVALID_ARG` —— 未定义 mask 位（不猜）/ 坏参数；
 *   `STFS_ERR_NOT_SUPPORTED` —— 补丁位要求一个**本实现不宣称的能力位**（今天：位 2 压缩、
 *       位 3 加密 —— 两处零引擎），或改尺寸（要数据路径）。**旧的假属性行为已撤销**：
 *       位不宣称时写 `压缩=1` 曾返回 OK 并读回 1，而字节一个都没压（调用方以为生效了）；
 *   `STFS_ERR_INVALID_HANDLE` —— 不是文件句柄；
 *   `STFS_ERR_READ_ONLY` / `STFS_ERR_DEVICE_WRITE_PROTECTED` —— 卷不可写。
 * 顺序即判据顺序：能力位是**实现属性** ⇒ 先于句柄校验与卷状态判定（与 `SIZE_BYTES` 同位）。
 * 逐位映射见 `stfs_meta_attr_patch_requires_caps()`（`meta_internal.h`），用例
 * `test_attr_patch_capability_gate()`（含负对照 `test/build_variant.py nogate`）。
 */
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

/*
 * ★task-227：map3（v4 压缩映射）移交入口 —— "批准后把文件重排成压缩布局"。
 *   - 请求里带的是**批准记录**的各字段（由批准 UI 生成并封口：record_crc32c = chunk_handoff 的
 *     stfs_ch_approval_seal 口径）。本层只调 stfs_ch_approval_gate()（唯一实现）判"批没批"；
 *   - 缓冲区全由调用方给（INV-2：无动态分配）；容量门槛见 chunk_write_internal.h 的 *_bytes_needed。
 *   - out->status：0 = 已提交 map3；1 = SKIP（省簇不达标，原样未动、不占新簇）。
 */
typedef struct stfs_meta_compress_req {
    uint32_t struct_size;
    uint32_t chunk_pages;          /* K ∈ {1,2,4,8}; 0 ⇒ 4 */
    uint32_t min_saving_permille;  /* 0 ⇒ 250 */
    uint32_t approved;             /* 必须 = 1（用户明确同意） */
    uint64_t job_id;
    uint32_t approver_id;
    uint32_t record_crc32c;        /* 批准记录封口 CRC */
    uint64_t approved_at_ms;
} stfs_meta_compress_req_t;
typedef struct stfs_meta_compress_io {
    uint32_t struct_size;
    uint8_t *src;        uint32_t src_cap;
    uint8_t *data;       uint32_t data_cap;
    uint8_t *table;      uint32_t table_cap;
    uint8_t *scratch;    uint32_t scratch_cap;
    uint8_t *page_buf;   uint32_t page_buf_cap;
    void    *lz4_workspace; uint32_t lz4_workspace_bytes;
} stfs_meta_compress_io_t;
typedef struct stfs_meta_compress_result {
    uint32_t struct_size;
    uint32_t status;
    uint32_t file_size;
    uint32_t chunk_pages;
    uint32_t data_clusters;
    uint32_t table_clusters;
    uint32_t saved_permille;
    uint32_t data_bytes;
    uint32_t table_bytes;
    uint32_t source_crc32c;
    uint32_t verify_pages;
    uint32_t ordered_clusters;
    uint64_t data_first_cluster;
    uint64_t table_first_cluster;
    uint64_t ordered_first_cluster;
    uint32_t max_read_clusters;
    uint32_t reserved;
} stfs_meta_compress_result_t;
/* 压缩移交所需**单块连续工作区**的方案（task-240 236b-05）：六段按此顺序紧排、每段已向上对齐到 8 字节
 * （05/驱动的 `compress_handoff` 只照方案切分，不抄尺寸公式）：src / data / table / scratch / page_buf /
 * lz4_workspace；`total_bytes` 是六段之和（= 调用方要给的 work_bytes，也是 work==NULL 时的 need_bytes）。
 * 入参语义同 stfs_meta_compress_req_t：chunk_pages 0 ⇒ 4（必须 ∈{1,2,4,8}）；file_size 0 或超 u32 ⇒ INVALID_ARG。 */
typedef struct stfs_meta_compress_work_plan {
    uint32_t src_bytes;
    uint32_t data_bytes;
    uint32_t table_bytes;
    uint32_t scratch_bytes;
    uint32_t page_bytes;
    uint32_t lz4_bytes;
    uint32_t total_bytes;
    uint32_t reserved;
} stfs_meta_compress_work_plan_t;
stfs_status_t stfs_meta_compress_work_plan(uint64_t file_size, uint32_t chunk_pages,
                                           stfs_meta_compress_work_plan_t *out);

/* ── 压缩**待压作业队列表**（task-242 236d；进程级，无卷 handle — 与 used_bitmap / write_window 同类）──
 * 为什么需要：驱动 D39 worker 的 tick 要把真实「待压页数」喂 csg_tick 的 env.queue_pages（此前硬编码 0 ⇒
 *   打开 CompressJob 只会落 SKIP_NO_WORK），并在放行（RUN）后按 granted pages 消费。
 * 队列 = FIFO 作业条目（每条记 `pages` 页；深度上限 STFS_META_COMPRESS_QUEUE_DEPTH），返回值为「当前待压页数」
 * （合计超 u32 ⇒ 饱和到 0xFFFFFFFF）。串行调用语义（40 本层不加锁：驱动在 D39 worker 单线程调；测试串行调）。
 *   QUERY(0)   → 当前待压页数（只读）；
 *   PUSH(1)    → 入队 `pages` 页（pages==0 或队满 ⇒ 不进队，返回不变）；
 *   CONSUME(2) → FIFO 消费 `pages` 页（可跨条目、可部分扣；超过合计 ⇒ 清空）；
 *   RESET(3)   → 清空并返回清前待压页数；未知 op ⇒ 只回当前值（不改状态）。 */
#define STFS_META_COMPRESS_QUEUE_QUERY   0u
#define STFS_META_COMPRESS_QUEUE_PUSH    1u
#define STFS_META_COMPRESS_QUEUE_CONSUME 2u
#define STFS_META_COMPRESS_QUEUE_RESET   3u
#define STFS_META_COMPRESS_QUEUE_DEPTH   16u
uint32_t stfs_meta_compress_queue(uint32_t op, uint32_t pages);

/* ── 压缩**待压作业表**（task-253；带批准载荷；进程级，无卷 handle — 与 compress_queue 同族）──
 * 与 stfs_meta_compress_queue（页数账）的分工：页数账只记「有多少页值得压」（写成功按覆盖页数入账，
 *   无文件身份）；**本表记「谁被批准压、按什么参数压」**：每条 = {file_id, pages, K/门槛, 批准字段}。
 * 为什么存 file_id 而不是句柄：作业表活在进程级、跨句柄的关闭与复用 —— 40 的句柄是槽指针
 *   （handles.c：释放即 generation++ 但句柄值本身不变），槽可被下一个打开复用 ⇒ 用句柄做作业身份
 *   会把「旧文件的批准」执行到新文件上。文件身份用 file_id（属性记录 / 文件主体 subject.a，单调不复用）。
 * 执行面（驱动 D39 worker 在 csg 放行时 pop 队头调 stfs_meta_file_compress_handoff）：
 *   批准闸门 / 省簇门槛 / 工作区方案**全在 ㉔ 里**；本表只存取、不判批准（approved 等字段原样进原样出）。
 * FIFO 深度 STFS_META_COMPRESS_JOB_DEPTH（16）；出参 pending_pages = 队列当前待压页数合计（饱和 u32）。
 *   op=QUERY(0)：只读当前 pending_pages / count（其余出参字段不写）；返回 STFS_OK；
 *   op=PUSH(1) ：入 = 待入队条目（struct_size/reserved==0、file_id!=0、pages!=0 必填；批准字段原样存）；
 *                队满 ⇒ STFS_ERR_NO_SPACE（本条丢弃、状态不变）；成功 ⇒ 出参 = 入队后 pending_pages/count；
 *   op=POP(2)  ：出 = 队头条目（全部字段）+ 出队后 pending_pages/count；空队 ⇒ STFS_ERR_NOT_FOUND；
 *   op=RESET(3)：清空；出参 pending_pages = 清前合计、count = 0；返回 STFS_OK；
 *   未知 op ⇒ STFS_ERR_INVALID_ARG（不改状态）；job==NULL ⇒ STFS_ERR_INVALID_ARG；
 *   struct_size 不符 / reserved!=0 ⇒ STFS_ERR_STRUCT_SIZE_INVALID / STFS_ERR_INVALID_ARG。
 * 与页数账同样**不持久化**：挂载成功（含只读降级）由 stfs_meta_volume_open 清一次（ledger.c）。 */
#define STFS_META_COMPRESS_JOB_QUERY 0u
#define STFS_META_COMPRESS_JOB_PUSH  1u
#define STFS_META_COMPRESS_JOB_POP   2u
#define STFS_META_COMPRESS_JOB_RESET 3u
#define STFS_META_COMPRESS_JOB_DEPTH 16u
typedef struct stfs_meta_compress_job {
    uint64_t file_id;              /* 40 文件身份（= 属性 file_id / 文件主体 subject.a）；PUSH 必填、非 0 */
    uint64_t job_id;
    uint64_t approved_at_ms;
    uint32_t struct_size;          /* = sizeof(stfs_meta_compress_job_t)（64） */
    uint32_t pages;                /* 待压页数（4 KiB 逻辑页；= (size + 4095) >> 12）；PUSH 必填、非 0 */
    uint32_t chunk_pages;          /* K ∈ {1,2,4,8}; 0 ⇒ 4（执行时按 stfs_meta_compress_req_t 口径解释） */
    uint32_t min_saving_permille;  /* 0 ⇒ 250 */
    uint32_t approved;             /* 必须 = 1（批准字段原样存；闸门在 ㉔ 里唯一判定） */
    uint32_t approver_id;
    uint32_t record_crc32c;
    uint32_t pending_pages;        /* 出参：队列当前待压页数合计（饱和 u32） */
    uint32_t count;                /* 出参：队列条目数 */
    uint32_t reserved;             /* 必须 0 */
} stfs_meta_compress_job_t;
stfs_status_t stfs_meta_compress_job(uint32_t op, stfs_meta_compress_job_t *job);
stfs_status_t stfs_meta_file_compress_handoff(stfs_handle_t volume, stfs_handle_t file,
                                              const stfs_meta_compress_req_t *req,
                                              const stfs_meta_compress_io_t *io,
                                              stfs_meta_compress_result_t *out);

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
/*
 * ★task-227：map3（v4 压缩 chunk 表档）。
 *   first_blk = 0（数据区不在块链里，由 CKI4 表头 data_first_cluster/data_clusters 指）
 *   map_blk   = CKI4 表首簇（连续簇、字节紧排）
 *   block_count = chunk 数（≥1）
 *   读：file.c 的 map3 分支（file_cm_*）；写：stfs_meta_file_compress_handoff()；
 *   改写/截断（task-236a）：旧内容走 reader mode 4（整表校验 + 逐页解码的连续字节流），新布局照旧走块链/
 *   载荷内；提交成功后旧 data/table 段经 file_cm_release_old 释放。extent_query：见上（压缩页语义）；已是
 *   map3 再移交 ⇒ NOT_SUPPORTED。
 */
#define STFS_META_FILE_MAP_VERSION_CHUNK     3u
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
 * 为什么取 128（Lead 裁定 = 最小充分值，而非容器算术上限 337/336）：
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

/** 缓冲尺寸常量（当前测试侧使用）：段表缓冲项数上界（256 = 2 × 单个映射块的 128 段）。
 *  **不要**在调用方硬编码 128/256 ✗。 */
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
 * **为什么 pack 是"簇的上级单位"**：本仓代码里**没有**固定大小的上级单位 —— 簇（`payload_bytes`
 *   载荷）之上只有**变长 extent**（`70/stfs_block_alloc.h:215`），文件层的"块"**== 1 簇**
 *   （`file_block_cap()`）。故 B2 **新引入** `pack = 32 个连续簇 = 128 KiB`（人类已批），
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
STFS_STATIC_ASSERT(STFS_META_PACK_CLUSTERS == 32u, "pack 必须为 32 簇 = 128 KiB（人类已批）");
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
/* 写选项里的**不支持项一律如实拒**：`mode != 0`、`preallocate_bytes != 0` ⇒
 *   `STFS_ERR_NOT_SUPPORTED`，且**发生在任何写动作之前**（被拒时 `bytes_written == 0`、
 *   文件大小与分配都不变）。
 *
 * `sparse`（I4）沿革：
 *   · 2026-12-14：洞引擎不存在（位 26 不宣称、债务 D-5）⇒ `sparse != 0` 同样如实拒
 *     （旧行为是静默照常写零、照常分配簇 ⇒ 调用方以为生效了）。
 *   · **2026-12-15：洞引擎落地、位 26 宣称 ⇒ `sparse != 0` 被接受**：全零块不分配簇、
 *     在位置映射里记洞段（`first == STFS_CLUSTER_NONE`）、读出为 0、`alloc_bytes` 只算数据簇
 *     （见 FREEZE §D-5 清偿）。写入口的能力位检查**保留**：位一旦降回 0 立即变回
 *     `NOT_SUPPORTED`（不再静默写满簇）。
 *   用例 `test_write_sparse_holes()`；变异负对照 `test/build_variant.py nodetect`。 */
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
 * 按**主体**删除目录项（库层身份权威）：先走 **R9 反向指针直达父目录**（按 (FILE, a) 找主体行、
 * 跳过 DEAD，取 `parent_folder_id` ⇒ 定位父目录 ⇒ 只在该目录里按主体找条目），一次删除只碰
 * 目标自己的目录（O(1)，且**别人的坏链不影响本次删除**）；反向指针走不通（目录主体 / 行缺失 /
 * 父目录行不在）才退「根 + 主体表全部 FOLDER_LOG 行」兜底扫描（无 64/4096 上限、名字按 name_len
 * 全量比较不截断），且扫描时**别人的错不上浮**：非 OK 只记一笔继续，只有确认该候选就是目标父
 * 目录时才把错误当成本次删除的结论。
 * 跨目录 rename 后，旧 parent+旧名可能已被 replacement 占用 —— 本函数只删该 subject 当前所在
 * 条目，不会误删同名 replacement。`recursive`/`mark_only`/`affected*` 语义同
 * `stfs_meta_dir_remove`。
 *
 * 为什么主路径必须走反向指针（2026-12-14 实测）：旧实现把兜底扫描当主路径，对每个候选先走完整
 * 条链校验，并把任一候选的 CORRUPT 原样当成这次删除的结论 ⇒ 卷上任何一处目录链/块头异常都会让
 * 每一个按主体删除在真正看到目标条目前返回 -6（Windows Delete rc=0 但文件还在，
 * CleanupDelRc = -6）。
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
 *
 * **完整性契约（2026-12-15 起，#2 方案 A）**：默认路径**按链指针导航**（下一页 = 块头
 * `reserved0`），并校验 `next` 严格递增、指到的块必须存在 ⇒ 越界 / 回环 / 中途缺块一律
 * `STFS_ERR_CORRUPT`（不再把缺块当链尾、静默少看）。这与按名查找（`stfs_meta_dir_find_entry`
 * / `stfs_meta_path_resolve`）在同一条坏链上的结论一致。
 * 逐页续读（`cursor` 来自上一次调用）时只有「块首却缺块」会判 CORRUPT —— 块内偏移续读的
 * 越界/自造游标仍按旧口径回 `STFS_ERR_INVALID_ARG`（AC 钉住）。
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
#define STFS_META_DIR_VERSION_V2 2u   /* 2026-12-21：属性槽步长 256 B（attr v2）；旧读者按 version!=1 明确拒绝 */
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
/** 目录版本 → 属性槽步长（v1=152 / v2=256；未知 = 0）。 */
uint32_t stfs_meta_attr_stride_for_version(uint32_t dir_version);

/** 2026-12-21：按步长分配空闲属性槽（v1/v2 通用；槽头 0 = 空闲：v1 槽头=152、v2 槽头=256）。 */
stfs_status_t stfs_meta_attrs_area_alloc_s(const uint8_t *buf, uint32_t cap, uint32_t stride,
                                           uint32_t *out_slot);
stfs_status_t stfs_meta_dirhead_validate(const uint8_t *payload, uint32_t payload_cap,
                                        stfs_meta_dir_head_t *out);
/** ★2026-12-21（oldtix3 残③④）：目录块头 flags 字段（原恒 0、无校验）读写。
 *   根目录块 0 用它记「根属性记录存在」+ 属性槽号（STFS_META_DIR_FLAG_ROOT_ATTR）。 */
uint32_t stfs_meta_dirhead_flags(const uint8_t *payload);
void stfs_meta_dirhead_set_flags(uint8_t *payload, uint32_t flags);
/** ★2026-12-21（oldtix4）：改条目区/属性区容量（entry_bytes 与条目字节不动；attrs_off = 32 + entry_cap）。 */
void stfs_meta_dirhead_relayout(uint8_t *payload, uint32_t entry_cap, uint32_t attrs_cap);
/** 2026-12-21：v1 目录头/槽区 → v2（256 B 槽步长）重编码（纯函数；支持 dst==src 原地升级）。 */
stfs_status_t stfs_meta_dirhead_upgrade_v2(const uint8_t *src, uint32_t src_len,
                                          uint8_t *dst, uint32_t dst_len,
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

/* === 2026-12-21 属性并集（docs/ATTR-UNION-DESIGN-2026-12-21.md）：属性记录 v2（256 B） ===
 * 线格式：前 152 B 的字段偏移与 v1 完全一致，但 buf[0..3] = 256（旧代码按 !=152 明确拒绝，不误读）；
 *   尾 104 B：attr_ver/flags + POSIX mode/uid/gid + special_bits + SD/ref + xattr/ref + sec_flags。
 * 盘上 v2 槽步长/目录头 v2 迁移见后续 commit；本段先落 编解码 + 双向同步（Win attrs ↔ POSIX）。 */
#define STFS_META_ATTR_REC_V2_BYTES 256u
#define STFS_META_ATTR_V2_VERSION   2u
/* 盘上属性槽 class_ 的实现约定（README F7）：0=文件 / 1=目录；不是 STFS_FILECLASS_* 枚举
 *（STFS_FILECLASS_REGULAR=1/DIRECTORY=5 仅 90 程序分类用）。属性 v2 的目录派生按此约定。 */
#define STFS_META_ATTR_CLASS_FILE   0u
#define STFS_META_ATTR_CLASS_DIR    1u

/* Windows FILE_ATTRIBUTE_*（盘上并集位；与 Win 同值） */
#define STFS_META_WIN_ATTR_READONLY        0x0001u
#define STFS_META_WIN_ATTR_HIDDEN          0x0002u
#define STFS_META_WIN_ATTR_SYSTEM          0x0004u
#define STFS_META_WIN_ATTR_DIRECTORY       0x0010u
#define STFS_META_WIN_ATTR_ARCHIVE         0x0020u
#define STFS_META_WIN_ATTR_NORMAL          0x0080u
#define STFS_META_WIN_ATTR_TEMPORARY       0x0100u
#define STFS_META_WIN_ATTR_SPARSE          0x0200u
#define STFS_META_WIN_ATTR_REPARSE_POINT   0x0400u
#define STFS_META_WIN_ATTR_COMPRESSED      0x0800u
#define STFS_META_WIN_ATTR_OFFLINE         0x1000u
#define STFS_META_WIN_ATTR_NOT_INDEXED     0x2000u
#define STFS_META_WIN_ATTR_ENCRYPTED       0x4000u
/** 可跨侧同步的特殊位（POSIX 无原生位 → special_bits + user.stfs.* xattr）。 */
#define STFS_META_ATTR_SPECIAL_MASK (STFS_META_WIN_ATTR_HIDDEN | STFS_META_WIN_ATTR_SYSTEM | \
                                     STFS_META_WIN_ATTR_ARCHIVE | STFS_META_WIN_ATTR_TEMPORARY | \
                                     STFS_META_WIN_ATTR_OFFLINE | STFS_META_WIN_ATTR_NOT_INDEXED)
/** 无底层数据特性 ⇒ 置位必拒（NOT_SUPPORTED），绝不假装成功。 */
#define STFS_META_ATTR_UNSUPPORTED_MASK (STFS_META_WIN_ATTR_REPARSE_POINT | \
                                         STFS_META_WIN_ATTR_COMPRESSED | STFS_META_WIN_ATTR_ENCRYPTED)

typedef struct stfs_meta_attr_v2 {
    stfs_file_attrs_t v1;            /* 152 B 旧字段（v1.struct_size == 152） */
    uint32_t attr_ver;               /* = 2 */
    uint32_t attr_flags;             /* 存在位/同步标志（保留给后续 xattr/SD 实现） */
    uint32_t posix_mode;             /* 07777：rwx + setuid/setgid/sticky（类型由 class_ 导出） */
    uint32_t uid;
    uint32_t gid;
    uint32_t special_bits;           /* STFS_META_ATTR_SPECIAL_MASK 位（与 ntfs_attrs 同步） */
    uint64_t sd_cluster;             /* 安全描述符 blob 引用（0 = 默认/未设） */
    uint32_t sd_bytes;
    uint32_t sd_crc32c;
    uint64_t xattr_cluster;          /* xattr/ACL blob 引用（0 = 空） */
    uint32_t xattr_bytes;
    uint32_t xattr_crc32c;
    uint32_t sec_flags;              /* 继承/显式标志 */
    uint32_t reserved0;
    uint8_t  reserved[40];           /* 对齐/未来（总 256 B） */
} STFS_ALIGN8 stfs_meta_attr_v2_t;
STFS_STATIC_ASSERT(sizeof(stfs_meta_attr_v2_t) == 256u, "属性记录 v2 必须 256 B");

stfs_status_t stfs_meta_attr_v2_from_v1(const stfs_file_attrs_t *v1, stfs_meta_attr_v2_t *out);
uint32_t stfs_meta_attr_v2_encode(uint8_t *buf, uint32_t buf_len, const stfs_meta_attr_v2_t *a);
stfs_status_t stfs_meta_attr_v2_decode(const uint8_t *buf, uint32_t buf_len,
                                       stfs_meta_attr_v2_t *out);
/** Win attrs 侧写（FileBasicInformation 语义：全量替换）；拒位/不一致返回明确错误。 */
stfs_status_t stfs_meta_attr_v2_set_ntfs(stfs_meta_attr_v2_t *a, uint32_t ntfs_attrs);
/** POSIX 侧写：mode（只收 07777）→ 同步 READONLY；special_bits 写 → 同步 Win 位。 */
stfs_status_t stfs_meta_attr_v2_set_mode(stfs_meta_attr_v2_t *a, uint32_t mode);
stfs_status_t stfs_meta_attr_v2_set_owner(stfs_meta_attr_v2_t *a, uint32_t uid, uint32_t gid);
stfs_status_t stfs_meta_attr_v2_set_special(stfs_meta_attr_v2_t *a, uint32_t special_bits);
/** 由 POSIX/special/derived 重算 Win 侧已知位（保留未知位）。 */
stfs_status_t stfs_meta_attr_v2_sync_to_win(stfs_meta_attr_v2_t *a);
/** 一致性校验（双向互洽：READONLY↔写位、special↔Win 特殊位、DIRECTORY↔class）。 */
stfs_status_t stfs_meta_attr_v2_validate(const stfs_meta_attr_v2_t *a);
/** 读槽（v1 或 v2 记录均转到 out_v2；旧记录按默认值补 v2 字段）；out_v1/out_v2 均可空（至少一）。 */
stfs_status_t stfs_meta_attrs_area_get_v2(const uint8_t *buf, uint32_t cap, uint32_t stride,
                                          uint32_t slot, stfs_file_attrs_t *out_v1,
                                          stfs_meta_attr_v2_t *out_v2);
/** 写 v2 记录槽（要求 stride == 256；stride=152 的旧目录须先升级目录头/槽区，不在此函数里伪造）。 */
stfs_status_t stfs_meta_attrs_area_put_v2(uint8_t *buf, uint32_t cap, uint32_t stride,
                                          uint32_t slot, const stfs_meta_attr_v2_t *a);

/* 2026-12-21：v1/v2 目录头通用的属性槽操作（dir/file 存量调用点用；stride=152/256）。
 *   get_any：读 v1 或 v2（v1 记录默认补齐 v2 字段后返回 v1 视图）；
 *   put_v1_any：写 v1 字段；v2 目录上保留 tail（mode/uid/gid/xattr/SD），ntfs_attrs 走 set_ntfs 同步；
 *   clear_any：按 stride 清零一个槽；empty 判定仍为槽头 0。 */
stfs_status_t stfs_meta_attrs_area_alloc_any(const uint8_t *buf, uint32_t cap, uint32_t stride,
                                            uint32_t *out_slot);
stfs_status_t stfs_meta_attrs_area_get_any(const uint8_t *buf, uint32_t cap, uint32_t stride,
                                          uint32_t slot, stfs_file_attrs_t *out);
stfs_status_t stfs_meta_attrs_area_put_v1_any(uint8_t *buf, uint32_t cap, uint32_t stride,
                                             uint32_t slot, const stfs_file_attrs_t *a);
void stfs_meta_attrs_area_clear_any(uint8_t *buf, uint32_t cap, uint32_t stride, uint32_t slot);

/* 2026-12-21：属性 v2 读写（文件/目录句柄均可；目录属性落在父目录属性槽）。
 *   get：v1 旧记录按默认补齐（mode 0644/0755、uid/gid 0）。
 *   set：整条记录写回（subject/class 必须与句柄一致）；父目录块若为 v1 先惰性升级 v2（同事务），
 *        升级容量不足如实 NO_SPACE；v2 记录校验失败原样上抛。 */
stfs_status_t stfs_meta_attr_v2_get(stfs_handle_t volume, stfs_handle_t handle,
                                    stfs_meta_attr_v2_t *out);
stfs_status_t stfs_meta_attr_v2_set(stfs_handle_t volume, stfs_handle_t handle,
                                    const stfs_meta_attr_v2_t *attr,
                                    stfs_subject_t *affected, uint32_t *affected_count);

/* ★2026-12-21（oldtix3 残③④）：卷根目录属性（根没有父条目/没有盘上属性槽 ⇒ 原恒 0 + 写回 INVALID_HANDLE）。
 *   落点：根目录块 0 的属性区一个普通槽（复用现有槽位布局，不改任何格式版本/魔数）；
 *   块头 flags bit31 = 存在、bits[0..15] = 槽号；旧卷 flags==0 ⇒ 无记录 ⇒ get 按
 *   「根与卷同生」以卷创建时间 created_ns 合成三时间（不再恒 0）。
 *   set：分配槽（与根的子项共用 4 槽预算，满 ⇒ NO_SPACE 如实）→写属性记录→改 flags →
 *   目录块 0 同一事务提交（CoW）。v1 块只在 v2 字段均为默认时写 v1 记录，否则如实 NOT_SUPPORTED。 */
#define STFS_META_DIR_FLAG_ROOT_ATTR       0x80000000u
#define STFS_META_DIR_FLAG_ROOT_SLOT_MASK  0x0000FFFFu
/* B1.2 F+（2026-12-21 16:05）：目录子树在 Shell 回收站命名空间（`$Recycle.Bin` 根及后代）内。
 *   目录块头 flags（bit16，避开 root 低 16 槽位与 bit31；同一目录链所有块都带）：
 *   · 删除时看**父目录所在块**的该位 ⇒ 绕过 B1.1 7 天软保留（RECYCLE/soft-free），直接
 *     TOMB 真删（与 root `$RECYCLE.BIN` 强制 TOMB 同口径）；
 *   · 建目录继承父位；名为 `$RECYCLE.BIN`（任意层）置位；ensure_room 新块复制该位；
 *   · 目录 rename 跨进/跨出（父 flags 变或改名进出 `$RECYCLE.BIN`）⇒ 递归设/清子树。
 *   限制：升级前盘上已有的 `$Recycle.Bin` 子树无该位（根 bin 删除本身已由名字强制 TOMB；
 *   Shell 重建 bin 后新树带位生效）。 */
#define STFS_META_DIR_FLAG_NO_SOFT_RETAIN  0x00010000u
stfs_status_t stfs_meta_root_attr_get(stfs_handle_t volume, stfs_meta_attr_v2_t *out);
stfs_status_t stfs_meta_root_attr_set(stfs_handle_t volume, const stfs_meta_attr_v2_t *attr);

/* === 2026-12-21 属性并集 v2 · B 段：SD / POSIX ACL / user.* xattr 的 blob 落盘通道 ===
 * 盘上形态：独立元数据对象（kind = STFS_META_OBJ_ATTR_BLOB），载荷 = 原始 blob 字节；
 * 属性记录 v2 存引用 {cluster, bytes, crc32c}（crc 覆盖 blob 载荷）。引用归该属性槽一份：
 * 替换/清除/删除时旧 blob 由本层回收（快照/批守卫下只记 orphan_clusters，不提前放）；
 * 读取校验对象头（kind/payload_len/cluster_count）+ 载荷 CRC ⇒ 坏数据如实 CORRUPT。
 * 设计（docs/ATTR-UNION-DESIGN-2026-12-21.md §2）：SD 主存（owner/group/DACL/SACL 的
 * self-relative 描述符）与 xattr 链（system.posix_acl_access / user.* / system.stfs.*）各一条。 */
#define STFS_META_ATTR_BLOB_SD       0u  /* sd_cluster / sd_bytes / sd_crc32c */
#define STFS_META_ATTR_BLOB_XATTR    1u  /* xattr_cluster / xattr_bytes / xattr_crc32c */
#define STFS_META_ATTR_BLOB_MAX_BYTES 32768u /* 单 blob 上限（32 KiB；超限如实 NO_SPACE，不截断） */
/** attr_flags 存在位（与引用严格等价：置位 ⇔ 对应 cluster != 0；validate 核对）。 */
#define STFS_META_ATTR_FLAG_HAS_POSIX 0x1u
#define STFS_META_ATTR_FLAG_HAS_SD    0x2u
#define STFS_META_ATTR_FLAG_HAS_XATTR 0x4u
#define STFS_META_ATTR_FLAG_MASK      (STFS_META_ATTR_FLAG_HAS_POSIX | STFS_META_ATTR_FLAG_HAS_SD | \
                                       STFS_META_ATTR_FLAG_HAS_XATTR)
/** sec_flags：创建期继承标志（与公开 STFS_ATTR_SEC_* 同值；只做创建时继承，不改父后的回溯传播）。 */
#define STFS_META_ATTR_SEC_INHERIT_SD    0x1u
#define STFS_META_ATTR_SEC_INHERIT_XATTR 0x2u
#define STFS_META_ATTR_SEC_MASK          (STFS_META_ATTR_SEC_INHERIT_SD | \
                                          STFS_META_ATTR_SEC_INHERIT_XATTR)

/** 属性记录 v2 的 blob 引用存取（纯函数；which = STFS_META_ATTR_BLOB_SD / XATTR）。
 *  put_ref 同步 attr_flags 的 HAS_SD/HAS_XATTR 位（cluster==0 清位）。 */
void stfs_meta_attr_v2_blob_get_ref(const stfs_meta_attr_v2_t *a, uint32_t which,
                                    stfs_cluster_t *out_cluster, uint32_t *out_bytes,
                                    uint32_t *out_crc);
stfs_status_t stfs_meta_attr_v2_blob_put_ref(stfs_meta_attr_v2_t *a, uint32_t which,
                                             stfs_cluster_t cluster, uint32_t bytes,
                                             uint32_t crc);
/** 属性 blob 读/写（文件+目录句柄；目录属性落父目录属性槽）。
 *  get：无 blob ⇒ NOT_FOUND（*out_len=0）；cap 不足（含 buf==NULL）⇒ BUFFER_TOO_SMALL 且
 *       *out_len=需要字节；对象头/载荷 CRC 不符 ⇒ CORRUPT（不返回半截数据）。
 *  set：len==0 清除（data 忽略；data==NULL 且 len!=0 ⇒ INVALID_ARG）；len>MAX ⇒ NO_SPACE；
 *       父目录块 v1 先惰性升级 v2（空间不足 NO_SPACE）；blob 对象先落盘、记录同事务提交；
 *       提交成功后回收旧 blob（快照/批守卫下记 orphan_clusters，不提前放）。 */
stfs_status_t stfs_meta_attr_blob_get(stfs_handle_t volume, stfs_handle_t handle, uint32_t which,
                                      uint8_t *buf, uint32_t cap, uint32_t *out_len);
stfs_status_t stfs_meta_attr_blob_set(stfs_handle_t volume, stfs_handle_t handle, uint32_t which,
                                      const uint8_t *data, uint32_t len,
                                      stfs_subject_t *affected, uint32_t *affected_count);

/* === 2026-12-21（F+ 路）：安全描述符（SD）校验 / 默认+继承生成 / 创建后指派 ==========
 * 这组实现只做「结构 + 默认/继承 DACL」，不执行访问检查（语义执行留给宿主）。 */
/** self-relative SECURITY_DESCRIPTOR 结构校验（rev=1 / SELF_RELATIVE / 偏移界内 / SID / DACL 链）；
 *  非法 ⇒ INVALID_ARG（调用方给的坏 SD 不当盘上 CORRUPT）。 */
stfs_status_t stfs_meta_sd_validate(const uint8_t *sd, uint32_t sd_len);
/** 纯函数：生成子项 SD（self-relative）：
 *   owner = owner_sid → 父 SD owner → BUILTIN\Administrators；
 *   group = group_sid → 父 SD group → 省略；
 *   DACL：父有 DACL ⇒ 取适用继承 ACE（文件 OI / 目录 CI），按简化规则改标志后按序复制；
 *         无适用 ACE ⇒ 空 DACL；父无 SD 或父无 DACL ⇒ 模板 owner/SYSTEM/Administrators Full +
 *         Users Read&Execute（目录 ACE 带 OI|CI）。父 SD 坏结构 ⇒ CORRUPT；
 *         cap 不足 ⇒ BUFFER_TOO_SMALL（*out_len=需要的总字节）。 */
stfs_status_t stfs_meta_sd_default_build(const uint8_t *parent_sd, uint32_t parent_sd_len,
                                         const uint8_t *owner_sid, uint32_t owner_sid_len,
                                         const uint8_t *group_sid, uint32_t group_sid_len,
                                         uint32_t is_dir, uint8_t *out, uint32_t cap,
                                         uint32_t *out_len);
/** 创建后指派 SD（对象须已有属性槽/父关系：新建句柄即可）：
 *   explicit_sd 非空 ⇒ 校验后原样存为 SD blob（≤32768 B；坏 SD ⇒ INVALID_ARG 不改对象）；
 *   否则按父 SD（parent 句柄；INVALID=按对象父关系推；根=卷句柄读根属性）生成默认/继承 SD 并落盘；
 *   is_dir 必须与句柄槽类型一致（否则 INVALID_ARG）。只读卷 ⇒ MEDIA_WRITE_PROTECTED/READ_ONLY。 */
stfs_status_t stfs_meta_attr_sd_assign(stfs_handle_t volume, stfs_handle_t handle,
                                       const uint8_t *explicit_sd, uint32_t explicit_len,
                                       const uint8_t *owner_sid, uint32_t owner_sid_len,
                                       const uint8_t *group_sid, uint32_t group_sid_len,
                                       uint32_t is_dir, stfs_handle_t parent);

/* === 2026-12-21 属性并集 v2 · ② 创建时继承/umask/idmap =========================
 * 每卷内存态 create profile（不落盘）：新文件 mode = 0666 & ~umask（默认 0644）、
 * 新目录 mode = 0777 & ~umask（默认 0755）、uid/gid = 创建者数字 id（由调用方/idmap 给出，
 * 本层不猜映射）、special_bits 并入新记录。父目录 v2 记录的 sec_flags 继承给新子项；
 * 父 sec_flags 带 INHERIT_SD / INHERIT_XATTR 且父 blob 存在时，把父 blob 内容**复制**成
 * 子项自己的新 blob 对象（不复用父簇；整份复制，不做 ACE 级过滤）。**只做创建时继承，
 * 不改父目录后的回溯传播**。只有 profile 显式设置、父有 sec_flags 或父块已是 v2 时才写
 * v2 记录（升级父块同 attr_v2_set：容量不足如实 NO_SPACE）；否则维持 v1 记录（读侧合成
 * 默认 0644/0755/user 0/group 0，与默认 profile 逐值相同）。 */
#define STFS_META_CREATE_UMASK_DEFAULT 0022u
#define STFS_META_CREATE_PROFILE_SET   0x1u
typedef struct stfs_meta_create_profile {
    uint32_t struct_size;
    uint32_t umask;        /* 0777 位 */
    uint32_t uid;
    uint32_t gid;
    uint32_t special_bits; /* STFS_META_ATTR_SPECIAL_MASK 子集 */
    uint32_t flags;        /* STFS_META_CREATE_PROFILE_SET（flags=0 清除 profile，回到默认） */
} STFS_ALIGN8 stfs_meta_create_profile_t;
stfs_status_t stfs_meta_create_profile_set(stfs_handle_t volume, const stfs_meta_create_profile_t *p);
stfs_status_t stfs_meta_create_profile_get(stfs_handle_t volume, stfs_meta_create_profile_t *out);
/* 纯函数：把创建模板应用到 v1 记录 → v2（mode/uid/gid/special + 父继承 sec_flags）。 */
stfs_status_t stfs_meta_attr_v2_create_defaults(stfs_meta_attr_v2_t *out, const stfs_file_attrs_t *v1,
                                                uint32_t is_dir, uint32_t umask, uint32_t uid,
                                                uint32_t gid, uint32_t special_bits,
                                                uint32_t parent_sec_flags);
/** 创建时模板/继承的中间态（栈上小型；blob 簇只在创建提交成功后归子项，失败由 discard 还簇）。 */
typedef struct stfs_meta_create_ctx {
    uint32_t umask, uid, gid, special, profile_set;
    uint32_t parent_sec, create_special;
    stfs_cluster_t sd_cluster, xa_cluster;
    uint32_t sd_bytes, sd_crc, xa_bytes, xa_crc;
} STFS_ALIGN8 stfs_meta_create_ctx_t;
/** 准备（读父 v2 记录 + 复制可继承 blob；keep_block != NULL 时保存/恢复该父块缓冲，因为
 *  内部用 obj_scratch 读父记录/父 blob）。失败即自行还掉已建 blob。 */
stfs_status_t stfs_meta_create_prepare(stfs_handle_t volume, stfs_handle_t parent,
                                       uint32_t create_special_bits,
                                       uint8_t *keep_block, uint32_t keep_len,
                                       stfs_meta_create_ctx_t *c);
/** 带创建请求特殊位（Win CREATE FileAttributes）的目录创建；旧 dir_create 等价 special=0。 */
stfs_status_t stfs_meta_dir_create_special(stfs_handle_t volume, stfs_handle_t parent,
                                           const char *name, uint32_t program_folder_set,
                                           uint32_t program_folder, uint32_t create_special_bits,
                                           stfs_handle_t *out_handle, stfs_file_attrs_t *out_attrs);

/* --- E2（§5.11 草案）目录名字条目：编解码 + 折叠/哈希 -------------------------
 * 盘上布局（修正草案里的算术错误：头不是 32 B）：
 *   name_len(2) + flags(2) + name_hash(4) + object_cluster(8) + attrs_slot(4) = 20
 *   + stfs_subject_t(40) = **60 B 头**，其后为名字字节（UTF-8，无 NUL），整体 4 字节对齐。
 *   B7：object_cluster 由 u32 宽化为 u64（地址域）⇒ 头部 56→60 B，见 40/FREEZE.md 追加节。
 * 大小写折叠**只用于比较与哈希**，不改变存储的原始字节（AC-40 已要求"保留名不分大小写"）。
 * 折叠（D5，2026-12-31）：Unicode 15.0.0 Simple Case Folding（CaseFolding.txt C+S 1:1，1454 条，
 * 见 names_casefold_table.h）；非 UTF-8 字节串回退旧 ASCII A-Z 折叠。盘上 name_hash 仍是旧
 * ASCII-fold FNV-1a（旧卷哈希不变）；内存目录索引用 fold hash（纯 ASCII 与旧哈希同值）。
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
 * 2026-12-30（#20 honest 口径）：软宽限删除已在删除时刻把文件对象交还分配器、主体行置
 * DEAD/清对象指针（条目只剩名字/属性槽记录），数据不可恢复 ⇒ `undelete` 对宽限内条目
 * 如实返回 `STFS_ERR_NOT_SUPPORTED`（不改条目、不假装恢复；宽限外/不存在仍 NOT_FOUND）；
 * `purge` = 真正走 `TOMB`。
 */
#define STFS_META_DIRENT_FLAG_RECYCLE 0x0008u   /* 回收站：名字仍在，可恢复 */
/** 整树删除标记（裁定 1，2026-11-12）：**子树已被标记删除、等待空闲向下渗透**。
 * 语义：名字/主体/属性槽全保留（渗透要靠它们往下走），但对**所有活查询不可见**
 * （与 TOMB/RECYCLE 同一张过滤掩码）⇒ 一次条目写入就让整棵子树从命名空间消失。
 * 与 RECYCLE 的区别：RECYCLE 可恢复、只藏一个条目；TREE 藏**整棵子树**且不可恢复。 */
#define STFS_META_DIRENT_FLAG_TREE    0x0010u
/** B1.2 视图 IN_VIEW 标记（bit 5，2026-12-21 接口骨架；实现前不写入任何盘上条目）：
 * 与 RECYCLE 的区别：RECYCLE = 真删后软保留托管（簇已进 soft 池、行 DEAD）；VIEW = 条目在
 * 回收站视图里、数据可读可还原（簇仍保留）。隐藏掩码须同时覆盖 RECYCLE/VIEW；清空 =
 * VIEW -> RECYCLE（B1.1 软删路径）-> sweep。 */
#define STFS_META_DIRENT_FLAG_VIEW    0x0020u

/* ==========================================================================
 * B4-②：回收站语义（人类裁定 2026-10-22）
 *
 * 「回收站语义默认开启、30 天默认宽限（参数可调、0=立即回收），期满或手动清空才（旧口径 2026-10-22，被 2026-12-21 软宽限取代）
 *   真正落盘回收。」
 *
 * 参数怎么给：`struct_size == 0` 的配置 = **默认值**（开启 + 7 天软保留）——与
 * `cooling_gate` / `pack_scratch` 同一条"全 0 = 没给 ⇒ 用默认"的既有纪律；
 * 想表达"0 = 立即回收"就必须显式填 `struct_size` 且 `grace_seconds = 0`
 * （否则"没给"与"立即"无法区分，那才会变成静默口径）。
 * ========================================================================== */
#define STFS_META_RECYCLE_DEFAULT_GRACE_SECONDS UINT64_C(604800)  /* 7 天（2026-12-21 软保留；旧 30 天已取代） */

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
    uint64_t clusters_released;   /* **实际放出**的簇数（真交给分配器；没冷透的不计，见 A4） */
} STFS_ALIGN8 stfs_meta_recycle_result_t;

typedef struct stfs_meta_dirent {
    uint16_t       name_len;       /* 0 = 墓碑/空洞 */
    uint16_t       flags;          /* STFS_META_DIRENT_FLAG_* */
    uint32_t       name_hash;      /* 落盘哈希：ASCII A-Z 折叠 + 原始字节 FNV-1a 32（D5 保持旧算法以兼容旧卷；查找以折叠比较为权威） */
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


/** 落盘 name_hash 的哈希（ASCII A-Z 折叠 + 原始字节 FNV-1a 32；D5 起保持旧算法以兼容旧卷）。 */
uint32_t stfs_meta_name_hash(const char *name);
/** 名字折叠比较（1 = 相同）。D5：Unicode 15.0.0 Simple Case Folding（C+S 1:1 码点映射）；
 *  合法 UTF-8 按码点比较（折叠可改变字节长度）；非 UTF-8 回退逐字节 ASCII 折叠；ß≠ss（simple）。 */
uint32_t stfs_meta_name_fold_eq(const char *a, const char *b);

/* --- 名字闸门的**公开查询面**（件187，2026-12-16）：规则只有一份，谁来问都问这里 ----
 *
 * 为什么公开：Windows 适配层（A0）与驱动都要回答「这个名字能不能用」，而**规则只能有一份**
 *   —— 40 的 `ledger.c` 里一张禁用字符表（`k_np_illegal`）+ 一张保留设备名表（`k_np_reserved`）。
 *   适配层自己再抄一张清单 = 两张表迟早漂移（**已经漂过**：A0 那份 22 条里少了 `$MFT`）。
 *   所以本块是那张表的**唯一对外查询口**：调用方只交名字字节，不自己维护清单。
 *
 * 边界（谁管什么，别糊在一起）：
 *   · **路径 → 叶名**（分隔符归一、尾斜杠、WTF-8/UTF-16 转换）= 适配层的事（A0 `path_win.c`）；
 *   · **叶名 → 合法/不合法 + 为什么** = 本库的事（本块）。
 *
 * 拒绝码固定 `STFS_ERR_NAME_INVALID`（**不新增公开错误码**，`fs-api-design` 零改动）；
 *   `out_reason` 给**原因**分类（可为 NULL）——调用方要分「是不是保留名」就只看原因码，
 *   不要自己去比字符串。
 */
typedef enum stfs_meta_name_reason {
    STFS_META_NAME_OK = 0,          /* 通过 */
    STFS_META_NAME_EMPTY,           /* 空名 */
    STFS_META_NAME_TOO_LONG,        /* 放不进定长字段（含 NUL） */
    STFS_META_NAME_ILLEGAL_CHAR,    /* 禁用字符（`:` `*` `?` `"` `<` `>` `|`）或控制字符 0x01-0x1F */
    STFS_META_NAME_TRAILING_DOT,    /* 结尾点（Windows 会静默吃掉） */
    STFS_META_NAME_TRAILING_SPACE,  /* 结尾空格（Windows 会静默吃掉） */
    STFS_META_NAME_RESERVED_DEVICE, /* 保留设备名（CON/PRN/AUX/NUL/COM1-9/LPT1-9/$MFT） */
    STFS_META_NAME_RESERVED_RECYCLE_VIEW /* B1.2 回收站视图保留名（跨系统；拒绝码 = STFS_ERR_ACCESS_DENIED） */
} stfs_meta_name_reason_t;

/* 策略族（位掩码）：一个族一位 ⇒ 加族不必动既有取值。`STFS_META_NAME_POLICY_WINDOWS`
 * 是**默认**（= 五族全开）。传 `NULL` 策略 = 默认；显式清位 = 放宽（测试/嵌入场景用）。 */
#define STFS_META_NAME_POLICY_NONE          0x00000000u
#define STFS_META_NAME_POLICY_ILLEGAL_CHARS 0x00000001u  /* `: * ? " < > |` + extra_illegal */
#define STFS_META_NAME_POLICY_CONTROL_CHARS 0x00000002u  /* 0x01-0x1F */
#define STFS_META_NAME_POLICY_TRAILING      0x00000004u  /* 结尾点 / 结尾空格 */
#define STFS_META_NAME_POLICY_RESERVED      0x00000008u  /* 保留设备名 */
/* B1.2（2026-12-21）：**跨系统回收站视图保留名** —— 一份盘上回收站按 OS 映射为
 *   Win `$RECYCLE.BIN` / Linux XDG Trash 视图（`.Trash` / `.Trash-<uid>` / `.Trash/<uid>`、
 *   `files/`、`info/`、`.trashinfo`）；这些名字由视图层占用，用户建同名/改名为其名 ⇒ **直接拒**。
 *   **闸门范围（2026-12-21 12:00 lead 裁定）**：只拦「新建 / 改到该名」——`dir_create`、
 *   `file_open`(CREATE)、`dir_link`、`dir_rename` 的**目的名**；**删除（dir_remove / tree_delete）与
 *   改名离开（源名）放行**（老卷上遗留的 `.Trash` 等能清掉/挪走；`file_open` 非 CREATE 只查历史规则）。
 *   **F+ 裁定（2026-12-21 15:05，path F 落地 / V 暂缓）**：`$RECYCLE.BIN` **已放行**（任何层；
 *   Shell 自建自管 `$Recycle.Bin` 需要它）；当前仍拒的只剩下方 `.Trash*` 与卷根三族。
 *   判定（ASCII 大小写不敏感；本 FS 目录名折叠比较，`.trash` 与 `.Trash` 是同一个名字）：
 *     · 任意层：`.Trash`、`.Trash-<十进制数字>`；
 *     · 只在卷根直属（at_volume_root=1）：`$I*`、`$R*`、`.trashinfo`。
 *   拒绝码 = `STFS_ERR_ACCESS_DENIED`（不是 NAME_INVALID——名字合法但被保留；也不是
 *   OBJECT_NAME_COLLISION——那会被当重试/改名；见 docs/B1.2-VIEW-RESERVED-2026-12-21.md §1）。 */
#define STFS_META_NAME_POLICY_RECYCLE_VIEW  0x00000010u  /* 回收站视图保留名（跨系统） */
#define STFS_META_NAME_POLICY_WINDOWS                                                  \
    (STFS_META_NAME_POLICY_ILLEGAL_CHARS | STFS_META_NAME_POLICY_CONTROL_CHARS |       \
     STFS_META_NAME_POLICY_TRAILING | STFS_META_NAME_POLICY_RESERVED |                 \
     STFS_META_NAME_POLICY_RECYCLE_VIEW)
/** `struct_size` 必须至少覆盖 `struct_size` + `flags` 两个字段。 */
#define STFS_META_NAME_POLICY_MIN_BYTES 8u

typedef struct stfs_meta_name_policy {
    uint32_t    struct_size;   /* = sizeof(stfs_meta_name_policy_t)（加性 ABI） */
    uint32_t    flags;         /* STFS_META_NAME_POLICY_* 位掩码；0 = 只留长度/UTF-8 底线 */
    const char *extra_illegal; /* 追加禁用**字节**串（NUL 结尾）；NULL = 无。仅 struct_size 覆盖时读取 */
} stfs_meta_name_policy_t;

/**
 * 名字校验（定长 UTF-8 字段；长度、空名、保留名、**禁用字符族**、回收站视图保留名）+ **原因分类**。
 *
 * `policy == NULL` ⇒ 默认策略（Windows 全开）；`out_reason` 可为 NULL。
 * **两个拒绝码，按「为什么」分**：
 *   · 名字内容不合法（空/过长/禁用字符/结尾点空格/保留设备名）⇒ `STFS_ERR_NAME_INVALID`；
 *   · 命中**回收站视图保留名**（`STFS_META_NAME_POLICY_RECYCLE_VIEW`，B1.2）⇒ `STFS_ERR_ACCESS_DENIED`
 *     （名字本身合法，但被视图保留；`out_reason = STFS_META_NAME_RESERVED_RECYCLE_VIEW`）。
 *     Windows 驱动映射：`-60 → STATUS_ACCESS_DENIED`；Linux 侧 = `-EACCES`。
 * `INVALID_ARG`（空指针 / 策略版本字段不足）时 `out_reason` **不被改写** —— 那不是名字内容问题。
 *
 * 本入口 `stfs_meta_check_name_ex` 视同**非卷根**（at_volume_root=0）⇒ 只拒「任意层」的保留名
 * （`.Trash` / `.Trash-<uid>`）；卷根直属才保留的 `$I*` / `$R*` / `.trashinfo`
 * 需要用 `stfs_meta_check_name_at(..., at_volume_root=1, ...)`（建名入口已按父目录位置传）。
 *
 * 「以后加字符只改一处」：加字符 = 改 `40-元数据引擎/ledger.c` 的 `k_np_illegal` 一行
 *   （或调用方传 `extra_illegal`）；`verify/check_name_policy_single_source.py` 机械保证
 *   全仓不再出现第二张字面量表。
 */
stfs_status_t stfs_meta_check_name_ex(const char *name, uint32_t max_bytes,
                                      const stfs_meta_name_policy_t *policy,
                                      stfs_meta_name_reason_t *out_reason);

/**
 * 同 `stfs_meta_check_name_ex`，但带**位置**：`at_volume_root != 0` 表示这个名字要落成卷根
 * 的直属条目（file/dir 的建名入口按父目录位置传；snapshot/subvol 名走非卷根）。
 * 只影响「仅卷根保留」的三类（`$I*` / `$R*` / `.trashinfo`）；任意层保留的三类与内容规则不变。
 * 见 `docs/B1.2-VIEW-RESERVED-2026-12-21.md` §1。
 */
stfs_status_t stfs_meta_check_name_at(const char *name, uint32_t max_bytes,
                                      const stfs_meta_name_policy_t *policy,
                                      uint32_t at_volume_root,
                                      stfs_meta_name_reason_t *out_reason);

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
    /* task-11 L2a：创建时由 open options 的 image_hash 携带（32 位哈希；0=匿名镜像槽）。 */
    uint32_t        image_hash;
    uint32_t        reserved_img;
} STFS_ALIGN8 stfs_meta_handle_slot_t;




/**
 * R-b：**提交点事实**（40 → 50 日志桥的入参；只读 POD）。
 *
 * 为什么要有它：`stfs_meta_edit_commit()` 是全包**唯一**的元数据落盘路径（cow.c §0），
 * 而日志的归属层语义（"这条记录是什么意图"）**只能由 40 解释**（journal.h §3c：50 只认结构）。
 * 故 40 在提交点把这一小段事实交给装配层注册的桥。
 *
 * `struct_size` **至少覆盖到 `txn_id` 末尾**（= 16；今天 `sizeof` = 32）—— 这是**加性**口径：
 *   50 的薄桥只读 `objects_written` 与 `txn_id`（`journal_layout.c` 的
 *   `STFS_JL_COMMIT_FACT_MIN_BYTES`），尾部 `commit_seq` / `retired_clusters` /
 *   `reserved0` **一个字节都不读** ⇒ 这里追加字段不破 50 的旧头，旧头（只到 `txn_id`）
 *   也不再被拒。原句"必须等于 sizeof"与 `struct_size` 机制的加性承诺正好相反，
 *   是矛盾源，已于 2026-12-14 同批改掉。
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



/* 公开 POD 前缀：调用方填充的配置面 + 挂载后只读的身份/视图事实。
 * 这是**稳定头字段**——调用方按 `sizeof(stfs_meta_context_t)`（或
 * `stfs_meta_context_size()`）分配并清零、按字段名填配置；字段顺序与内部结构
 * 逐字段一致（meta_internal.h 的静态断言钉死）。可变实现尾部在不透明区里，
 * 布局归 40 独占，调用方不得按偏移解读。 */
#define STFS_META_CONTEXT_PREFIX_FIELDS(X) \
    X(uint64_t, mount_seq, ) \
    X(uint32_t, struct_size, ) \
    X(uint32_t, flags, ) \
    X(stfs_st_context_t, storage, ) \
    X(stfs_meta_host_fns_t, host, ) \
    X(uint8_t *, stage_memory, ) \
    X(uint32_t, stage_bytes, ) \
    X(uint32_t, reserved0, ) \
    X(uint8_t *, obj_scratch, ) \
    X(uint32_t, obj_scratch_bytes, ) \
    X(uint32_t, reserved1, ) \
    X(stfs_safepath_v1_t, safepath, ) \
    X(stfs_handle_t, storage_handle, ) \
    X(uint64_t, magic, ) \
    X(uint32_t, state, ) \
    X(uint32_t, read_only, ) \
    X(uint32_t, flags_effective, ) \
    X(stfs_snapshot_id_t, view_snapshot, ) \
    X(stfs_subvol_id_t, view_subvol, ) \
    X(stfs_meta_recycle_config_t, recycle, ) \
    X(uint32_t, payload_bytes, ) \
    X(uint32_t, tables_present, ) \
    X(void    *, subject_row_memory, ) \
    X(uint32_t, subject_row_bytes, ) \
    X(void            *, journal, ) \
    X(uint32_t, journal_bytes, ) \
    X(uint32_t, journal_ready, ) \
    X(uint8_t         *, pack_scratch, ) \
    X(uint32_t, pack_scratch_bytes, ) \
    X(uint8_t         *, io_scratch, ) \
    X(uint32_t, io_scratch_bytes, ) \
    X(uint32_t, io_batch_bytes, ) \
    X(stfs_meta_cooling_gate_t, cooling_gate, ) \
    X(uint8_t, lease_owner, [STFS_META_LEASE_OWNER_BYTES]) \
    X(uint32_t, lease_held, ) \
    X(uint8_t, map_validate_scope, ) \
    X(uint8_t, map_scope_reserved, [3]) \
    X(uint32_t, map_validate_min_blocks, ) \
    X(uint32_t, commit_flush, ) \
    X(uint32_t, durable_unproven, ) \
    X(stfs_meta_handle_slot_t *, handle_slots, ) \
    X(uint32_t, handle_capacity, ) \
    X(stfs_meta_ledger_view_t, ledger, ) \
    X(stfs_meta_volume_status_t, status, ) \
    X(uint32_t, lock_count, ) \
    X(stfs_meta_place_table_t, place, )

/* 不透明尾部字节数：= 内部完整布局尾部的 sizeof（meta_internal.h 静态断言钉死）。
 * 它让 `sizeof(stfs_meta_context_t)` 仍等于完整上下文尺寸（现有 sizeof 用户不必改），
 * 同时公开头看不到尾部任何一个字段。 */
/**
 * 不透明区字节数（F1.1b/task-164：91428 → **93148**；task-158：93140 → **93156**，+16 = 锁表四个
 * 只观测计数 `uint32_t × 4`。`lock_slot.reserved0 → handle` 是同名同宽的替换，不占字节）。
 * task-190（件190）：93156 → **93180**，+24 = 子卷视图回写的四个尾部字段
 * （主卷根首簇 8 + 主卷根簇数 4 + 回写开关 4 + 保留 4 + 对齐 4，见 `meta_internal.h`）。
 * 为什么变大：引用计数表的内存镜像进了尾部（表 64 B + undo 事务 1552 B + 分片首簇表 64 B
 * + 三个指针/计数 32 B + 对齐 = 1720 B）。断言一个字节都不许漂：
 * `meta_internal.h` 的 `opaque + 常量 == sizeof(内部布局)` 就是这条账的账本。
 */
/* 2026-12-16 两笔叠加（task-152 + task-190）：
 * · task-152：前缀新增 `stfs_meta_place_table_t place`（偏好表 288 B = 8 槽 × 32 B + 三个计数）
 * · task-190：尾部新增子卷视图回写的四个字段（主卷根首簇 8 + 根簇数 4 + 回写开关 4 + 保留 4）
 * 两个尺寸不许任何一方单独推算：**唯一账本是 `meta_internal.h` 那条 opaque + 常量 == sizeof(内部布局) 的断言**，
 * 谁加了字段就让它把数字改成断言通过为止（这里先按合并后的实测值写）。 */
/* 2026-12-16（task-210，COMMIT-GROUP）：93184 → **104096**，+10912 = 提交点组提交的尾部状态
 * （组宽/组边界/计数/回滚基准 + 8 槽组项 × 每项 {视图 + 槽位 + ≤24 个对象的{新簇,旧簇}}）。
 * 实测：内部布局 107,336 B，opaque 偏移 3,240 B ⇒ 尾部 104,096 B。
 * 账本仍是 `meta_internal.h` 的 `opaque + 常量 == sizeof(内部布局)` 断言；谁再动尾部字段就改到断言过为止。 */
/* 2026-12-20（task-226）：104096 → **104240**，+144 = 总账视图 `stfs_meta_ledger_view_t` 尾追加
 * 已用簇位图快照指针（首簇 8 + 簇数 4 + 保留 4 = 16 B）× 9 份内嵌视图（`ledger`、
 * `cg_base_ledger`、组提交项 `cg_items[].view`…）。实测：internal 107,496 B，opaque 偏移 3,256 B。
 * 体积自动跟随：05 的 EA_MAIN_BYTES = sizeof(ctx) + 宿主通道，驱动按 `volume_ctx_bytes` 分配 ⇒
 * 零子模块改动。账本仍是 meta_internal.h 那条 opaque 断言。 */
/* 2026-12-20（隐式写普查 A2/A3/A4）：104240 → **104312**，+72 = `stfs_meta_stats_t` 尾追加 10 个观测字段
 * （quick-retry/gap 计数、L4 事件排空计数与容量、events_dropped 从 ctx 内部迁入 stats：8×u64 + 2×u32 = 72 B）。
 * 目的与判据见 `docs/SILENT-WRITE-AUDIT-2026-12-20.md` 与 `docs/IMPLICIT-WRITE-HANDLING-2026-12-20.md`。 */
/* 2026-12-20（A7 续）：104312 → **104320**，+8 = `stats.event_notify_missed`（30 的 event_notified==0 被 40 读进来）。 */
/* 2026-12-21（属性并集 v2 ②）：104320 → **104344**，+24 = 每卷创建 profile（umask/uid/gid/special/set/保留 6×u32）。 */
/* 2026-12-30：提交组宽上限 8→16（`cg_items` 8→16 × 1328 B，+10624）⇒ 不透明尾 694168 → 704792。
 * 2026-12-30（P0/F2）：尾部加单调 `cache_epoch`（u64，+8）⇒ 704800。
 * 2026-12-30（R1）：map-shard LRU（`map_epoch`+时钟 16 B + 16×2048 B 私有区 32768 B，+32784？
 *   实际 +32784）⇒ **737584**。
 * 2026-12-30（R2）：每槽读缓存 dbuf 64K→256K（FILE_RD_CACHE_BYTES 73728→270592，8 槽 +1574912）
 *   ⇒ **2312496**。
 * 2026-12-31（task-17①a）：map-shard LRU 16→64 槽（file_map_cache 32768→131072，+98304）
 *   ⇒ **2410800**。
 * 2026-12-31（task-17①b）：逻辑块→分片目录缓存（file_map_dir 8 链×64 片 = 12608 B，+12608）
 *   ⇒ **2423408**。
 * 2026-12-31（H-27）：组内旧簇退休任务表（64×40 B = 2560 B + 4×u32 = 16 B，+2576）
 *   ⇒ **2425984**。
 * 2026-12-31（H-37/task-20）：txn_commit_inner 改动集从栈移入 ctx（stfs_meta_edit_t 4568 B +
 *   busy/pad 8 B，+4576）⇒ **2430560**；另加 dir_scratch（STFS_META_DIR_CAP_BYTES 4088 B，
 *   dir 深链 4KiB 局部缓冲移入 ctx，+4088）⇒ **2434648**；dir_scratch 尾部再留 rename acc 槽
 *   （8×stfs_subject_t = 320 B，+320）⇒ **2434968**。
 * 2026-12-31（D2-(b)/task-33）：尾部加写后批量收纳触发面四字段（every/pending/runs/members，4×u32，+16）
 *   ⇒ **2434984**。默认 every=0（关）⇒ file_close 逐次关闭收纳行为逐字不变；只读卷/事务中/无 scratch 不触发。
 *   · task-8 Phase2a（2026-12-31）：目录名索引行上限 512→4096 且行压紧 20→16 B（去掉恒为 1 的
 *     used；4 槽 × (4096×16 − 512×20) = +221184 B）⇒ **2656168**（大目录 1000/2486 条不再
 *     skipped、不再每次全链扫描）。
 *   · task-8 Phase2b（2026-12-31）：主体表 (kind,a,b)→row 哈希索引（8192 桶 + 8192 行链 +
 *     计数/内测字段 = 65592 B，零分配）⇒ 2721760（create 的主体查找从 O(N) 线性扫变 O(1)）。
 * 2026-12-31（task-9 F1 审计）：前 8 槽之外加 16 条元数据 LRU（16×6024 B + owner/lru/clock
 *   = 96648 B；无 256K dbuf）⇒ **2818408**（驱动槽池 1024，第 9+ 槽也能命中 attr/filehead/map
 *   validate 跳过；256K 数据窗仍只在前 8 槽）。
 *   · task-10（P1/P5）：stfs_meta_pred_t pred（16 流权重/PHT + 2×64KiB stage + 目录块缓存 4×4088B
 *     + path-target 128 条等，pred 总 183736 B；≤224KiB 预算）⇒ 2892176 + 183736 = **3075912**
 *     （不落盘、挂载 reset、默认 STFS_PRED_ENABLE=1）。
 *   · task-11 L2a/L2b（2026-12-31）：pred 加 L2 工作负载层（per-image Markov/角色/app_head 2048B×2
 *     + ZERO/ALIAS 内容表 32×96B 等，+28952 B）⇒ **3104864**（pred 总 212688 B ≤224KiB 预算；
 *     L2 bits 默认开，STFS_PRED_FLAGS_DEFAULT=0x1FF（回退降 0x07F）。
 *   · task-263 P0（2027-01-01，lib-fix2）：预测机在线自学习字段（每流 pht_u[256] 2-bit useful +
 *     20 特征/弱置信/饱和置信/反馈/退避字段 + 全局 utility/计数；+5016 B）⇒ **3109880**
 *     （pred 总 217704 B ≤224KiB 预算；默认 flags/STFS_PRED_ENABLE 不变，仍 0x1FF/1）。
 *   · task-264 P1（2027-01-01，lib-fix2）：预测机 P1（TAGE-lite 3×32 项/流 ×16 流 + 几何历史；
 *     per-subject 键用主体表权威世代号（visible_ref，无本地版本表）+ reset_epoch；stage use_tick；
 *     L2 命中/浪费计数与内容/角色/app_head 有用性字段；+7432 B（含 P1-2 reset_pending/last_forward_txn/n_global_reset 32B）⇒ **3117312**
 *     （pred 总 225136 B ≤224KiB 预算；默认 flags 仍 0x1FF、
 *     STFS_PRED_ENABLE=1，回退位保留；无 diag 键/ktbl 变更）。 */
#define STFS_META_CONTEXT_OPAQUE_BYTES 3117312u
/** 上下文完整字节数（= sizeof(stfs_meta_context_t)，含不透明尾部）。 */
uint32_t stfs_meta_context_size(void);
/** 上下文对齐字节数（= _Alignof(stfs_meta_context_t)）。 */
uint32_t stfs_meta_context_align(void);

#define STFS_META_CTX_DECL_(t, n, a) t n a;
typedef struct stfs_meta_context {
    STFS_META_CONTEXT_PREFIX_FIELDS(STFS_META_CTX_DECL_)
    /* 不透明尾部：实现状态（表/锁/配额/目录索引/USN/事件环…），布局见 meta_internal.h。 */
    unsigned char opaque[STFS_META_CONTEXT_OPAQUE_BYTES];
} STFS_ALIGN8 stfs_meta_context_t;
#undef STFS_META_CTX_DECL_

/* --- 放置偏好（`place_hint` 在 40 侧的唯一落点，2026-12-16） -------------------
 *
 * 为什么归 40：偏好必须挂在**卷**上（谁在什么时候想放哪儿是卷级状态），而分配的唯一闸门
 * 也在本层（`stfs_meta_alloc_clusters`）。70 只回答"这一枪能不能往那儿打"（近邻选段），
 * 40 回答"这一枪要不要往那儿打"（按主体查偏好），宿主负责"能不能打到那儿"
 * （`alloc_clusters_near`；NULL = 没有近放置能力）。
 *
 * 返回码分类（不许把两件事混成一个码）：
 *   `STFS_OK`                  偏好已登记（对**之后**的分配生效；不承诺立刻被满足）；
 *   `STFS_ERR_INVALID_ARG`     入参非法（ctx 空 / near_cluster 越界 / subject 与 set 不自洽）；
 *   `STFS_ERR_NO_SPACE`        偏好表满（固定 `STFS_META_PLACE_SLOTS` 槽）⇒ **如实拒**，
 *                               不覆盖别人的条目、也不静默丢；
 *   `STFS_ERR_NOT_SUPPORTED`   本卷分配器没有近放置通道（`alloc_clusters_near == NULL`）
 *                               ⇒ 登记了也不会被采纳 ⇒ 干脆不登记（"登记成功"必须意味着"可能生效"）。
 *
 * `clear`：`subject_id` 不存在 ⇒ `STFS_ERR_NOT_FOUND`（不静默成功）。
 * `diag`：四个计数（adopted / rejected / dist_sum / 在用条数）+ 通道是否已接线 ——
 *   「已采纳 / 未采纳」的**唯一可观测出口**（本版 API 的 place_hint 没有 out 通道）。
 */
stfs_status_t stfs_meta_place_pref_set(stfs_handle_t volume,
                                       const stfs_meta_place_entry_t *pref);
stfs_status_t stfs_meta_place_pref_clear(stfs_handle_t volume, uint64_t subject_id);
stfs_status_t stfs_meta_place_diag(stfs_handle_t volume,
                                   uint64_t *out_adopted,
                                   uint64_t *out_rejected,
                                   uint64_t *out_dist_sum,
                                   uint32_t *out_entries,
                                   uint32_t *out_has_channel);

/* ==========================================================================
 * 9. API（本包实现面；`stfs_api_v1_t` 的装配由集成层负责）
 * ========================================================================== */

/* --- 卷（ledger.c：挂载 = 读总账 + 探测 + 打开存储层） --- */
/**
 * 卷身份**三态**探测（Lead 裁定 2026-11-12：`volume_identify` 归 40，入参用 30 的上下文）。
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
/* 包内辅助（B 段）：blob 引用回收（槽清/删/墓碑时调；快照/批守卫下只记 orphan）与
 * 无反向指针旧行的父块扫描定位（只读；调用方把结果缓存进句柄槽）。 */
stfs_status_t stfs_meta_attr_blob_release_ref(stfs_meta_context_t *ctx,
                                              stfs_cluster_t cluster, uint32_t bytes);
stfs_status_t stfs_meta_dir_find_subject_any(stfs_handle_t volume, const stfs_subject_t *target,
                                             stfs_subject_t *out_parent, uint32_t *out_attrs_slot);
/** ★2026-12-21（oldtix2 残①）：子项增/删/改名后推进父目录属性槽的 modified_ns（best-effort；
 *   根目录/无效句柄=无属性槽 ⇒ 如实返回 OK 不动作）。now_ns<=0 → 用库时钟。 */
stfs_status_t stfs_meta_dir_touch_parent_mtime(stfs_handle_t volume, stfs_handle_t parent,
                                               int64_t now_ns);
/** 失败路径：还掉已建的子 blob 对象（未提交）。 */
void stfs_meta_create_discard(stfs_meta_context_t *ctx, stfs_meta_create_ctx_t *c);
/** 把模板写进已分配的属性槽（v2 记录；blob 引用取自 c）；成功后 *at_io = 新的 v1 字段视图。 */
stfs_status_t stfs_meta_create_attr_write(stfs_meta_context_t *ctx, stfs_meta_create_ctx_t *c,
                                          uint32_t is_dir, uint8_t *attrs, uint32_t cap,
                                          uint32_t stride, uint32_t slot, stfs_file_attrs_t *at_io);

stfs_status_t stfs_meta_volume_query(stfs_handle_t volume, stfs_volume_info_t *out);
/* --- 卷头 owner 租约（多进程 L2：一写多读；布局见 stfs_meta_layout.h §8）------------
 * 人类裁定 2026-11-12（裁定 8-L2）：**读路径零改动**（只读挂载不读也不写租约）；
 * 读写挂载做一次 CAS；第二个写者拿不到租约 ⇒ 返回**可区分**的错误码。
 */
#define STFS_META_LEASE_DEFAULT_TTL_MS 60000u   /* 60 s；崩溃后最多这么久可抢 */
/**
 * 取/续租约（CAS）。`owner16` 全 0 ⇒ INVALID_ARG。
 *
 * 返回：
 *   `STFS_OK`                       拿到（或续到）租约；`*out_epoch` 是本次的 epoch（单调 +1）；
 *   `STFS_ERR_ALREADY_MOUNTED`      另一个写者持有未过期租约（**可区分、非权限类**，不要当 ACCESS_DENIED 重试）。
 *                                  ⚠️ **临时码**：v1.20.0 起换成 `STFS_ERR_VOLUME_LEASED`（Lead 裁定 2026-11-12，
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
     * 各次回调 `count` 之和 —— **含重叠，不是去重后的已用簇数**（Lead 2026-11-11 裁定）。
     *
     * 多个逻辑对象可以共享同一物理区间（快照与活卷共用旧对象、pack 成员共用 32 簇容器）
     * ⇒ 直接把它当"卷已用簇数"会**偏大**。去重是消费方责任（按区间合并）；
     * 需要去重后的已用簇数时，用包 70 的分配器诊断或自己合并，**不得**直接当 `used_clusters`。
     */
    uint64_t clusters;
    /**
     * **本次枚举不完整**（人类 2026-11-11 裁定 A：跳过可以，但必须可观察）。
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
 * **分页续扫**（人类 2026-11-11 裁定：选项 1 —— 不透明令牌；理由见 `ledger.c` 该实现头注释）。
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
 * **带 owner 的 extent 回调**（加性；2026-11-11 Lead 裁定：05 的 `ea_alloc_walk` 依赖它）。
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
 *     按 Lead 裁定「0 = 无父日志区 / 未知」，消费侧（defrag）在 0 时**必须**自己走树或拒绝搬动。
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

/**
 * `stfs_meta_alloc_walk_ex` 的**快路径变体**（task-226；同签名、同令牌空间、同 stats 口径）。
 *
 * 行为：cursor == 0 且该卷的已用簇位图快照**通过全部校验**（头 CRC / 位图 CRC /
 *   cluster_count / cluster_size / 与当前总账同 txn_id 同 epoch / 自含自身簇）时，
 *   直接按位图发**合并后的连续已用区间**（kind = STFS_META_USED_SUBJECT_OBJECT），
 *   令牌相位的最高 4 位为 6（慢路径只用 0..5）。任何一项不符 ⇒ **回退**慢路径
 *   `stfs_meta_alloc_walk_ex`（从 cursor==0 重新走对象图，结果与全表逐 extent 等价）。
 *
 * 口径限制（05 的 ea_alloc_walk 是其唯一消费者；drv 分配器重建只消费占用集）：
 *   快路径条目只保证「哪些簇已用」——owner 字段全 0、无 NOT_MOVABLE / PACK_SHARED 标志；
 *   需要 owner 归属或可搬性标志的调用方（如归属探针 `footprint_sink.c`）继续用慢路径。
 * 代价（task-248 起）：第 1 页（cursor==0）做一次全量校验（inline：1..N 簇；chunked：根 + 全部分块对象
 *   全读 + 自含）；续页（cursor!=0）只读**根对象**（1..N 簇，N≤128）做头/表/几何/同代/表项结构核，
 *   分块块体按需懒装（逐块核 payload 长 + 块位图 CRC）⇒ 分页不再每页付全量成本。
 *   令牌：相位恒为 6（高 4 位）+ 续扫位置（task-248：inline = 全局位偏移 c；chunked = 分块号
 *   bits[52..58] + 块内位偏移 bits[0..51]）——对调用方不透明、只原样回传；跨布局/越界令牌如实拒
 *   （CORRUPT / INVALID_ARG）；页满判定在扫下一段 run 之前就交出令牌（不白扫下一段）。
 *   225 MiB chunked 卷实测（40 套件）：单页 56 扇区；max_extents=1 分页 26 页总额 1256→456
 *   （均 48.3→17.5/页）；分页占用集与单页/慢路径逐簇一致。
 */
stfs_status_t stfs_meta_alloc_walk_ex_fast(stfs_handle_t volume, uint64_t cursor,
                                           stfs_meta_used_extent_ex_fn fn, void *cookie,
                                           uint32_t max_extents,
                                           stfs_meta_used_extent_stats_t *out,
                                           uint64_t *out_next_cursor);

stfs_status_t stfs_meta_progress_query(stfs_handle_t volume, uint32_t opcode,
                                       stfs_progress_t *out);
/* 配额（v1.9.0）：按责任主体的上限表 + **现场派生**的用量（不累加、不落盘）。
 * 语义 / 缺口 / 口径见 `quota.c` 头注释；硬限制的执行点闸门是包内面，声明在 `meta_internal.h`。 */
stfs_status_t stfs_meta_quota_get(stfs_handle_t volume, const stfs_subject_t *subject,
                                  stfs_quota_t *out);
stfs_status_t stfs_meta_quota_set(stfs_handle_t volume, const stfs_quota_t *quota);
/* ★ 表面收窄（2026-12-15）：配额的写/建对象闸门是包内执行点（只有 40 的 file.c / dir.c 调），
 *   声明已移入 `meta_internal.h`；外部契约面是 `stfs_meta_quota_get` / `stfs_meta_quota_set`。 */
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

/* --- 字节范围锁（API v1.9.0 `file_lock` / `file_unlock` 的唯一实现，在 lock.c）---------
 * 契约面：`fs-api-design/stfs.h` 的 `stfs_lock_range_t` + `STFS_LOCK_*`。
 *
 * 逐项语义（契约原文 → 本实现的落法，缺一不可）：
 *   · `file`      —— 必须是本卷的**文件**槽（`STFS_META_SLOT_FILE`）；卷句柄 / 目录槽 /
 *                    别的卷的槽 ⇒ `STFS_ERR_INVALID_HANDLE`（不静默接受）。
 *   · `offset`    —— 起始字节（闭端）。
 *   · `length`    —— `0 = 到文件末尾`。本实现按**无界**处理（含之后的增长）：POSIX
 *                    fcntl 的 `l_len == 0` 与 Windows `LockFileEx` 的零长度都是这个口径，
 *                    两边一致，故不是"自选语义"。
 *   · `flags`     —— `STFS_LOCK_EXCLUSIVE` 独占/共享；`STFS_LOCK_NO_FAIL` 只探测不获取；
 *                    `STFS_LOCK_WAIT` **本实现如实拒绝**（v1.31.1 起是专用码
 *                    `STFS_ERR_LOCK_WOULD_BLOCK`(-83)，**不是** -4）：契约给了"等待"位，
 *                    却没有"等多久 / 谁来取消"的通道，同步接口无法表达有界等待 ——
 *                    实现成"等到天荒地老"或"偷偷按失败返回"都是骗人；而"现在拿不到、等等再来"
 *                    与"这个能力没做"是两件事，调用方据此重试是对的 ⇒ 必须可区分。
 *   · `owner_id`  —— `0` ⇒ 由实现分配（按槽位派生，恒非 0）；非 0 ⇒ **原样作持有者身份**。
 *                    同持有者之间**不冲突**（POSIX fcntl 的进程语义：同一持有者重叠加锁
 *                    是合并，不是互斥）；不同持有者且至少一把独占且字节范围相交 ⇒ 冲突。
 *
 * 冲突判定是**客观不允许**：交集区间非空 ∧ 至少一把 `EXCLUSIVE` ∧ 持有者不同 ⇒
 * `STFS_ERR_TXN_CONFLICT`。
 * ⚠️ 契约缺口（本层不补）：`stfs_lock_range_t` 只有入参、没有出参 ⇒ **报不出**"和谁冲突、
 *    冲突区间是哪里"；调用方只能得到"有冲突"这一个事实。
 *
 * ★ v1.31.1（任务 158；契约 §⑤「记账与归属」六条）：本层从"只记 owner"升级为**句柄级记账**，
 *   并把此前两处"契约没写、本层不发明"的缺口**按裁定**补齐（不再是缺口）：
 *   (a) **关句柄释放**：锁按 `(owner_id, handle_id)` 记账，`handle_id` 由槽位派生；
 *       `stfs_meta_file_close()` 在释放槽**之前**调 `stfs_meta_lock_release_slot()`，
 *       该句柄持有的锁全部释放（同 owner 的另一句柄的锁不动）。
 *   (b) **读/写强制**：`file.c` 的读/写入口在**任何读盘/分配之前**调
 *       `stfs_meta_file_lock_check()`；冲突 ⇒ `STFS_ERR_LOCK_CONFLICT`(-84)、整次调用拒绝、
 *       一个字节都不动。为什么是 -84 而不是复用的 -81：写路径本来就会因**事务冲突**回 -81，
 *       两个语义混在一个码上会让"因锁被拒"数不干净（诊断键 `LkConflictN`）。
 *   (c) 释放不存在的锁 ⇒ `STFS_ERR_NOT_LOCKED`(-48)；锁表满 ⇒ `STFS_ERR_BUSY`(-2)。
 *
 * unlock 的范围语义（v1.31.1 已写进契约 §⑤ ⑤）：**精确匹配**（subject + owner + handle +
 *   offset + length 全等）才释放，与 Windows `UnlockFile` 的"同一范围、同一句柄"要求一致；
 *   不是 POSIX 的"释放交集子区间"。合并只在 `(owner, handle)` 内部发生 —— 不同句柄即使
 *   `owner_id` 相同也各记一条（否则"关 A 释放 A 的锁"会连 B 的那把一起放掉）。
 *
 * I/O 面的"自己"是**句柄**（不是 owner）：本句柄自己持有的锁不挡自己的读/写；同 owner 的
 *   另一个句柄持有的锁**挡**（= Windows 的"同一进程两个文件对象也互斥"）。驱动走 IRP 时
 *   `owner_id` 传 0 ⇒ 身份落在句柄上 ⇒ 拿到的正是 Windows 语义。
 */
stfs_status_t stfs_meta_file_lock(stfs_handle_t volume, const stfs_lock_range_t *lock);
stfs_status_t stfs_meta_file_unlock(stfs_handle_t volume, const stfs_lock_range_t *lock);
/** 挂载时清表（`stfs_meta_volume_open` 的唯一调用点）。空表上重复调用安全。 */
void stfs_meta_locks_reset(stfs_meta_context_t *ctx);
/** 锁表的**只观测**计数（v1.31.1；契约内核子表 ⑮ `lock_diag` 的唯一来源）。
 *  纯观测纪律（与 `walk_diag` 同一条）：任何判定都不得读它，调用方也不得据它改行为。
 *  `what`：1 = 当前占用槽数 / 2 = 历史峰值 / 3 = 因锁被拒次数（-84） /
 *           4 = `WOULD_BLOCK` 次数（-83） / 5 = `NOT_LOCKED` 次数（-48）。
 *  其余值 ⇒ `STFS_ERR_INVALID_ARG`（不静默回 0：那会把"不认识的问法"伪装成"计数为 0"）。
 *  计数是**挂载期累计**（与锁表同为内存态，重挂载从 0 起）。消费者：05 的 `lock_diag` 接线。 */
stfs_status_t stfs_meta_lock_diag(stfs_handle_t volume, uint32_t what, uint32_t *out);

/*
 * 释放类操作的窗口（rm / purge / sweep / truncate 进入；单出口退出）。
 * 惰性基础设施：没有调用者时 depth 恒 0，分配闸门行为与引入前逐字相同。
 *
 * ★ 2026-11-13（Lead）：`enter/exit` 的**声明已移到 `meta_internal.h`** —— 它们是包内辅助，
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
/* --- 只读表视图（诊断/工具；借用上下文内部存储，句柄失效即失效；只读，不得写入）---
 * 上下文布局本身不再公开；这三张表的内部镜像通过只读视图给工具看。 */
const stfs_meta_subject_table_t *stfs_meta_subject_table_of(stfs_handle_t volume);
const stfs_meta_subject_chain_t *stfs_meta_subject_chain_of(stfs_handle_t volume);
const stfs_meta_snapshot_table_t *stfs_meta_snapshot_table_of(stfs_handle_t volume);
const stfs_meta_subvol_table_t *stfs_meta_subvol_table_of(stfs_handle_t volume);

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
/**
 * 脏位自写（SELFHEAL 2，路 B）：把 `set` 置上、把 `clear` 清掉，写进**盘上** vol_attrs。
 *
 * 语义：new = (ctx->ledger.vol_attrs | set) & ~clear。变了才写：`.ledger.vol_attrs = new`
 *   后经 `stfs_meta_ledger_repair(PRIMARY)` + `(SECONDARY)` 把两份总账写回（盘上落点是 EXT
 *   记录的 vol_attrs，格式不变）。`*out_wrote` = 1 表示这次真动过盘（两份之一写成）。
 * 前置（缺一条就拒，不写）：
 *   · 40 侧内部标志 `STFS_META_OPEN_ATTR_MARK` 必须在挂载标志里（默认关 ⇒ `NOT_SUPPORTED`）；
 *   · 卷必须是**可写**打开的（`ctx->read_only == 0`）⇒ 否则 `STFS_ERR_READ_ONLY`；
 *   · ctx 必须已打开（magic/state 不符 ⇒ `STFS_ERR_INVALID_HANDLE`，同 ledger_repair）；
 *   · `set & clear != 0` ⇒ `STFS_ERR_INVALID_ARG`（同一位置又置又清，语义自相矛盾）。
 * 幂等：new == 旧值 ⇒ `STFS_OK` + `wrote = 0`（**不清**对方的位，也不写盘）。
 * 清除条件（纪律）：只允许调用方在**一次完整判绿之后显式**调它清 `DIRTY_FROM_CRASH` ——
 *   本函数本身不做任何「判绿就自动清」的联动（自动清 = 把损坏伪装成健康）。
 */
stfs_status_t stfs_meta_ledger_attr_mark(stfs_meta_context_t *ctx, uint64_t set,
                                          uint64_t clear, uint32_t *out_wrote);
/** 总账核验（含扩展、交叉校验、元数据表可读性）。 */
stfs_status_t stfs_meta_ledger_verify(stfs_meta_context_t *ctx, uint32_t level,
                                      stfs_meta_ledger_verify_result_t *out);
/** `stfs_meta_ledger_migrate_v5` 的出参（值在任何返回下有效；零写时 copies/slots 均为 0）。 */
typedef struct stfs_meta_ledger_migrate_result {
    uint32_t struct_size;
    uint32_t from_version;      /* 迁移前扩展版本（3/4；已是 v5 ⇒ 5；0 = 没读到可迁移/可读副本） */
    uint32_t copies_migrated;   /* 真改写成 v5 的总账副本数（0..2） */
    uint32_t slots_written;     /* 写入的扩展槽扇区数（每副本两槽） */
    uint32_t already_v5;        /* 1 = 所有可读副本本来就是 v5（零写，幂等） */
    uint32_t reserved0;
} STFS_ALIGN8 stfs_meta_ledger_migrate_result_t;
/**
 * task-237：旧卷（总账扩展 v3=248 / v4=264）→ v5（288）的**离线迁移入口**。
 *
 * 工具消费者 = `tools/stfs_image migrate <img>`（宿主镜像）；也可由宿主直接调（ctx 只需绑定存储/设备，
 * 不需挂载；已 OPEN 的 ctx ⇒ `STFS_ERR_BUSY`）。语义：
 *   · 只改写总账区第 1/2 扇区的扩展槽（v1 前缀/其它区一个字节都不碰）；
 *   · v4/v3 的尾字段按本版布局补齐（v5 尾追加字段清 0：used_bitmap_cluster/clusters = 0 = 无快照），
 *     重算 crc32c（[0,256)）与 crc32c_tail（[0,280)）；旧槽自身 CRC 坏 / 保留位不合 / 与 v1 不同代 ⇒ 不拿它迁移；
 *   · 重建后的记录必须过本版解析 + 与 v1 交叉校验才落盘；写时两槽同写（崩在中间任一读者仍能挑到匹配槽）；
 *   · 已是 v5 的副本零写（全部如此 ⇒ `already_v5=1`，幂等）；没有可读副本 ⇒ `CORRUPT`（不支持的老版 ⇒ `NOT_SUPPORTED`）。
 * 迁移成功后该卷就是普通 v5 卷（旧读者拒挂它——如需回退请走备份，本函数不建快照）。
 */
stfs_status_t stfs_meta_ledger_migrate_v5(stfs_meta_context_t *ctx,
                                          stfs_meta_ledger_migrate_result_t *out);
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
 *   而不是拒绝——这与人类 2026-11-11 裁定「抢占可以、抹除不行、留痕尽力」一致。
 *
 * @param out_released 可空：**实际放出（真交给分配器）的簇数**（不是 0/1 布尔量 —— 改前这里
 *   写成「1 = 已归到空闲；0 = 留在延迟释放」，把"簇数"说成了"判词"，A4 审计一并改正）。
 *   · 冷透且 `reusable == 1` ⇒ `clusters`；
 *   · 没冷透 ⇒ **0**（簇留在延迟释放，另记 `stats.orphan_clusters`）；
 *   · 未接线 `release_cooled` 的直落路径 ⇒ `clusters`（`free_clusters` 已返回 OK，真放了）。
 *   失败（rc != OK）时**不写**（调用方不得据此记账）。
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
/** 当前事务状态（STFS_META_TXN_*）。 */
stfs_status_t stfs_meta_txn_state(stfs_handle_t volume, uint32_t *out_state);
/**
 * 暂存一次「对象整体换版」：只进暂存区，**对外不可见**（提交前）。
 *
 * ★ **公开面的理由（2026-11-11 Lead 裁定，本轮教训）**：它是「**从包外构造一个事务内容**」的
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

/* --- 批（batch.c；task-157，2026-12-16）--- */
/*
 * 批：把**多笔事务**包成**一次物理落盘**。
 *
 * 为什么需要（拓扑事实，不是性能口号）：`stfs_meta_edit_commit()` 是全包唯一的元数据
 *   落盘路径，每次提交都要重写主体表（根索引 + 脏分片）+ 写提交点（总账）+ 下发一次
 *   提交点前的顺序屏障。一次逻辑操作里若有多笔事务（多成员文件逐成员更新同一个
 *   FILE 主体、批量建目录项……），这份"表 + 提交点 + 屏障"会被重复写 N 次；
 *   写入耐久性默认开启之后，每一次重复都各配一次屏障 ⇒ 代价乘上 N。
 *
 * 批做什么：批内每笔仍把**用户对象**按 CoW 立刻写到新簇（此刻没有任何指针指向它们
 *   ⇒ 对外不可见），但**主体表与提交点只写一次**（在 `batch_end`）。批内的可见性发生在
 *   内存镜像里（批内后一笔能读到前一笔 —— 多成员写不互相覆盖的前提）。
 *
 * 边界（谁能进批 / 谁必须立即提交）—— 这是本接口**唯一需要背下来**的一条：
 *   ① 能进批：只有"用户对象（FILE / FOLDER_LOG）+ 主体表镜像"这种形状的提交。
 *   ② 必须立即提交（批开着时调用它们 ⇒ `STFS_ERR_BUSY`，批状态一字未改）：
 *      · 整卷结构变更（VOLUME 世代递增，`STFS_TXN_SCOPE_STRUCTURAL`）；
 *      · 责任主体移交（handover：权威方切换必须当场落盘）；
 *      · 快照 / 子卷 / 引用计数表（表类对象一律立即提交）；
 *      · 主体转换的收尾（认领式簇）；
 *      · 检查点 / flush（`stfs_meta_volume_flush`、`stfs_meta_checkpoint` 这一类）：
 *        它们问的是"**此刻盘上是什么**"，答"批内还攒着 N 笔"没有意义 —— 先 `batch_end`。
 *   ③ 引用计数（`refcount_on`）开着时**整批不可用**（`STFS_ERR_NOT_SUPPORTED`）：计数表的
 *      undo 事务必须与提交点同一次落地，批会把它拆成两段。
 *
 * 容量边界（如实，不静默丢）：一批最多累积 `STFS_META_BATCH_MAX_OBJECTS`(8) 个用户对象；
 *   超过 ⇒ `STFS_ERR_TXN_TOO_LARGE`；跨主体表分片超过 `STFS_META_SUBJECT_DIRTY_MAX`(8) 片 ⇒
 *   `batch_end` 如实返回 `STFS_ERR_TXN_TOO_LARGE` 且**整批回滚**（全有或全无）。
 *
 * 与契约 ABI 的关系：契约里的 `stfs_api_v1_t::batch_open` 是**数据面环形缓冲**
 *   （capacity / slot_size / out_mapping / out_header），与"事务成批提交"不是一回事 ⇒
 *   本层**不**借用那个名字，也不新增顶层 ABI：它是 40 的包内接口，与 `stfs_meta_txn_*` 同层
 *   （同样比顶层多一个卷句柄）。契约若将来要把它升为对外面，形状按这四个函数提交提案。
 */
typedef struct stfs_meta_batch_info {
    uint32_t struct_size;   /* = sizeof(stfs_meta_batch_info_t) */
    uint32_t open;          /* 1 = 批开着（state 只有这一种成功形态） */
    uint32_t batch_id;      /* 批号（进程内递增；0 = 从未开过） */
    uint32_t commits;       /* 批内已并入的提交笔数（判据 ③ 的读数） */
    uint32_t objects;       /* 批内已累积（且已写就位）的用户对象数 */
    uint32_t superseded;    /* 其中被后写覆盖、因而成为中间版本的笔数 */
    uint32_t sync;          /* end 成功后的持久化要求（原样透传给设备屏障） */
    uint32_t reserved0;
} STFS_ALIGN8 stfs_meta_batch_info_t;

/**
 * 开批。`sync` 与 `stfs_meta_txn_commit()` 的 `sync` 同义：批结束时是否要求"返回即持久"。
 *
 * 拒绝（如实，批不进入任何半开状态）：已有开着的批 ⇒ `STFS_ERR_BUSY`（**不可嵌套**：嵌套的
 *   提交点语义没有定义，不发明）；进行中的事务 ⇒ `STFS_ERR_BUSY`（批要跨多笔事务，边界说不清）；
 *   事务状态 UNCERTAIN ⇒ `STFS_ERR_INTEGRITY_UNCERTAIN`；引用计数开着 ⇒ `STFS_ERR_NOT_SUPPORTED`；
 *   登记表满 ⇒ `STFS_ERR_BUSY`；只读卷 ⇒ `STFS_ERR_READ_ONLY`。
 */
stfs_status_t stfs_meta_batch_begin(stfs_handle_t volume, uint32_t sync,
                                    stfs_meta_batch_info_t *out);
/**
 * 结束批：把批内攒下的**全部**改动合成**一次**提交（主体表 + 提交点各一次）。
 *
 * 出参 `out->committed = 1` 表示提交点已落、批内全部改动成为可见版本；批内事务各自的
 * `stfs_meta_commit_result_t.committed` 在批内是 **0**（它们本来就没有提交点）。
 * 失败 ⇒ **整批回滚**（新簇全部归还、镜像重载回盘上状态），读回的是批开始前的值 ——
 *   不存在"批内前几笔可见、后几笔不可见"这种状态。
 * 没有开着的批 ⇒ `STFS_ERR_NOT_FOUND`（与包 50 的窗口口径一致："空批"与"没批"必须可区分）。
 * 空批（一笔都没有）⇒ `STFS_OK` 且 `committed = 0`、**零设备写**、提交点不推进。
 */
stfs_status_t stfs_meta_batch_end(stfs_handle_t volume, stfs_meta_commit_result_t *out);
/** 回滚整批（归还全部新簇、镜像重载）。没有开着的批 ⇒ `STFS_ERR_NOT_FOUND`。 */
stfs_status_t stfs_meta_batch_abort(stfs_handle_t volume);
/** 查询当前批（没有开着的批 ⇒ `STFS_ERR_NOT_FOUND`，不是 OK+0）。 */
stfs_status_t stfs_meta_batch_state(stfs_handle_t volume, stfs_meta_batch_info_t *out);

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
/**
 * **本窗口该含哪些主体**（`50/journal.h` H.0 裁定 1：主体集合由 40 决定，不由调用方传）。
 *
 * 选定口径 = **待移交**：主体表里 `state ∈ {FROZEN, CONVERTING}` 且 `handed_over == 0`
 * 的行。`ACTIVE`（无待办）与 `DEAD`（已丢弃）一律不选；`handed_over != 0` 的行也不选
 * ——50 的 `window_commit` 对 `handed_over != 0` 直接跳过，选进来只会占位而不执行。
 * **进度过半（crossed_half）不是入选闸门**：它是资格计数（50 的结果里如实报），而
 * 50 的 `handover` 只按 state 判、并在窗口边界以一次性预算把剩余簇转换完。40 今天
 * 没有对外的增量转换入口，若拿进度当闸门，集合在真实路径上永远为空（= 本入口要
 * 修的「窗口永远只开空窗口」）。顺序 = 主体表行序（稳定、可复算）。
 *
 * 出参（成对）：`subjects[i]` = 该主体身份；`targets[i]` = 它的转换目标（表内 `next`）。
 * `next` 全 0（只能整体丢弃）时 `targets[i]` 填**同 kind 的空目标**——`handover` 的同族
 * 闸门只校验 `target->kind == subject->kind`，真正的目标身份取自表内 `next`。
 * 调用方（装配层 05）把这两个数组原样交给 50 的 `stfs_journal_window_begin`（执行输入），
 * 由 `stfs_journal_window_commit` 在窗口边界执行移交。本函数**只读、零写入**。
 *
 * 入参：`count` 不可空。`cap == 0`（或 `subjects == NULL`/`targets == NULL` 且 cap==0）
 *   只回报条数（`*count`），不写数组、返回 `STFS_OK`；`cap > 0` 时两个数组都必须给，
 *   否则 `STFS_ERR_INVALID_ARG`。
 * 容量：`cap < *count` 或 `*count > STFS_META_WINDOW_SET_MAX` ⇒
 *   `STFS_ERR_BUFFER_TOO_SMALL`，`*count` 给真实条数，**不写半份数组**。
 * 错误：坏卷句柄 `STFS_ERR_INVALID_HANDLE`；`count == NULL` / 数组半缺 `STFS_ERR_INVALID_ARG`。
 */
stfs_status_t stfs_meta_subject_window_set(stfs_handle_t volume,
                                           stfs_subject_t *subjects,
                                           stfs_subject_t *targets,
                                           uint32_t cap, uint32_t *count);
/** 读主体当前对象载荷（提交前读到旧版本——可见性边界是提交）。 */
stfs_status_t stfs_meta_subject_read(stfs_handle_t volume,
                                     const stfs_subject_t *subject,
                                     uint8_t *out, uint32_t cap, uint32_t *out_len,
                                     stfs_gen_t *out_gen);

/* --- 快照 / 子卷 --- */
/* --- B4-②：回收站（墓碑 / 宽限 / 恢复 / 清空）---------------------------------
 * 语义（2026-12-21 新口径，取代 2026-10-22 的 30 天硬保留）：默认开启、7 天软保留（604800 s，可调、0=立即软释放），
 * 期满或手动清空才真正落盘回收。
 * 关系：`stfs_meta_dir_remove` 在开启回收站时改为"打 RECYCLE 标记 + 记删除时刻"
 * （旧语义 = 打 TOMB 空洞，名字当场丢），因此 **`rm` 的 API 与错误码一字未改**。
 */
/** 设置本卷回收站参数（必须在挂载**前**填，或直接写 `ctx->recycle`）。 */
stfs_status_t stfs_meta_recycle_configure(stfs_meta_context_t *ctx,
                                          const stfs_meta_recycle_config_t *cfg);
/** 取生效值（`struct_size == 0` ⇒ 开启 + 7 天软保留）。 */
void stfs_meta_recycle_effective(const stfs_meta_context_t *ctx, uint32_t *enabled,
                                 uint64_t *grace_seconds);
/**
 * 按名字或 file_id 恢复（二者给其一；都非 0 ⇒ 优先名字）。
 * 宽限外/不存在/非回收条目 ⇒ `STFS_ERR_NOT_FOUND`（**绝不静默成功**）。
 * 2026-12-30（#20）：回收站条目在删除时刻已软释放数据/主体行置 DEAD，无法保真恢复；
 * 宽限内命中条目时**如实返回 `STFS_ERR_NOT_SUPPORTED`**，不改条目也不动回收站记录。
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

/* --- B1.2（2026-12-21）：回收站视图映射 · P1 Win $I 索引文件（纯格式；P0 实测前按取证口径）----
 *
 * 盘上布局（libyal/dtformats，小端）：
 *   +0  u64 format_version（1 = Vista..8.1；2 = Win10+）
 *   +8  u64 original_size（原文件字节数）
 *   +16 u64 deletion_filetime（FILETIME，UTC，100ns since 1601-01-01）
 *   v1：+24 UTF-16LE 原路径 + NUL（变长；读侧容忍尾部零填充，兼容 544 B 固定样本）
 *   v2：+24 u32 path_units（UTF-16 码元数，**含**结尾 NUL）；+28 UTF-16LE 原路径 + NUL
 *
 * P0（tools/harness/p0_recycle_io/）实测拿到 Explorer 的 $I 字节后，以实测为准修改 view.c 的
 *   count/路径口径并回填测试向量；E2E 前本层只承诺「与上述取证口径逐字节一致」。
 * 视图层（$RECYCLE.BIN\<SID> 目录/ACL/写透）与三态（IN_VIEW/SOFT_RETAINED/RELEASED）待 P0
 *   后另落（docs/B1.2-VIEW-MAPPING-DESIGN-2026-12-21.md）。
 * ========================================================================== */
#define STFS_META_VIEW_IFILE_VERSION_1 1u
#define STFS_META_VIEW_IFILE_VERSION_2 2u
#define STFS_META_VIEW_IFILE_HEADER_BYTES 24u   /* v1/v2 共有的固定头 */
#define STFS_META_VIEW_IFILE_V2_HEADER_BYTES 28u /* v2 多 4 B 字符数字段 */
/* 1601-01-01T00:00:00Z 到 1970-01-01T00:00:00Z 的 100ns 数（FILETIME 转换常量） */
#define STFS_META_VIEW_FILETIME_UNIX_EPOCH UINT64_C(116444736000000000)

typedef struct stfs_meta_view_ifile_info {
    uint32_t struct_size;        /* 输出：sizeof(stfs_meta_view_ifile_info_t) */
    uint32_t version;            /* 1 或 2 */
    uint64_t original_size;      /* 原文件大小 */
    uint64_t deleted_filetime;   /* 删除时刻 FILETIME（UTC） */
    uint32_t path_units;         /* UTF-16 码元数（含结尾 NUL；v2 即盘上 count） */
    uint32_t flags;              /* 保留 = 0 */
} STFS_ALIGN8 stfs_meta_view_ifile_info_t;

/** FILETIME <-> Unix ns（UTC；100ns 粒度，向过去取整；范围外饱和 0 / INT64_MIN / INT64_MAX）。 */
uint64_t stfs_meta_view_filetime_from_unix_ns(int64_t unix_ns);
int64_t stfs_meta_view_unix_ns_from_filetime(uint64_t filetime);

/**
 * 编码 $I（version = 1 或 2）。original_path_utf8 为严格 UTF-8（非空、无代理码点），
 * 写盘时转 UTF-16LE + NUL；v2 字符数 = 码元数 + 1（含 NUL）。
 * 返回：OK（*out_len = 实写）；BUFFER_TOO_SMALL（*out_len = 需要；out=NULL 可用于查询，
 *   此时不写 out）；INVALID_ARG（空指针/版本/空路径/非法 UTF-8）。错误不改 out 缓冲区。
 */
stfs_status_t stfs_meta_view_ifile_encode(uint32_t version, uint64_t original_size,
                                          uint64_t deleted_filetime,
                                          const char *original_path_utf8,
                                          uint8_t *out, uint32_t cap, uint32_t *out_len);
/**
 * 解码 $I。校验：版本 1/2、头长度、路径以 NUL 结尾、无内嵌 NUL、UTF-16 无孤立代理。
 * 返回：OK；BUFFER_TOO_SMALL（*path_len = 需要字节数含 NUL；out_info 已填，path_utf8=NULL/
 *   cap 不足时可先查询）；CORRUPT（字节不合法）；INVALID_ARG（空指针）。
 * 路径 UTF-8 输出含结尾 NUL；成功时 *path_len = 所写字数（含 NUL）。v2 尾部多余字节忽略；
 *   v1 尾部零填充容忍。
 */
stfs_status_t stfs_meta_view_ifile_decode(const uint8_t *buf, uint32_t len,
                                          stfs_meta_view_ifile_info_t *out_info,
                                          char *path_utf8, uint32_t path_cap,
                                          uint32_t *path_len);

/* --- B1.2（2026-12-21）：回收站视图 P2 · .trashinfo 编解码（Linux XDG Trash 纯格式） ----------
 * 规范：freedesktop Trash Specification 1.0。格式：
 *   [Trash Info]\nPath=<URL 转义 UTF-8，/ 保留>\nDeletionDate=YYYY-MM-DDThh:mm:ss\n
 * 解码宽容：首行 [Trash Info]（CRLF 容忍）；重复键取第一次；其它行忽略；DeletionDate 兼容
 *   规范示例的 YYYYMMDDThh:mm:ss 变体；Path 仅解 %XX、拒 %00/非法转义/非法 UTF-8。
 *   编码只写带连字符标准形；不判断时区/夏令时（调用方给本地时间字段）。
 * ========================================================================== */
#define STFS_META_VIEW_TRASHINFO_HEADER "[Trash Info]"
typedef struct stfs_meta_view_local_time {
    uint32_t struct_size;   /* 输入/输出 = sizeof(stfs_meta_view_local_time_t) */
    uint16_t year;          /* 1970..9999（本地时间字段） */
    uint8_t  month;         /* 1..12 */
    uint8_t  day;           /* 1..31（按公历/闰年校验） */
    uint8_t  hour;          /* 0..23 */
    uint8_t  minute;        /* 0..59 */
    uint8_t  second;        /* 0..59 */
    uint8_t  reserved0;     /* 必须 0 */
} STFS_ALIGN8 stfs_meta_view_local_time_t;
/**
 * 编码 .trashinfo。返回 OK（*out_len=实写）；BUFFER_TOO_SMALL（*out_len=需要；out=NULL 可查询，
 *   不写半截）；INVALID_ARG（空指针/空路径/非法 UTF-8/日期字段非法）。
 */
stfs_status_t stfs_meta_view_trashinfo_encode(const char *path_utf8,
                                              const stfs_meta_view_local_time_t *deletion,
                                              uint8_t *out, uint32_t cap, uint32_t *out_len);
/**
 * 解码 .trashinfo。返回 OK；BUFFER_TOO_SMALL（out_deletion 已填、*path_len=需要字节数含 NUL，
 *   path_utf8=NULL/cap 不足可查询）；CORRUPT（缺首行/缺键/坏转义/坏 UTF-8/坏时间）；
 *   INVALID_ARG（空指针）。成功时 *path_len = 所写字数（含 NUL），path_utf8 以 NUL 收尾。
 */
stfs_status_t stfs_meta_view_trashinfo_decode(const uint8_t *buf, uint32_t len,
                                              stfs_meta_view_local_time_t *out_deletion,
                                              char *path_utf8, uint32_t path_cap,
                                              uint32_t *path_len);

/* --- B1.2 视图映射：40 侧接口骨架（2026-12-21；P0 gate-off/裁定后实现，当前 stub 返回 NOT_SUPPORTED）--
 * 三态（设计档 §E.2）：活条目 --view_stage--> IN_VIEW(VIEW 位，簇保留) --view_restore--> 活条目；
 *   IN_VIEW --view_purge/清空--> B1.1 RECYCLE 软删（7d 软池）--sweep--> 释放。
 * 视图对客户端呈现由驱动/05 合成（$RECYCLE.BIN\<SID> / .Trash*）；40 只持有真源条目。
 * 错误码：参数坏 INVALID_ARG；未接线 NOT_SUPPORTED（不假装成功）；不存在 NOT_FOUND；
 *   目标名已被占 NAME_CONFLICT；无权限/保留名 ACCESS_DENIED；缓冲不足 BUFFER_TOO_SMALL。
 * ========================================================================== */
#define STFS_META_VIEW_KIND_WIN_RECYCLE_BIN 1u   /* Win: $RECYCLE.BIN\<SID>（$I/$R） */
#define STFS_META_VIEW_KIND_XDG_TRASH       2u   /* Linux: .Trash/<uid> 或 .Trash-<uid>（files/info） */

typedef struct stfs_meta_view_item {
    uint32_t struct_size;        /* = sizeof(stfs_meta_view_item_t) */
    uint32_t view_kind;          /* STFS_META_VIEW_KIND_*（list 出参；其余入参可忽略/校验） */
    uint32_t is_dir;             /* 1 = 目录（目录项 FLAG_DIR） */
    uint32_t flags;              /* 保留 = 0 */
    uint64_t original_size;      /* 原文件字节数（目录 = 0；子树大小未计） */
    uint64_t deleted_ns;         /* 删除时刻 Unix ns（UTC）；$I 用 FILETIME 转换 */
    uint64_t file_id;            /* 原 file_id（0 = 未知） */
    stfs_subject_t subject;      /* 原对象主体 */
    stfs_subject_t parent;       /* 原父目录主体 */
    uint32_t name_len;           /* original_name 字节数（不含 NUL） */
    uint32_t reserved0;
    char     original_name[STFS_META_MAX_NAME_BYTES + 1u];  /* 原名（UTF-8 含 NUL） */
} STFS_ALIGN8 stfs_meta_view_item_t;

/** 列本卷 IN_VIEW 条目（cap 不足 => BUFFER_TOO_SMALL，*count 给真值；当前骨架返回 NOT_SUPPORTED）。 */
stfs_status_t stfs_meta_view_list(stfs_handle_t volume, uint32_t view_kind,
                                  stfs_meta_view_item_t *out, uint32_t cap, uint32_t *count);
/** 把活条目（parent 下 name）移入 IN_VIEW：隐藏、保留数据簇；out 回填视图条目信息。 */
stfs_status_t stfs_meta_view_stage(stfs_handle_t volume, stfs_handle_t parent,
                                   const char *name, stfs_meta_view_item_t *out);
/** 从 IN_VIEW 还原（item 按 subject/parent/original_name 识别；原名已被占 => NAME_CONFLICT）。 */
stfs_status_t stfs_meta_view_restore(stfs_handle_t volume, const stfs_meta_view_item_t *item);
/** 清空/彻底删除 IN_VIEW（item 指定一条；all!=0 清全部）：转 B1.1 RECYCLE 软删 → 后续 sweep。 */
stfs_status_t stfs_meta_view_purge(stfs_handle_t volume, const stfs_meta_view_item_t *item,
                                   uint32_t all, stfs_meta_recycle_result_t *out);
/** 取卷相对原路径（UTF-8；含 NUL；路径缓冲不足 => BUFFER_TOO_SMALL + *path_len=需要）。 */
stfs_status_t stfs_meta_view_item_path(stfs_handle_t volume, const stfs_meta_view_item_t *item,
                                       char *path_utf8, uint32_t path_cap, uint32_t *path_len);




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
    uint64_t clusters_released; /* **实际放出**的簇数（真交给分配器：冷透的 + 未接线直落的；
                                 * 没冷透的不计 —— 那批由 stats.orphan_clusters 记账。A4 收紧） */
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

/* --- 裁定 §1 后半句（2026-11-13 人类裁定「消费者未建？不等，该做就做」）：**渗透调度器** ----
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
    uint64_t clusters_released;   /* 本轮**实际放出**的簇数（同 stfs_meta_tree_percolate_result_t
                                   * 的口径；没冷透的不计 ⇒ 为 0 时本轮不留痕，见 dir.c） */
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

/* ==========================================================================
 * I7（2026-12-15）：USN 风格变更流的公开查询面（实现在 usn.c）
 * ========================================================================== */

typedef struct stfs_meta_usn_state {
    uint32_t struct_size;
    uint32_t active;      /* 1 = 卷处于已打开状态、变更流在记 */
    uint64_t journal_id;  /* 本挂载的日志身份（重挂载会变：内存态，不持久） */
    uint64_t first_usn;   /* 环里最老一条的 USN；空 = 0 */
    uint64_t next_usn;    /* 下一个待分配的 USN（= 最后一条 + 1） */
    uint32_t count;       /* 环里有效条数 */
    uint32_t capacity;    /* STFS_META_USN_RING */
    uint64_t dropped;     /* 被环满淘汰掉的条数（> 0 = 已截断，调用方须全量重扫） */
    uint32_t reserved0;
    uint32_t reserved1;
} STFS_ALIGN8 stfs_meta_usn_state_t;

/** 读出的记录格式：48 B 头（小端）+ name_len 字节 UTF-8 名 + 0 填充到 8 B 对齐。 */
typedef struct stfs_meta_usn_record_hdr {
    uint32_t struct_size;   /* = 48 */
    uint32_t reason;
    uint64_t usn;
    uint64_t file_id;
    uint64_t parent_id;
    uint64_t timestamp_ns;
    uint32_t name_len;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_meta_usn_record_hdr_t;

/**
 * 查询变更流状态。只读；不改环。
 * 返回：坏卷句柄 ⇒ INVALID_HANDLE；out = NULL ⇒ INVALID_ARG。
 */
stfs_status_t stfs_meta_usn_state(stfs_handle_t volume, stfs_meta_usn_state_t *out);

/**
 * 从 start_usn 起按 USN 递增读出记录（过滤 reason_mask：0 = 全部；否则命中任一原因位）。
 *
 *  - start_usn == 0 或 < first_usn ⇒ 从环里最老一条开始（旧记录已被淘汰，dropped 可见）；
 *  - 只写完整记录；装不下下一条即停（已写出的照常返回 OK）；
 *  - 一条都装不下（out_cap 太小）⇒ BUFFER_TOO_SMALL，out_len/out_count = 0、
 *    out_next_usn = 那条记录的 USN（调用方扩容后从同一 USN 重试）；
 *  - 读尽 ⇒ out_next_usn = 当前 next_usn（"下次从这里接着问"，与 Windows 语义同形）。
 * out_len / out_count / out_next_usn 必填（NULL ⇒ INVALID_ARG）。
 */
stfs_status_t stfs_meta_usn_read(stfs_handle_t volume, uint64_t start_usn, uint32_t reason_mask,
                                 uint8_t *out, uint32_t out_cap, uint32_t *out_len,
                                 uint32_t *out_count, uint64_t *out_next_usn);

/**
 * 挂载期引用计数 attach —— **按字节给缓冲**的公开入口（task-208）。
 *
 * 05 的 `meta_mem` 尾追加了 `refcount_entries / refcount_entries_bytes / refcount_enable`
 * （fs-api-design/stfs.h），但 05 不 include 40 的包内头（`meta_internal.h`）⇒ 给一个
 * 只认字节、不暴露 `stfs_meta_refc_entry_t` 的公开入口：
 *   · 条目大小 16 B（内部 `sizeof(stfs_meta_refc_entry_t)` 是唯一真值，这里不写死）；
 *   · `entries == NULL`、`entries_bytes < 16` 或 `entries_bytes % 16 != 0` ⇒ INVALID_ARG；
 *   · 其余语义与内部 `stfs_meta_refcount_attach(ctx, entries, capacity)` 逐字相同：
 *     启用 → 装载盘上的表 → 表缺失/损坏时按对象图重建（视图挂载上不重建，如实拒绝）。
 */
stfs_status_t stfs_meta_refcount_attach_bytes(stfs_meta_context_t *ctx, void *entries,
                                              uint32_t entries_bytes);
/** 挂载期引用计数开关状态 / 表读数 / 不变量自检（观测面；只读）。 */
uint32_t stfs_meta_refcount_enabled(const stfs_meta_context_t *ctx);
uint32_t stfs_meta_refcount_live_count(const stfs_meta_context_t *ctx);
stfs_status_t stfs_meta_refcount_check(const stfs_meta_context_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* STFS_META_H */

/**
 * **允许子卷视图挂载可写**（task-190 / 件190；默认 **0 = 行为逐字不变**）。
 *
 * 现状（改前）：`opts->subvol` 走到 `stfs_meta_mount_view_route()` 之后，挂载被**无条件**
 * 置只读（ledger.c 的 6a 段）⇒ 子卷根没有回写路径，判据②（写源 ⇒ 克隆读旧内容；
 * 写克隆 ⇒ 源不受影响）只能靠「根切换模型」在测试里模拟，不是产品路径。
 *
 * 本位置位后允许两条**只针对子卷**的放宽（快照视图仍然恒只读：它是冻结视图）：
 *   · 挂载不再强制 `read_only = 1`；
 *   · 提交时把新的子卷根**写回子卷表条目**，而**不是**写进总账的 `subject_table_cluster`
 *     —— 那一位必须永远指向**主卷**的根，否则一次子卷写就把整卷命名空间换成克隆的。
 *
 * 硬前置（做不到就**如实拒绝**，不假装能写）：`refcount_on` 必须开着 —— 子卷根是
 * **共享**对象（主卷 / 快照 / 其它克隆都可能指着同一版），释放它只能靠引用计数
 * 「减一条边、归 0 才真回收」；没有记账就释放等于提前归还别人还在用的簇。
 * 判据说在**提交**而不是挂载：引用计数的启用入口按架构是挂载之后的
 * `stfs_meta_refcount_attach()`，挂载期判它会让「永远满足不了」成为常态。
 *
 * 谁能设本位：40 的挂载标志是**调用方直填**的既有面（05 的 `ea_volume_open` 只映射
 * `STFS_MOUNT_INIT_TABLES` 一位，其余位原样透传，见 assembly.c:738 的注释）。
 */
#define STFS_META_OPEN_SUBVOL_WRITABLE (1u << 4)
/* ★2026-12-16（SELFHEAL 2，路 B）：**脏位自写**的 40 侧内部标志（默认 0 = 关）。
 * 只有挂载时显式带上这一位的上下文，`stfs_meta_ledger_attr_mark()` 才被允许把 vol_attrs
 * 写回盘上（两份总账）；不带 ⇒ NOT_SUPPORTED、一个字节都不写。为什么要有它：写卷属性
 * 是「**证明它坏了**」的判词，只能由显式动作（判红后的标记/修复 CLI）发出 —— 挂载/打开
 * 本身不写、也不能被默认路径顺手写进去。 */
#define STFS_META_OPEN_ATTR_MARK (1u << 5)
/** SELFHEAL 2（task-212）：② 态无账只读挂载（40 侧内部标志，默认关）。
 *  由 05 的映射点从公开位 STFS_MOUNT_ALLOW_DAMAGED_RO 映射而来（唯一映射点）。
 *  只读 + 本位置位时：总账不可用 ⇒ 不拒绝，而是无账只读打开（degrade_reason=
 *  DAMAGED_NO_LEDGER、tables_present=0、dirty=FROM_CRASH）；不置位时行为逐字不变。 */
#define STFS_META_OPEN_DAMAGED_RO (1u << 6)
