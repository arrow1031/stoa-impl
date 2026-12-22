/*
 * journal.h — StFS 开发包 50（日志体系与恢复）对外调用面
 * ============================================================================
 *
 * 归属：开发包 `50-日志体系与恢复`。依赖方向只允许向上：50 依赖 20/30/40；
 * 被 60/70/80/90/A0/B0 消费。
 *
 *   · `70`/`90`：写目录项时**只**用本包的"条目读写 + 头记录构造"，条目区/数据区
 *     边界以本包头记录自述为准（`50` 是这条规则的**所有者**）；
 *   · `80`/`A0`：装配与诊断用 `locate` / `probe`；
 *   · `B0`：只读路径用 `head_verify` / `head_read`（零分配、freestanding 可编译）；
 *     前缀解析 `head_parse` 属格式实现面（`journal_internal.h`），不对外。
 *
 * 本包实现的范围与显式边界：
 *   ✅ 头记录构造/自验证（`AC-50.2`）、父日志条目编解码（`AC-50.3`）、O(层数) 直寻
 *      （`AC-50.1`）、总账降级链如实上报（`AC-50.9`）、日志区落位（`AC-50.4` 实现面）、
 *      升降层执行（`AC-50.5`/`.6`/`.7`）、检查点自上而下 + 树自洽（`AC-50.8`）、
 *      重放计时（`AC-50.10`）、分片恢复（`AC-50.11`）。
 *   ⛔ **日志重放对目录项载荷的语义**（那是 `70`/`90` 的字节）——本包只定位、校验、计数。
 *   ⛔ **移交窗口的世代语义**（`AC-50.12` / `.13`）→ 留给下一批。
 *
 * 术语纪律：本头的 `layer` 一律指**数据层**（顶层/中间层/底层，固定 3 层）；
 *   `STFS_SAFEPATH_MAX_DEPTH = 16` 是**契约层**深度，两者不换算（`10-公共约定` §1）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_JOURNAL_H
#define STFS_JOURNAL_H

#include "stfs.h"
#include "storage.h"              /* 包 30：簇读写与几何（只用 storage.h 第 1~14 节） */
#include "meta.h"                 /* 包 40：总账视图与降级链（meta_internal.h 禁用） */
#include "stfs_journal_layout.h"  /* 本包磁盘格式 */

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 0. 本包自有的返回码
 *
 * 错误码全表在 `stfs.h`（负值域）。**中断点注入**是"长操作可中断续作"的机制
 * （`AC-50.8` 的逐点中断），它不改变任何盘上语义，也不属于通用错误分类，
 * 故由本包自持。用 `#ifndef` 守卫：若 `stfs.h` 将来收录同名码，本定义自动让位，
 * 不重定义、不遮蔽。
 * ========================================================================== */
#ifndef STFS_ERR_INTERRUPTED
#define STFS_ERR_INTERRUPTED (-1101)
#endif

/* ==========================================================================
 * 1. 标志、状态与上下文
 * ========================================================================== */

/** 一个物理区域的簇区间（半开 `[start_cluster, start_cluster + clusters)`）。 */
typedef struct stfs_journal_zone {
    stfs_cluster_t start_cluster;
    uint32_t       clusters;
    uint32_t       reserved0;
    uint32_t       reserved1;
} STFS_ALIGN8 stfs_journal_zone_t;

/** 一段簇区间（半开），用于空闲清单与分配结果。 */
typedef struct stfs_journal_range {
    stfs_cluster_t start_cluster;
    uint32_t       clusters;
    uint32_t       reserved0;
    uint32_t       reserved1;
} STFS_ALIGN8 stfs_journal_range_t;

/** 上下文魔数（open 写入；用于识别过期/未初始化的句柄）。 */
#define STFS_JOURNAL_CONTEXT_MAGIC UINT64_C(0x314C524A53465453) /* "STFSJRL1" LE */

/** 挂载标志（`stfs_journal_context_t::flags`）。 */
#define STFS_JOURNAL_OPEN_READ_ONLY (1u << 0) /* 任何写路径返回 READ_ONLY */
/** 显式同意"降级使用副总账"（与包 40 的 `STFS_MOUNT_ALLOW_DOWNGRADE_SECONDARY` 同取向）。 */
#define STFS_JOURNAL_OPEN_ALLOW_DEGRADE (1u << 1)
/**
 * **关闭"提交点保序"**（B9/T2；与包 40 的 `STFS_META_OPEN_NO_COMMIT_BARRIER` 同口径）。
 *
 * 默认**开**：本层每个**提交点**（日志区头记录写入）之前先调一次 `stfs_st_flush()`
 * 下发设备屏障——"先溢出段/先数据、后提交点"的顺序因此被钉死。
 * 关掉它 = 在可重排设备上**失去该顺序保证**，故只接受**显式**标志（不是静默降级）。
 * 设备无屏障原语时照常提交，并由 `stfs_journal_stats_t::device_barrier_missing` 如实计数。
 */
#define STFS_JOURNAL_OPEN_NO_COMMIT_BARRIER (1u << 2)
/**
 * ★2026-12-03（C3 可关）：**关掉日志区翻新**。置位后检查点完成时不再翻新，
 * 行为逐字回到 2026-12-03 之前（entry_count 只增不减 ⇒ 满后永久 -90）。
 * 只用于对拍与回退，默认不置位。
 */
#define STFS_JOURNAL_OPEN_NO_ROLL_GENERATION (1u << 3)
/**
 * ★2026-12-14（判据③ 的单点最大收益）：**本层提交点的顺序由调用方屏障覆盖**。
 *
 * 置位后，**只有**来自 40 提交点桥（`stfs_journal_wire_meta_commit`）的那次追加会
 * 在写头记录之前**跳过本层自己的设备屏障**（头簇照写、提交点语义不变）；顺序改由
 * 调用方在桥返回之后、落自己的提交点之前下发的那一次屏障承担。默认不置位 ⇒
 * 逐字回到改前行为（每次提交点前一次屏障）。
 *
 * **为什么调用方那次（40 的 C2）能覆盖日志写** —— 逐行证据：
 *   · 桥在 `cow.c:1389` 被调用，C2 屏障在 `cow.c:1429` ⇒ 桥**严格早于** C2；
 *     两者之间没有任何设备写（`cow.c:1405-1428` 只有注释与判据），所以桥写下的
 *     溢出条目簇与头簇都在 C2 之前发到设备；
 *   · 两个上下文**同设备、同屏障回调**：驱动把同一份 `st_host`（`cookie` = 同一个
 *     DEV、`barrier` = `WinFlushBarrier`）分别交给 40（`stfs_win.c:8311/8349`）与
 *     50（`stfs_win.c:6722`），设备对象同为 `&d->spdev`（`stfs_win.c:6711/8325`）；
 *   · `WinFlushBarrier` 下发的是 `IRP_MJ_FLUSH_BUFFERS`（`stfs_win.c:5081-5090`），
 *     作用于**整个目标设备**，而不是「某个句柄自己写下的那些字节」⇒ 它同样覆盖 50
 *     经自己句柄写下的日志簇。
 *   ⇒ 本层那次屏障在这条路径上是**重复**的：它保证的「先溢出段、后提交点」，C2 用
 *     **更晚的一次**设备级屏障一并保证。
 *
 * 边界（不许含混）：
 *   · 只覆盖**桥路径**。建区（`head_init` 后的首写）、`head_roll_generation`、直连
 *     `entry_append` 等提交点**仍各自下发屏障** —— 它们的调用方没有「写后补屏障」的
 *     约定，把它们也并进去就是凭空少一道顺序保证；
 *   · 与 `STFS_JOURNAL_OPEN_NO_COMMIT_BARRIER` 不同：那个是**全层**放弃顺序保证
 *     （没有任何覆盖），这个只放弃「R-b 路径这一份」，前提是调用方真的下发 C2；
 *   · 崩溃窗口的残余：头簇落盘之后、C2 屏障完成之前掉电，可能留下「头记录说有这么
 *     一条、溢出条目却还没落」的半截 —— 这正是重放侧早已按 `truncated` 如实上报的
 *     形态（`checkpoint.c` 的截断用例），且那一笔事务**没有**总账提交点（阶段 D 在
 *     C2 之后）⇒ 不构成「提交了但读不到日志」。
 */
#define STFS_JOURNAL_OPEN_CALLER_BARRIER (1u << 4)

/** 上下文状态。 */
#define STFS_JOURNAL_STATE_CLOSED 0u
#define STFS_JOURNAL_STATE_OPEN   1u

/** 调用方需提供的工作缓冲：前半头记录工作区、后半溢出条目簇工作区（各 `payload_bytes`）。 */
#define STFS_JOURNAL_SCRATCH_BYTES(payload_bytes) (2u * (payload_bytes))
/** 头记录工作区在 `scratch` 内的偏移（`locate` / `entry_append` 用）。 */
#define STFS_JOURNAL_SCRATCH_HEAD_OFF  0u
/** 溢出条目簇工作区在 `scratch` 内的偏移（`entry_read` / `entry_append` 用）。 */
#define STFS_JOURNAL_SCRATCH_ENTRY_OFF(payload_bytes) (payload_bytes)

/** 观测计数（`AC-50.1` 的读次数口径在此可核；非"仅测试可见"）。 */
typedef struct stfs_journal_stats {
    uint32_t struct_size;
    uint32_t reserved0;
    uint64_t head_reads;            /* 头记录读次数（每层一次 ⇒ 定位读数的上界） */
    uint64_t entry_reads;           /* 条目读次数（仅溢出条目才发生） */
    uint64_t entry_writes;          /* 条目追加导致的簇写次数 */
    uint64_t locates;               /* locate 调用次数 */
    uint64_t located_steps;         /* 累计走过的层数（= Σ depth） */
    uint64_t head_crc_failures;     /* 头记录校验失败次数（含版本/魔数不符） */
    uint64_t entry_check_failures;  /* 条目校验字节不符次数 */
    uint64_t ledger_degraded_reads; /* 走到副总账的次数（降级可见性计数） */
    /**
     * **输入侧**提前跳过的坏簇数（`stfs_journal_bad_probe_set` 注册的探针"查得到 ⇒ 坏"）。
     *
     * 为什么单独计数：它把"**提前知道**"与"**靠读失败才知道**"区分开——两者的报告必须逐项
     * 同义（`AC-50.11`），但成因不同。下游据此能判断"这次恢复有没有拿到坏道位图信息"，
     * **不需要**去猜（纪律三：不静默）。
     */
    uint64_t bad_cluster_skips;
    /**
     * 提交点屏障（B9/T2）：在**提交点之前**成功下发设备屏障的次数
     * （提交点 = 日志区头记录写入；每次提交恰一次，与一次追加几条**无关**）。
     */
    /**
     * 日志区**翻新成下一代**的次数（entry_count 归零 + generation 递增）。
     * 只在"条目到高水位（≥75%）且检查点已完成"时发生；每次翻新都意味着此前的条目区**整体退役**。
     */
    uint64_t generations_rolled;
    uint64_t commit_barriers;
    /**
     * **设备无屏障原语**而如实降级的提交次数：提交照常成功，但顺序保证可见地降级
     * （`stfs_st_flush` 回报 `device_barrier = 0`）。单独计数而不是什么都不记 ——
     * **不假装**屏障已下发。
     */
    uint64_t device_barrier_missing;
    /**
     * **open 时对包 40 的原子接线**（裁定 2026-11-12：open 成功 ⇔ 已绑好 40）。
     *
     * 为什么必须可观察：驱动侧原先自己调 `stfs_meta_journal_bind()`/`set_commit_hook()`，
     * 现在这两步搬进 `stfs_journal_open_ex()`。搬进去之后，驱动**看不到自己那两行了** ——
     * 若没有计数，"到底绑没绑"就只剩一个间接推断（去问 40）。三个计数把三种结局分开：
     *   · `meta_bind_ok`      —— 本次 open 真的绑上了（钩子已挂）；
     *   · `meta_bind_skipped` —— 调用方没给 `meta_handle` ⇒ 按契约不绑（**不是失败**，是"没这个意图"）；
     *   · `meta_bind_failures`—— 绑/挂钩子失败 ⇒ 本次 open 已回滚成"未开"（见下）。
     * 三者互斥且**每次 open 恰加一**，所以 `ok + skipped + failures == 成功+失败的 open 次数`
     * 本身就是一条可核对的不变量。
     */
    uint64_t meta_bind_ok;
    uint64_t meta_bind_skipped;
    uint64_t meta_bind_failures;
} STFS_ALIGN8 stfs_journal_stats_t;

/**
 * 恢复探测报告：**日志层对"采用了哪一份总账、为什么"的如实陈述**（`AC-50.9`）。
 * 50 必须把"来源 + 原因"一路带上去，**不得静默降级**（`10-公共约定` §4 纪律三）。
 */
typedef struct stfs_journal_recovery_report {
    uint32_t       struct_size;
    uint32_t       valid;            /* 1 = 至少一份总账副本可用（数据面可信） */
    uint32_t       source;           /* stfs_journal_source_t：**实际采用的那一份** */
    uint32_t       reason;           /* stfs_journal_degrade_reason_t：为什么是它 */
    uint32_t       degraded;         /* 1 = 未采用主副本（等价于 source != PRIMARY） */
    uint32_t       copies_differ;    /* 两份副本 txn_id 不一致（半写窗口的观测面） */
    uint32_t       secondary_corrupt;/* 副总账不可信 */
    uint32_t       ext_invalid;      /* 该副本的元数据表指针不可信（40 的 ext_valid == 0） */
    stfs_txn_id_t  txn_id;           /* 采用副本的事务号 */
    stfs_cluster_t root_log_cluster; /* 日志树根日志区起始簇（B7：地址域 u64） */
    stfs_cluster_t checkpoint_cluster; /* B7：地址域 u64 */
    uint32_t       reserved0;
    uint64_t       journal_total_bytes;
} STFS_ALIGN8 stfs_journal_recovery_report_t;

