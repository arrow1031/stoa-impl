/*
 * stfs_block_alloc.h — 包 70（文件块与分配）公开头
 *   批 70-A：预留分档 + 增长三档决策。
 *   批 70-B：删除即时回报 + 按 extent 批量回收 + 延迟释放状态机 + 分配侧簇状态判定。
 *   批 70-C：紧急保留 5% + 达 95% 返回 NO_SPACE。
 *   批 70-D：文件夹块迁入路径（按源顺序写、不调整理、天然紧凑）+ 封块判定。
 *   批 70-E：块级整理（旧块释放晚于父日志偏移更新；可引导卷内核文件豁免迁移）
 *           + 预留回收（时间 ∧ 使用率双条件）。
 *   批 70-G：块级整理的**真实接线**——"偏移是否已指向新块"不再由本包自述，
 *           新增 `stfs_defrag_block_wired()`：偏移由**调用方注入的实测探针**给出
 *           （调用方用包 50 的公开读接口真读父日志条目）；探针缺失 / 读不到
 *           ⇒ 显式 `STFS_BLK_ERR_NOT_WIRED` 且**不释放旧块**；
 *           实测偏移 ≠ 目标 ⇒ `STFS_BLK_ERR_OFFSET_MISMATCH` 且**不释放旧块**。
 *           旧入口 `stfs_defrag_block()` 的 ABI 与行为一字不动，只在结果里以
 *           `offset_self_reported == 1` 显式标明"偏移是本包自述、无实测凭据"。
 *
 * 权属边界（贯穿本包）：
 *   - 簇大小 / 块几何 / 容量换算 / LBN 换算 **属于包 30**；本包**不定义**任何几何常量，
 *     只在入参里接收 cluster_size、簇号、容量与状态表指针。
 *   - 落位动作经包 40 的公开头（storage.h / meta.h）调用；日志可见性经包 50（journal.h）。
 *     目前各批都还是**判定 / 记账层**：不读写磁盘、不调 40/50 的持久化面。
 *   - 批 70-E 的整理顺序在 `defrag.c` 里**表达并断言**（trace + 顺序判据）；
 *     批 70-G 起，实测面 `stfs_defrag_block_wired()` 的"父日志偏移是否已指向新块"
 *     由**调用方注入的探针实测**给出（探针由宿主实现，内部走包 50 的公开读接口），
 *     本包仍然**不 include 50 的头**、不自己读盘
 *     ⇒ "零依赖孤岛 + 判据来自外部事实"两条同时成立。
 *
 * 纪律：无动态分配、无运行期断言、不含宿主头（仅 stdint / stddef；
 *      内核档（`__KERNEL__`）改取 `<linux/types.h>` —— 见下方**唯一**分派点）。
 */

#ifndef STFS_BLOCK_ALLOC_H
#define STFS_BLOCK_ALLOC_H

/*
 * 基础类型的来源：**只有这一处分派点**（照 `fs-api-design/stfs.h` v1.19.1 的同一做法）。
 *
 *   __KERNEL__  —— Linux 内核模块（kbuild）。两条实测事实逼出这一档：
 *     ① kbuild 传 `-nostdinc`，而 Ubuntu 的 `linux-headers-*` 树不补编译器自带头
 *        ⇒ `<stddef.h>` 直接 fatal error；
 *     ② 内核的 `<linux/types.h>` 把 `int64_t` 定义成 `s64`(=long long)，gcc 的
 *        `<stdint.h>` 定义成 `long` ⇒ `stdint-gcc.h:43: conflicting types for 'int64_t'`。
 *     两者都是**内核与 libc 的类型模型不同**，不是写法问题 ⇒ 内核档只能取内核的类型。
 *   __UEFI__ / 其它 —— 用户态、UEFI、Windows：标准 freestanding 头（编译器自带，不拉 libc）。
 *
 * 为什么可以接受在公开头里出现 `__KERNEL__` 分支：它**不改任何布局**，只决定
 * `uint32_t` 这类名字从哪来；三档都必须能编译，布局断言在每档都跑。
 * 判据：用户态 70/60 包全绿 + C11/C++17 双编 + 内核档由 T20 真编。
 *
 * 不用 `-include` 垫片：那会变成**第二个实现点**（另一处就得跟着它同步）。
 */
#if defined(__KERNEL__)
#  include <linux/types.h>    /* 同时给出 uintN_t / intN_t / size_t */
/* 内核不给 C99 的整数常量宏（用 U64_C 一族）—— 而本包（`alloc_internal.h`）用 `UINT32_C` 做魔数。
 * `stfs.h` 的内核档也补过同一组；这里再补是因为**本头不 include stfs.h**（它只依赖 freestanding 类型），
 * 靠 `#ifndef` 保证两处同时可见时不冲突。 */