/** 报告里的"来源"（**只有两个取值，没有"未知"**：不知道就等于没探测成功）。 */
#define STFS_JOURNAL_SOURCE_PRIMARY   0u /* 主总账 */
#define STFS_JOURNAL_SOURCE_SECONDARY 1u /* 副总账（降级） */

/** 报告里的"原因"（为什么采用这一份）。 */
#define STFS_JOURNAL_REASON_NONE                  0u /* 主副本健康可用 */
#define STFS_JOURNAL_REASON_PRIMARY_CORRUPT       1u /* 主副本校验不过 → 降级到副副本 */
#define STFS_JOURNAL_REASON_COPIES_DIFFER         2u /* 主可用，但两份 txn_id 不一致（半写窗口） */
#define STFS_JOURNAL_REASON_SECONDARY_CORRUPT     3u /* 副副本不可信（主仍可用，如实回报） */
#define STFS_JOURNAL_REASON_BOTH_CORRUPT          4u /* 两份皆不可信：终局，valid == 0 */
/** 探测本身失败（IO 错误 / 上下文不合法）：**来源未知**，不代表"两份都坏"。 */
#define STFS_JOURNAL_REASON_PROBE_FAILED          5u

/** 探测选项。 */
typedef struct stfs_journal_probe_options {
    uint32_t struct_size;
    /** 1 = 显式同意降级到副总账；0 时降级即返回 `LEDGER_PRIMARY_CORRUPT`（out 仍有效）。 */
    uint32_t consent_degrade;
} STFS_ALIGN8 stfs_journal_probe_options_t;

/**
 * 日志上下文（**调用方提供内存**；open 填充内部状态，之后调用方只读）。
 *
 * 为什么自带一份 `stfs_st_context_t` 而不是借用 40 的：40 的上下文归 40 所有，
 * 50 借用它会形成"两个所有者写同一份状态"的隐患。
 */
typedef struct stfs_journal_context {
    /* —— 调用方填充 —— */
    uint32_t struct_size;              /* = sizeof(stfs_journal_context_t) */
    uint32_t flags;                    /* STFS_JOURNAL_OPEN_* */
    stfs_st_context_t storage;         /* 包 30 上下文（safe / scratch / flags 由调用方填） */
    stfs_meta_context_t *meta;         /* 包 40 上下文；NULL = 不做总账探测（须显式给 root） */
    uint8_t *scratch;                  /* STFS_JOURNAL_SCRATCH_BYTES(payload_bytes) */
    uint32_t scratch_bytes;
    uint32_t reserved0;

    /* —— open 填充（之后只读） —— */
    uint64_t magic;                    /* = STFS_JOURNAL_CONTEXT_MAGIC */
    uint32_t state;                    /* STFS_JOURNAL_STATE_* */
    uint32_t read_only;
    stfs_handle_t storage_handle;      /* 包 30 句柄 */
    stfs_handle_t meta_handle;         /* 包 40 的卷句柄（open 时由 opts 或 ctx->meta 定） */
    uint32_t cluster_size;
    uint32_t payload_bytes;
    stfs_cluster_t root_cluster;       /* 日志树根日志区起始簇 */
    uint32_t reserved1;
    stfs_journal_recovery_report_t recovery; /* 装载时探得的总账来源事实链 */
    stfs_journal_stats_t stats;

    /*
     * 移交窗口的**待办**（唯一持久的窗口状态）。判定与执行之间隔着窗口边界，
     * 这段间隙必须有地方放，否则窗口就退化成"边判定边移交"（`AC-50.13` 禁止）。
     */
    uint32_t window_active;
    uint32_t window_subject_count;
    uint64_t window_id;
    stfs_subject_t window_subject[16];
    stfs_subject_t window_target[16];
    uint32_t reserved3;
    uint32_t reserved4;

    /*
     * 本窗口的**累计账**（window_begin 清零、window_commit 逐步累加、window_status 只读）。
     *
     * 为什么放进上下文而不是留在 window_commit 的局部变量里：window_status 必须回答
     * "当前窗口里累计了什么"，而"一个事实只有一份数字"（10-公共约定 §14.4）不许
     * commit 与 status 各记一套。故这三项是**唯一账本**，window_commit 的 out 是它的投影。
     *
     * **诚实的边界**（人类 2026-11-11 裁定 A1）：50 的移交在 window_commit 的窗口边界上
     * **一次性执行**（layer.c 的 §3），开窗期间不做任何移交 ⇒ 开窗时 window_status
     * 读到的累计**恒为 0**。这不是缺陷，是"边界才执行"的直接推论；window_status 的可观测
     * 价值在于三件事：① 当前窗口号；② empty_window（窗口里有没有待办）；③ 把"**没窗口**"
     * 与"**空窗口**"分成两个事实（前者 STFS_ERR_NOT_FOUND，后者 STFS_OK + empty_window == 1）。
     */
    uint32_t window_handed_over;      /* 本窗口已移交的主体数 */
    uint32_t window_mutated_count;    /* 本窗口已发生世代变化的主体数 */
    uint32_t window_crossed_half;     /* 本窗口内**有资格**移交的主体数（≠ 已移交） */
    uint32_t reserved5;
    stfs_subject_t window_mutated[STFS_META_HANDOVER_MAX_MUTATIONS];
} STFS_ALIGN8 stfs_journal_context_t;

/** 装载选项。 */
typedef struct stfs_journal_open_options {
    uint32_t struct_size;
    uint32_t flags;                /* 见 STFS_JOURNAL_OPEN_* */
    uint32_t cluster_size;         /* 0 = 取 ctx->storage.geometry.cluster_size */
    uint32_t consent_degrade;      /* 1 = 显式同意降级到副总账（纪律三） */
    stfs_cluster_t root_cluster;   /* 0 = 取总账（此时 ctx->meta 必须非 NULL） */
    /**
     * 包 40 的**卷句柄**（= `stfs_meta_context_t::storage_handle`）。
     * 40 的主体接口以**卷句柄**为入口，而 40 的上下文是调用方借给 50 的；50 不去猜
     * 这个句柄——猜就是"两个所有者读同一份私有字段"。不给（= `STFS_HANDLE_INVALID`）
     * 时窗口类接口返回 `INVALID_HANDLE`，如实拒绝。
     */
    stfs_handle_t meta_handle;
    uint32_t reserved1;
} STFS_ALIGN8 stfs_journal_open_options_t;

/* ==========================================================================
 * 2. 头记录（本包磁盘格式的唯一实现点）
 * ========================================================================== */

/** 头记录构造参数（**不落盘**；写盘由调用方经包 30 的簇写完成）。 */
typedef struct stfs_journal_head_init_options {
    uint32_t struct_size;
    uint32_t layer;                /* STFS_JOURNAL_LAYER_*（数据层） */
    uint32_t folder_id;            /* 本日志区所属文件夹 ID */
    uint32_t parent_folder_id;     /* 0 = 根 */
    uint32_t parent_slot;          /* 本日志区在父条目区中的槽位 */
    uint32_t log_clusters;         /* 本日志区总簇数（≥ 1） */
    uint32_t entry_area_clusters;  /* 条目区簇数（0 = 1：只有头簇内联段） */
    uint32_t data_cluster;         /* 数据区起始（日志区内簇偏移；0 = 紧跟条目区） */
    uint32_t data_clusters;        /* 数据区簇数 */
    uint32_t flags;                /* 头记录 flags（v1 必须为 0） */
    uint64_t generation;           /* 世代号（0 = 首建即 1；0 是非法世代） */
} STFS_ALIGN8 stfs_journal_head_init_options_t;

/**
 * 把日志区翻新成下一代（只解决"条目到高水位"这一件事）：
 *   entry_count = 0、generation += 1，其余几何（层/所属文件夹/簇布局）逐字保留。
 *
 * 调用前提（调用方负责）：该日志区的条目**全部已被检查点越过**。本函数不判断这一点，
 * 也不推进检查点——它只做"计数归零 + 世代递增"这一次头记录改写。
 * 翻新的合法性由"检查点完成"定义（判据唯一），故调用点在 50 的 checkpoint 完成处。
 *
 * 高水位：要求 entry_count*4 >= entry_capacity*3（≥75%，2026-12-20 PROPOSAL §9 Q1 裁定）
 *   才写盘；低于此**不做任何写**，直接返回 STFS_OK 并带出当前世代（幂等、可反复调用）。
 *   所以调用点不需要自己判断用量。
 *
 * 崩溃一致性：只改写头记录一个簇，与每次追加日志时改头记录走**同一条 head_write 路径**
 *（同一提交点、同一次设备屏障），没有引入新的写入序列，因此不新增崩溃窗口。
 *
 * out_generation（可为 NULL）返回翻新后的世代号；未翻新时返回当前世代。
 */
stfs_status_t stfs_journal_head_roll_generation(stfs_journal_context_t *ctx,
                                                stfs_cluster_t log_cluster,
                                                uint64_t *out_generation);
/** 在调用方缓冲里构造一个**空日志区**的头记录（含 CRC；不落盘）。 */
stfs_status_t stfs_journal_head_init(uint8_t *head, uint32_t head_bytes,
                                     const stfs_journal_head_init_options_t *init);

/**
 * 头记录**自验证**：只吃这一段字节，不读盘、不看父条目、不看总账。
 *
 *   `STFS_OK`                     魔数 / 版本 / 自描述一致 / CRC 全过；
 *   `STFS_ERR_CORRUPT`            身份或版本自洽但 CRC 不符（含保留字节被改）、
 *                                 **或 `entry_stride` 不符**（单一格式：宽度字段必须恰等于
 *                                 `STFS_JOURNAL_PARENT_ENTRY_BYTES`；不按宽度分叉，故报腐败）；
 *   `STFS_ERR_VERSION_MISMATCH`   魔数自洽但版本不是本实现认识的版本；
 *   `STFS_ERR_NOT_SUPPORTED`      仅剩"宿主字节序/平台能力"一类（见实现）；
 *   `STFS_ERR_INVALID_ARG`        空指针 / `head_bytes` 小于最小头记录。
 */
stfs_status_t stfs_journal_head_verify(const uint8_t *head, uint32_t head_bytes);

/* 自验证通过后读前缀（`stfs_journal_head_parse`）是**格式实现面** ⇒ 声明已收窄到
 * `journal_internal.h`（2026-11-13 公开面收窄批；库外零消费者）。对外读头请用 `head_read`。 */

/**
 * 从盘上读一个日志区的头记录（**一次簇读**）并自验证。
 * `head_out` 由调用方提供（≥ `head_bytes`），原始字节留在里面供 `entry_read()` 使用。
 */
stfs_status_t stfs_journal_head_read(stfs_journal_context_t *ctx,
                                     stfs_cluster_t log_cluster,
                                     uint8_t *head_out, uint32_t head_bytes,
                                     stfs_journal_head_prefix_t *out_prefix);

/** 把一段已构造好的头记录写到盘上（一次簇写；只读上下文返回 `READ_ONLY`）。 */
stfs_status_t stfs_journal_head_write(stfs_journal_context_t *ctx,
                                      stfs_cluster_t log_cluster,
                                      const uint8_t *head, uint32_t head_bytes);

/**
 * 就地改写头记录的 `layer` 与 `generation`（**只动这两处**，条目区原样保留）。
 *
 * 存在的理由：`stfs_journal_head_init()` 会把整段头记录清零再填，用它来"改层"
 * 会把内联段里已写的父日志条目一并抹掉——那是"降层后日志树自己断掉"的缺陷形态。
 *
 * 已经是目标层时返回 `STFS_ERR_ALREADY_EXISTS`（**不递增世代**：没有权威性变更）。
 */
stfs_status_t stfs_journal_head_patch_layer(stfs_journal_context_t *ctx,
                                            stfs_cluster_t log_cluster, uint32_t layer,
                                            uint64_t *out_generation);

/* ==========================================================================
 * 3. 父日志条目（15 B；与通用索引条目 12 B 不是同一结构）
 * ========================================================================== */

/* 15 B 父条目的编解码（`entry_encode` / `entry_decode`）是**格式实现面** ⇒ 已收窄到
 * `journal_internal.h`（2026-11-13）。线格式契约在 `stfs_journal_layout.h`；
 * 对外请用 `entry_append` / `entry_read`，不要自己编解码（那会是第二份口径）。 */



/**
 * 读第 `slot` 个父日志条目。
 * `head` / `head_bytes` 是**已自验证的原始头记录**（`stfs_journal_head_read()` 的输出）。
 *
 * **读计数契约（`AC-50.1` 的口径）**：`slot` 落在头簇内联段时**零额外读**；
 * 落在溢出段时**恰好多一次簇读**。故定位深度 d 的总读次数是 `d + 1`（内联）。
 */
stfs_status_t stfs_journal_entry_read(stfs_journal_context_t *ctx,
                                      stfs_cluster_t log_cluster,
                                      const uint8_t *head, uint32_t head_bytes,
                                      uint32_t slot,
                                      stfs_journal_parent_entry_t *out);

/**
 * 追加一条父日志条目（= 批量追加的 `count == 1` 退化：读改写头记录 = 1 次头读 + 1 次头写；
 * 溢出段另加 1 次簇读 + 1 次簇写，同簇多条合并成一次写）。
 * **本函数不分配空间**：容量在建区时定死，用满即 `STFS_ERR_JOURNAL_FULL`。
 * `out_slot` 回填落位的槽位下标。
 */
stfs_status_t stfs_journal_entry_append(stfs_journal_context_t *ctx,
                                        stfs_cluster_t log_cluster,
                                        const stfs_journal_parent_entry_t *entry,
                                        uint32_t *out_slot);

/* **批量追加**（`entry_append_batch`）是单条追加与整链追加的共同实现面 ⇒ 声明已收窄到
 * `journal_internal.h`（2026-11-13）。对外用 `entry_append`（单条）或
 * `payload_link_append_chain`（整链，一次提交）。 */

/* ==========================================================================
 * 3c. 载荷链接条目（B10 追加：本包**只认结构**，不解释载荷）
 *
 * `tag` 的取值域与 `value` 的含义**归归属层**——70 分配/脚印、40 元数据意图、90 标记层
 * 各自解释自己的记录类型；本包只做两件事：按结构落位/回读两个槽，以及在重放时把**原始
 * 条目**交给接线表选中的解码器（`stfs_journal_replay_wired()`，见 §7.1）。
 * 因此本包**不为 `tag` 设枚举**：那会把归属层的语义偷进格式层（INV-4）。
 * ========================================================================== */

/* 单条载荷链接追加（`payload_link_append`）是整链与提交点桥的共同实现面 ⇒ 声明已收窄到
 * `journal_internal.h`（2026-11-13）。对外用 `payload_link_append_chain`（一次提交）或
 * `stfs_journal_wire_meta_commit`（40 提交点 → 日志）。 */

/**
 * **一次追加一条链**（`links[0..count-1]`，`count ∈ [1, STFS_JOURNAL_PAYLOAD_LINK_MAX_ENTRIES]`）。
 *
 * 为什么要"链"而不是"一条更大的条目"：父条目步长是 **15 B**，一格只能放"一个 u64 + 一个 u32"
 * （§5 的编译期断言钉住 15 B）——**改步长就是改格式版本**，不是承载更多信息的手段。
 * 一条链承载 N 个槽对，链序 = 追加序 = **槽位单调递增**（`out_slot[i] == out_slot[0] + i`）。
 *
 * ★★ **`out_slot` 是数组，必须能放 `count` 个 `uint32_t`**（= `sizeof(uint32_t) * count` 字节）。
 *   只传一个 `uint32_t` ⇒ `count > 1` 时会往调用方栈上多写 `(count-1)` 个 u32：
 *   实测 `count = 5` 写穿 **16 B**，砸掉调用方的返回地址。现场特征是**布局摇奖**：
 *   只在 `-O1`/`-O2` 且从**非 main 帧**调用时崩，`-O0` 或「从 main 直接调」都侥幸通过。
 *   （2026-11-13 的 PURE50 复现即此：调用方 `uint32_t slot;` 应为 `uint32_t slots[count];`）
 *   本包不为这个契约设运行期护栏 —— 长度是**调用方**的事实；但本包的用例把它钉住
 *   （`test/test_main.c` 断言 `slots[i] == slots[0] + i`，`test_zone_plan.c` 另加哨兵用例）。
 *
 * · **要么整条链落位、要么一条不落**：走批量追加 ⇒ 提交点仍是头记录那一次写，
 *   中断只会留下**不可见**的溢出条目（这正是"脚印登记必须在释放之前"能成立的理由）；
 * · 链上任一条的某个槽为 0 ⇒ 整条链 `STFS_ERR_INVALID_ARG`，**一条也不动盘**。
 */
stfs_status_t stfs_journal_payload_link_append_chain(stfs_journal_context_t *ctx,
                                                     stfs_cluster_t log_cluster,
                                                     const stfs_journal_payload_link_t *links,
                                                     uint32_t count, uint32_t *out_slot);

/**
 * R-b：**40 提交点 → 本包日志的薄桥**（装配层把它注册进 40，见 meta.h `stfs_meta_journal_hook_t`）。
 *
 * 签名与 `stfs_meta_journal_hook_t` **逐字相同** ⇒ 本身即回调，不需要第二层适配：
 * `journal` 是 40 里 `stfs_meta_journal_bind()` 交进来的**不透明指针**（真身 = 本上下文）。
 *
 * 落位方式：复用 §3c 的**载荷链接条目**（`type = ..._TYPE_PAYLOAD_LINK`，**非树边**），
 * 而**不是**父条目 —— 父条目 `child_cluster` 是"子日志区簇号"的树边语义，拿它记"提交发生了"
 * 会凭空插一条假树边、污染树自洽判定。`.value = 事务号`、`.tag = 本次写下的对象数`：
 * 这两个槽的解释**归 40**（journal.h §3c：本包只认结构，`tag` 取值域归归属层）。
 *
 * · `struct_size` 两级校验（上下文与事实）⇒ 版本漂移即 `STFS_ERR_INVALID_ARG`；
 * · `objects_written == 0`（只动世代、无对象写入）⇒ **无事实可陈述**，不落条目、返回 `STFS_OK`；
 * · 其余非 0 校验（如 `txn_id == 0`）由 `stfs_journal_payload_link_append` 在**动盘之前**拒绝；
 * · 返回非 `STFS_OK` ⇒ 40 **不落提交点**（WAL 顺序：日志先、提交点后）。
 *
 * ★ **"桥坏了"与"提交失败"是两个事实，不许混成一个返回码**（实测教训，2026-11-12）：
 *   · **桥不存在**（未注册 / 已解绑）⇒ 提交**照常成功**，只是**不留痕**。
 *     `stfs_meta_edit_commit()` 的条件是 `journal_ready && journal_hook != NULL`，
 *     两者缺一就整段跳过 —— 这是"未注册 ⇒ 零行为变化"那条纪律的直接后果。
 *   · **桥被调用且返回非 OK** ⇒ 提交**失败**（不落提交点）：日志先于提交点，崩在中间只留不可见条目。
 *   ⇒ 所以**不要**为了让"提交能成功"去动桥（摘掉桥、改成恒返回 OK 都行得通，但那是把留痕义务偷偷取消）；
 *     也**不要**把"没留痕"当成"提交失败"上报 —— 那是两个不同的事实，调用方要能分开处理。
 *   ⇒ 另一条推论：**解绑必须做在"这块内存失效之前"**（见 `stfs_journal_close_ex()`）。
 *     留着悬空指针时，桥"看起来还能跑"（内存刚释放、还没被复用）—— 这种缺陷单次运行永远绿。
 */
stfs_status_t stfs_journal_wire_meta_commit(void *journal, void *user,
                                            const stfs_meta_commit_fact_t *fact,
                                            uint32_t *out_slot);

/**
 * 回读第 `slot` 条条目**当且仅当**它确实是载荷链接条目（`type` 相符）。
 *
 * 不是链接条目 ⇒ `STFS_ERR_INVALID_ARG`：本包**不替上层猜**"这条算不算链接"
 * （猜错就会把一条树边的簇号读成"值槽"）。`head`/`head_bytes` 的契约与
 * `stfs_journal_entry_read()` 相同（**已自验证的原始头记录** ⇒ 本函数零额外头读）。
 */
stfs_status_t stfs_journal_payload_link_read(stfs_journal_context_t *ctx,
                                             stfs_cluster_t log_cluster,
                                             const uint8_t *head, uint32_t head_bytes,
                                             uint32_t slot,
                                             stfs_journal_payload_link_t *out);

/* ══════════════════════════════════════════════════════════════════════
 * 裁定 2026-11-12 §1 另半句：**空闲向下渗透**的盘上留痕 + 可续做（本包只留痕，不调度）
 *
 * 原文（四、删除与回收）：「选择空闲向下渗透删除标记」。调度归 40（它拥有树与主体），
 * 本包负责**把"渗透做到哪一批"变成盘上事实** —— 否则"空闲时做"就是"没做"：
 * 卸载/断电之后没人知道渗透到哪，只能从头再来（或干脆不做）。
 *
 * 为什么复用**载荷链接条目**而不是新造一种条目：那是本包已有的"非树边事实"载体
 * （`type = PAYLOAD_LINK`，不进树自洽判定）；新造条目类型会同时动格式版本、
 * 90 的三态取值域与三档布局断言 —— 为一条"进度记号"付那个代价不值得。
 *   · `.value = 渗透批次号`（**单调递增**，续做就靠它）；
 *   · `.tag   = 本次归还的簇数`（>0；"渗透了 0 个簇"不是事实）。
 * 两个槽的**解释权归上层**（§3c 的既有纪律），本包只认结构。
 * ══════════════════════════════════════════════════════════════════════ */

/** 渗透留痕的回读结果（`notes == 0` ⇒ 一次都没留痕，只能从头开始）。 */
typedef struct stfs_journal_penetrate_progress {
    uint32_t struct_size;      /* 必填 = sizeof(本结构) */
    uint64_t max_batch_id;     /* 已留痕的**最大**批次号；0 = 没有 */
    uint64_t clusters_total;   /* 已留痕的簇数之和（可复算的"渗透了多少"） */
    uint32_t notes;            /* 留痕条数 */
    uint32_t gaps;             /* 相邻批次号差 > 1 的次数（**如实报断层**，不假装连续） */
} stfs_journal_penetrate_progress_t;

/**
 * 记一批"渗透已完成"：`batch_id` 单调递增、`clusters` > 0。
 *
 * 走既有的单条追加 ⇒ **一次提交点**：要么这条留痕可见，要么不可见（不留半条）。
 * 返回非 `STFS_OK` ⇒ 这一批**没留痕**，调用方不许把它当"做过了"。
 */
stfs_status_t stfs_journal_penetrate_note(stfs_journal_context_t *ctx,
                                          stfs_cluster_t log_cluster,
                                          uint64_t batch_id, uint32_t clusters,
                                          uint32_t *out_slot);

/**
 * 从**盘上**回读渗透进度（`head_scratch`/`head_bytes` 由调用方给，语义与
 * `stfs_journal_head_read()` 相同 —— 本包不在栈上摊开一个簇）。
 *
 * 续做口径：**从 `max_batch_id + 1` 接着做**。`gaps > 0` 表示历史里有断层
 * （容量截断 / 旧版本写入），调用方按自己的策略处理，本包**不替它猜**"断层算不算没做"。
 */
stfs_status_t stfs_journal_penetrate_progress(stfs_journal_context_t *ctx,
                                              stfs_cluster_t log_cluster,
                                              uint8_t *head_scratch, uint32_t head_bytes,
                                              stfs_journal_penetrate_progress_t *out);

/* ==========================================================================
 * 4. 日志树直寻（O(层数) 次读，不扫描）
 * ========================================================================== */

/** 一层下探：在**父**日志区的条目区里取第 `slot` 条条目，落到它的子日志区。 */
typedef struct stfs_journal_step {
    uint32_t slot;              /* 父条目区里的槽位下标（0 基） */
    uint32_t expect_folder_id;  /* 0 = 不校验；非 0 = 必须等于子头记录的 folder_id */
} STFS_ALIGN8 stfs_journal_step_t;

/** 定位结果。 */
typedef struct stfs_journal_location {
    uint32_t struct_size;
    uint32_t depth;             /* 走过的层数（= 入参 count） */
    uint32_t folder_id;
    uint32_t layer;             /* 数据层 */
    stfs_cluster_t log_cluster;
    uint32_t log_clusters;
    uint32_t entry_count;
    uint32_t head_reads;        /* 本次定位实际发生的头记录读次数（应为 depth + 1） */
    uint32_t entry_reads;       /* 本次定位实际发生的**溢出**条目读次数 */
    uint32_t spill_levels;      /* 有多少层走了溢出段（内联时恒 0） */
    uint64_t generation;
} STFS_ALIGN8 stfs_journal_location_t;

/**
 * 从根逐层直寻到目标文件夹（设计稿 §3.2"直寻优先，重放兜底"）。
 * 每走一层：父头记录已在手 → 直接取条目 → 读子头记录（一次簇读）。
 * **不扫描日志、不依赖日志规模**。
 */
stfs_status_t stfs_journal_locate(stfs_journal_context_t *ctx,
                                  const stfs_journal_step_t *steps, uint32_t count,
                                  stfs_journal_location_t *out);

/* ==========================================================================
 * 5. 生命周期与观测
 * ========================================================================== */

/**
 * 打开日志层：打开存储层（包 30）、必要时经包 40 读总账并**如实回报来源**。
 *
 *   `STFS_OK`                          主总账可用（或调用方显式给了 root_cluster）；
 *   `STFS_ERR_LEDGER_PRIMARY_CORRUPT`  已降级到副总账但调用方未显式同意
 *                                      （此时 `ctx->recovery` 仍**已填好**）；
 *   `STFS_ERR_LEDGER_SECONDARY_CORRUPT` 两份皆不可信（终局）；
 *   `STFS_ERR_RECOVERY_REQUIRED`       总账未指向根日志区。
 */
stfs_status_t stfs_journal_open(stfs_journal_context_t *ctx,
                                const stfs_journal_open_options_t *opts);

/** 关闭日志层（**不**关闭包 40 的上下文：借用方与所有权方不是同一个）。 */
void stfs_journal_close(stfs_journal_context_t *ctx);

/* ==========================================================================
 * 5b. `_ex` 形态：**不透明内存块**（人类 2026-11-11 裁定，B2b 前置）
 *
 * 为什么有这一段：驱动要「零包内头」。它现在直接读写 `stfs_journal_context_t` 的 8 个字段
 * （写 `struct_size`/`meta`/`storage`/`scratch`/`scratch_bytes`，读 `state`/`root_cluster`/
 * `payload_bytes`）—— 把该结构搬进内核头，等于把 50 的布局 + 30 的上下文 + 40 的上下文指针
 * 一起变成内核契约。故加一组**同语义的显式形态**：调用方只持有一块**不透明内存**与字节数。
 *
 * 四条口径：
 *   1. **`stfs_journal_open` / `_close` / `_head_read` / `_head_write` 原样保留**，既有调用者不破；
 *      `_ex` 是同一语义的显式形态，**不引入新语义**。
 *   2. **一块内存装全部内嵌需求**：`stfs_journal_ctx_bytes()` 给出该簇大小下"上下文 + 工作缓冲"
 *      的总字节数；内存块前段放上下文、后段放工作缓冲（本层自己切分，调用方不碰）。
 *   3. **fail-closed**：块不够 / 未对齐 / 未先 attach 存储层 ⇒ 入口即拒，**绝不越界写**。
 *   4. **判据**：`_ex` 与旧形态对同一输入产生**逐字节相同的盘上结果**；负对照 = 把
 *      `stfs_journal_ctx_bytes()` 少报 1 字节 ⇒ 必须红。
 *
 * 为什么多一个 `attach_storage_ex`（原提案只有五个入口）：`stfs_journal_open()` 会**按值**读
 * `ctx->storage`（包 30 的 `stfs_st_context_t`：safe/scratch/flags 是调用方配置，无法从别处推出）
 * 再交给 `stfs_st_open()`。而 `stfs_journal_open_options_t` 里没有它、也不该加（铁则 3）。
 * 故单独给一个只装存储层配置的入口；**40 的上下文不用它**——`stfs_meta_ctx_of(meta_handle)`
 * 已能从 `opts->meta_handle` 合法解析（`meta.h` 公开面），本层不猜任何 40 的私有字段。
 * ========================================================================== */