#  ifndef UINT32_C
#    define UINT32_C(v) v##U
#  endif
#  ifndef UINT64_C
#    define UINT64_C(v) v##ULL
#  endif
#  ifndef UINT16_C
#    define UINT16_C(v) v
#  endif
#  ifndef UINT8_C
#    define UINT8_C(v) v
#  endif
#else
#  include <stddef.h>
#  include <stdint.h>
#endif
#ifdef __cplusplus
extern "C" {
#endif

/* ── 状态码（所有失败路径必须显式回报，不静默吞、不截断而不报错） ────── */
typedef enum stfs_blk_status {
    STFS_BLK_OK                 = 0,  /* 成功 */
    STFS_BLK_ERR_BADARG         = 1,  /* 入参非法（空指针 / 零簇大小 / 容量溢出 / 结构不自洽） */
    STFS_BLK_ERR_IN_PLACE_ONLY  = 2,  /* 间隔不足且调用方禁止迁移（不自行升级） */
    STFS_BLK_ERR_NO_TARGET      = 3,  /* 需要迁移但未提供迁移候选目标 */
    STFS_BLK_ERR_NOT_GROWING    = 4,  /* requested <= current：不是增长请求 */
    /* ── 批 70-B 追加 ─────────────────────────────────────────────── */
    STFS_BLK_ERR_NO_FREE        = 5,  /* 扫描范围内没有"空闲"簇（已用 / 延迟释放都不算） */
    STFS_BLK_ERR_STATE          = 6,  /* 簇 / 主体状态迁移非法（非延迟释放簇做释放、重复删除等） */
    STFS_BLK_ERR_RANGE          = 7,  /* 簇区间越界：明确报错，不截断、也不部分生效 */
    STFS_BLK_ERR_SINK           = 8,  /* 批量落地钩子报告"落地失败"（由钩子返回，原样透传） */
    STFS_BLK_ERR_NOT_RELEASABLE = 9,  /* 延迟释放条件未满足：一个簇都不放 */
    /* ── 批 70-F 追加（有状态空闲空间分配器） ─────────────────────── */
    STFS_BLK_ERR_NOT_READY      = 10, /* 未 seal（R7：重建没收尾，分配器不得发簇） */
    STFS_BLK_ERR_OVERLAP        = 11, /* 区间与已有占用重叠 ⇒ 两个权威，拒；不静默合并 */
    STFS_BLK_ERR_NOT_HELD       = 12, /* 未持有 / 重复释放 / 未保留：不静默成功 */
    STFS_BLK_ERR_BAD_CLUSTER    = 13, /* 坏道判据否决（含"判据查不到且未授权降级"） */
    STFS_BLK_ERR_NO_SCRATCH     = 14, /* 调用方给的外部存储（scratch）不足或非法 */
    /* ── 批 70-G 追加（整理的真实接线） ───────────────────────────── */
    STFS_BLK_ERR_NOT_WIRED      = 15, /* 父日志偏移**测不到**（未注入探针 / 探针读不到）
                                       * ⇒ 不声称顺序、不释放旧块（fail-closed） */
    STFS_BLK_ERR_OFFSET_MISMATCH = 16, /* 实测偏移 ≠ 目标新块 ⇒ 偏移未真正更新，
                                        * 释放旧块会留悬空引用，故一律不放 */
    /* ── B10 追加（搬动脚印） ─────────────────────────────────────── */
    STFS_BLK_ERR_NO_FOOTPRINT   = 17, /* 内存面里没有这条脚印：明确报"没有"，
                                       * **不返回空条目**当"找到了"（空条目 = 假凭据，
                                       * 恢复侧会照着一个不存在的旧块去走链） */
    STFS_BLK_ERR_FP_FULL        = 18  /* 脚印环装不下**整批**（一次蒸发 N 段、环里只剩 M < N 条）：
                                       * **整批拒绝**，一个簇都不动 —— 不许只记一半
                                       * （区间不完整的历史比没有历史更坏） */
} stfs_blk_status_t;

/* ── 写入模式（由调用方给定；本包按之执行，不自行升级） ──────────────
 * ⚠️ **本包不自造"写模式"词汇**（D-70 的严格化处理，反面案例见 `verify/反面案例/`）：
 *   设计 API `stfs.h` 已冻结 `stfs_write_mode_t`。本包**不 include 它**（保持零依赖孤岛），
 *   而是在此**逐值等同**地声明一份带包前缀的同义词：**名字不撞，取值一字不差**。
 *   等同关系由合成者（编排层）以编译期断言证明（`tools/vm/uefi_wiring.c`）。
 *   ⇒ 跨包赋值是**位级恒等**，系统里不存在"两套写模式口径"。
 */
typedef enum stfs_blk_write_mode {
    STFS_BLK_WRITE_DEFAULT         = 0, /* = API `STFS_WRITE_DEFAULT`：按块内预留增长规则 */
    STFS_BLK_WRITE_IN_PLACE_ONLY   = 1, /* = API 同名者（也是 1）：不允许迁移，空间不足即失败 */
    STFS_BLK_WRITE_ALLOW_MIGRATION = 2, /* = API 同名者（也是 2）：允许占用间隔与块内迁移 */
    STFS_BLK_WRITE_ALLOW_SPLIT     = 3, /* 值同 API；但**超出本包模型** ⇒ 显式 BADARG，不猜 */
    STFS_BLK_WRITE_APPEND          = 4  /* 值同 API；同样超出本包模型 ⇒ 显式 BADARG */
} stfs_blk_write_mode_t;

/* ── 预留分档 ──────────────────────────────────────────────────────
 * 小文件预留为**绝对字节数**（≥ 64 KiB），**不随文件大小成比例放大**。
 * 大文件预留至少覆盖文件本身，按调用方给出的簇大小对齐（簇几何归包 30）。
 */
#define STFS_SMALL_FILE_RESERVE_BYTES  (64u * 1024u)  /* 小文件预留绝对值下限（≥ 64 KiB） */
#define STFS_SMALL_FILE_LIMIT_BYTES    (64u * 1024u)  /* 小文件判定上限（含） */

typedef enum stfs_reserve_tier {
    STFS_RESERVE_TIER_SMALL = 0,
    STFS_RESERVE_TIER_LARGE = 1
} stfs_reserve_tier_t;

typedef struct stfs_reserve_info {
    stfs_reserve_tier_t tier;           /* 命中档位 */
    uint64_t            reserve_bytes;  /* 该档位的预留绝对字节数 */
} stfs_reserve_info_t;

/* ── 增长请求 / 结果（三档：就地扩展 / 占用间隔 / 迁移） ────────────── */
typedef enum stfs_grow_action {
    STFS_GROW_IN_PLACE = 0,  /* 档 1：预留内就地扩展 */
    STFS_GROW_USE_GAP  = 1,  /* 档 2：预留用尽但间隔足够，占用间隔 */
    STFS_GROW_MIGRATE  = 2   /* 档 3：间隔不足且允许迁移，迁移到新位置 */
} stfs_grow_action_t;

typedef struct stfs_grow_request {
    uint64_t          current_bytes;          /* 当前占用（字节） */
    uint64_t          requested_bytes;        /* 期望增长到的目标（字节） */
    uint64_t          reserved_bytes;         /* 当前预留（字节） */
    uint64_t          gap_bytes;              /* 紧随其后、可被本对象占用的空闲间隔（字节） */
    uint32_t          cluster_size;           /* 簇大小（由包 30 提供，本包不定义几何） */
    stfs_blk_write_mode_t mode;               /* 调用方给定的写入模式 */
    uint64_t          subject;                /* 当前对象标识 */
    uint64_t          migrate_candidate;      /* 迁移候选新对象标识 */
    uint8_t           has_migrate_candidate;  /* 0 / 1：候选是否可用 */
} stfs_grow_request_t;

typedef struct stfs_grow_result {
    stfs_grow_action_t action;             /* 本次判定选择的动作 */
    uint8_t            migrated;           /* 是否发生迁移：0 / 1 */
    uint64_t           subject;            /* 迁前对象标识（= 请求的 subject） */
    uint64_t           new_subject;        /* 迁后对象标识；未迁移时等于 subject */
    uint64_t           new_bytes;          /* 增长后的占用 */
    uint64_t           new_reserved_bytes; /* 增长后的预留 */
} stfs_grow_result_t;

/* ── 预留查询：按文件大小给出档位与预留（小文件取绝对值，不按比例） ──── */
stfs_blk_status_t stfs_reserve_query(uint32_t cluster_size,
                                     uint64_t file_size,
                                     stfs_reserve_info_t *out);

/* ── 增长三档判定：就地扩展 / 占用间隔 / 迁移（或按 WriteMode 拒绝） ── */
stfs_blk_status_t stfs_grow_eval(const stfs_grow_request_t *req,
                                 stfs_grow_result_t *out);

/* ══════════════════════════════════════════════════════════════════════
 * 批 70-B · 簇状态机 / 删除即时回报 / 批量回收 / 延迟释放
 * ══════════════════════════════════════════════════════════════════════ */

/* ── 簇状态机 ──────────────────────────────────────────────────────
 *   - 只有"空闲"可被新写入占用（分配侧唯一的合法来源）；
 *   - "延迟释放"是删除后的**中间态**：已不属占用主体，但在释放条件满足前
 *     **绝不允许**新写入复用（避免旧数据仍被引用时被覆盖）；
 *   - "已用"是正常占用。
 * 迁移动线（单向，不可跳级）：
 *   USED --(批量回收)--> DELAYED --(释放条件满足)--> FREE --(分配)--> USED
 */
typedef enum stfs_cluster_state {
    STFS_CLUSTER_FREE    = 0,  /* 空闲：唯一可被新写入占用 */
    STFS_CLUSTER_DELAYED = 1,  /* 延迟释放：已删除，但释放条件未满足 */
    STFS_CLUSTER_USED    = 2   /* 已用 */
} stfs_cluster_state_t;

/* ── "没有这个簇"的**唯一哨兵**（维护者 2026-11-11 裁定 G70-11）─────────────────
 *
 * 为什么不是 0：**簇号 0 是合法簇号**。生产分配器的可分配区首簇就是 0
 * （tools/stfs_use.c:1175 的 o.first_cluster = 0u，注释"分配器管整卷（簇号 = 卷内簇号）"）。
 * 把 0 当"无对象"会让卷首簇变成永久禁区：它被分配出去后**永远无法通过回收面释放**
 * （旧写法见本包 defrag.c 的 req->cluster == 0u ⇒ BADARG，以及 05 的脚印编码器），
 * 而且每次分配/回收都要多一个特例分支 —— 特例是最容易漏的地方。
 *
 * 这与本仓已经踩过并写下来的教训**同型**：50/journal.h:701-708 ——
 * "u64 地址下 0xFFFFFFFF 是**合法簇号**，旧写法会把读到了 16 TiB 之后的簇误报成没有坏簇"，
 * 故 50 把 STFS_JOURNAL_NO_CLUSTER 定为 UINT64_MAX。本包同规。
 *
 * 取值与 API 的 STFS_CLUSTER_NONE（fs-api-design/stfs.h，v1.10.0）**必须相同**：
 * 本包零依赖、不 include stfs.h，故自带一份同名定义并用 #ifndef 守卫
 * （外层已定义则原样尊重，不重复定义）；STFS_BLK_LOCK 把"全 1"这条钉成编译期事实。
 */
#ifndef STFS_CLUSTER_NONE
#define STFS_CLUSTER_NONE ((uint64_t)~(uint64_t)0)
#endif

/* ── 分配侧判定：只从"空闲"取 ───────────────────────────────────────
 * 这是"分配只看空闲"的**判定入口**（可被测试直接调用），不是注释约定。
 */
stfs_blk_status_t stfs_alloc_cluster_usable(stfs_cluster_state_t state,
                                            uint8_t *usable_out);

typedef struct stfs_alloc_pick_request {
    const stfs_cluster_state_t *states;       /* 簇状态表；索引 = 簇号 */
    uint64_t                    state_count;  /* 表容量（簇数），由包 30/40 给出 */
    uint64_t                    start_cluster;/* 起始簇号（含） */
} stfs_alloc_pick_request_t;

typedef struct stfs_alloc_pick_result {
    uint64_t cluster;  /* 选中的空闲簇号 */
    uint64_t scanned;  /* 自 start_cluster 起扫描（含被跳过的）簇数 */
} stfs_alloc_pick_result_t;

stfs_blk_status_t stfs_alloc_pick(const stfs_alloc_pick_request_t *req,
                                  stfs_alloc_pick_result_t *out);

/* ── 删除即时回报（整块蒸发） ───────────────────────────────────────
 * 即时步骤**只做一次主体状态写**：不遍历子树、不查 extent 表、不触碰簇状态。
 * 待回收的 extent 数只做**记账**；真正的回收走 stfs_reclaim_extents（另一个阶段）。
 *
 * ⚠️ **本包不拥有、也不解释"主体状态"的取值**（D-70 的严格化处理，反面案例见
 *    `verify/反面案例/`）：主体状态是**包 40 元数据面**的词汇（设计 API 已冻结
 *    `stfs_subject_state_t`）。本包此前自造了一套**同名**枚举
 *    （`LIVE/DELETING/DEAD = 0/1/2`），而 API 的同名类型是
 *    `ACTIVE/FROZEN/CONVERTING/DEAD = 0/1/2/3` —— **`DEAD` 一个 2 一个 3**；
 *    偏偏本包写的正是 40 持有的那个字段 ⇒ 跨编译单元**静默写错值**。
 *    现在改为：**由调用方（40 侧）给出"允许被标记的取值"与"标记后的取值"**，
 *    本包只做"取值为 expect 时改成 mark"这一个动作 ⇒ 系统里只剩一套主体状态词汇，
 *    而本包依旧零依赖。
 */
typedef struct stfs_blk_subject_slot {
    uint32_t *state;   /* 指向包 40 元数据面持有的状态字段（本包不解释其取值） */
    uint32_t  expect;  /* 允许被即时标记时的取值；不匹配 ⇒ STATE，且一字不改 */
    uint32_t  mark;    /* 标记后写入的取值（由调用方给出） */
} stfs_blk_subject_slot_t;

typedef struct stfs_delete_request {
    uint64_t                 subject;          /* 主体标识 */
    uint64_t                 extents_pending;  /* 待回收 extent 数（记账；本步骤不遍历） */
    stfs_blk_subject_slot_t *state_slot;       /* 主体状态槽（由包 40 的元数据面持有） */
} stfs_delete_request_t;

typedef struct stfs_delete_result {
    uint8_t  marked;          /* 即时标记完成：0 / 1 */
    uint8_t  pad[7];          /* 显式填充，避免未初始化字节 */
    uint64_t subject;         /* 被标记的主体 */
    uint64_t extents_pending; /* 记账：留给批量回收阶段的 extent 数 */
} stfs_delete_result_t;

stfs_blk_status_t stfs_delete_mark(const stfs_delete_request_t *req,
                                   stfs_delete_result_t *out);

/* ── 批量回收：按 extent 更新，不逐簇 ───────────────────────────────
 * 一个 extent = 一段连续簇区间（首簇号 + 簇数）。实现**每个 extent 发一次**
 * 批量落地调用（`batches == extent_count`），绝不逐簇调用 ⇒ `batches ≪ 簇数`。
 * 批次如何落地（位图 / 包 40 的持久化面）由调用方提供的钩子承担；
 * 本包不定义任何簇 / 块几何，容量与簇号一律从入参来。
 */
typedef stfs_blk_status_t (*stfs_reclaim_sink_fn)(void *ctx,
                                                  uint64_t first_cluster,
                                                  uint64_t cluster_count);

/*
 * 名字为什么是 stfs_reclaim_extent_t 而不是 stfs_extent_t（2026-11-11 改名）：
 * API v1.8.0 的 fs-api-design/stfs.h 新增了**稀疏文件观察面**的 stfs_extent_t
 * （40 B：struct_size/flags/first_cluster/cluster_count/file_offset/byte_length），
 * 与本结构**概念不同、布局不同、曾经同名** ⇒ 任何同时 include 两边的 TU 直接
 * "redefinition of 'stfs_extent'"（05/assembly.c 与 50 的分配序列用例都红过）。
 * 本结构只出现在**回收请求**与**迁移请求**里（首簇 + 簇数），语义是"要动的那段簇区间"，
 * 故取 stfs_reclaim_extent_t：名字说清归属，且与 API 的观察面各占各的名字。
 */
typedef struct stfs_reclaim_extent {
    uint64_t first_cluster;  /* 首簇号（由包 30/40 给出） */
    uint64_t cluster_count;  /* 本 extent 覆盖的簇数（≥ 1） */
} stfs_reclaim_extent_t;

typedef struct stfs_reclaim_request {
    uint64_t              subject;           /* 被回收的主体 */
    const stfs_reclaim_extent_t *extents;    /* extent 数组（调用方 / 元数据面持有） */
    uint32_t              extent_count;      /* extent 个数 */
    uint32_t              pad;               /* 显式填充 */
    uint64_t              cluster_capacity;  /* 簇空间容量（由包 30/40 给出）：区间校验用 */
    stfs_reclaim_sink_fn  sink;              /* 必填：一次调用 = 一次批量更新 */
    void                 *sink_ctx;          /* 钩子上下文（可为 0） */
} stfs_reclaim_request_t;

typedef struct stfs_reclaim_result {
    uint64_t subject;         /* 被回收的主体 */
    uint64_t batches;         /* 实际发出的批量更新次数（成功时 == extent_count） */
    uint64_t clusters_total;  /* 这些批次覆盖的簇总数（Σ cluster_count） */
} stfs_reclaim_result_t;

stfs_blk_status_t stfs_reclaim_extents(const stfs_reclaim_request_t *req,
                                       stfs_reclaim_result_t *out);

/* ── 延迟释放状态机 ────────────────────────────────────────────────
 * 释放条件（如父日志偏移已更新）由调用方判定并显式传入；条件未满足时必须
 * **一个簇都不放**（明确返回码，不静默、不部分生效）。
 */
typedef struct stfs_release_request {
    stfs_cluster_state_t *states;        /* 簇状态表；索引 = 簇号 */
    uint64_t              state_count;   /* 表容量（簇数），由包 30/40 给出 */
    uint64_t              first_cluster; /* 区间首簇号 */
    uint64_t              cluster_count; /* 区间簇数（≥ 1） */
    uint8_t               release_safe;  /* 释放条件是否已满足：0 / 1 */
    uint8_t               pad[7];        /* 显式填充 */
} stfs_release_request_t;

typedef struct stfs_release_result {
    uint64_t first_cluster;      /* 被释放区间首簇号 */
    uint64_t released_clusters;  /* 实际由"延迟释放"转为"空闲"的簇数 */
} stfs_release_result_t;

stfs_blk_status_t stfs_delayed_release(const stfs_release_request_t *req,
                                       stfs_release_result_t *out);
/* （B10 追加：**冷却闸门版**入口 `stfs_delayed_release_cooled()` 与闸门本体
 *  `stfs_cooling_gate_eval()` 见下方「B10 追加 · 冷却闸门」一节；本函数行为一字未动。） */

/* ══════════════════════════════════════════════════════════════════════
 * 批 70-D · 文件夹块：迁入路径（源顺序 / 不整理 / 天然紧凑）+ 封块判定
 * ══════════════════════════════════════════════════════════════════════ */

/* ── 块状态：封块是单向的（OPEN → SEALED），不可回退 ──────────────── */
typedef enum stfs_block_state {
    STFS_BLOCK_OPEN   = 0,  /* 可写：还可以继续放入条目 */
    STFS_BLOCK_SEALED = 1   /* 已封：封块动作**正常成功**完成 */
} stfs_block_state_t;

/* ── 迁入路径 ──────────────────────────────────────────────────────
 * 契约（AC-70.10 的可证伪口径）：
 *   - 目标条目**严格按源顺序**逐项下发写入调用：第 k 次调用必须携带
 *     第 k 个源条目的源序号 ⇒ 写调用序列与源顺序**逐项相等**；
 *   - **一次都不调用整理**：`compact_fn` 只是把"整理"这条可选路径暴露出来
 *     （惯常做法是先整理再写），迁入路径禁止调用它；
 *   - 目标位置由本包**按源顺序顺序追加**得到（起点 start_cluster，逐条向后排），
 *     ⇒ 结果天然紧凑：块内空隙簇数 == 0，无需任何整理。
 * 失败路径不部分生效：任一条目非法 / 目标块放不下 ⇒ 明确报错，且不写出任何条目。
 */
typedef stfs_blk_status_t (*stfs_block_write_fn)(void *ctx,
                                                 uint64_t src_index,
                                                 uint64_t dst_cluster,
                                                 uint64_t cluster_count);

typedef stfs_blk_status_t (*stfs_block_compact_fn)(void *ctx);

typedef struct stfs_block_migrate_request {
    stfs_cluster_state_t  *states;         /* 目标块占用表（in/out）；索引 = 块内簇下标 */
    uint64_t               block_clusters; /* 目标块容量（簇数），由包 30/40 给出 */
    uint64_t               start_cluster;  /* 顺序追加起点（块内下标，含） */
    const stfs_reclaim_extent_t *entries;  /* 源条目表，**按源顺序**排列 */
    uint32_t               entry_count;    /* 条目个数 */
    uint32_t               pad;            /* 显式填充 */
    stfs_block_write_fn    write_fn;       /* 必填：每调用一次写一个条目 */
    stfs_block_compact_fn  compact_fn;     /* 可选：整理钩子；**迁入路径不得调用** */
    void                  *write_ctx;      /* 写入钩子上下文（可为 0） */
    void                  *compact_ctx;    /* 整理钩子上下文（可为 0） */
} stfs_block_migrate_request_t;

typedef struct stfs_block_migrate_result {
    uint64_t entries_written;  /* 已按源顺序写出的条目数（成功时 == entry_count） */
    uint64_t used_clusters;    /* 写入后块内"已用"簇数 */
    uint64_t gap_clusters;     /* 块内空隙簇数：最后一个已用簇之前的空闲簇数 */
} stfs_block_migrate_result_t;

stfs_blk_status_t stfs_block_migrate_in(const stfs_block_migrate_request_t *req,
                                        stfs_block_migrate_result_t *out);

/* ── 碎片率：块内空隙簇数 / 已用簇数（定义见 README） ────────────────
 * 以**千分比整数**回报（floor），避免浮点（freestanding 侧不引入浮点运行库）。
 * used_clusters == 0 时碎片率定义为 0；入参非法（空指针）明确报错。
 */
stfs_blk_status_t stfs_block_frag_permille(uint64_t used_clusters,
                                           uint64_t gap_clusters,
                                           uint64_t *permille_out);

/* ── 封块判定 ──────────────────────────────────────────────────────
 * 触发条件（任一满足即封块；两者同时满足时以日志区为准）：
 *   - 日志区已达阈值：journal_used >= journal_threshold；
 *   - 子文件夹数超限：subfolder_count > subfolder_limit（严格大于）。
 * 达阈值 ⇒ **正常返回成功**（不是错误）：块状态 OPEN → SEALED，
 *   result.sealed == 1，reason 指明触发方，并把触发时的实际计数原样带出；
 * 未达阈值 ⇒ **不得封块**：块状态一字不改，result.sealed == 0，
 *   reason == STFS_SEAL_NOT_TRIGGERED（明确报告"未达阈值"，不是靠沉默）。
 */
typedef enum stfs_block_seal_reason {
    STFS_SEAL_NOT_TRIGGERED = 0,  /* 未达阈值：本次不封块 */
    STFS_SEAL_BY_JOURNAL    = 1,  /* 日志区达阈值触发 */
    STFS_SEAL_BY_SUBFOLDERS = 2   /* 子文件夹数超限触发 */
} stfs_block_seal_reason_t;

typedef struct stfs_block_seal_request {
    stfs_block_state_t *state_slot;        /* 块状态槽（由包 40 的元数据面持有） */
    uint64_t            block_id;          /* 被判定封块的块 */
    uint64_t            journal_used;      /* 日志区已用（由包 50 给出） */
    uint64_t            journal_threshold; /* 日志区阈值 */
    uint32_t            subfolder_count;   /* 子文件夹数 */
    uint32_t            subfolder_limit;   /* 子文件夹数上限 */
} stfs_block_seal_request_t;

typedef struct stfs_block_seal_result {
    uint64_t                 block_id;         /* 被判定封块的块 */
    uint64_t                 journal_used;     /* 判定时的日志区实际计数 */
    uint8_t                  sealed;           /* 本次是否真的封块：0 / 1 */
    uint8_t                  pad[3];           /* 显式填充，避免未初始化字节 */
    uint32_t                 subfolder_count;  /* 判定时的子文件夹实际计数 */
    stfs_block_seal_reason_t reason;           /* 判定原因 */
} stfs_block_seal_result_t;

stfs_blk_status_t stfs_block_seal_check(const stfs_block_seal_request_t *req,
                                        stfs_block_seal_result_t *out);

/* ══════════════════════════════════════════════════════════════════════
 * 批 70-E · 块级整理与预留回收（AC-70.11 / AC-70.12 / AC-70.13）
 * ══════════════════════════════════════════════════════════════════════ */

/* ── 卷属性（AC-70.12 的判据来源） ────────────────────────────────── */
typedef enum stfs_volume_kind {
    STFS_VOLUME_DATA     = 0,  /* 数据盘：内核文件同样可迁移（判据不是"一律不迁"） */
    STFS_VOLUME_BOOTABLE = 1   /* 可引导卷：内核文件是硬闸门，禁迁 */
} stfs_volume_kind_t;

/* ── 整理 trace：两个动作的先后与序号（AC-70.11 证据①③） ────────────
 * 顺序不变量：**父日志偏移更新必须先于旧块释放**。
 * 只有偏移已指向新块之后，旧块才允许释放，否则会留下悬空引用。
 * 批 70-G：trace 里的 OFFSET_UPDATE 不再是"到点就打"的自述——
 * 只有在**探针实测**到父日志偏移确实等于 `new_lba` 之后才落这一笔。
 */
typedef enum stfs_defrag_action {
    STFS_DEFRAG_ACT_NONE          = 0,  /* 槽位未使用 */
    STFS_DEFRAG_ACT_OFFSET_UPDATE = 1,  /* 父日志偏移已指向新块（**实测成立**后才落） */
    STFS_DEFRAG_ACT_FREE_OLD      = 2,  /* 旧块已释放 */
    STFS_DEFRAG_ACT_FOOTPRINT     = 3   /* 搬动脚印已登记（**仅脚印面**落这一笔；见下） */
} stfs_defrag_action_t;

#define STFS_DEFRAG_TRACE_SLOTS 4u

typedef struct stfs_defrag_trace {
    stfs_defrag_action_t action[STFS_DEFRAG_TRACE_SLOTS]; /* 第 k 个动作 */
    uint64_t             seq[STFS_DEFRAG_TRACE_SLOTS];    /* 第 k 个动作的序号（从 1 起） */
    uint64_t             count;             /* 实际记录的动作数 */
    uint64_t             offset_update_seq; /* 偏移更新序号；未发生为 0 */
    uint64_t             free_old_seq;      /* 旧块释放序号；未发生为 0 */
    /* ── B10 追加：脚印在 trace 里的序号 ─────────────────────────────
     * 只有**脚印面**（`stfs_defrag_block_footprinted()`）会落 `FOOTPRINT` 这一笔，
     * 且它在释放旧块**之前**：于是"登记先于释放"在同一条 trace 上直接可读
     * （`footprint_seq < free_old_seq`）。旧的两个入口**不进这个分支**，
     * 它们的 `free_old_seq` 仍是 2、`footprint_seq` 恒为 0——旧断言与旧 ABI 一字不动。 */
    uint64_t             footprint_seq;     /* 脚印登记序号；未发生为 0 */
} stfs_defrag_trace_t;

/* ── 父日志偏移的**实测**探针（AC-70.11 的真实接线；批 70-G） ─────────
 * 语义：调用方（宿主 / 集成层）**真的去读**"父日志里记的那个偏移"当前指向哪一簇，
 * 并把实测值回报给本包。本包不预设它怎么读——典型实现是用包 50 的公开读接口
 * （`stfs_journal_head_read()` + `stfs_journal_entry_read()`，见 `journal.h` §3）
 * 读回父日志条目，回报其 `child_cluster`；也可以由别的**权威面**回答
 * （例如包 40 的主体表 `obj_cluster`）。
 *
 * 契约（三条，缺一不可）：
 *   ① 返回 `STFS_BLK_OK` 且 `*out_measured == 1` ⇒ `*out_offset` 是**实测值**；
 *   ② 返回非 `STFS_BLK_OK`，或 `*out_measured == 0` ⇒ **测不到**，
 *      本包一律按"未接线"处理（`STFS_BLK_ERR_NOT_WIRED`），**不把测不到当测到了**；
 *   ③ 探针**不得**在探测过程中释放 / 改写旧块（它是只读观测；判据由本包下）。
 */
typedef stfs_blk_status_t (*stfs_defrag_offset_probe_fn)(void *cookie,
                                                         uint64_t file_id,
                                                         uint64_t old_lba,
                                                         uint64_t new_lba,
                                                         uint64_t *out_offset,
                                                         uint8_t *out_measured);

/* ── 整理请求 / 结果 ─────────────────────────────────────────────── */
typedef struct stfs_defrag_request {
    stfs_volume_kind_t    kind;                     /* 卷属性：数据盘 / 可引导卷 */
    uint64_t              file_id;                  /* 被整理的块标识 */
    uint64_t              old_lba;                  /* 旧块起始 LBA（几何归包 30/40） */
    uint64_t              new_lba;                  /* 新块起始 LBA */
    stfs_cluster_state_t *old_block_states;         /* 旧块占用表（in/out）；索引 = 块内簇下标 */
    uint64_t              old_block_clusters;       /* 旧块簇数（≥ 1，由包 30/40 给出） */
    uint8_t               is_kernel_file;           /* 0 / 1：是否内核文件 */
    uint8_t               allow_kernel_file_move;   /* 0 / 1：调用方给出的允许位 */
    uint8_t               enforce_kernel_gate;      /* 负对照入口：0 = 关闭"可引导卷禁迁内核文件"闸门 */
    uint8_t               stop_after_offset_update; /* 1 = 逐点中断在"偏移已更新、旧块未释放" */
} stfs_defrag_request_t;

/* ── 整理的**接线参数**（批 70-G：实测量从请求里独立出来） ──────────────
 * 为什么不把探针塞进 `stfs_defrag_request_t`：该请求结构已有**跨包调用方**
 * （包 90 的 `layout.c`、包 B0 的用例）在栈上**逐字段赋值、不整块清零**；
 * 往中间加函数指针会让它们把**未初始化的野指针**传进来（跨包 UB，且静默）。
 * 独立结构 + 显式 `struct_size` 让"接线"成为调用方的**显式动作**：
 * 旧调用方、旧 ABI 一个字节都不用动。
 */
typedef struct stfs_defrag_wiring {
    uint32_t                     struct_size;         /* 必填 = sizeof(stfs_defrag_wiring_t) */
    uint32_t                     reserved0;           /* 显式保留，必须为 0 */
    stfs_defrag_offset_probe_fn  offset_probe;        /* NULL ⇒ 未接线（wired 入口 fail-closed） */
    void                        *offset_probe_cookie; /* 探针上下文（原样透传，不解释） */
} stfs_defrag_wiring_t;

typedef struct stfs_defrag_result {
    stfs_defrag_trace_t trace;                /* 两动作先后与序号 */
    stfs_volume_kind_t  kind;                 /* 卷属性原样带出（证据④） */
    uint64_t            file_id;              /* 被整理的块标识 */
    uint64_t            old_lba;              /* 未迁移时等于 new_lba */
    uint64_t            new_lba;              /* 未迁移时等于 old_lba */
    uint8_t             kernel_file;          /* 0 / 1：是否内核文件 */
    uint8_t             migrated;             /* 0 / 1：本次是否真的迁移 */
    uint8_t             interrupted;          /* 0 / 1：是否停在逐点中断处 */
    uint8_t             offset_points_to_new; /* 偏移当前是否指向新块（**由实测值判定**） */
    uint8_t             old_block_readable;   /* 旧块当前是否仍可读 */
    uint8_t             old_block_released;   /* 旧块释放动作是否已执行 */
    uint8_t             pad[2];               /* 显式填充，避免未初始化字节 */
    /* ── 批 70-G 追加：偏移实测凭据（自述 → 实测 的证据面） ────────── */
    uint64_t            offset_cluster;       /* 探针实测到的偏移（未实测 = 0） */
    uint64_t            offset_probe_calls;   /* 探针实际被调用次数（0 = 未接线） */
    uint8_t             offset_measured;      /* 1 = 偏移来自实测，不是本包自述 */
    uint8_t             offset_matches_new;   /* 1 = 实测偏移 == new_lba */
    uint8_t             offset_probe_failed;  /* 1 = 探针在但读不到（等同未接线） */
    uint8_t             offset_self_reported; /* 1 = 走的是旧入口：偏移由本包**自述**，无实测凭据 */
    uint8_t             pad2[4];              /* 显式填充，避免未初始化字节 */
    /* ── B10 追加：搬动脚印的登记凭据（脚印面 / 生产面） ──────────────
     * 这些字段只在 `stfs_defrag_block_footprinted()` 里被赋值；旧的两个入口
     * 由 `result_clear()` 一律清零 ⇒ 旧面读到的仍是"没有脚印"，不产生假凭据。 */
    uint64_t            footprint_seq;        /* 本次脚印序号（≥ 1；未登记 = 0） */
    uint64_t            footprint_old_lba;    /* 脚印里的旧块（**原样带出**，非本包推断） */
    uint64_t            footprint_new_lba;    /* 脚印里的新块（**原样带出**） */
    uint64_t            footprint_file_id;    /* 身份原样带出；0 = 本层拿不到（见下） */
    uint64_t            footprint_sink_calls; /* 落地面实际被调用次数（0 = 未接线） */
    uint8_t             footprint_registered; /* 1 = 脚印**已在释放旧块之前**登记成功 */
    uint8_t             footprint_unwired;    /* 1 = 脚印面未接线 ⇒ 红（旧块一个簇都不放） */
    uint8_t             footprint_failed;     /* 1 = 落地面拒绝了这条脚印（旧块不放） */
    uint8_t             footprint_identity_reported; /* 1 = file_id 非 0，身份已如实带出；
                                                       * 0 表示**身份未知**这个缺口已登记在案 */
    /* ── B10-S4 追加：冷却闸门的判定凭据（仅整理释放路径） ──────────────
     * `cooling_checked` 只表示**释放判定真的发生过**：逐点中断停在释放之前、
     * 或走的不是冷却面时它都是 0（没发生 ≠ 发生过）。 */
    uint8_t             cooling_checked;      /* 1 = 本次释放动作经过闸门判定 */
    uint8_t             cooling_reusable;     /* 1 = 闸门说"冷透"、旧块已转空闲 */
    uint8_t             delayed_to_cool;      /* 1 = 没冷透：旧块转入"延迟释放"（不可复用） */
    uint8_t             cooling_unwired;      /* 1 = 冷却面未接线（闸门为空）⇒ 红 */
    /* 尾部的 8 个 u8 正好填满到 192 字节（结构宽度与 B10 脚印批**一字不变**，
     * 且每一字节都有名字、都被 `result_clear()` 显式清零，无隐式填充）。 */
} stfs_defrag_result_t;

/* 整理入口（**旧面 / 策略面**，批 70-E 起的 ABI 原样保留）：
 *   - 可引导卷上的内核文件**即使** allow_kernel_file_move == 1 也**不迁移**；
 *   - 允许迁移的场合按"先更新父日志偏移、后释放旧块"固定顺序执行，两个动作的
 *     序号写入 out->trace；stop_after_offset_update == 1 时在两者之间停下。
 *   - **本入口不实测**父日志偏移：`offset_points_to_new` 是**本包自述**
 *     （依据 = 调用方已把 `new_lba` 交给本包），结果里以
 *     `offset_self_reported == 1` / `offset_measured == 0` / `offset_probe_calls == 0`
 *     **显式标明**，调用方据此自行判断可信度。需要实测凭据的场合改用
 *     `stfs_defrag_block_wired()`。
 *   - 保留本入口的理由：包 90 / B0 的既存调用方走的是**内核闸门路径**（未到迁移段），
 *     一个字节都无需改动；把"必须实测"作为默认值会静默改变它们的语义（跨包 = 越权）。 */
stfs_blk_status_t stfs_defrag_block(const stfs_defrag_request_t *req,
                                    stfs_defrag_result_t *out);

/* 整理入口（**实测面 / 生产面**）：AC-70.11 的真正接线。
 * 语义与旧面完全一致，唯一差别 = "偏移已指向新块"**必须由实测值成立**：
 *   - `wiring == NULL` / `offset_probe == NULL`
 *     ⇒ `STFS_BLK_ERR_NOT_WIRED`：trace 空、`old_block_states` 一个字节不改；
 *   - `struct_size` 不匹配 / `reserved0 != 0` ⇒ `STFS_BLK_ERR_BADARG`
 *     （接线参数本身填错，属于调用方误用，与"没接线"分开报，两个事实都可见）；
 *   - 探针返回非 `STFS_BLK_OK`，或 `out_measured == 0`
 *     ⇒ `STFS_BLK_ERR_NOT_WIRED`，并置 `offset_probe_failed = 1`（测不到 ≠ 测到了）；
 *   - 实测值 ≠ `new_lba` ⇒ `STFS_BLK_ERR_OFFSET_MISMATCH`：**旧块绝不释放**
 *     （"偏移还指着旧块却把旧块放走"是最坏的一种静默损坏）；
 *   - 实测值 == `new_lba` ⇒ 才落 OFFSET_UPDATE 这一笔并继续释放旧块
 *     （`offset_measured = 1` / `offset_matches_new = 1` / `offset_cluster` = 实测值）。
 * 与旧面一样：内核闸门在**实测之前**判定且优先级更高（可引导卷禁迁内核文件先返回）。 */
stfs_blk_status_t stfs_defrag_block_wired(const stfs_defrag_request_t *req,
                                          const stfs_defrag_wiring_t *wiring,
                                          stfs_defrag_result_t *out);

/* ══════════════════════════════════════════════════════════════════════
 * B10 追加 · **搬动脚印**（旧块 → 新块）的生产面 ＋ 本包的内存面
 *
 * ② 的语义（设计裁定）：**整理本身也要留脚印**——它是脚印的**生产者**，不是覆盖者；
 * 真正的覆盖者是"后来的一次写又用上了已经释放的簇"。因此每完成一次搬动，
 * 都必须留下 `{旧块, 新块, 序号}` 这条链，恢复侧才能顺着链走查"这个块现在在哪"。
 *
 * 三个必须同时成立的硬性口径：
 *   ① **登记先于释放**：脚印必须在 `FREE_OLD` **之前**登记成功；登记不成立 ⇒
 *      旧块**一个簇都不放**（放掉旧块而没留脚印 = 链断在这里 = 静默损坏）。
 *   ② **两个面都要**：脚印同时进 (a) 注入的**落地面**（宿主接到包 50 的载荷链接
 *      条目上，持久化）与 (b) 本包**内存面**（定长环，进程内走查）。两者**同进同退**：
 *      落地面拒绝 ⇒ 内存面也不记（内存面不许比日志记得更多）。
 *   ③ **身份如实报**：本包只知道调用方给它的 `file_id`。`file_id == 0` ⇒
 *      结果里 `footprint_identity_reported == 0`，**显式登记"身份未知"这个缺口**：
 *      恢复侧仍能按 `{旧块, 新块, 序号}` 走链，但**认不出是哪个文件**
 *      （不许默默省掉，也不许替调用方编一个身份）。
 *
 * 为什么不塞进 `stfs_defrag_wiring_t`：与批 70-G 同一条理由——那是**跨包调用方**
 * 逐字段赋值、不整块清零的结构，往里加函数指针会让它们传进未初始化的野指针。
 * 独立结构 + 自述 `struct_size` 让"接线"成为调用方的显式动作。
 * ══════════════════════════════════════════════════════════════════════ */

/** 一条搬动脚印（旧块 → 新块）。字段一律**原样**带出，本包不解释身份与卷属性。 */
typedef struct stfs_defrag_footprint {
    uint64_t seq;      /* 脚印序号（≥ 1，由本包分配且单调递增；调用方不改） */
    uint64_t old_lba;  /* 搬走前的物理块（必须非 0；0 是"无对象"哨兵） */
    uint64_t new_lba;  /* 搬去后的物理块（必须非 0） */
    uint64_t file_id;  /* 归属文件身份；0 = **本层拿不到**（见 identity_reported） */
    uint32_t kind;     /* 卷属性（`STFS_VOLUME_*`），原样带出 */
    uint32_t clusters; /* 这段块多少簇（旧块与新块同长，由包 30/40 给出） */
} stfs_defrag_footprint_t;

/**
 * 脚印**落地面**：调用方（宿主 / 集成层）把这条脚印真正记下来的地方。
 *
 * 契约：返回 `STFS_BLK_OK` = **已登记且可见**（宿主典型实现 = 调包 50 的
 * `stfs_journal_payload_link_append_chain()` 把 `{旧块, 新块, 序号}` 作为一条链落盘，
 * 见 `journal.h` §3c）；返回非 OK = 没登记成功，本包**原样透传该码**并
 * **不释放旧块**（`footprint_failed = 1`）。
 * 落地面**不得**在登记过程中释放 / 改写旧块（判据由本包下）。
 */
typedef stfs_blk_status_t (*stfs_defrag_footprint_sink_fn)(void *cookie,
                                                           const stfs_defrag_footprint_t *fp);

typedef struct stfs_defrag_footprint_wiring {
    uint32_t                       struct_size;   /* 必填 = sizeof(stfs_defrag_footprint_wiring_t) */
    uint32_t                       reserved0;     /* 显式保留，必须为 0 */
    stfs_defrag_footprint_sink_fn  sink;          /* NULL ⇒ 未接线（脚印入口 fail-closed） */
    void                          *sink_cookie;   /* 落地面上下文（原样透传，不解释） */
} stfs_defrag_footprint_wiring_t;

/* ── 本包的**内存面**：最近登记的脚印（定长环，无动态分配） ──────────────
 * 下标 0 = 最旧的在册条目，下标 `count - 1` = 最新；`count` 至多 SLOTS 条。
 * `total` 是**累计成功登记次数**（≥ 在册条数）：环满之后旧条目被覆盖，
 * 但"一共留过多少次脚印"这个事实仍然看得见（不许因为环满而无声丢失历史口径）。
 */
#define STFS_DEFRAG_FOOTPRINT_SLOTS 16u

stfs_blk_status_t stfs_defrag_footprint_count(uint64_t *out);
stfs_blk_status_t stfs_defrag_footprint_total(uint64_t *out);
stfs_blk_status_t stfs_defrag_footprint_at(uint64_t index, stfs_defrag_footprint_t *out);
/* 按身份取**最新**一条脚印（从最新往回扫）。`file_id == 0` ⇒ `STFS_BLK_ERR_BADARG`
 * （身份未知的脚印**不能**按身份查：这不是"找不到"，是"这个查询本身不成立"）。 */
stfs_blk_status_t stfs_defrag_footprint_latest_for(uint64_t file_id,
                                                   stfs_defrag_footprint_t *out);
void stfs_defrag_footprint_reset(void);

/* 整理入口（**脚印面 / B10 生产面**）：= `stfs_defrag_block_wired()` 的全部纪律
 * ＋ 一条**先登记脚印、后释放旧块**的硬顺序。
 *   - 偏移仍必须**实测**成立（实测值 == `new_lba`），否则 `NOT_WIRED` / `OFFSET_MISMATCH`
 *     且旧块一个簇都不放（与 wired 面逐字同规）；
 *   - `fp_wiring == NULL` / `sink == NULL` ⇒ `STFS_BLK_ERR_NOT_WIRED` 且
 *     `footprint_unwired = 1`：**未接线就是红**，不释放旧块；
 *   - `fp_wiring->struct_size` 不匹配 / `reserved0 != 0` ⇒ `STFS_BLK_ERR_BADARG`
 *     （填错 ≠ 没接线，两个事实都可见），且此时 `out` 一个字节都没被写；
 *   - 落地面返回非 OK ⇒ **原样透传**该码、`footprint_failed = 1`、**不释放旧块**；
 *   - 登记成功 ⇒ 内存面与落地面同时记上，trace 落第三笔 `FOOTPRINT(seq=2)`，
 *     之后才落 `FREE_OLD(seq=3)`（旧面保持 `FREE_OLD(seq=2)` 不变）；
 *   - `stop_after_offset_update == 1` ⇒ 停在**脚印登记之后、释放旧块之前**：
 *     `footprint_registered == 1` 而 `old_block_released == 0`、占用表一字未改
 *     （这就是"登记先于释放"的**注入中断**证据）。
 * 内核闸门（可引导卷禁迁内核文件）在**实测与脚印之前**判定且优先级更高：
 * 不迁移就没有脚印，`footprint_registered = 0`（这是"没发生"，不是"漏了"）。 */
stfs_blk_status_t stfs_defrag_block_footprinted(const stfs_defrag_request_t *req,
                                                const stfs_defrag_wiring_t *wiring,
                                                const stfs_defrag_footprint_wiring_t *fp_wiring,
                                                stfs_defrag_result_t *out);

/* 顺序断言：两个动作都已记录且 offset_update_seq < free_old_seq ⇒ *ok_out = 1；
 * 顺序反了 ⇒ 0；缺偏移更新只有释放 ⇒ 0；trace 空（count == 0）⇒ BADARG。 */
/* ── 紧凑化判定（AC-70.10 的「块内空隙簇数 == 0」之**度量入口**）────────────────────
 * 给定块内簇占用表，算出**尾部连续空隙簇数**与"是否需要紧凑化"。
 * **纯判定**：不改动任何状态、不迁移任何数据（是否迁移由调用方决定，沿用 70-E 的顺序契约）。
 */
typedef struct stfs_compact_request {
    const stfs_cluster_state_t *states;   /* 块内簇占用表；索引 = 块内簇下标 */
    uint64_t                    clusters; /* 块内簇数（≥ 1） */
    uint32_t                    pad;      /* 显式填充 */
} stfs_compact_request_t;

typedef struct stfs_compact_result {
    uint64_t tail_gap_clusters; /* 尾部连续空隙簇数（0 == 天然紧凑） */
    uint64_t used_clusters;     /* 块内已用簇数 */
    uint8_t  needs_compact;     /* 1 = 尾部有空隙（需要紧凑化；判定，不做动作） */
    uint8_t  pad[7];
} stfs_compact_result_t;

stfs_blk_status_t stfs_compact_tail_gap(const stfs_compact_request_t *req,
                                        stfs_compact_result_t *out);

stfs_blk_status_t stfs_defrag_trace_order_ok(const stfs_defrag_trace_t *trace,
                                             uint8_t *ok_out);

/* 逐点中断自洽性（无悬空引用）：
 *   - 旧块未释放 ⇒ 旧块必须仍可读；
 *   - 旧块已释放 ⇒ 偏移必须已指向新块。
 * 两条同时成立 ⇒ *ok_out = 1，否则 0。 */
stfs_blk_status_t stfs_defrag_state_consistent(const stfs_defrag_result_t *res,
                                               uint8_t *ok_out);

/* ══════════════════════════════════════════════════════════════════════
 * B10 追加 · **冷却闸门**（释放过的簇什么时候才可复用）
 *
 * ② 的问题：真正的**覆盖者**不是整理，而是"后来的一次写又用上了刚释放的簇"。
 * 所以释放过的簇必须先**冷透**才能回到"空闲"——空闲是唯一可被新写入占用的
 * 状态（`alloc.c` 的 `stfs_alloc_cluster_usable()`：DELAYED ⇒ 不可用，这条规则
 * 70-B 就有，本批不动）；没冷透的簇进**延迟释放**（`STFS_CLUSTER_DELAYED`）。
 * 本批新增的只是"释放侧什么时候把簇放进去"。
 *
 * **闸门只有一处实现点**：`stfs_cooling_gate_eval()`。两条释放路径调的是
 * 同一个函数，不存在"整理一套、普通一套"的双份判定：
 *   · 普通释放：`stfs_delayed_release_cooled()` = 闸门 ＋ 既有
 *     `stfs_delayed_release()`（DELAYED → FREE 的实现只有那一处，不改写它）；
 *   · 整理释放：`stfs_defrag_block_cooled()` = 留脚印 ＋ 闸门；冷透 ⇒ 旧块转
 *     空闲（可复用）；没冷透 ⇒ 旧块转 DELAYED（`delayed_to_cool = 1`），再由
 *     上面那个普通入口在冷透之后放。
 *
 * 三条口径（都是"不许悄悄放宽"）：
 *   ① **阈值只从入参来**：阈值 0 ⇒ `BADARG`。0 **不是**"冷却期 0"，那是把
 *      "没给阈值"当成"冷透了"＝假绿。不想冷却的调用方走**不带闸门的入口**，
 *      而不是把阈值填 0。
 *   ② **比较方向与回收侧同一口径**（`stfs_reserve_reclaim_eval()`，AC-70.13）：
 *      时间 `idle_ms >= idle_threshold_ms`、水位 `usage_ratio_permille <
 *      usage_threshold_permille`；回收侧本批**一字不动**。
 *   ③ **闸门有牙**：`release_safe == 1` 也绕不过闸门；闸门说"没冷透" ⇒ 一个
 *      簇都不放。
 * 时间值是**同机相对**量（只与同一次调用里的阈值比，**不可跨机比较**）。
 * ══════════════════════════════════════════════════════════════════════ */
typedef struct stfs_cooling_gate {
    uint64_t idle_ms;                  /* 实测空置时长（同机相对量） */
    uint64_t idle_threshold_ms;        /* 冷却期阈值（≥ 1；0 = 未给定 ⇒ BADARG） */
    uint64_t usage_ratio_permille;     /* 实测占用率（千分比整数） */
    uint64_t usage_threshold_permille; /* 水位阈值（≥ 1；0 = 未给定 ⇒ BADARG） */
    uint8_t  require_both;             /* 1 = 时间 ∧ 水位（规范口径）；0 = 或（负对照入口） */
    uint8_t  pad[7];                   /* 显式填充 */
} stfs_cooling_gate_t;

/* **闸门本体**（唯一实现点，两条释放路径共用）。
 *   *reusable_out = 1 ⇒ 冷透，可回到空闲；0 ⇒ 没冷透，只能进延迟释放。
 * 失败时 *reusable_out **不被写**：不给一个"看起来像判定结果"的值。 */
static inline stfs_blk_status_t stfs_cooling_gate_eval(const stfs_cooling_gate_t *gate,
                                                       uint8_t *reusable_out) {
    uint8_t time_ok;
    uint8_t level_ok;

    if ((gate == 0) || (reusable_out == 0)) {
        return STFS_BLK_ERR_BADARG;
    }
    if (gate->require_both > 1u) {
        return STFS_BLK_ERR_BADARG;
    }
    /* 阈值缺省 ≠ "冷却期 0 / 水位 0"：明确报错，绝不把没给阈值判成冷透。 */
    if ((gate->idle_threshold_ms == 0u) || (gate->usage_threshold_permille == 0u)) {
        return STFS_BLK_ERR_BADARG;
    }

    time_ok  = (gate->idle_ms >= gate->idle_threshold_ms) ? 1u : 0u;
    level_ok = (gate->usage_ratio_permille < gate->usage_threshold_permille) ? 1u : 0u;

    *reusable_out = gate->require_both ? ((uint8_t)((time_ok && level_ok) ? 1u : 0u))
                                       : ((uint8_t)((time_ok || level_ok) ? 1u : 0u));
    return STFS_BLK_OK;
}

/* 普通释放（**冷却闸门版**）：先过闸门，再走既有 `stfs_delayed_release()` 的
 * `release_safe` / 区间 / 整段延迟释放校验；通过才把簇转回空闲。
 * 顺序刻意如此：**闸门在 `release_safe` 之前**（冷透是物理前提），因此
 * `release_safe == 1` 也绕不过闸门。失败一律**一个簇都不放**：
 *   · 闸门判"没冷透" ⇒ `STFS_BLK_ERR_NOT_RELEASABLE`（与 `release_safe == 0`
 *     同码——两者都是"释放条件未满足"；想分清是哪一个，直接调
 *     `stfs_cooling_gate_eval()`：**同一个函数**、同一份入参，判定必然一致）；
 *   · 闸门入参非法（阈值缺省等）⇒ `STFS_BLK_ERR_BADARG`，状态表一字未改。
 * 旧面 `stfs_delayed_release()` 不看闸门，也不该看。 */
stfs_blk_status_t stfs_delayed_release_cooled(const stfs_release_request_t *req,
                                              const stfs_cooling_gate_t *gate,
                                              stfs_release_result_t *out);

/* 整理释放（**冷却闸门版**）= `stfs_defrag_block_footprinted()` 的全部纪律
 * （实测偏移 ＋ 先登记脚印后释放）＋ 同一个闸门：
 *   · 冷透 ⇒ 旧块转空闲（`cooling_reusable = 1`、`old_block_released = 1`、
 *     trace 落 `FREE_OLD(3)`）；
 *   · 没冷透 ⇒ 旧块转 **DELAYED**（`delayed_to_cool = 1`、
 *     `old_block_released = 0`、`old_block_readable = 1`；trace **不落**
 *     `FREE_OLD`——释放没完成就不许记账成完成，只有 `OFFSET_UPDATE(1)` ＋
 *     `FOOTPRINT(2)`）。
 * 闸门为空（冷却面未接线）⇒ `NOT_WIRED` ＋ `cooling_unwired = 1`（没接线就是红）；
 * 闸门入参非法 ⇒ `BADARG`，且**发生在任何脚印 / 状态改动之前**（out 一字未写）。 */
stfs_blk_status_t stfs_defrag_block_cooled(const stfs_defrag_request_t *req,
                                           const stfs_defrag_wiring_t *wiring,
                                           const stfs_defrag_footprint_wiring_t *fp_wiring,
                                           const stfs_cooling_gate_t *gate,
                                           stfs_defrag_result_t *out);

/* ══════════════════════════════════════════════════════════════════════
 * B10-R 追加 · **回收面**（删除 / 回收 / 压力抢占 的脚印与冷却）
 *
 * 脚印面 `stfs_defrag_block_footprinted()` 回答的是「**搬动**了哪一块」；本面回答的是
 * 「这一块**曾经**归谁、现在被归还了」。两者共用**同一条**脚印序列（同一个内存环、
 * 同一个 sink 契约、`seq` 单调递增）：恢复侧要走的是**一条**历史，不是按操作类型
 * 裂开的两条。
 *
 * 为什么需要这个面（现场依据）：`40-元数据引擎/dir.c` 的回收站清扫在落墓碑之后直接
 * 调 `stfs_meta_object_free()` ⇒ 直落 `host.free_clusters`，**没有脚印、没有冷却**。
 * `40-元数据引擎/小文件合并-设计说明.md` §12 明写「空隙回收必须走 B10（不新增旁路）」，
 * 所以回收必须有一个**能留痕的释放入口**——否则那条路径要么绕过 B10，要么根本不能用。
 *
 * 三条硬顺序（与脚印面同规，缺一不可）：
 *   ① **登记先于释放**：脚印必须在状态表被改写成 FREE / DELAYED **之前**登记成功；
 *      登记不成立 ⇒ **一个簇都不动**（放掉而没留脚印 = 链断在这里 = 静默损坏）。
 *   ② **闸门先于释放**：冷透由 `stfs_cooling_gate_eval()`（**唯一判词**）回答；没冷透 ⇒
 *      只进 `DELAYED`（不可被新写入占用——`stfs_alloc_cluster_usable()` 这条 70-B 的
 *      既有规则本批**一字不动**，判据因此不靠本函数自觉）。
 *   ③ **抢占可以，抹除不行**（设计裁定 2026-11-11）：压力下允许越过冷却窗口把簇收回
 *      可用池，但**必须**留一条 `kind = STFS_FP_KIND_PREEMPT` 的脚印——「这是取舍」
 *      不是「可以不记」的许可。
 *
 * 脚印里的 `new_lba`：搬动面写**新块**；本面写 **0**（`0` 是既有词汇里的「无对象」
 * 哨兵）⇒ 恢复侧按「有没有新块」就能分辨一条脚印是搬动还是归还，`kind` 再细说原因。
 * 本面**不解释身份**：`file_id == 0` ⇒ `footprint_identity_reported == 0`，
 * 「身份未知」这个缺口被显式登记，而不是悄悄记一条查不到的脚印。
 * ══════════════════════════════════════════════════════════════════════ */

/** 脚印的**原因**（`stfs_defrag_footprint_t::kind` 的取值域，按面解释）。
 *  0 / 1 与 `stfs_volume_kind_t` **同值**（搬动面原样沿用，旧断言一字不动）；
 *  4 / 5 是本面新增的**归还原因**，与卷属性取值域不重叠（卷属性只有 0 / 1）。 */
typedef enum stfs_footprint_kind {
    STFS_FP_KIND_MOVE_DATA     = 0, /* = STFS_VOLUME_DATA：搬动面（整理） */
    STFS_FP_KIND_MOVE_BOOTABLE = 1, /* = STFS_VOLUME_BOOTABLE：搬动面（整理） */
    STFS_FP_KIND_RELEASE       = 4, /* 规范口径：块被归还（没有新块 ⇒ new_lba == 0） */
    STFS_FP_KIND_PREEMPT       = 5  /* 压力取舍：没冷透也被收回可用池（**仍旧留痕**） */
} stfs_footprint_kind_t;

/** 归还一条区间的请求（簇号与容量一律从入参来，本包不定义几何）。 */
typedef struct stfs_free_footprint_request {
    /** 簇状态表（in / out）：给了就由本包按判词写成 FREE / DELAYED；
     *  `NULL` ⇒ 本包**一个状态都不写**（`state_written == 0`），只登记脚印 + 给判词，
     *  执行归调用方（通道面）。缺表**不等于**可以直接放——见结果里的 `state_written`。 */
    stfs_cluster_state_t *states;
    uint64_t state_count;  /* 表容量（簇数），由包 30 / 40 给出 */
    uint64_t cluster;      /* 首簇号（非 0：0 是「无对象」哨兵） */
    uint64_t clusters;     /* 簇数（≥ 1；且须装进脚印的 u32 字段，超了报 BADARG，不截断） */
    uint64_t file_id;      /* 归属身份；0 = 本层拿不到（如实登记缺口，不编一个身份） */
    uint8_t  preempt;      /* 0 = 规范：没冷透就只进 DELAYED；1 = 压力取舍：允许收回可用池 */
    uint8_t  pad[7];       /* 显式填充 */
} stfs_free_footprint_request_t;

typedef struct stfs_free_footprint_result {
    uint64_t footprint_seq;             /* 本次脚印序号（≥ 1；未登记 = 0） */
    uint64_t old_lba;                   /* 脚印里的块（**原样带出**，非本包推断） */
    uint64_t file_id;                   /* 身份原样带出；0 = 本层拿不到 */
    uint64_t released_clusters;         /* 真写成 FREE 的簇数（`states` 缺失时恒 0） */
    uint64_t delayed_clusters;          /* 真写成 DELAYED 的簇数（`states` 缺失时恒 0） */
    uint64_t footprint_sink_calls;      /* 落地面实际被调用次数（0 = 没到那一步） */
    uint32_t kind;                      /* 落进脚印的原因（`stfs_footprint_kind_t`） */
    uint8_t  footprint_registered;      /* 1 = 脚印**已在任何状态改写之前**登记成功 */
    uint8_t  footprint_unwired;         /* 1 = 脚印面未接线 ⇒ 红（一个簇都不动） */
    uint8_t  footprint_failed;          /* 1 = 落地面拒绝 / 内存面看不见 ⇒ 一个簇都不动 */
    uint8_t  footprint_identity_reported; /* 1 = file_id 非 0；0 = 身份未知这个缺口已登记 */
    uint8_t  cooling_checked;           /* 1 = 本次真的过了闸门（未过闸门时是「没发生」） */
    uint8_t  cooling_reusable;          /* 1 = 闸门说「冷透」（可回到空闲） */
    uint8_t  preempted;                 /* 1 = 没冷透但按压力取舍收回可用池（脚印 kind = PREEMPT） */
    uint8_t  cooling_unwired;           /* 1 = 冷却面未接线（闸门为空）⇒ 红 */
    uint8_t  state_written;             /* 1 = 本函数真的改写过状态表 */
    uint8_t  pad[7];                    /* 显式填充，避免未初始化字节 */
} stfs_free_footprint_result_t;

/* 回收面入口（**删除 / 回收 / 压力抢占**的唯一留痕通道；B10-R）。
 *
 * 失败一律**一个簇都不动**（状态表按入参原样留在内存里）、且结果里如实标明是哪一类红：
 *   · `fp_wiring == NULL` / `sink == NULL` ⇒ `NOT_WIRED` ＋ `footprint_unwired = 1`；
 *   · `gate == NULL` ⇒ `NOT_WIRED` ＋ `cooling_unwired = 1`（没接线就是红，不默认放行）；
 *   · `fp_wiring->struct_size` 不匹配 / `reserved0 != 0` ⇒ `BADARG`（填错 ≠ 没接线），
 *     且此时 `out` **一个字节都没被写**；
 *   · 落地面返回非 OK ⇒ **原样透传**该码 ＋ `footprint_failed = 1`（宿主要能分清是
 *     「落地面自己失败了」还是「包 70 出了问题」）；
 *   · 闸门入参非法（阈值缺省 / `require_both` 越界）⇒ `BADARG`，同样 `out` 一字未写、
 *     状态表一字未改（`0` **不是**「冷却期 0」，那是把「没给阈值」判成「冷透」＝假绿）；
 *   · 区间越界 ⇒ `RANGE`；区间里出现「空闲」簇 ⇒ `STATE`（回收一个已经不属任何主体的
 *     空闲簇是把别人的块放走的最坏形态）——两者都在**任何效果之前**判完。
 *
 * 成功语义（判词与动作都在结果里，不留灰区）：
 *   · 冷透（`cooking_reusable == 1`）⇒ 状态 → FREE、`released_clusters == clusters`；
 *   · 没冷透且 `preempt == 0` ⇒ 状态 → DELAYED、`delayed_clusters == clusters`、
 *     `released_clusters == 0`（**不是**失败：簇留在延迟释放里，冷透后再放）；
 *   · 没冷透且 `preempt == 1` ⇒ 状态 → FREE、`preempted == 1`、脚印 `kind == PREEMPT`
 *     （取舍被允许，**留痕不被免除**）。
 * 三种情形下脚印都**已经先登记好了**（`footprint_registered == 1`）——抢占也不例外。 */
stfs_blk_status_t stfs_free_footprinted(const stfs_free_footprint_request_t *req,
                                        const stfs_defrag_footprint_wiring_t *fp_wiring,
                                        const stfs_cooling_gate_t *gate,
                                        stfs_free_footprint_result_t *out);

/* ══════════════════════════════════════════════════════════════════════
 * 裁定 2026-11-12 §1 · **整块蒸发**（文件夹整树回收）的留痕通道
 *
 * 原文（四、删除与回收）：「把每个文件夹和里头的所有文件都视为统一的一个文件
 * 『蒸发』掉，这样回收也能很快」。
 *
 * 为什么需要**一个新入口**（不是循环调 `stfs_free_footprinted()`）：
 *   ① 一次蒸发是**一个事件**，不是 N 次互不相干的释放 —— 循环调用会让恢复侧看到
 *      N 条独立脚印，无法回答「这一批簇是不是同一次蒸发」；
 *   ② 循环调用**不是原子的**：第 3 段登记失败时前 2 段已经改了状态表 ⇒ 留下一个
 *      「半蒸发」的子树。那是本仓判据学里最坏的一类（有痕迹、但不是事实）。
 *   ③ 本入口先整批预校验、再整批登记、最后整批写状态 ⇒ 失败时**一个簇都不动**。
 *
 * **一次蒸发 = 一个连续的 `seq` 区间**（`footprint_first_seq .. footprint_last_seq`，
 * 长度恰为 `extent_count`）。区间就是"同一次蒸发"的身份：恢复侧按区间取整批，
 * 区间不完整（`footprint_range_complete == 0`）⇒ **整段丢弃**，不许拿半份历史去修。
 * 每个 extent 一条脚印（`kind` 同批一致、`file_id` 同批一致、`new_lba` 恒为哨兵
 * `STFS_CLUSTER_NONE`）—— 单条脚印只有一对 `{old_lba, clusters}`，装不下 N 段，
 * 所以"统一的一个文件"落在**同一区间 + 同一身份**上，而不是硬塞进一条记录。
 *
 * 判据方向（裁定 §1）：**正向面必须有** —— 正常蒸发 ⇒ 脚印齐全（区间完整、逐段可读回）
 * 且可重放；负对照 = 绕过本入口直接改状态表 ⇒ 蒸发后 `alloc_walk` 看不到这批簇的去向
 * （状态表里已经 FREE、脚印里查不到）⇒ 必红。
 * ══════════════════════════════════════════════════════════════════════ */

/** 蒸发区间里的一段（簇号与簇数一律从入参来，本包不定义几何）。 */
typedef struct stfs_evaporate_extent {
    uint64_t cluster;      /* 首簇号（0 是**合法**簇号；"无对象"的哨兵是 STFS_CLUSTER_NONE） */
    uint64_t clusters;     /* 簇数（≥ 1；须装进脚印的 u32 字段，超了报 BADARG，不截断） */
} stfs_evaporate_extent_t;

/** 一次蒸发的请求。`extents` 里的段**不许互相重叠**（重叠 ⇒ 同一批簇被放走两次）。 */
typedef struct stfs_evaporate_request {
    /** 簇状态表（in / out）：给了就由本包按判词整批写成 FREE / DELAYED；
     *  `NULL` ⇒ 本包**一个状态都不写**（`state_written == 0`），只登记脚印 + 给判词。 */
    stfs_cluster_state_t *states;
    uint64_t state_count;                 /* 表容量（簇数），由包 30 / 40 给出 */
    uint64_t file_id;                     /* 被蒸发主体的身份（文件夹 / 文件）；0 = 本层拿不到 */
    const stfs_evaporate_extent_t *extents; /* 区间数组（≥ 1 段，≤ STFS_EVAPORATE_EXTENT_MAX） */
    uint32_t extent_count;                /* 段数 */
    uint8_t  preempt;                     /* 0 = 规范：没冷透只进 DELAYED；1 = 压力取舍 */
    uint8_t  pad[7];                      /* 显式填充 */
} stfs_evaporate_request_t;

typedef struct stfs_evaporate_result {
    uint64_t footprint_first_seq;    /* 区间首序号（0 = 没登记） */
    uint64_t footprint_last_seq;     /* 区间末序号；与首连续、长度 = extents_registered */
    uint64_t extents_registered;     /* 真的登记成功的段数（全成或 0，不出现"记了一半"） */
    uint64_t clusters_total;         /* 请求里所有段的簇数之和 */
    uint64_t released_clusters;      /* 真写成 FREE 的簇数（`states` 缺失时恒 0） */
    uint64_t delayed_clusters;       /* 真写成 DELAYED 的簇数（`states` 缺失时恒 0） */
    uint64_t footprint_sink_calls;   /* 落地面实际被调用次数（整批 = 段数） */
    uint64_t file_id;                /* 身份原样带出；0 = 身份未知 */
    uint32_t kind;                   /* 落进脚印的原因（`stfs_footprint_kind_t`） */
    uint8_t  footprint_registered;   /* 1 = 整批登记成功（任何状态改写之前） */
    uint8_t  footprint_range_complete; /* 1 = [first..last] 恰好是整批（恢复侧可整段采信） */
    uint8_t  footprint_unwired;      /* 1 = 脚印面未接线 ⇒ 红（一个簇都不动） */
    uint8_t  footprint_failed;       /* 1 = 落地面拒绝 / 内存面看不见 ⇒ 一个簇都不动 */
    uint8_t  footprint_identity_reported; /* 1 = file_id 非 0；0 = 身份未知已登记 */
    uint8_t  cooling_checked;        /* 1 = 本次真的过了闸门 */
    uint8_t  cooling_reusable;       /* 1 = 闸门说"冷透" */
    uint8_t  preempted;              /* 1 = 没冷透但按压力取舍收回可用池（kind = PREEMPT） */
    uint8_t  cooling_unwired;        /* 1 = 冷却面未接线 ⇒ 红 */
    uint8_t  state_written;          /* 1 = 本函数真的改写过状态表 */
    uint8_t  pad[6];                 /* 显式填充，避免未初始化字节 */
} stfs_evaporate_result_t;

/** 一次蒸发最多多少段（= 脚印环槽数：装不下的整批拒绝，不许只记一半）。 */
#define STFS_EVAPORATE_EXTENT_MAX STFS_DEFRAG_FOOTPRINT_SLOTS

/* 整块蒸发的留痕入口（裁定 2026-11-12 §1）。
 *
 * 失败一律**一个簇都不动**（状态表按入参原样留在内存里、脚印环回到调用前）：
 *   · `extents == NULL` / `extent_count == 0` / 某段 `clusters == 0` / 簇数超出 u32 ⇒ BADARG；
 *   · 段与段**重叠** ⇒ `OVERLAP`（同一批簇放走两次 = 两个权威）；
 *   · 区间越界 ⇒ `RANGE`；段里出现"空闲"簇 ⇒ `STATE`（放走别人的块）；
 *   · 脚印环装不下整批 ⇒ `FP_FULL`（**整批拒绝**：区间不完整的历史比没有历史更坏）；
 *   · 未接线 ⇒ `NOT_WIRED`（`footprint_unwired` / `cooling_unwired` 分清是哪一面）；
 *   · 落地面返回非 OK ⇒ **原样透传**该码 + `footprint_failed = 1`，内存面**回滚**到调用前
 *     （内存面不许比日志记得更多，也不许比它更少）。
 * 成功语义与 `stfs_free_footprinted()` 同一套判词：冷透 ⇒ FREE；没冷透且未授权抢占 ⇒
 * DELAYED；没冷透但授权抢占 ⇒ FREE + `kind = PREEMPT`（取舍被允许，留痕不被免除）。 */
stfs_blk_status_t stfs_evaporate_footprinted(const stfs_evaporate_request_t *req,
                                             const stfs_defrag_footprint_wiring_t *fp_wiring,
                                             const stfs_cooling_gate_t *gate,
                                             stfs_evaporate_result_t *out);

/* ── 预留回收：时间 ∧ 使用率（AC-70.13） ────────────────────────────
 * 两个条件**同时**满足才回收：
 *   - 时间条件：idle_ms >= idle_threshold_ms（空闲时长达到阈值，含相等）；
 *   - 使用率条件：usage_ratio_permille < usage_threshold_permille（严格低于阈值）。
 * 只满足其一 ⇒ **一个簇都不回收**，明确给出原因码（不是靠沉默）。
 * 阈值与实测值一律从入参来，本包不定义几何 / 容量常量。
 */
typedef enum stfs_reserve_reclaim_reason {
    STFS_RESERVE_RECLAIM_NONE       = 0,  /* 两条件未同时满足：不回收 */
    STFS_RESERVE_RECLAIM_TIME_ONLY  = 1,  /* 只满足时间 */
    STFS_RESERVE_RECLAIM_USAGE_ONLY = 2,  /* 只满足使用率 */
    STFS_RESERVE_RECLAIM_BOTH       = 3   /* 两条件同时满足：回收 */
} stfs_reserve_reclaim_reason_t;

typedef struct stfs_reserve_reclaim_request {
    uint64_t idle_ms;                  /* 实测空闲时长 */
    uint64_t idle_threshold_ms;        /* 时间阈值 */
    uint64_t usage_ratio_permille;     /* 实测使用率（千分比整数） */
    uint64_t usage_threshold_permille; /* 使用率阈值（千分比整数） */
    uint64_t resident_clusters;        /* 当前预留簇数 */
    uint64_t reclaim_clusters;         /* 拟回收簇数（≤ resident_clusters） */
    uint8_t  require_both;             /* 负对照入口：1 = 与关系（规范口径）；0 = 或关系 */
    uint8_t  pad[7];                   /* 显式填充 */
} stfs_reserve_reclaim_request_t;

typedef struct stfs_reserve_reclaim_result {
    uint64_t idle_ms;                  /* 实测值原样带出（证据④） */
    uint64_t idle_threshold_ms;        /* 阈值原样带出 */
    uint64_t usage_ratio_permille;     /* 实测值原样带出 */
    uint64_t usage_threshold_permille; /* 阈值原样带出 */
    uint64_t reclaimed_clusters;       /* 实际回收簇数；未回收为 0 */
    uint8_t  time_ok;                  /* 时间条件是否满足：0 / 1 */
    uint8_t  usage_ok;                 /* 使用率条件是否满足：0 / 1 */
    uint8_t  reclaimed;                /* 本次是否回收：0 / 1 */
    uint8_t  pad;                      /* 显式填充 */
    stfs_reserve_reclaim_reason_t reason; /* 判定原因 */
} stfs_reserve_reclaim_result_t;

stfs_blk_status_t stfs_reserve_reclaim_eval(const stfs_reserve_reclaim_request_t *req,
                                            stfs_reserve_reclaim_result_t *out);

/* ══════════════════════════════════════════════════════════════════════
 * 批 70-F · **有状态空闲空间分配器**（`决策-有状态分配器.md` §3 / §7 / §8.2）
 *
 * 裁定（维护者，2026-10-04）：走**后期升级**路线 —— 包 70 从纯决策层升级为**有状态
 * 空闲空间分配器**，接口稳定，Windows 驱动与 Linux 侧（及工具）共用同一实现。
 *
 * 权属（R1 · 本批的**唯一**口径变化）：
 *   - **"某簇是已分配还是空闲"的权威从此在包 70**（唯一分配器）；
 *   - 30 层位图只回答一件事：**坏道**（`stfs_st_cluster_is_bad`）；
 *   - 40 层只持有"对象 = 起始簇 + 簇数"，**选簇是宿主的**（它只声明 `alloc_clusters`
 *     等五个回调，见 `40-元数据引擎/meta.h`）。
 *
 * 关键设计（逐条对应 §3 的约束，全部为"降代价"取向）：
 *   ① **状态不落盘**：每次挂载由调用方按盘上真相重建（`note_extent`）⇒ **零格式改动、
 *      零迁移成本**；代价是每次挂载要重建一次（见 §9.3 权衡栏）。
 *   ② **内存由调用方给**：状态位图放在调用方提供的 `scratch` 里，本包**不自己分配**
 *      （`stfs_blk_alloc_ctx_bytes` 给出不透明上下文所需的字节数，符合"存储交还调用方"）。
 *   ③ **几何/容量/簇号一律从入参来**：本包不定义任何几何常量，也不猜默认值
 *      （与 30 层的 `stfs_st_geometry_default` 同一取向：权威在调用方）。
 *   ④ **不内置锁**（纯逻辑）⇒ 并发锁归宿主；工具是单线程。
 *   ⑤ **`hold` 第三态必须处处可见**：保留区在 `states` 里报**已用**，否则 R1 破。
 *
 * 纪律（§7）：R1 单一权威、R2 坏道先验否决、R4 替身同批移除、R5 不改盘上格式、
 *   R6 守恒自查、R7 先 seal 后 reserve、R8 代次可见。
 * ══════════════════════════════════════════════════════════════════════ */

/* `STFS_ALIGN8` 是本仓跨编译单元的结构对齐约定（10-公共约定 §8）。本包**零依赖**，
 * 不 include 声明它的头，故这里自带一份**同名语义**的包前缀同义词（取值/语义一致；
 * 若外层已定义 `STFS_BLK_ALIGN8` 则原样尊重，不重复定义）。 */
#ifndef STFS_BLK_ALIGN8
#  if defined(_MSC_VER)
#    define STFS_BLK_ALIGN8 __declspec(align(8))
#  elif defined(__GNUC__) || defined(__clang__)
#    define STFS_BLK_ALIGN8 __attribute__((aligned(8)))
#  else
#    define STFS_BLK_ALIGN8
#  endif
#endif

/* ── 用途（值域与 30 层 `STFS_ST_PURPOSE_*` 逐值等同；本包不 include 它的头）──
 * `NORMAL` 不得占用紧急保留空间；`EMERGENCY` 仅"避免缺口不可见"类用途可借用
 * （`alloc.c` 的 `stfs_alloc_reserve_check` 就是这条判据的既有实现，本批直接复用）。
 */
#define STFS_BLK_ALLOC_PURPOSE_NORMAL    0u
#define STFS_BLK_ALLOC_PURPOSE_EMERGENCY 1u
/* 回收用途：把"上一会话中断泄漏、本会话重建时记为已用"的区间收归本分配器持有
 * （§8.3：「`note_extent` + `hold` 合起来就是那条『标回已用』通道的宿主侧形态」）。 */
#define STFS_BLK_ALLOC_PURPOSE_RECLAIM   2u

/* ── 选项旗标（每一位都必须是"可定行为"，不是死档位） ───────────────── */
/** 坏道判据"查不到"时仍允许发簇（**显式人工确认**的降级；不置位则 fail-closed）。
 *  用它的代价：允许把"未知"当"好" —— 因此必须**可见**（diag 的 `degraded_no_bad`）
 *  且由调用方**显式授权**（P4：放宽须显式授权 + 可见 + 留痕 + 人机同规）。 */
#define STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD   (1u << 0)
/** §8.2 候选③（降级策略，默认关闭）：只在"本会话**从未**分配过任何簇"且"该区间
 *  此前完全空闲"时允许 `hold` 复用；否则如实报 `STFS_BLK_ERR_STATE`。 */
#define STFS_BLK_ALLOC_FLAG_HOLD_ONLY_WHEN_VIRGIN (1u << 1)

/* ── 坏道判据（R2 · 可选注入） ───────────────────────────────────────
 * 返回值 = **判据是否可用**：1 = `*out_bad` 有效；0 = "查不到"（位图不可用 / 越界）。
 * `*out_bad` = 1 表示**该簇**是坏簇。
 *
 * 为什么是**逐簇**（而不是"问一段有没有坏簇"）：30 层的权威判据本身就是逐簇的
 * （`stfs_st_cluster_is_bad(handle, stfs_cluster_t, uint32_t *out_bad)`）。逐簇问才
 * 与权威一一对应：既不会把一段好簇跟一个坏簇一起否掉（浪费），也不会漏掉段中间的坏簇。
 * 代价是 seal 时对空闲区逐簇问一遍（每簇一次位查；只读挂载可以不重建，见 §9.3）。
 *
 * 为什么要有"查不到"这一档：30 层已明说"位图不可用时**不猜**，调用方一律当**查不到**
 * 处理，**不得**当成'不坏'"（`30-存储抽象层/storage.h`）。R2 因此要求：
 * **未提供判据（NULL）或判据说"查不到"时，不得把"未知"当"好"** —— 默认 fail-closed。
 */
typedef uint8_t (*stfs_blk_bad_query_fn)(void *cookie,
                                        uint64_t cluster,
                                        uint8_t *out_bad);

/* ── 构造函数选项（几何 / 外部存储 / 判据，全部由调用方给） ───────────── */
typedef struct stfs_blk_alloc_options {
    uint32_t struct_size;        /* = sizeof(stfs_blk_alloc_options_t) */
    uint32_t reserved0;          /* 必须为 0 */
    uint64_t total_clusters;     /* 可分配区簇总数（由宿主几何给出，≥ 1） */
    uint64_t first_cluster;      /* 可分配区首簇号（由宿主几何给出） */
    uint32_t cluster_size;       /* 簇大小（字节）；只用于换算，本包不定义几何 */
    uint32_t reserved1;          /* 必须为 0 */
    uint8_t *scratch;            /* 调用方提供的外部存储（状态位图 arena） */
    uint32_t scratch_bytes;      /* `scratch` 的字节数；不足 ⇒ STFS_BLK_ERR_NO_SCRATCH */
    uint32_t reserved2;          /* 必须为 0 */
    uint32_t flags;              /* STFS_BLK_ALLOC_FLAG_* */
    uint32_t reserved3;          /* 必须为 0 */
    uint64_t rebuild_epoch;      /* R8：调用方给的代次（如卷 txn_id / 挂载计数）。 */
    stfs_blk_bad_query_fn is_bad_cluster; /* 可选：R2 先验否决（NULL ⇒ 未知） */
    void *bad_cookie;            /* 判据上下文（可为 0） */
} STFS_BLK_ALIGN8 stfs_blk_alloc_options_t;

/* ── 不透明上下文（sizeof 由 `stfs_blk_alloc_ctx_bytes` 给出） ───────── */
typedef struct stfs_blk_alloc_ctx stfs_blk_alloc_ctx_t;

/* ── 诊断 / 代次（R8 + 全部降级与拒发计数都必须可见） ────────────────── */
typedef struct stfs_blk_alloc_diag {
    uint32_t struct_size;            /* = sizeof(stfs_blk_alloc_diag_t) */
    uint32_t sealed;                 /* 1 = 已 seal（R7 的闸门是否已收尾） */
    uint64_t rebuild_epoch;          /* R8：调用方给的代次，原样带出 */
    uint64_t note_extent_count;      /* 重建期记账次数（每次调用 +1） */
    uint64_t total_clusters;         /* 区域簇总数 */
    uint64_t used_clusters;          /* 已用（含保留区、含 seal 时标为已用的坏簇） */
    uint64_t free_clusters;          /* 空闲（= total - used） */
    uint64_t held_clusters;          /* 保留（**占用但不发出**的第三态） */
    uint64_t reserved_total;         /* 本会话由 `reserve` 发出的簇数（累计） */
    uint64_t released_total;         /* 本会话由 `release` 归还的簇数（累计） */
    uint64_t bad_marked_clusters;    /* seal 时因坏道判据被标为已用的簇数 */
    uint64_t bad_unknown_clusters;   /* 判据"查不到"的空闲簇数（降级留痕） */
    uint64_t reject_unknown_bad;     /* 因"未知不得当好"而被拒的分配次数 */
    uint64_t bad_skip_clusters;      /* 因坏簇被跳过的候选簇数（跳过也要记账） */
    uint64_t reserve_fail_no_space;  /* 如实"放不下"的次数（不是"越额"） */
    uint64_t last_hold_purpose;      /* 最近一次 `hold` 的用途（可读留痕） */
    uint32_t degraded_no_bad;        /* 1 = 正以"未授权未知降级"运行（必须可见） */
    uint32_t flags_seen;             /* 生效的旗标（原样带出） */
} STFS_BLK_ALIGN8 stfs_blk_alloc_diag_t;

/* ── 外部存储需求（人可读的**公式**，避免调用方猜） ──────────────────────
 * 状态 = 每簇 **2 bit** 的状态码（空闲 / 已用·非本会话持有 / 本会话已发出 / 本会话保留）
 * ⇒ 每字节装 4 簇：
 *   `STFS_BLK_ALLOC_SCRATCH_BYTES(n)` = ceil(n / 4)。
 * `stfs_blk_alloc_ctx_bytes()` 给的是**上下文本身**的字节数（不含 scratch）。
 */
#define STFS_BLK_ALLOC_CODES_BYTES(total_clusters) \
    ((((uint64_t)(total_clusters)) + 3u) / 4u)
#define STFS_BLK_ALLOC_SCRATCH_BYTES(total_clusters) \
    STFS_BLK_ALLOC_CODES_BYTES(total_clusters)

/* ── 生命周期：init（构造）→ note_extent*（重建记账）→ seal（收尾自查） ──
 * `stfs_blk_alloc_ctx_bytes`：调用方需要准备的**上下文**字节数（scratch 另算）。
 * `init`：只做构造与校验，**不动任何 bit**；选项非法/几何非法 ⇒ 明确码，**绝不用
 *   默认值兜底填充**（§9.2）。同一份 scratch 重新 init 即可开新代次（幂等）。
 * `note_extent`：重建期把"盘上真相里的**已用**区间"逐段登记。区间越界 ⇒ RANGE；
 *   与**已有占用重叠**（含上一次 note 的区间）⇒ OVERLAP —— **不静默合并**（那是两个权威）。
 *   `seal` 之后调用 ⇒ STATE（重建期已结束，不再接受盘上真相）。
 * `seal`：收尾 + 自查（R6 守恒：`已用 + 空闲 == 总数`；`空闲 ∩ 坏道 == ∅`）：
 *   - 按坏道判据扫一遍**空闲段**，命中的整段标为已用（R2：坏簇永不可发出）；
 *   - 判据"查不到"且未置 `ALLOW_UNKNOWN_BAD` ⇒ `STFS_BLK_ERR_BAD_CLUSTER`，
 *     **一字不改**（不用部分生效换取"看起来通过"）；
 *   - 未 seal 就 `reserve` ⇒ `STFS_BLK_ERR_NOT_READY`（R7）。
 */
uint64_t stfs_blk_alloc_ctx_bytes(const stfs_blk_alloc_options_t *opt);
stfs_blk_status_t stfs_blk_alloc_init(stfs_blk_alloc_ctx_t *ctx,
                                      const stfs_blk_alloc_options_t *opt);
stfs_blk_status_t stfs_blk_alloc_note_extent(stfs_blk_alloc_ctx_t *ctx,
                                             uint64_t first_cluster,
                                             uint64_t cluster_count);
stfs_blk_status_t stfs_blk_alloc_seal(stfs_blk_alloc_ctx_t *ctx);

/* ── 运行期：分配 / 归还 / 查询（与 `stfs_meta_host_fns_t` 逐项对应） ────
 * `reserve`：找一段**连续** `count` 个空闲簇（顺序优先 + next-fit + 回绕，沿用替身与
 *   `stfs_alloc_pick` 的既有取向），再过 ①紧急保留闸门（NORMAL 不得占用 5% 保留，
 *   复用 `alloc.c` 的既有判据）②坏道先验否决。放不下 ⇒ 如实 `NO_FREE`
 *   （**不是**"越额"），坏簇候选 ⇒ 跳过并记账（`reject_unknown_bad` / 跳过而非发出）。
 * `release`：归还**本会话由 `reserve` 发出**的区间（USED → FREE，可被下次 reserve 复用）。
 *   未持有 / 重复释放 / 区间是 `hold` 的 ⇒ `STFS_BLK_ERR_NOT_HELD`（**不静默成功**）。
 *   重建期 `note_extent` 登记的区间**不可** release（它不是本会话发出的）——回收走
 *   `hold` + `unhold`（见 §8.3），那才是"标回已用"的授权通道。
 * `states`：逐簇状态，值域与 `stfs_cluster_state_t` 一致（0 = FREE / 2 = USED）；
 *   **保留区必须报已用**；越界 ⇒ RANGE。本批**不产生** DELAYED（延迟释放的中间态仍由
 *   既有 `stfs_reclaim_extents` / `stfs_delayed_release` 在调用方状态表上表达，未改动）。
 * `space`：`已用簇数 / 总簇数`（已用含保留区；字节换算归宿主 —— 本包只报簇数）。
 */
stfs_blk_status_t stfs_blk_alloc_reserve(stfs_blk_alloc_ctx_t *ctx,
                                         uint64_t cluster_count,
                                         uint32_t purpose,
                                         uint64_t *out_first_cluster);
stfs_blk_status_t stfs_blk_alloc_release(stfs_blk_alloc_ctx_t *ctx,
                                         uint64_t first_cluster,
                                         uint64_t cluster_count);
stfs_blk_status_t stfs_blk_alloc_states(const stfs_blk_alloc_ctx_t *ctx,
                                        uint64_t first_cluster,
                                        uint32_t count,
                                        stfs_cluster_state_t *out_states);
stfs_blk_status_t stfs_blk_alloc_space(const stfs_blk_alloc_ctx_t *ctx,
                                       uint64_t *out_used_clusters,
                                       uint64_t *out_total_clusters);
stfs_blk_status_t stfs_blk_alloc_diag(const stfs_blk_alloc_ctx_t *ctx,
                                      stfs_blk_alloc_diag_t *out);

/* ── B10/J2 · 冷却判据的**注入面**："没冷透的簇在 reserve 时不被发出" ────────────
 *
 * 缺口（本面补的就是它）：冷却判词原本只落在**调用方状态表**上（`stfs_delayed_release_cooled()`
 * 与 `stfs_defrag_block_cooled()` 把簇写成 `STFS_CLUSTER_DELAYED`），而分配器的码表只有
 * FREE/USED/RESERVED/HELD 四个码 —— 于是 `reserve` 只看码表，**会把仍在冷却的簇当空闲发出去**。
 * 唯一的护栏是调用方自己记得再 `hold()` 一次。
 *
 * 本面把判据接进选簇路径：`reserve` 在发出前逐簇问一次，答"仍在冷却"就整段跳过。
 * **判词的唯一实现点仍是 `stfs_cooling_gate_eval()`**（本包内），本面只消费，不发明第二份比较。
 *
 * 语义（与 R2 的坏道判据**同规**，这是刻意的：两条都是"未知不得当好"）：
 *   · 未接线（`probe == NULL`）⇒ **不改变既有行为**（`reserve` 照旧，向后兼容）；
 *     "没接冷却表"这件事由 `stfs_blk_alloc_cooling_diag()` 的 `out_probe_set == 0` 如实暴露；
 *   · 已接线但回调答 `0`（"查不到"）⇒ **该候选不可发**（fail-closed），并计入
 *     `out_unknown_rejects`；
 *   · 已接线且答 `*out_cooling != 0` ⇒ 该候选不可发，按整段跳过并计入 `out_skips`。
 *
 * 为什么是**逐簇**回调（而不是"问一段有没有冷却簇"）：冷却判据的权威是包 70 的闸门，
 * 闸门吃的是**卷级实测**（idle_ms / usage_ratio），逐簇问才与"哪些簇还在冷却期"一一对应；
 * 段级问会把一个好簇跟一个冷却簇一起否掉（浪费）或漏掉段中间的冷却簇（损坏）。
 */
typedef uint8_t (*stfs_blk_cooling_query_fn)(void *cookie,
                                            uint64_t cluster,
                                            uint8_t *out_cooling);

/**
 * 接线 / 注销冷却判据（`probe == NULL` 即注销，退回"不判冷却"的既有行为）。
 * 与分配器上下文同生命周期；`init` 会清零它（同一份 scratch 重开新代次即重新接线）。
 *
 *   STFS_BLK_OK          接线成功（或已注销）；
 *   STFS_BLK_ERR_BADARG  ctx 空 / 魔数不符 / 未 seal（R7：先 seal 后运行）。
 */
stfs_blk_status_t stfs_blk_alloc_set_cooling_probe(stfs_blk_alloc_ctx_t *ctx,
                                                   stfs_blk_cooling_query_fn probe,
                                                   void *cookie);

/**
 * 冷却判据的**可见性**查询（不是"仅测试可见"：这是 P4"降级必须可见"的落点）。
 *
 *   out_probe_set       1 = 判据已接线；0 = **没接**（此时 `reserve` 不判冷却，行为与旧版一致）；
 *   out_skips           `reserve` 累计因"仍在冷却"跳过的簇数；
 *   out_unknown_rejects `reserve` 累计因"冷却判据查不到"被拒发的候选次数。
 *
 * 三个出参都可为 NULL（只要一个）。越界/未初始化 ⇒ `STFS_BLK_ERR_BADARG`。
 */
stfs_blk_status_t stfs_blk_alloc_cooling_diag(const stfs_blk_alloc_ctx_t *ctx,
                                              uint8_t *out_probe_set,
                                              uint64_t *out_skips,
                                              uint64_t *out_unknown_rejects);

/* ── 保留（§8.2）："占用但不发出"的第三态 ───────────────────────────────
 * 用途（设计约定 T8 窗口）：挂载期**预留一段**、提交时**直写**它 —— 这段位置既不能被
 * 别人分配走，也不该被当成"空闲"（否则 `reclaim`/`compact` 会把它当孤儿）。
 *
 * `hold`：把 `[first, first+count)` 置为"保留"：`states` 报**已用**、`reserve` **不会**
 *   发出它；`purpose` 只做留痕（`STFS_BLK_ALLOC_PURPOSE_*`）。
 *   与**本会话已持有**的区间重叠 ⇒ `STFS_BLK_ERR_OVERLAP`（两个权威）；
 *   与"仅在被重建登记过的已用区间"重叠是**合法**的（那正是回收通道：note → hold → unhold）。
 * `unhold`：撤销保留 ⇒ 回到**空闲**（与 `release` 同样要求"本会话持有"）。
 *   `unhold` 未持有 ⇒ `STFS_BLK_ERR_NOT_HELD`。
 * ⚠️ `hold` 的区间**不可**直接 `release`（必须先 `unhold`）——三条出路互不静默混淆：
 *   发出（reserve）→ 归还（release）；保留（hold）→ 撤销（unhold）。
 */
stfs_blk_status_t stfs_blk_alloc_hold(stfs_blk_alloc_ctx_t *ctx,
                                      uint64_t first_cluster,
                                      uint64_t cluster_count,
                                      uint32_t purpose);
stfs_blk_status_t stfs_blk_alloc_unhold(stfs_blk_alloc_ctx_t *ctx,
                                        uint64_t first_cluster,
                                        uint64_t cluster_count);

/* ── 编译期锁定（关系不变量，运行期零成本） ────────────────────────
 * 本包该管的常量之间的相互关系在此锁死，避免手写魔数漂移。
 */
#ifndef STFS_BLK_LOCK
#define STFS_BLK_LOCK(name, cond) typedef char stfs_blk_lock_##name[(cond) ? 1 : -1]
#endif

STFS_BLK_LOCK(small_reserve_at_least_64k,
              STFS_SMALL_FILE_RESERVE_BYTES >= (64u * 1024u));
STFS_BLK_LOCK(small_limit_covers_reserve,
              STFS_SMALL_FILE_LIMIT_BYTES >= STFS_SMALL_FILE_RESERVE_BYTES);
STFS_BLK_LOCK(free_is_state_zero,
              STFS_CLUSTER_FREE == 0);
STFS_BLK_LOCK(cluster_states_distinct,
              (STFS_CLUSTER_FREE != STFS_CLUSTER_DELAYED) &&
              (STFS_CLUSTER_DELAYED != STFS_CLUSTER_USED) &&
              (STFS_CLUSTER_FREE != STFS_CLUSTER_USED));
/* D-70 严格化：写模式必须与冻结 API **逐值等同**（本包不 include API，故在此把
   "等同"钉成编译期事实；编排层另有一份跨包静态断言做双向证明）。 */
STFS_BLK_LOCK(write_mode_values_match_api,
              (STFS_BLK_WRITE_DEFAULT == 0) &&
              (STFS_BLK_WRITE_IN_PLACE_ONLY == 1) &&
              (STFS_BLK_WRITE_ALLOW_MIGRATION == 2) &&
              (STFS_BLK_WRITE_ALLOW_SPLIT == 3) &&
              (STFS_BLK_WRITE_APPEND == 4));
STFS_BLK_LOCK(block_open_is_zero,
              STFS_BLOCK_OPEN == 0);
STFS_BLK_LOCK(block_states_distinct,
              (STFS_BLOCK_OPEN != STFS_BLOCK_SEALED));
STFS_BLK_LOCK(seal_not_triggered_is_zero,
              STFS_SEAL_NOT_TRIGGERED == 0);
STFS_BLK_LOCK(seal_reasons_distinct,
              (STFS_SEAL_NOT_TRIGGERED != STFS_SEAL_BY_JOURNAL) &&
              (STFS_SEAL_BY_JOURNAL != STFS_SEAL_BY_SUBFOLDERS) &&
              (STFS_SEAL_NOT_TRIGGERED != STFS_SEAL_BY_SUBFOLDERS));
/* ── 批 70-E 追加 ───────────────────────────────────────────────── */
STFS_BLK_LOCK(volume_data_is_zero,
              STFS_VOLUME_DATA == 0);
STFS_BLK_LOCK(volume_kinds_distinct,
              STFS_VOLUME_DATA != STFS_VOLUME_BOOTABLE);
STFS_BLK_LOCK(defrag_action_none_is_zero,
              STFS_DEFRAG_ACT_NONE == 0);
STFS_BLK_LOCK(defrag_offset_update_before_free,
              STFS_DEFRAG_ACT_OFFSET_UPDATE < STFS_DEFRAG_ACT_FREE_OLD);
STFS_BLK_LOCK(defrag_trace_slots_at_least_two,
              STFS_DEFRAG_TRACE_SLOTS >= 2u);
STFS_BLK_LOCK(reclaim_none_is_zero,
              STFS_RESERVE_RECLAIM_NONE == 0);
STFS_BLK_LOCK(reclaim_reasons_distinct,
              (STFS_RESERVE_RECLAIM_NONE != STFS_RESERVE_RECLAIM_TIME_ONLY) &&
              (STFS_RESERVE_RECLAIM_NONE != STFS_RESERVE_RECLAIM_USAGE_ONLY) &&
              (STFS_RESERVE_RECLAIM_NONE != STFS_RESERVE_RECLAIM_BOTH) &&
              (STFS_RESERVE_RECLAIM_TIME_ONLY != STFS_RESERVE_RECLAIM_USAGE_ONLY) &&
              (STFS_RESERVE_RECLAIM_TIME_ONLY != STFS_RESERVE_RECLAIM_BOTH) &&
              (STFS_RESERVE_RECLAIM_USAGE_ONLY != STFS_RESERVE_RECLAIM_BOTH));

/* ── 批 70-F 追加（有状态分配器） ───────────────────────────────── */
STFS_BLK_LOCK(alloc_purpose_normal_is_zero,
              STFS_BLK_ALLOC_PURPOSE_NORMAL == 0);
STFS_BLK_LOCK(alloc_purposes_distinct,
              (STFS_BLK_ALLOC_PURPOSE_NORMAL != STFS_BLK_ALLOC_PURPOSE_EMERGENCY) &&
              (STFS_BLK_ALLOC_PURPOSE_NORMAL != STFS_BLK_ALLOC_PURPOSE_RECLAIM) &&
              (STFS_BLK_ALLOC_PURPOSE_EMERGENCY != STFS_BLK_ALLOC_PURPOSE_RECLAIM));
STFS_BLK_LOCK(alloc_flags_distinct,
              (STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD !=
               STFS_BLK_ALLOC_FLAG_HOLD_ONLY_WHEN_VIRGIN));
/* 状态值必须与 30/40 的**字节通道**逐值等同（`meta.h` 的 `query_states` 注释：
 * "0 = FREE / 1 = DELAYED / 2 = USED，与包 70 的 `stfs_cluster_state_t` 同值"）。
 * 这一条把"同值"从散文变成编译期事实：谁改了一个值，这里立刻红。 */
STFS_BLK_LOCK(cluster_state_values_match_channel,
              (STFS_CLUSTER_FREE == 0) &&
              (STFS_CLUSTER_DELAYED == 1) &&
              (STFS_CLUSTER_USED == 2));
/* G70-11："没有这个簇"的哨兵必须是**全 1**（与 API 的 STFS_CLUSTER_NONE 同值）。
 * 这条锁防的是"有人图省事把它改成 0"——那会让簇号 0 变成永久禁区，
 * 而簇号 0 是生产分配器真实会发出的第一个簇（tools/stfs_use.c:1175）。 */
STFS_BLK_LOCK(cluster_none_is_all_ones,
              STFS_CLUSTER_NONE == ((uint64_t)~(uint64_t)0));
/* 分配器新增状态码必须两两不同（同码不同义 = 静默误判）。 */
STFS_BLK_LOCK(alloc_status_codes_distinct,
              (STFS_BLK_ERR_NOT_READY != STFS_BLK_ERR_OVERLAP) &&
              (STFS_BLK_ERR_NOT_READY != STFS_BLK_ERR_NOT_HELD) &&
              (STFS_BLK_ERR_NOT_READY != STFS_BLK_ERR_BAD_CLUSTER) &&
              (STFS_BLK_ERR_NOT_READY != STFS_BLK_ERR_NO_SCRATCH) &&
              (STFS_BLK_ERR_OVERLAP != STFS_BLK_ERR_NOT_HELD) &&
              (STFS_BLK_ERR_OVERLAP != STFS_BLK_ERR_BAD_CLUSTER) &&
              (STFS_BLK_ERR_OVERLAP != STFS_BLK_ERR_NO_SCRATCH) &&
              (STFS_BLK_ERR_NOT_HELD != STFS_BLK_ERR_BAD_CLUSTER) &&
              (STFS_BLK_ERR_NOT_HELD != STFS_BLK_ERR_NO_SCRATCH) &&
              (STFS_BLK_ERR_BAD_CLUSTER != STFS_BLK_ERR_NO_SCRATCH));
/* 外部存储需求：每簇 2 bit ⇒ 每字节 4 簇（少算一半必然越界写，多算一簇就是浪费）。 */
STFS_BLK_LOCK(scratch_is_two_bits_per_cluster,
              STFS_BLK_ALLOC_SCRATCH_BYTES(1u) == 1u &&
              STFS_BLK_ALLOC_SCRATCH_BYTES(4u) == 1u &&
              STFS_BLK_ALLOC_SCRATCH_BYTES(5u) == 2u);

/* ── 批 70-G 追加（整理真实接线） ─────────────────────────────────── */
/* "测不到"与"测到不符"必须是**两个不同**的可见结论码：
 * 前者是"还没接线"，后者是"接了线但偏移真的没更新"——同码即静默误判。 */
STFS_BLK_LOCK(defrag_wiring_codes_distinct,
              (STFS_BLK_ERR_NOT_WIRED != STFS_BLK_ERR_OFFSET_MISMATCH) &&
              (STFS_BLK_ERR_NOT_WIRED != STFS_BLK_OK) &&
              (STFS_BLK_ERR_OFFSET_MISMATCH != STFS_BLK_OK));

#ifdef __cplusplus
}
#endif

#endif /* STFS_BLOCK_ALLOC_H */