/**
 * 该簇大小下 `_ex` 形态需要的**总字节数**（上下文 + 工作缓冲）。
 *
 *   `cluster_size` 必须是本实现认识的簇大小（与 `stfs_journal_open()` 的合法域同一处判定）；
 *   不认识 / 0 ⇒ 返回 0（**0 不是"够用"，是"这个簇大小没法算"**，调用方必须当成失败）。
 *
 * 返回值 = `8 字节对齐的 sizeof(stfs_journal_context_t)` + `STFS_JOURNAL_SCRATCH_BYTES(payload)`；
 * 两块一次给足，调用方不需要也不应该自己算第二块。
 */
uint32_t stfs_journal_ctx_bytes(uint32_t cluster_size);

/**
 * 把包 30 的存储层配置装进不透明内存块（**必须在 `stfs_journal_open_ex()` 之前调**）。
 *
 *   · `jctx_mem` 必须 8 字节对齐（结构含 u64，未对齐即拒）；
 *   · `jctx_bytes` 必须 ≥ 上下文本身（`stfs_journal_open_ex()` 会再按最终簇大小复核一次）；
 *   · 本函数**清零**上下文段（不碰工作缓冲段），因此可重复调用以换一份配置。
 */
stfs_status_t stfs_journal_attach_storage_ex(void *jctx_mem, uint32_t jctx_bytes,
                                             const stfs_st_context_t *storage);

/**
 * `_ex` 形态的打开（语义与 `stfs_journal_open()` **逐项相同**）。
 *
 *   · 未先 `attach_storage_ex` ⇒ `STFS_ERR_INVALID_ARG`（不猜一份存储配置）；
 *   · `jctx_bytes` < 该簇大小所需 ⇒ `STFS_ERR_NO_SPACE`（fail-closed，绝不越界写）；
 *   · `opts->meta_handle` 合法时经 `stfs_meta_ctx_of()` 解析出 40 的上下文（解析不到即
 *     `STFS_ERR_INVALID_HANDLE`，**不猜**）；
 *   · `out_root_cluster` / `out_payload_bytes` 允许为 NULL；非 NULL 时回填本次打开的根日志区
 *     起始簇与簇载荷字节数（就是驱动原先从结构里读的那两个值）。
 *   · 其余返回码与 `stfs_journal_open()` 完全一致（含总账降级链那几个）。
 *
 * ★ **open 成功即已绑好 40，原子完成**（裁定 2026-11-12 §3，drv-win 提出、Lead 采纳）：
 *   `opts->meta_handle` 合法时，本函数在打开成功后**紧接着**做完这两步，调用方不必再调：
 *     ① `stfs_meta_journal_bind(meta_handle, jctx_mem, jctx_bytes)`（40 的 `checkpoint` 面看得见日志）；
 *     ② `stfs_meta_journal_set_commit_hook(meta_handle, stfs_journal_wire_meta_commit, NULL)`
 *        （40 的提交点从这里起经本包落日志条目）。
 *   顺序固定：先 bind、后挂桥。任一步失败 ⇒ **回滚到未接线** + 关闭日志并返回该错误码
 *   （绝不留"打开了但 40 不知道"或"40 知道但没有桥"的半状态）。
 *   为什么必须由本层做：本层手上**同时**有 `meta_handle` 与 `jctx_mem`，而桥本来就是本包的函数；
 *   让调用方补两步的后果已经实测过 —— Linux 驱动漏了挂桥那一步，症状是"日志区是空的，却谁也没报错"。
 *   `opts->meta_handle == STFS_HANDLE_INVALID` ⇒ **不绑**（不许顺手绑上一个猜的卷）。
 *   未绑定时 40 的提交点**照常工作**（桥缺失 ≠ 提交失败），只是不落日志条目。
 */
stfs_status_t stfs_journal_open_ex(void *jctx_mem, uint32_t jctx_bytes,
                                   const stfs_journal_open_options_t *opts,
                                   stfs_cluster_t *out_root_cluster,
                                   uint32_t *out_payload_bytes);

/**
 * `_ex` 形态的关闭（语义与 `stfs_journal_close()` 逐项相同；`jctx_mem` 为 NULL 时无操作）。
 *
 * ★ 与 `stfs_journal_open_ex()` **对称**：若本次打开曾绑定 40，关闭时**先摘桥、再解绑**。
 *   不解绑的后果不是"少了一步"，而是 40 手里留着**指向调用方内存的指针** ——
 *   调用方一释放那块内存，下一次 `stfs_meta_edit_commit()` 就会对着已释放内存调桥。
 */
void stfs_journal_close_ex(void *jctx_mem);

/** `_ex` 形态的头记录读（语义与 `stfs_journal_head_read()` 逐项相同）。 */
stfs_status_t stfs_journal_head_read_ex(void *jctx_mem, stfs_cluster_t log_cluster,
                                        uint8_t *head_out, uint32_t head_bytes,
                                        stfs_journal_head_prefix_t *out_prefix);

/** `_ex` 形态的头记录写（语义与 `stfs_journal_head_write()` 逐项相同）。 */
stfs_status_t stfs_journal_head_write_ex(void *jctx_mem, stfs_cluster_t log_cluster,
                                         const uint8_t *head, uint32_t head_bytes);

/* ==========================================================================
 * 5c. L4 盘上事件日志的**排空器**（J6 / J7；人类 2026-11-11 派活）
 *
 * 为什么在这里：L4 的高优先事件是**盘上事实**（主区 256 + 借用区 64 扇区，一条记录独占
 * 一个 512 B 扇区），掉电后仍在。20 只提供"读 / 消费 / 容量"三个原语，**排空归本层**
 * （`safepath.h` §3b 的归属裁定：事件区的盘上布局归 20，别包自行解析就是第二份布局实现）。
 *
 * 四步（20 定稿的口径）：`scan` → 转 `stfs_deferred_event_t`（`occurred_ns` **由本层重新计时**）
 * → 交下游（40/驱动，经注入的 sink）→ 成功后 `consume`。
 *
 * 三条硬口径：
 *   1. **`occurred_ns` 由注入的宿主时钟给**。本层是 freestanding、**没有时钟**
 *      （与 `stfs_replay_timing_t::elapsed_ms` 同一条立场：本包置 0、由调用方回填）。
 *      盘上记录里没有时间戳，所以"发生时刻"只能是**排空时刻**——这是 O1 清槽语义的代价，
 *      如实写在这里，不假装记得原始时刻。
 *   2. **幂等义务在本层，不推给下游**。O1 = 至少一次：处置完成但没来得及清槽 ⇒ 下次重放。
 *      本层是**唯一重放者**，故按**记录内容**做去重键（`kind + subject + offset + length`）——
 *      不能按槽号：清槽后该槽会被后续 append 复用（`safepath.h` §3b 边界一）。
 *   3. **未 consume 成功就不算交付完成**，但**已交付的键留在去重环里** ⇒ 重放时抑制重复交付。
 *      consume 失败单独计数（`consume_failed`），不静默。
 * ========================================================================== */

/** 去重环容量上限（固定，无动态分配）。 */
#define STFS_JOURNAL_EVENT_DEDUP_SLOTS 32u

/** 一次 `scan` 分块的视图条数（`stfs_sp_event_view_t` 约 80 B；分块是为了不在栈上摊开全表）。 */
#define STFS_JOURNAL_EVENT_SCAN_CHUNK 8u

/** 宿主时钟（纳秒）。**库内无时钟**：不注入 ⇒ `drain_init` 拒（不猜"现在几点"）。 */
typedef int64_t (*stfs_journal_now_ns_fn)(void *cookie);

/**
 * 下游 sink：收到一条已转换的事件。
 *   · `ev->seq` **由下游分配**（40 的事件环负责发号），本层置 0 —— 本层不发明序号；
 *   · `ev->struct_size` / `kind` / `subject` / `offset` / `length` / `crc32c` / `occurred_ns` 由本层填好；
 *   · 返回 `STFS_OK` ⇒ 本层才会 `consume` 该槽；非 `STFS_OK` ⇒ **原样上抛、不 consume**（至少一次）。
 */
typedef stfs_status_t (*stfs_journal_event_sink_fn)(void *cookie, stfs_deferred_event_t *ev);

/** 去重键：**记录内容**（不含 crc 与槽号）。 */
typedef struct stfs_journal_event_key {
    uint32_t kind;
    uint32_t subject_kind;
    uint32_t subject_a;
    uint32_t subject_b;
    uint64_t offset;
    uint32_t length;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_journal_event_key_t;

/** 排空器状态（**调用方提供内存**；`init` 清零并填字段，之后本层维护）。 */
typedef struct stfs_journal_event_drain {
    uint32_t struct_size;
    uint32_t dedup_cap;        /* 去重环有效容量（<= STFS_JOURNAL_EVENT_DEDUP_SLOTS） */
    uint32_t dedup_count;      /* 环内条数 */
    uint32_t dedup_next;       /* 下一个待写槽 */
    stfs_journal_event_sink_fn sink;
    void *sink_cookie;
    stfs_journal_now_ns_fn now_ns;
    void *now_cookie;
    /* —— 计数（如实回报，不静默）—— */
    uint64_t scanned;          /* 累计扫到的盘上记录数 */
    uint64_t delivered;        /* 累计交给下游成功的条数 */
    uint64_t suppressed_dup;   /* 累计因**内容键命中**而未重复交付的条数 */
    uint64_t consumed;         /* 累计成功清槽的条数 */
    uint64_t consume_failed;   /* 累计清槽失败的条数（不清除就不算 ack） */
    stfs_journal_event_key_t keys[STFS_JOURNAL_EVENT_DEDUP_SLOTS];
} STFS_ALIGN8 stfs_journal_event_drain_t;

/**
 * 初始化排空器。
 *   · `dedup_cap == 0` ⇒ 取 `STFS_JOURNAL_EVENT_DEDUP_SLOTS`；`> 上限` ⇒ `INVALID_ARG`；
 *   · `sink == NULL` ⇒ `INVALID_ARG`（没有下游就没有排空这件事）；
 *   · `now_ns == NULL` ⇒ `INVALID_ARG`（本层无时钟，不猜"现在"）；
 *   · 成功 ⇒ 全清零、`struct_size` 填好。
 */
stfs_status_t stfs_journal_event_drain_init(stfs_journal_event_drain_t *d, uint32_t dedup_cap,
                                            stfs_journal_event_sink_fn sink, void *sink_cookie,
                                            stfs_journal_now_ns_fn now_ns, void *now_cookie);

/** 清空去重环（**计数保留**）。只在"确认盘上已无对应记录"后调用，否则会重新交付已消费的事件。 */
void stfs_journal_event_drain_forget(stfs_journal_event_drain_t *d);

/**
 * 跑**一遍**排空：分块 scan → 逐条转换 → sink → consume。
 *
 *   · `out_delivered`（可 NULL）回填**本次**交付成功的条数；
 *   · sink 返回非 OK ⇒ 立刻返回该码，**不 consume**（该条下次会重放 ⇒ 至少一次）；
 *   · consume 失败 ⇒ 该条**不算**交付完成（`consumed` 不增、`consume_failed` 增），
 *     但**键已留在环里** ⇒ 下次重放时抑制重复交付，只再试一次 consume；
 *   · 全轮跑完无错 ⇒ `STFS_OK`（即使一条都没有）。
 */
stfs_status_t stfs_journal_event_drain_pass(stfs_journal_context_t *ctx,
                                            stfs_journal_event_drain_t *d,
                                            uint32_t *out_delivered);

/**
 * 只读：盘上当前有多少条**占用且 CRC 有效**的 L4 记录（用于"是否还有积压"的可观测面）。
 * 走 20 的 `stfs_sp_event_capacity()`（逐槽读一遍，零分配）。
 */
stfs_status_t stfs_journal_event_backlog(stfs_journal_context_t *ctx,
                                         uint32_t *out_used, uint32_t *out_corrupted);

/* 句柄 → 上下文（`ctx_of`）是 `stats` / `recovery` 两个公开面的内部取址口 ⇒ 声明已收窄到
 * `journal_internal.h`（2026-11-13）。宿主侧取上下文请用 `_ex` 形态（不透明内存块）。 */

/** 观测计数（借用上下文内部存储；句柄失效即失效）。 */
const stfs_journal_stats_t *stfs_journal_stats(stfs_handle_t handle);

/** 装载时探得的总账来源报告（借用上下文内部存储；未装载时返回 NULL）。 */
const stfs_journal_recovery_report_t *stfs_journal_recovery(stfs_handle_t handle);

/**
 * 单独探测总账来源（`AC-50.9`；由 `recover.c` 实现）。
 * 只读总账、**不打开存储层、不写任何字节**。降级时 `out` 仍**已填好**；
 * 未显式同意降级则返回 `STFS_ERR_LEDGER_PRIMARY_CORRUPT` 而不是默默成功。
 */
stfs_status_t stfs_journal_ledger_probe(stfs_meta_context_t *meta,
                                        const stfs_journal_probe_options_t *opts,
                                        stfs_journal_recovery_report_t *out);

/* ==========================================================================
 * 6. 日志区分配（AC-50.4：物理分散 + ≥1 簇隔离带）
 *
 * **分工**：包 70 拥有**空闲空间池**；包 50 拥有**日志区的落位规则**
 * （按物理区域轮转分散 + 日志区之间 ≥1 簇隔离带）。
 * 因此本节接口**只做落位决策**：入参是调用方给出的**空闲区清单**，出参是选中的区间。
 * 本包**不实现空闲池**，也不记账（`10-公共约定` §14.4）。
 * ========================================================================== */

/** 分配请求。`zones` 由调用方给出（外/中/内圈如何切分是卷级几何事实）。 */
typedef struct stfs_journal_alloc_request {
    uint32_t struct_size;
    uint32_t clusters;          /* 本次要分配的日志区簇数（≥ 1） */
    uint32_t isolation_clusters; /* 与既有/上一次日志区之间的最小隔离带（≥ 1，默认 1） */
    uint32_t cursor;            /* 区域轮转游标（入参；调用方保留） */
    const stfs_journal_zone_t *zones;
    uint32_t zone_count;
    uint32_t reserved0;
    /** 需要避让的**既有日志区**：分配结果不得落在它们的隔离带之内。 */
    const stfs_journal_range_t *exclude;
    uint32_t exclude_count;
    uint32_t reserved1;
    /** 可用空闲区清单（由包 70 提供；本包只读，不修改）。 */
    const stfs_journal_range_t *free_ranges;
    uint32_t free_count;
    uint32_t reserved2;
} STFS_ALIGN8 stfs_journal_alloc_request_t;

/** 分配结果。 */
typedef struct stfs_journal_alloc_result {
    uint32_t struct_size;
    uint32_t zone_index;        /* 落在哪个物理区域（**可观测**：分散性由此复算） */
    uint32_t cursor_next;       /* 下一次分配的区域游标（调用方保存） */
    uint32_t reserved0;
    stfs_journal_range_t range; /* 选中的区间（半开） */
} STFS_ALIGN8 stfs_journal_alloc_result_t;

/** 簇号落在哪个物理区域；不属于任何区域时 `*out_index` 不变并返回 `NOT_FOUND`。 */
stfs_status_t stfs_journal_zone_of(const stfs_journal_zone_t *zones, uint32_t zone_count,
                                   stfs_cluster_t cluster, uint32_t *out_index);

/**
 * 选一个日志区落位。三条规则（都可被复算）：
 *   1. **物理分散**：从 `cursor` 指定的区域开始轮转，取第一个仍有连续空闲的区域；
 *      游标前进到下一区域。**不是**简单首次适配。
 *   2. **≥1 簇隔离带**：结果区间与每一条 `exclude` 保持 `isolation_clusters` 的间距。
 *   3. **不越出区域**：结果必须完整落在所选区域之内，且与空闲清单相符。
 * 任何一条不满足都返回 `STFS_ERR_NO_SPACE`——**绝不返回一个"差不多"的位置**。
 */
stfs_status_t stfs_journal_plan_alloc(const stfs_journal_alloc_request_t *req,
                                      stfs_journal_alloc_result_t *out);

/* ==========================================================================
 * 7. 升降层执行（AC-50.5 / AC-50.6 / AC-50.7）
 *
 * 触发**判定**归 `40`；**执行**归本包。主体身份（冻结 / 转换 / 世代递增）是 `40` 的能力
 * ——本包**调用** `meta.h` 的 `stfs_meta_subject_*`，**不重写**。
 * ========================================================================== */

/** 升层计划（**决策**；不改任何字节）。 */
typedef struct stfs_journal_layer_plan {
    uint32_t struct_size;
    uint32_t change_layer;     /* 1 = 需要落实升层（分配 + 改头记录层标识） */
    /** 1 = 只登记"待变更"（父条目状态），**不分配任何空间、不变更主体**。 */
    uint32_t defer;
    uint32_t layer_from;       /* 数据层 */
    uint32_t layer_to;         /* 数据层 */
    uint32_t parent_slot;      /* 应为哪条父条目登记"待变更"（`defer` 时有效） */
    uint32_t reserved0;
} STFS_ALIGN8 stfs_journal_layer_plan_t;

/** 升层请求：本文件夹的**当前**状态（由调用方读出来后原样传入）。 */
typedef struct stfs_journal_upgrade_request {
    uint32_t struct_size;
    uint32_t current_layer;   /* 本文件夹日志区头记录里的 `layer` */
    uint32_t parent_slot;     /* 本文件夹在父条目区里的槽位 */
    /** 1 = 已在子文件夹里创建过文件（`40` 的判定结果）；0 = 从未创建过。 */
    uint32_t has_file_created;
} STFS_ALIGN8 stfs_journal_upgrade_request_t;

/**
 * 升层计划（`AC-50.5`）。
 * `has_file_created == 0` 时 `defer == 1` 且 `change_layer == 0`：调用方**什么都不做**
 * ——设计稿 §10.1 的"不消耗额外空间"就落在这一条上。
 */
stfs_status_t stfs_journal_plan_upgrade(const stfs_journal_upgrade_request_t *req,
                                        uint32_t journal_total_bytes,
                                        stfs_journal_layer_plan_t *out);

/** 降层计划请求。 */
typedef struct stfs_journal_downgrade_request {
    uint32_t struct_size;
    uint32_t current_layer;
    uint32_t parent_slot;
    uint32_t child_folder_count; /* 当前仍在的**子文件夹**数（0 = 全删） */
} STFS_ALIGN8 stfs_journal_downgrade_request_t;

/**
 * 降层计划（`AC-50.7`）。
 * 子文件夹**全删**且当前不是底层时，头记录的层标识应改回**底层**。
 * "全删"看的是**子文件夹数**，不是条目数。
 */
stfs_status_t stfs_journal_plan_downgrade(const stfs_journal_downgrade_request_t *req,
                                          stfs_journal_layer_plan_t *out);

/**
 * 落一次层标识变更（升层落实 / 降层）。
 * 读改写头记录：`layer` 换成 `plan->layer_to`、`generation` 递增（**权威性变更**
 * 必须递增，`10-公共约定` §6）。**只改头记录的两处字段**，条目区/数据区一字不动。
 */
stfs_status_t stfs_journal_layer_apply(stfs_journal_context_t *ctx,
                                       stfs_cluster_t log_cluster,
                                       const stfs_journal_layer_plan_t *plan,
                                       uint64_t *out_generation);

/* --------------------------------------------------------------------------
 * H.0 **窗口面的契约边界（裁定 2026-11-12 §9；给下一个装配的人，不用重新推）**
 *
 * 本层只提供**执行面**：登记一个窗口的待办、在窗口边界执行移交、报告状态。
 * 下面三件事**不属本层**，装配层（05）与元数据层（40）必须自己承担：
 *
 *   1. **主体集合由 40 决定，不由调用方传。** 谁拥有主体表是 40（`stfs_meta_subject_*` 在 40）。
 *      本层的 `subjects[]`/`targets[]` 是**执行输入**，不是"本窗口该含哪些主体"的判定。
 *      40 若给不出"本窗口该含哪些主体" ⇒ 那是 **40 的能力缺口**，记 API 需求，
 *      **不许用空集合糊过去**（空集合 = 空窗口 = 完全无操作，那会把"做不了"伪装成"做完了"）。
 *   2. **`wait` 不支持 ⇒ `STFS_ERR_NOT_SUPPORTED`。** 本层窗口是**同步**的：`window_begin` 只登记、
 *      `window_commit` 在边界一次性执行完毕，没有"等一会儿再回来"的实现点。
 *      API 的 `stfs_window_options_t::wait == 1` 必须被**可见地**拒绝，不许假装支持——
 *      假装支持会让调用方以为拿到了等待保证。
 *   3. **`convert_budget` 不属本层。** 升降层转换是 40 的能力（本层只调 `stfs_meta_subject_*`），
 *      所以预算既不读也不解释；它归 40 的转换路径。
 *
 * 另：本层两个"空"必须分开（见 `stfs_journal_window_status` 的三条硬口径）——
 *   **没窗口** ⇒ `STFS_ERR_NOT_FOUND`；**空窗口** ⇒ `STFS_OK` 且 `empty_window == 1`。
 * 装配层**原样透出**这两个码，不许映射成通用码。
 *
 * 本层返回值里有两个**API 当前装不下**的事实（`empty_window` / `crossed_half_count`）——
 * 它们**已有字段承载**（`stfs_journal_window_result_t`），只是 API 的 `stfs_window_result_t`
 * 还没有对应字段（Lead 记为 A-5，下一个 MINOR 尾追加）。在那之前：
 * **装配层不许把它们翻译成别的字段**（翻译 = 编造一个不存在的事实）。
 * -------------------------------------------------------------------------- */

/** 窗口请求（移交与转换窗口；`AC-50.12` / `AC-50.13`）。 */
typedef struct stfs_journal_window_request {
    uint32_t struct_size;
    uint32_t flags;            /* 保留：v1 必须为 0 */
    const stfs_subject_t *subjects;
    const stfs_subject_t *targets;
    uint32_t subject_count;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_journal_window_request_t;

/** 窗口结果（**空窗口必须完全无操作**：`mutated_count == 0` 且世代全不变）。 */
typedef struct stfs_journal_window_result {
    uint32_t struct_size;
    uint32_t empty_window;        /* 1 = 空窗口：没有发生任何世代变化 */
    uint32_t handed_over_count;
    uint32_t mutated_count;
    uint32_t crossed_half_count;  /* 本次窗口内有**资格**移交的主体数（≠ 已移交） */
    uint32_t reserved0;
    stfs_subject_t mutated[STFS_META_HANDOVER_MAX_MUTATIONS];
} STFS_ALIGN8 stfs_journal_window_result_t;

/**
 * 移交窗口（`AC-50.12` / `AC-50.13`）。
 * `window_begin` 只分配窗口号；`window_commit` 才**在窗口边界**执行移交。
 * 空窗口时 `empty_window == 1`、`mutated_count == 0`、**不递增任何世代**。
 *
 * **返回码语义（装配层原样透出，不许映射成通用码）**：
 *   · `STFS_ERR_BUSY`          **已有在途窗口**：一次只允许一个窗口。
 *     这条不是"小气"——二次 begin 会清零重填 `window_subject`/`window_target` 并推进
 *     `window_id`，于是上一个窗口**永远提交不了**（旧号提交 ⇒ 窗口号不符），
 *     它的待办移交就这么静默消失。故必须拒绝，而不是安静覆盖。
 *   · `STFS_ERR_NOT_SUPPORTED` 请求里的 `flags != 0`（v1 只认 0）：未知标志一律拒绝，
 *     不静默忽略意图。
 *   · `STFS_ERR_NOT_FOUND`     仅 `stfs_journal_window_status`：**当前没有开窗**
 *     （与"空窗口 ⇒ OK + empty_window == 1"是两个事实，见该函数的注释）。
 *   · `STFS_ERR_BUFFER_TOO_SMALL` `subject_count > 16`（本层的固定容量）。
 */
stfs_status_t stfs_journal_window_begin(stfs_journal_context_t *ctx,
                                        const stfs_journal_window_request_t *req,
                                        uint64_t *out_window_id);
stfs_status_t stfs_journal_window_commit(stfs_journal_context_t *ctx,
                                         uint64_t window_id,
                                         stfs_journal_window_result_t *out);

/**
 * 查询**当前已开窗口**的只读状态（人类 2026-11-11 裁定 A1；对应 API 的 window_status）。
 *
 *   STFS_OK                      有开窗：out 填本窗口的**累计账**与窗口号；
 *   STFS_ERR_NOT_FOUND           **没有开窗**（注意：不是 OK+0 —— 见下）；
 *   STFS_ERR_INVALID_ARG         空 ctx / 空 out / out->struct_size 过小；
 *   STFS_ERR_INVALID_HANDLE      上下文未 open / 已 close / 魔数不符。
 *
 * 三条硬口径：
 *   1. **只读、无副作用**：不动盘、不改 window_active / window_id、不递增任何世代；
 *      重复调用逐字段相同（幂等）。因此它**不会**把一个在途窗口推进一格。
 *   2. **"没窗口"与"空窗口"是两个事实**：没窗口 ⇒ STFS_ERR_NOT_FOUND（out 仍被清零并
 *      填好 struct_size，可读）；空窗口 ⇒ STFS_OK 且 out->empty_window == 1。
 *      把前者也回成 OK+0 会让"什么都没发生"与"发生了一个空窗口"不可区分。
 *   3. **累计恒为 0 是诚实边界**：50 的移交只在 window_commit 的边界一次性执行，
 *      开窗期间累计计数必为 0（见 stfs_journal_context_t 的 window_handed_over 段注释）。
 *      本入口**不**为了让数字好看而假装已经移交。
 *
 * out 的字段来源（唯一账本 = 上下文的 window_* 累计项，commit 与 status 同源）：
 *   empty_window       = (window_subject_count == 0)；
 *   handed_over_count  = window_handed_over；
 *   mutated_count      = window_mutated_count；
 *   crossed_half_count = window_crossed_half；
 *   mutated[0..n-1]    = window_mutated[0..n-1]（n = mutated_count）。
 */
stfs_status_t stfs_journal_window_status(stfs_journal_context_t *ctx,
                                         stfs_journal_window_result_t *out);

/** 一次世代扫描登记的指纹容量（固定，无动态分配）。 */
#define STFS_JOURNAL_FINGERPRINT_CAPACITY 32u

/** 一条"主体 + 世代号"指纹（世代号 0 表示"该主体当前不可查询"）。 */
typedef struct stfs_journal_fingerprint {
    uint32_t kind;
    uint32_t a;
    uint32_t b;
    uint32_t reserved0;
    uint64_t generation;
} STFS_ALIGN8 stfs_journal_fingerprint_t;

/** 世代扫描结果：**世代号真的变了的主体集合**（`AC-50.12` 的观测面）。 */
typedef struct stfs_journal_gen_scan_result {
    uint32_t struct_size;
    uint32_t scanned;              /* 本次查询过的主体数 */
    uint32_t mutated_count;        /* 世代号与上次登记不同（或新出现）的主体数 */
    uint32_t forgotten_count;      /* 上次登记过、本次已不可查询的主体数 */
    stfs_subject_t mutated[STFS_JOURNAL_FINGERPRINT_CAPACITY];
} STFS_ALIGN8 stfs_journal_gen_scan_result_t;

/**
 * 世代扫描：把 `table` 里每个主体的**当前**世代号查一遍，与上次登记值比较。
 * 空窗口之后调用它，`mutated_count` 必须为 0——**这就是"完全无操作"的可观测证明**。
 * 首次调用会把全部主体登为"新出现"，故正确姿势是：先调一次建立基线，再操作，再调一次。
 */
stfs_status_t stfs_journal_gen_scan(stfs_meta_context_t *meta,
                                    stfs_journal_fingerprint_t *table, uint32_t capacity,
                                    stfs_journal_gen_scan_result_t *out);

/* ==========================================================================
 * 8. 检查点 / 树自洽 / 重放计时 / 分片恢复
 *    （AC-50.8 / AC-50.10 / AC-50.11）
 *
 * **检查点为什么必须自上而下**（开发包 §5）：上层记录下层的位置。若先回收下层
 * 而上层还指向旧位置，中断后就会出现悬空引用。自上而下保证**任何中断点上的树
 * 都是自洽的**。状态存在本包内部的固定容量表里（按上下文指针索引，无动态分配）。
 *
 * **分工**：检查点/升降层的**判定**归包 40；本包做**执行**。重放只做"读条目 +
 * 校验 + 计数"，**不解释目录项载荷**（那是 70/90 的字节）。
 * ========================================================================== */

/** 检查点推进的最大格数（= 树里日志区数的上限；超出即"没扫完"）。 */
#define STFS_JOURNAL_CHECKPOINT_STEP_MAX 32u
/** 树自洽校验与分片恢复访问的最大日志区数。 */
#define STFS_JOURNAL_TREE_VISIT_MAX 32u
/** 分片恢复登记的最大物理区域数。 */
#define STFS_JOURNAL_REGION_MAX 8u
/** 分片恢复逐条在册的最大条目数（固定容量，无动态分配）。 */
#define STFS_JOURNAL_REGION_ENTRY_MAX 96u
/** "不注入中断"的哨兵。 */
#define STFS_JOURNAL_NO_INTERRUPT 0xFFFFFFFFu
/** "无父"的哨兵（**槽序号域**：派生索引，不是簇号）。 */
#define STFS_JOURNAL_NO_SEQ 0xFFFFFFFFu
/**
 * "无问题簇"的哨兵（**地址域**：B7 随 stfs_cluster_t 宽到 u64）。
 *
 * 为什么必须与 NO_SEQ 分成两个常量：同一个值原先既当槽下标（parent_seq）、又当
 * bad_cluster 的"无"——u64 地址下 0xFFFFFFFF 是**合法簇号**（4 KiB 簇约 16 TiB 处），
 * 旧写法会把"读到了 16 TiB 之后的簇"误报成"没有坏簇"。类型化后两个域各有各的"无"。
 */
#define STFS_JOURNAL_NO_CLUSTER ((stfs_cluster_t)UINT64_MAX)

/** 检查点一格的推进报告。 */
typedef struct stfs_checkpoint_report {
    uint32_t struct_size;
    uint32_t seq;              /* 本格推进序号（0 起；= 该日志区在层序里的位置） */
    uint32_t finished;         /* 1 = 整棵树的推进已完成（本格之后没有更多格） */
    uint32_t interrupted;      /* 1 = 本格因注入的中断点未执行（`seq` 未前进） */
    uint32_t layer;            /* 本格日志区的数据层 */
    uint32_t folder_id;
    uint32_t depth;            /* 距根的层数（根 = 0） */
    uint32_t parent_seq;       /* 父日志区的落定序号；STFS_JOURNAL_NO_SEQ = 无父 */
    stfs_cluster_t log_cluster;
    uint32_t entries_affected; /* 本格校验的条目数 */
    uint32_t steps_total;      /* 整棵树的格数（= 日志区数） */
    uint32_t entries_total;    /* 整棵树的条目总数 */
    uint64_t generation;
} STFS_ALIGN8 stfs_checkpoint_report_t;

/** 树自洽报告（`AC-50.8` 的"无悬空 / 无环 / 世代不倒退"三条）。 */
typedef struct stfs_tree_report {
    uint32_t struct_size;
    uint32_t consistent;         /* 1 = 三条全过 */
    uint32_t nodes;              /* 成功读到的日志区数 */
    uint32_t links;              /* 走过的父边数 */
    uint32_t dangling;           /* 悬空父引用数（父指向的条目读不到 / 身份不符） */
    uint32_t cycles;             /* 重复访问（环）次数 */
    uint32_t generation_regress; /* 世代倒退次数 */
    uint32_t entry_count;        /* 累计读到的条目数 */
    stfs_cluster_t bad_cluster;  /* 首个问题簇（B7：地址域 u64）；STFS_JOURNAL_NO_CLUSTER = 无 */
    uint32_t reserved0;
    uint64_t min_generation;
} STFS_ALIGN8 stfs_tree_report_t;

/** 重放计时报告（`AC-50.10`）。 */
typedef struct stfs_replay_timing {
    uint32_t struct_size;
    uint32_t entries_seen;      /* 扫到的条目总数 */
    uint32_t entries_replayed;  /* 校验通过、已重放的条目数 */
    uint32_t entries_rejected;  /* 校验不过的条目数（**如实计数，不许静默吞**） */
    uint32_t tree_ok;           /* 1 = 全部头记录与条目都校验通过 */
    uint32_t nodes;             /* 参与重放的日志区数 */
    uint32_t reserved0;
    uint32_t reserved1;
    /**
     * 重放函数自身的耗时（毫秒）。
     * **实现层无宿主时钟**（freestanding：不许 `<time.h>`），故本字段由本包置 0，
     * 由调用方按自身时钟回填——"只计重放函数自身耗时"的口径因此在调用方成立。
     */
    uint64_t elapsed_ms;
    uint64_t generation;
} STFS_ALIGN8 stfs_replay_timing_t;

/** 分片恢复报告（`AC-50.11`）。 */
typedef struct stfs_region_report {
    uint32_t struct_size;
    uint32_t region_count;          /* 登记的物理区域数 */
    uint32_t region_index;          /* 本次询问的区域 */
    uint32_t region_readable;       /* 该区域是否可读（0 = 整片不可读） */
    uint32_t nodes_total;           /* 成功读到的日志区数 */
    uint32_t nodes_lost;            /* 落在不可读区域的日志区数 */
    uint32_t links_lost;            /* 指向不可读区域的链接数（= 该区域丢失的"日志"） */
    uint32_t entries_kept;          /* 其余区域**逐条在册**的条目数 */
    uint32_t entries_lost_in_region;/* 只计本区域：落在它的丢失链接数 */
    uint32_t kept_count;            /* `kept_entry_*` 的有效项数 */
    uint32_t kept_cap;              /* = STFS_JOURNAL_REGION_ENTRY_MAX */
    uint32_t lost_node_count;       /* `lost_node_cluster` 的有效项数 */
    stfs_cluster_t kept_entry_cluster[STFS_JOURNAL_REGION_ENTRY_MAX];
    uint32_t kept_entry_slot[STFS_JOURNAL_REGION_ENTRY_MAX];
    uint32_t kept_entry_region[STFS_JOURNAL_REGION_ENTRY_MAX];
    stfs_cluster_t lost_node_cluster[STFS_JOURNAL_REGION_MAX];
} STFS_ALIGN8 stfs_region_report_t;

/** 重置检查点推进状态（游标归零、清中断点、丢弃已建序列表）。 */
stfs_status_t stfs_journal_checkpoint_begin(stfs_journal_context_t *ctx);

/**
 * 注入中断点：推进到第 `step_index` 格时**不执行该格**并返回
 * `STFS_ERR_INTERRUPTED`（`out->interrupted == 1`、`out->seq` 不前进）。
 * 传 `STFS_JOURNAL_NO_INTERRUPT` 表示清除中断。
 */
stfs_status_t stfs_journal_checkpoint_set_interrupt(stfs_journal_context_t *ctx,
                                                    uint32_t step_index);

/**
 * 推进**一格**检查点（自上而下：父的落定序号严格小于子的落定序号）。
 * 第一次调用时建立层序表（BFS，父先于子）；此后每次推进一格并回报该格。
 * `finished == 1` 表示整棵树推进完毕（重复调用仍是幂等的完成态）。
 */
stfs_status_t stfs_journal_checkpoint_step(stfs_journal_context_t *ctx,
                                           stfs_checkpoint_report_t *out);

/**
 * 校验整棵树：**无悬空引用**、**无环**、**世代不倒退**。三条全过返回 `STFS_OK`
 * 且 `out->consistent == 1`；否则返回 `STFS_ERR_CORRUPT` 并如实指出首个问题簇。
 */
stfs_status_t stfs_journal_tree_consistent(stfs_journal_context_t *ctx,
                                           stfs_tree_report_t *out);

/* ==========================================================================
 * 8.4 **重放的调用契约（给驱动/装配层的抄写块）**
 *
 * 这一段是"谁调、什么时候调、失败怎么报"的**唯一说法**（裁定 2026-11-12 §4）。
 * 原文要求：「意外断电恢复后**直接按簇无感知修复**」——挂载路径必须跑重放。
 *
 * ── 谁调 / 什么时候调 ────────────────────────────────────────────────
 *   1. **挂载路径，在 `stfs_journal_open()` 成功之后、对任何元数据做第一笔写之前**
 *      （Windows：`StfsWinOpenVolume` 打开日志层之后；Linux：`fill_super` 里挂载完成之前）。
 *   2. **只读挂载也要跑**：只读不代表"盘上没半写"，它照样要能把上一次的日志解释出来；
 *      重放本身**不写盘**（判据 J6 已用设备写计数证明），所以只读卷上跑它是安全的。
 *   3. 需要"逐条解释载荷"时用接线面 `stfs_journal_replay_wired()`（见 §7.1）；
 *      只要"遍历＋校验＋计数"时用计时面 `stfs_journal_replay_timed()`。
 *
 * ── 失败怎么报（三条，缺一条就会把"修了一半"当"修好了"）────────────────
 *   ① **返回码不是全部**：`stfs_journal_replay_timed()` 在"遍历过程中有头记录读不回、
 *      有条目校验不过"时**仍然返回 `STFS_OK`**，把"这次不完整"如实记在 `out->tree_ok == 0`
 *      与 `entries_rejected` 里。⇒ **调用方必须同时看 `tree_ok`**，只看返回码就是静默降级。
 *   ② **层序表建不全 ⇒ 明确报错**：本实现对日志树的访问是**固定容量**的
 *      （`STFS_JOURNAL_CHECKPOINT_STEP_MAX` 个日志区）。树比容量大时，多出来的子区进不了
 *      层序表 ⇒ 重放只覆盖一部分树。这时**不再返回 `STFS_OK`**，而是
 *      `STFS_ERR_BUFFER_TOO_SMALL` 且 `tree_ok == 0` —— "本实现看不到那么多"与
 *      "这棵树没问题"是两个事实，各有各的码。
 *   ③ **上层据此怎么处置**（建议，不是本层义务）：`tree_ok == 1` 且返回 `STFS_OK` ⇒
 *      正常挂载；否则**挂载必须拒绝或降级为只读并如实报给调用方**，不许"看起来挂上了"。
 *
 * ── 关于 "timed" 这个名字（别误会）───────────────────────────────────
 *   本层**没有任何"时间到了就放弃"的路径**：`elapsed_ms` 只是**测量**字段，而且由本层置 0、
 *   由调用方按自身时钟回填（实现层 freestanding、无 `<time.h>`）。重放**总是走完整棵已枚举的树**，
 *   不会因为慢而提前收场。真正的"不完整"来源只有两个：**读/校验失败**（记 `tree_ok = 0`）
 *   与**层序表容量到顶**（报 `BUFFER_TOO_SMALL`）——两者都可见。
 * ========================================================================== */

/**
 * 断电后重放（`AC-50.10`）：遍历日志树、逐条读取并校验父日志条目，回报计数。
 * 计时口径见 `stfs_replay_timing_t::elapsed_ms`。**不许为了快而跳过校验**。
 */
stfs_status_t stfs_journal_replay_timed(stfs_journal_context_t *ctx,
                                        stfs_replay_timing_t *out);

/**
 * 计时面的 **`_ex` 形态**（不透明内存块）：驱动"零包内头"的最后一笔（B5 1/5）。
 *
 * 为什么必须有：驱动要读 `stfs_replay_timing_t` 的六个值打诊断，其中 `tree_ok` /
 * `entries_rejected` 是 **fail-closed 判据**；但 `stfs_journal_replay_timed()` 吃的是
 * **类型化上下文** `stfs_journal_context_t *` ⇒ 驱动只能 `#include "journal.h"`。
 * 只加函数、不改出参类型没用（出参类型也得是不透明镜像），两件一起才让驱动删掉那个 include。
 *
 * 语义 = `stfs_journal_replay_timed()` **逐项相同**（本函数不复制重放逻辑，只做
 * "把不透明内存变回类型化指针 + 闸门"）。三道闸门**沿用本包既有 `_ex` 入口的同一套**：
 *   · `jctx_mem == NULL` / 未 8 字节对齐 ⇒ `STFS_ERR_INVALID_ARG`（`jc_blob_ok()`）；
 *   · magic / state 不符 ⇒ `STFS_ERR_INVALID_ARG` —— **如实拒绝**，不崩、不返回 OK
 *     （闸门是 `stfs_journal_ctx_of()` + `state == STFS_JOURNAL_STATE_OPEN`，
 *      与 `stfs_journal_stats()` 同一个判定点，不另写第二份）；
 *   · `jctx_bytes < stfs_journal_ctx_bytes(ctx->cluster_size)` ⇒ `STFS_ERR_INVALID_ARG`
 *     （少 1 字节也拒：不按"能读多少算多少"）。
 * 空日志卷（还没有任何日志区）**不特殊处理** —— 行为与计时面完全一致，
 * `_ex` 层不发明"空就 OK"（那是把"没做"说成"做完了"）。
 *
 * 失败口径与计时面相同：返回码不是全部，`tree_ok` / `entries_rejected` 也是事实
 * （见 `journal.h` §7.1 与 `journal.h` 的 `stfs_journal_replay_timed()` 注释）。
 */
stfs_status_t stfs_journal_replay_ex(void *jctx_mem, uint32_t jctx_bytes,
                                     stfs_replay_timing_t *out);

/* ==========================================================================
 * 7.1 重放的**载荷语义接线**（B10：把「重放」从计数升级为解释）
 *
 * 立场（沿用本包既有的 `INV-4` 精神，见 `journal_layout.c` 第 14 行）：**50 不解释载荷**。
 * 本包对一条记录的陈述到此为止——它是一条**结构链接**（15 B 父日志条目）＋它所在
 * 日志区的归属层标识；**语义**（这条记录对文件 / 文件夹 / 分配意味着什么）归各归属层：
 * 40 元数据意图、70 分配与脚印、90 文件夹布局。50 只做**接线与未知兜底**。
 *
 * 三条硬口径（人类裁定，不许打折）：
 *
 *   1. **未接线 ≠ 绿**。生产面 `stfs_journal_replay_wired()` 在接线表缺失、或某数据层
 *      没有解码器时，把该条计入 `entries_unwired` 并以 `STFS_ERR_NOT_SUPPORTED` 收场
 *      ——**绝不假装重放已完成**。
 *   2. **未知语义必上报**。解码器答 `STFS_ERR_NOT_SUPPORTED` ⇒ 计入 `entries_unknown`；
 *      **不猜**、也不静默跳过（「看不懂」与「看懂了」必须是两个事实）。
 *   3. **接线表自述**。`struct_size` ＋ `version` 不符 ⇒ `STFS_ERR_INVALID_ARG`：
 *      把「表填错」（调用方误用）与「没接线」（能力缺失）分成两个**都可见**的事实。
 *
 * 计时面 `stfs_journal_replay_timed()` 的 ABI 与行为一字不动：它只尽「遍历 ＋ 校验 ＋
 * 计数」的义务（旧面），**不承担**载荷解释义务；需要解释的场合用接线面。
 * 两个面共用同一段遍历，账目同源（不出第二份数字）。
 * ========================================================================== */

/** 接线表版本（表自身自述；与本次实现不符 ⇒ `STFS_ERR_INVALID_ARG`）。 */
#define STFS_JOURNAL_REPLAY_WIRING_VERSION 1u

/** 接线表槽位数 = 数据层数（层词汇由本包定义，不新增跨包词汇）。 */
#define STFS_JOURNAL_REPLAY_WIRING_SLOTS STFS_JOURNAL_LAYER_COUNT

/**
 * 交给解码器的**量表事实**（只含本包确实知道的：结构 ＋ 归属层标识 ＋ 身份）。
 * 本包不往里面塞任何「语义猜测」——替别的包猜载荷就是越权解释。
 */
typedef struct stfs_journal_replay_record {
    uint32_t kind;                  /* 归属层标识 = 数据层（`STFS_JOURNAL_LAYER_*`） */
    uint32_t slot;                  /* 本条在该日志区条目区中的槽位下标 */
    stfs_cluster_t owner_cluster;   /* 承载本条目的日志区起始簇 */
    uint32_t owner_folder_id;       /* 该日志区的文件夹 ID（身份，原样带出） */
    uint32_t length_clusters;       /* 条目自述的日志区簇数（原样） */
    uint32_t state;                 /* 条目状态（`STFS_JOURNAL_ENTRY_STATE_*`，原样） */
    uint32_t entry_type;            /* 条目类型（`STFS_JOURNAL_ENTRY_TYPE_*`，原样） */
    uint64_t owner_generation;      /* 该日志区的世代号（原样） */
    stfs_journal_parent_entry_t entry; /* 15 B 结构链接（**未经本包解释**） */
} STFS_ALIGN8 stfs_journal_replay_record_t;

/** 解码结论（**归属层自述**；本包只汇总账目，不重解释）。 */
typedef struct stfs_journal_decode_verdict {
    uint32_t struct_size;
    uint32_t applied;       /* 1 = 本条已落定（或归属层明确声明无需落定） */
    uint64_t owner_id;      /* 归属层自己的身份（file_id / subject…）；0 = 未提供 */
    uint64_t payload_bytes; /* 归属层本次解释的载荷字节数；0 = 无载荷 */
} STFS_ALIGN8 stfs_journal_decode_verdict_t;

/**
 * 记录语义解码回调（**由归属层提供**）。
 *
 *   `STFS_OK` 且 `out->applied == 1` ⇒ 语义已解释（`out` 可写，允许 `out == NULL`）；
 *   `STFS_ERR_NOT_SUPPORTED` ⇒ **未知语义**（必上报，不许猜）；
 *   其它非 `STFS_OK`         ⇒ 解释失败（本包按**首个**失败码收场）。
 *
 * **懒解码也是红**：答 `STFS_OK` 却把 `applied` 留 0（既没落定、也没声明「无需落定」）
 * ⇒ 本包按**未知语义**计入 `entries_unknown` 并以 `NOT_SUPPORTED` 收场。
 * 要声明「看了，什么都不用做」必须显式给 `applied = 1` —— 让"没建立语义"无处藏身。
 */
typedef stfs_status_t (*stfs_journal_record_decode_fn)(
    void *cookie, const stfs_journal_replay_record_t *record,
    stfs_journal_decode_verdict_t *out);

/** 接线表一格：一个数据层 ＋ 它的解码器（`decode == NULL` ⇒ 该层未接线）。 */
typedef struct stfs_journal_replay_wiring_slot {
    uint32_t                      kind;   /* 数据层（< `STFS_JOURNAL_LAYER_COUNT`） */
    uint32_t                      reserved0;
    stfs_journal_record_decode_fn decode; /* NULL ⇒ 未接线（生产面 ⇒ 红） */
    void                         *cookie;
} STFS_ALIGN8 stfs_journal_replay_wiring_slot_t;

/** 接线表（**必须**显式填 `struct_size` 与 `version`）。 */
typedef struct stfs_journal_replay_wiring {
    uint32_t struct_size;  /* = sizeof(stfs_journal_replay_wiring_t) */
    uint32_t version;      /* = STFS_JOURNAL_REPLAY_WIRING_VERSION */
    uint32_t count;        /* 有效槽位数（≤ STFS_JOURNAL_REPLAY_WIRING_SLOTS） */
    uint32_t reserved0;
    stfs_journal_replay_wiring_slot_t slots[STFS_JOURNAL_REPLAY_WIRING_SLOTS];
} STFS_ALIGN8 stfs_journal_replay_wiring_t;

/** 接线面重放报告：**旧计时面原样带出** ＋ 载荷解释的账。 */
typedef struct stfs_replay_report {
    uint32_t struct_size;
    uint32_t wired;             /* 1 = 接线面在位；0 = 未接线（生产面 ⇒ 红） */
    uint32_t wiring_version;    /* 接线表自述版本；未接线 = 0 */
    uint32_t decode_calls;      /* 解码回调实际被调用次数（0 = 一条都没解释过） */
    uint32_t entries_explained; /* 语义已解释的条目数 */
    uint32_t entries_unknown;   /* 归属层答「未知语义」的条目数（**必上报**） */
    uint32_t entries_unwired;   /* 该层在表里没有解码器的条目数 */
    uint32_t entries_failed;    /* 解码器返回失败的条目数 */
    uint32_t first_error;       /* 收场错误码（0 = 无） */
    uint32_t reserved0;
    uint64_t owner_bytes;       /* 归属层累计解释的载荷字节数（如实汇总） */
    stfs_replay_timing_t timing;/* 旧计时面（ABI 不动，账目同源） */
} STFS_ALIGN8 stfs_replay_report_t;

/**
 * **接线面**重放（生产面）：遍历 ＋ 校验 ＋ **逐条交给归属层解释**。
 *
 * 收场码（按优先级，第一条命中即返回；`out` 在**任何结局**下都已填好，可读）：
 *   ① 有解释失败 ⇒ 该**首个**失败码；
 *   ② 有未知语义 / 有未接线层 / 接线表缺失 ⇒ `STFS_ERR_NOT_SUPPORTED`；
 *   ③ 遍历本身不完整（头记录或条目读失败）⇒ `STFS_ERR_CORRUPT`；
 *   ④ 全解释且遍历完整 ⇒ `STFS_OK`。
 *
 * 前置校验：`ctx` / `wiring` / `out` 空指针 ⇒ `STFS_ERR_INVALID_ARG`；
 * `wiring->struct_size` 或 `version` 不符 ⇒ `STFS_ERR_INVALID_ARG`；
 * `count` 超出槽位数、或槽位 `kind` 不是合法数据层 ⇒ `STFS_ERR_INVALID_ARG`。
 * 同一层给两格 ⇒ 后一格覆盖前一格（表是「一层一解码器」，50 不解释优先级）。
 */
stfs_status_t stfs_journal_replay_wired(stfs_journal_context_t *ctx,
                                        const stfs_journal_replay_wiring_t *wiring,
                                        stfs_replay_report_t *out);

/**
 * 登记物理区域表与每片可读性（`AC-50.11`）。
 * `zones` 与 `readable` 都由调用方给出：**外/中/内圈如何切分是卷级几何事实**，
 * 本包不发明第二份区域划分。`readable[i] == 0` 表示第 `i` 片整片不可读。
 */
stfs_status_t stfs_journal_region_set(stfs_journal_context_t *ctx,
                                      const stfs_journal_zone_t *zones,
                                      const uint8_t *readable, uint32_t zone_count);

/**
 * 分片恢复：询问第 `region_index` 片整片不可读时的后果。
 * ① 只有落在该片的日志（链接）计入丢失；② 其余区域的条目**逐条在册**。
 * 未登记区域表时返回 `STFS_ERR_INVALID_ARG`（不猜区域划分）。
 */
stfs_status_t stfs_journal_recover_region(stfs_journal_context_t *ctx,
                                          uint32_t region_index,
                                          stfs_region_report_t *out);

/* ==========================================================================
 * 8.1 分片恢复的**输入侧**：带坏簇来源的入口（`AC-50.11` 的"提前知道"那一半）
 *
 * 现状（收尾批已闭环的**反应式**路径）：区域**声明可读**、区内某个日志区的头簇
 * **真读失败** ⇒ 只丢该日志区、同区兄弟存活、诊断点名。缺的是**输入侧**：
 * 50 只能"等读失败才知道坏"，不能**提前**知道哪些簇坏。
 *
 * **归属（统筹预裁定，本包只消费）**：坏道位图的**唯一所有者是包 30**
 * （`stfs_storage_layout.h:100-108`："1 位 = 1 个 512 B 扇区……坏道是介质级事实"），
 * 且 30 已公开扇区级查询 `stfs_st_is_bad_sector()`，另有簇级入口
 * `stfs_st_cluster_is_bad()`（簇 → LBA 换算归 30）。
 * ⇒ **本包不新增第二份坏道清单、不新增跨包词汇**，只**消费**调用方注入的查询回调。
 *
 * **两条路径必须同义**：能查到 ⇒ 提前跳过（连头簇都不读）；查不到（回调未注册 /
 * 返回 `STFS_ERR_NOT_SUPPORTED` 等）⇒ 退回反应式路径（靠读失败兜底）。
 * 两条路径的**丢失集与诊断逐项一致**（`nodes_lost` / `links_lost` /
 * `entries_lost_in_region` / `lost_node_cluster[]`），且都用
 * `stfs_journal_recover_region()` 报告——**同一个事实只有一份报告语义**。
 * ========================================================================== */

/**
 * 坏簇查询回调：`*out_bad = 1` 表示该簇**已知坏**。
 *
 * 典型实现是一行转发：`return stfs_st_cluster_is_bad(handle, cluster, out_bad);`
 * （`handle` 经 `cookie` 传入）。**返回非 `STFS_OK` 一律按"查不到"处理**——
 * 调用方不得把"位图不可用"当成"不坏"（纪律三）。
 */
typedef stfs_status_t (*stfs_journal_bad_cluster_fn)(void *cookie,
                                                     stfs_cluster_t cluster,
                                                     uint32_t *out_bad);

/**
 * 注册/注销坏簇查询探针（`probe == NULL` 即注销，退回纯反应式路径）。
 * 探针与区域表同生命周期：按 `ctx` 指针索引、`stfs_journal_close()` 后作废。
 */
stfs_status_t stfs_journal_bad_probe_set(stfs_journal_context_t *ctx,
                                         stfs_journal_bad_cluster_fn probe,
                                         void *cookie);

/* ==========================================================================
 * 8.2 物理区域划分的**消费侧**（`W2`）
 *
 * 划分的**所有者是包 30**（`stfs_storage_layout.h` §5 / `stfs_st_zone_plan()`）：
 * 盘面 zone 是**物理几何事实**，而 30 持有几何、簇 ↔ LBA 换算与设备自述权责
 * （`COORDINATION.md` §5.9 判据 3）。本包**只消费**，并**保留**"调用方显式传入区域表"
 * 的既有能力（`stfs_journal_region_set()`——既有用例与真机取证都依赖它）。
 * ========================================================================== */

/**
 * 校验一张区域表自身是否**自洽**（纯函数，不碰上下文、不读盘）。
 *
 * 判据（任一条不满足 ⇒ `STFS_ERR_INVALID_ARG`）：
 *   1. `count` 落在 `[1, STFS_JOURNAL_REGION_MAX]`；
 *   2. 每片区簇数 ≥ 1（空片不是"合法的零长度片"）；
 *   3. **连续**：`zones[i+1].start_cluster == zones[i].start_cluster + zones[i].clusters`，
 *      且首片从 **0** 起——区域表是"把数据区**划分**成片"，不是"随手挑几段"；
 *   4. 簇号不溢出（`start + clusters` 不超出 `stfs_cluster_t`）。
 *
 * 这条判据的用途：`stfs_journal_region_set_from_geometry()` 拿到的表必须过它；
 * 调用方自制区域表时也可以先用它自查（"区域表与几何不一致"要在**入口**报错，
 * 不许事后靠报告字段的差异才发现）。
 */
stfs_status_t stfs_journal_zone_table_verify(const stfs_journal_zone_t *zones,
                                             uint32_t count);

/**
 * 按**卷级几何**登记区域表：调包 30 的 `stfs_st_zone_plan()` 拿划分，校验后登记为
 * **全部可读**。几何取自 `ctx->storage.geometry`（`stfs_journal_open()` 已解析/回填）。
 *
 * `STFS_OK`；`STFS_ERR_NOT_SUPPORTED` 表示包 30 拒绝该几何（段压到元数据区 / 段重叠）；
 * `STFS_ERR_NOT_FOUND` 表示划分区数超出本包区域表容量（`STFS_JOURNAL_REGION_MAX`）；
 * 其余为 30 的错误码原样上抛（**不吞**）。
 */
stfs_status_t stfs_journal_region_set_from_geometry(stfs_journal_context_t *ctx,
                                                    uint32_t zone_count);

/**
 * 上一条的 **`_ex` 形态**（不透明内存块）：**驱动只持 `jctx_mem` 也能登记区域表**。
 *
 * 为什么必须有：B5 之后驱动对包内头零 include，它手上只有一块按 `stfs_journal_ctx_bytes()`
 * 分配的不透明内存 ⇒ 类型化签名 `(stfs_journal_context_t *, …)` **签名上就调不到**，
 * 于是 `AC-50.11`「片内部分坏道只丢该片」的登记能力在生产上是死的（只有 B0 与 tools 在登记）。
 *
 * ★ **几何从哪来（本层定，别让驱动猜）**：几何**唯一来源**是这块内存里的
 * `storage.geometry`——驱动在 `stfs_journal_attach_storage_ex()` 时就已经把
 * `stfs_st_context_t`（含 `partition_sectors` / `cluster_size` / `segments`）填进去了，
 * 而 `stfs_journal_open_ex()` 又会把它解析/回填完整。所以本入口**不再多收
 * `partition_sectors` / `cluster_size` 两个参数**：
 *   · 同一事实两份数字（blob 里一份、入参一份）⇒ 不一致时没有裁决规则，
 *     违反 `10-公共约定` §14.4「一个事实只有一份数字」；
 *   · 驱动因此**不需要**知道 Zone 划分算法，也**不需要**把包 30 的
 *     `stfs_st_zone_plan()` 单独进内核子表 —— 那一步已经在 50 内部
 *     （`region_set_from_geometry()` 自己调），内核面少一个符号。
 *
 * 闸门与 `stfs_journal_replay_ex()` 同规（不另写一份）：非空 + 8 字节对齐 /
 * magic + `state == OPEN` / `jctx_bytes ≥ stfs_journal_ctx_bytes(cluster_size)`，
 * 任一不符 ⇒ `STFS_ERR_INVALID_ARG`。
 *
 * ★ `zone_count == 0` ⇒ **按默认片数**（`STFS_STORAGE_ZONE_DEFAULT_COUNT` = 3，外/中/内三圈）。
 *   片数是策略、策略归包 30；本层只取它的默认值，**不自己发明数字**，也**不要求**驱动去调 30 的
 *   `stfs_st_zone_plan()`（那会把 30 拖进内核子表）。显式片数仍按 30 的区间 `[1, MAX]` 判：
 *   1 片**合法**（区间下界），`> MAX` 才非法。
 *
 * 语义 = `stfs_journal_region_set_from_geometry()` **逐项相同**（本函数只做形态适配）：
 * 调 30 的划分 → 50 自洽校验 → 登记为全部可读。几何压住元数据 ⇒ 30 拒绝、**原样上抛且一个字节都不登记**。
 *
 * ★ **"表不动"的可复现观测口径**（drv-linux 提的，本层采纳）：失败调用**前后**各读一次
 *   `stfs_journal_recover_region(ctx, i, &rep)`（i = 0..region_count-1），`region_count` 与**每片**
 *   的 `region_readable` 必须逐项相同。**不新增查询 API** —— 用的就是既有的分片报告面。
 *   本包用例 `test_zone_plan.c` 的 `zp_test_opaque_geometry()` 就是照这个口径写的。
 */
stfs_status_t stfs_journal_region_set_from_geometry_ex(void *jctx_mem, uint32_t jctx_bytes,
                                                      uint32_t zone_count);

/* ==========================================================================
 * 8.3 抢救入口（B10 ③）：只读勘察 · 坏点跳过并点名 · 元数据优先 · 账目守恒
 *
 * 立场（人类裁定，本批落地）。本入口**只消费**既有能力，不另立第二份清单：
 *
 *   1. **抢救是只读的**。勘察面只读（复用 `stfs_journal_recover_region()`），本入口
 *      自己不写盘一个字节；**写意图**（`REPAIR`）在只读装载（`ctx->read_only != 0`）
 *      下一律 `STFS_ERR_READ_ONLY` —— 与包 30/50 既有的「只读卷拒绝写类操作」同一口径
 *      （`journal_layout.c` 的头记录写 / 条目追加）。
 *   2. **坏点跳过 ＋ 记录 ＋ 扫描继续**。存活集与诊断**不在本入口另立一份**：逐区域
 *      调用 `stfs_journal_recover_region()`（`AC-50.11`）并把它的报告原样带出来
 *      （`account`）——同区兄弟存活、坏点被点名、扫描不中断，都是那份报告的既有语义
 *      （`10-公共约定` §14.4：一个事实只有一份解释）。
 *   3. **元数据优先**。本包是元数据日志层 ⇒ 元数据面勘察**必做且先做**；`planes`
 *      不含元数据位 ⇒ `INVALID_ARG`（"跳过元数据"不是一个合法请求，而不是被静默重排）。
 *      载荷语义**不在本入口**（那是 §7.1 的接线面：逐条交给归属层解释）⇒ 请求载荷面
 *      如实 `STFS_ERR_NOT_SUPPORTED`，且此时 `metadata_done == 1` 证明元数据确实
 *      **先做完了** —— 不给假绿。
 *   4. **计数守恒 ＋ 逐条点名**。`nodes_total + nodes_lost == nodes_covered`：覆盖数由
 *      逐区域勘察**互相印证**给出（同一棵树的存活账与 `region_index` 无关，两遍不一致即
 *      `accounts_disagree` ⇒ 红，且**一个数都不外露**）；`links_attributed +
 *      links_unattributed == nodes_lost`（无区域归属的丢失**如实单列**，不摊派）；
 *      点名**被容量截断时必须自述**（`rollcall_truncated`）。
 *   5. **拒绝也是事实**（`refused` / `refusal`）：入参错 / 只读拒写 / 能力缺失 / 账目
 *      自相矛盾各自有名有姓，**不靠错误码猜**。
 * ========================================================================== */

/** 抢救意图。`SURVEY` = 只勘察（只读）；`REPAIR` = 写意图（本层不做修复）。 */
#define STFS_JOURNAL_RESCUE_SURVEY 0u
#define STFS_JOURNAL_RESCUE_REPAIR 1u

/** 勘察面（位标志）。元数据位**必须置**：抢救勘察不得跳过元数据面。 */
#define STFS_JOURNAL_RESCUE_PLANE_METADATA (1u << 0)
#define STFS_JOURNAL_RESCUE_PLANE_PAYLOAD  (1u << 1)

/** 报告里的拒绝原因（`refused != 0` 时有效；与返回码是同一个事实的两个面）。 */
#define STFS_JOURNAL_RESCUE_REFUSED_NONE       0u /* 没有被拒绝 */
#define STFS_JOURNAL_RESCUE_REFUSED_INPUT      1u /* 入参 / 上下文 / 区域表 / 根不合法 */
#define STFS_JOURNAL_RESCUE_REFUSED_READ_ONLY  2u /* 只读装载下的写意图 */
#define STFS_JOURNAL_RESCUE_REFUSED_REPAIR     3u /* 修复不在本层（写意图本身无实现） */
#define STFS_JOURNAL_RESCUE_REFUSED_PAYLOAD    4u /* 载荷语义不在本入口（见 §7.1） */
#define STFS_JOURNAL_RESCUE_REFUSED_ACCOUNTS   5u /* 逐区域账目自相矛盾 */

/** 抢救请求（`struct_size` 必须显式填）。 */
typedef struct stfs_journal_rescue_request {
    uint32_t struct_size;
    uint32_t intent;       /* STFS_JOURNAL_RESCUE_SURVEY / _REPAIR */
    uint32_t planes;       /* STFS_JOURNAL_RESCUE_PLANE_*（元数据位必置） */
    uint32_t region_count; /* 0 = 勘察全部已登记区域；否则勘察前 region_count 片 */
} STFS_ALIGN8 stfs_journal_rescue_request_t;

/** 抢救报告（**任何结局下都已填好**，与 `stfs_journal_ledger_probe()` 同一口径）。 */
typedef struct stfs_journal_rescue_report {
    uint32_t struct_size;
    uint32_t refused;            /* 1 = 本次请求没有得到可信的勘察结果 */
    uint32_t refusal;            /* STFS_JOURNAL_RESCUE_REFUSED_* */
    uint32_t read_only;          /* ctx->read_only 原样带出（拒绝的依据，不猜） */
    uint32_t metadata_done;      /* 1 = 元数据面勘察已完成（"元数据优先"的机器证据） */
    uint32_t payload_done;       /* 1 = 载荷面勘察完成（本入口不做 ⇒ 恒 0） */
    uint32_t regions_scanned;    /* 实际勘察的区域数 */
    uint32_t region_count;       /* 已登记的区域数（0 = 未登记） */
    uint32_t nodes_total;        /* 存活日志区数（kept；= account.nodes_total） */
    uint32_t nodes_lost;         /* 丢失日志区数（lost；= account.nodes_lost） */
    uint32_t nodes_covered;      /* = nodes_total + nodes_lost（守恒式的"总数"） */
    uint32_t links_lost;         /* 丢失链接数（= nodes_lost：一个日志区 = 一条日志） */
    uint32_t entries_kept;       /* 逐条在册的条目数 */
    uint32_t kept_rollcall;      /* 在册点名项数（≤ STFS_JOURNAL_REGION_ENTRY_MAX） */
    uint32_t lost_rollcall;      /* 丢失点名项数（≤ STFS_JOURNAL_REGION_MAX） */
    uint32_t rollcall_truncated; /* 1 = 点名被容量截断（截断必须自述，不许默默省掉） */
    uint32_t accounts_cross_checked; /* 1 = 逐区域账目真的互相印证过（≥ 2 片） */
    uint32_t accounts_disagree;  /* 1 = 逐区域账目不一致 ⇒ 红，且一个数都不外露 */
    uint32_t links_attributed;   /* Σ 逐区域归属（= Σ region_lost_links[i]） */
    uint32_t links_unattributed; /* = nodes_lost - links_attributed（无归属，如实单列） */
    uint32_t bad_cluster_skips;  /* **本次勘察**"提前知道"的跳过次数（增量，不是累计） */
    uint32_t reserved0;
    /** 逐区域归属（下标 = 区域号；同一份丢失事实的**归属**，不是第二份清单）。 */
    uint32_t region_lost_links[STFS_JOURNAL_REGION_MAX];
    /**
     * 元数据面账目：**就是** `stfs_journal_recover_region()` 的报告（首个勘察区域那份）。
     * 存活集的逐条点名（`kept_entry_*` / `lost_node_cluster[]`）在它里面；顶层的
     * `nodes_*` / `entries_kept` / `*_rollcall` **是它的镜像**（不出第二份数字）。
     * 存活账与 `region_index` 无关 ⇒ 每片勘察给出的这份账必须逐项相同（见
     * `accounts_cross_checked`）；不一致时本结构**被清零**：绝不挑一份当成事实。
     */
    stfs_region_report_t account;
} STFS_ALIGN8 stfs_journal_rescue_report_t;

/**
 * 抢救勘察（**只读**）。收场码见下；`out` 在**任何结局**下都已填好、可读。
 *
 *   ① 入参 / 上下文 / 区域表 / 根不合法 ⇒ `STFS_ERR_INVALID_ARG` / `INVALID_HANDLE` /
 *      `BUFFER_TOO_SMALL` / `RECOVERY_REQUIRED`（"根不在任何已登记区域"原样上抛
 *      `STFS_ERR_NOT_FOUND`，不夹取），`refusal = INPUT`，且**不动盘**
 *      （`metadata_done == 0`：畸形请求不得驱动一次扫描）；
 *   ② 元数据面勘察（必做且先做）⇒ 逐区域 `stfs_journal_recover_region()`；任两片
 *      不一致 ⇒ `STFS_ERR_CORRUPT`、`refusal = ACCOUNTS`、报告里的数**全部留 0**；
 *   ③ 写意图 `REPAIR`：`ctx->read_only != 0` ⇒ `STFS_ERR_READ_ONLY`
 *      （`refusal = READ_ONLY`），否则 `STFS_ERR_NOT_SUPPORTED`（`refusal = REPAIR`）。
 *      **两种情形都已完成元数据面勘察**（`metadata_done == 1`）：元数据优先意味着先把
 *      只读的账交出来、再如实拒绝写意图 —— 拒绝的是"写"，不是"看"；
 *   ④ 请求载荷面 ⇒ `STFS_ERR_NOT_SUPPORTED`（`refusal = PAYLOAD`、`payload_done == 0`；
 *      载荷语义用 §7.1 的接线面）；元数据面的账照旧带出；
 *   ⑤ 只勘察元数据面 ⇒ `STFS_OK`（`refused == 0`）。
 */
stfs_status_t stfs_journal_rescue(stfs_journal_context_t *ctx,
                                  const stfs_journal_rescue_request_t *req,
                                  stfs_journal_rescue_report_t *out);

#ifdef __cplusplus
}
#endif

#endif /* STFS_JOURNAL_H */
