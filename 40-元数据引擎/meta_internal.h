/*
 * meta_internal.h — StFS 开发包 40（元数据引擎）包内共享符号
 * ============================================================================
 *
 * 与包 20 把 `stfs_sp_crc32c` / `stfs_sp_check_depth` 放进包内公共头是同一做法：
 * 这些符号**不是对外契约**，但跨文件共享，以免同一件事被写两遍而各自漂移。
 * 外部调用方（50/60/70/80）应只用 `meta.h` 第 9 节的接口。
 *
 * 本文件里最要紧的是 **`stfs_meta_edit_t` 与 `stfs_meta_edit_commit()`**：
 * 全包只有这一条"把新的元数据版本落盘"的路径——
 *   用户事务（txn.c）、快照/子卷表的改写（snapshot.c / subvol.c）、
 *   主体转换（subject.c）、挂载期建表（ledger.c）**全部走它**。
 * 一条路径意味着"先写数据、后换指针、总账是提交点"这套顺序只有一处实现，
 * 也意味着可见性边界只有一处可被改错。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_META_INTERNAL_H
#define STFS_META_INTERNAL_H

#include "meta.h"
#include "predict_internal.h"

/* ==========================================================================
 * 内部完整上下文布局（唯一权威）
 * --------------------------------------------------------------------------
 * 公开头 meta.h 的 `stfs_meta_context_t` 只暴露「POD 前缀 + opaque[N]」：
 *   稳定头字段 = 调用方契约面（配置/身份/视图）；可变实现尾部（表、锁、配额、
 *   目录索引、USN 环、事件环……）全在这个内部类型里。
 *   包内源文件一律 include 本头，并用 stfs_meta_ctx_i(ctx) 取内部指针；
 *   公开尺寸与内部布局的一致性由下方静态断言钉死。
 * ========================================================================== */
/* --- 字节范围锁（API v1.9.0 的 `file_lock` / `file_unlock` 的**唯一**落点）----------
 *
 * 归属（为什么在 40，而不是 05 / 50 / 70）：
 *   ① 锁的主体是**文件对象**，而「句柄 → 文件对象」的唯一权威映射是上面的槽
 *      （`subject`）；换任何别的包都要再存一份这层映射（两份映射必然漂）。
 *   ② 锁表是**卷实例**的状态：同一卷的两把锁必须由同一张表判定。卷上下文只有 40 有；
 *      放进 05 会把「锁语义」混进「装配」（05 的硬纪律：只接线不重写规则）。
 *   ③ 锁**不是**持久对象：POSIX fcntl 与 Windows `LockFile` 都规定「持有者消失即释放、
 *      重新挂载后从空表开始」。故**不落盘、不动盘上格式**，只占卷上下文里的一块定长内存
 *      （零动态分配，与 `events[]` 同一形态）。
 *
 * 容量口径如实写在这里：表容量 = `STFS_META_LOCK_SLOTS`（编译期常量）。
 * 表满 ⇒ `STFS_ERR_BUSY`。**契约没有「锁表满」的专用码**（见 05 的裁定卡），
 * 这是**容量边界**而不是格式边界：调大本常量即可扩容，不需要动盘。
 */
#define STFS_META_LOCK_SLOTS 64u

typedef struct stfs_meta_lock_slot {
    uint32_t        used;       /* 1 = 本槽有效 */
    uint32_t        flags;      /* 只驻留 `STFS_LOCK_EXCLUSIVE`；`NO_FAIL` 不驻留、`WAIT` 被拒 */
    stfs_subject_t  subject;    /* 持锁的**文件对象**（同一文件多次打开 ⇒ 同一 subject）。
                                 * 判等只看 `kind/a/b`，**不看 `gen`**：gen 是缓存失效世代，
                                 * 同一文件在不同时刻打开会得到不同 gen，拿它判身份会让
                                 * "同文件的两把锁"互不相认。 */
    uint64_t        offset;
    uint64_t        length;     /* 0 = 到文件末尾（无界，含之后的增长） */
    uint32_t        owner;      /* 持有者；调用方给 0 ⇒ 由实现按槽位分配（恒非 0） */
    uint32_t        handle;     /* 句柄身份（由槽位派生，槽下标 + 1；v1.31.1 起参与记账）。
                                 * 为什么必须记：只记 owner 推不出「这个句柄关了算不算持有者消失」——
                                 * 关句柄释放、释放时按句柄匹配、合并只合同一句柄，三处都要它。 */
} STFS_ALIGN8 stfs_meta_lock_slot_t;

/** E2（§5.15）：卷内事件环容量（编译期常量；必须在上下文结构体**之前**定义）*/
#define STFS_META_EVENT_RING 64u

/* --- 目录名内存索引表（★2026-12-15 task-35）：从 dir.c 的静态全局搬进卷上下文 --------
 * 为什么搬：原先是 dir.c 的 `static dir_index_t g_dir_idx[4]`（原 4 目录 × 512 行 ≈ 40 KB；
 * task-8 Phase2 起 4 目录 × 4096 行 × 16 B = 256 KiB）——
 *   一张全进程共享表，多卷同时挂载时靠 owner / mount_seq 自辩，但 4 个目录槽仍是两卷
 *   争用（先到先得轮转，说不出按卷配额）。搬成 ctx 成员后：每卷自带 4 个槽、互不串；
 *   49 KB 不再常驻进程全局，内存随**调用方给的上下文**（ctx 按 sizeof 提供）走。
 * 前提与其余尾部加性字段一致：调用方给出的上下文必须**先清零**（0 = 空表 = 默认）。
 * 字段语义归 dir.c 所有；类型放在这里只因 ctx 要内嵌它（与 locks / quota 同形）。 */
#define STFS_META_DIR_IDX_SLOTS 4u     /* 每卷同时可索引的目录数（超限轮转丢弃，丢弃只清标志） */
/* 每目录最多索引的条目数。task-8 Phase2：512 行在 1000/2486 条大目录上装不下 ⇒ 整表 skipped，
 * 每次 create/open 退回全链扫描（实测 2486 条 open 77 万对象加载、~10ms/次）。抬到 4096 覆盖
 * 2486 条（及 4 条目/块下的约 1024 块）并对 4096 以内保持完整快照；仍是有界静态表、零分配，
 * 超限仍按 C2 整表不建（绝不部分索引），绝不改磁盘格式。 */
#define STFS_META_DIR_IDX_ROWS 4096u
#define STFS_META_DIR_IDX_BUCKETS 1024u
#define STFS_META_DIR_IDX_NONE 0xFFFFu

typedef struct stfs_meta_dir_idx_row {
    uint32_t name_hash;   /* D5：内存索引键 = stfs_meta_name_fold_hash_n（Unicode Simple Case Folding） */
    uint32_t subject_a;   /* 条目指向的主体 a：命中后交叉校验（设计 §4.1） */
    uint32_t chunk;       /* 所在目录块下标（链序，与 dir_chunk_load 的 index 同口径） */
    uint16_t slot;        /* 块内**条目区偏移**（块 ≤ STFS_META_DIR_CAP_BYTES=4088 ⇒ u16 够用） */
    uint16_t attrs_slot;  /* 条目的属性槽号（(主体, 属性槽) 那条查找的第二个键；每块 ≤ 4 槽） */
    /* 无 used 字段：有效行恒为 [0, count)，删除用尾行交换填充（task-8 压紧 20→16 B/行）。 */
} stfs_meta_dir_idx_row_t;

/* --- 主体表 (kind,a,b)→row 哈希索引（task-8 Phase2b）-------------------------------
 * 每卷 ctx 内定长静态表（零分配）；rows 用链式哈希：
 *   buckets[h] = 链首（0=空，否则 row_index+1）；next[row] = 下一行（0=链尾，否则 row_index+1）。
 * 覆盖规则：
 *   · 索引完整有效（valid=1）时覆盖当前 [0, table.head.count) 的**全部**行（含 DEAD 行，
 *     与线性扫口径一致）⇒ 未命中可直接答 SUBJECT_UNKNOWN，不退回线性扫；
 *   · 当前行数 > STFS_META_SUBJ_IDX_ROWS（8192；默认调用方行内存约 4k 行、自定义可更大）或
 *     entries 缺失 ⇒ 不建/退回
 *     线性扫（valid=0，仍正确）；后续行数降到可容纳时下一次查找重建；
 *   · 构建时机：懒构建（挂载/重载/回滚/批丢弃后 invalidate；下一次查找重建一次 O(count)）；
 *   · 增量维护：只在本层唯一的主体行新增/复用点（cow.c edit_apply_subjects）调用
 *     note_add/note_remove；行字段（obj_cluster/next/gen/parent_folder_id/attrs_slot 等）
 *     变化不改变 (kind,a,b) 键，无需动索引。任何批量改行（装载/回滚/批丢弃/视图切根）
 *     必须 invalidate（见 subject.c / cow.c / batch.c / ledger.c 的调用点）。
 * counters 为内测读数（非 ABI）：linear_steps 只统计**退回线性扫**的逐行比较步数；
 * 完整索引路径命中/未命中只走哈希桶链（hits/misses），目标 linear_steps==0。 */
#define STFS_META_SUBJ_IDX_ROWS 8192u
#define STFS_META_SUBJ_IDX_BUCKETS 8192u
#define STFS_META_SUBJ_DEAD_SLOTS 8192u
typedef struct stfs_meta_subj_idx {
    uint32_t buckets[STFS_META_SUBJ_IDX_BUCKETS];
    uint32_t next[STFS_META_SUBJ_IDX_ROWS];
    uint32_t count;          /* 当前已索引行数（不变量：valid=1 ⇒ count==table.head.count） */
    uint32_t valid;          /* 1 = 完整覆盖 [0,count) 的索引 */
    uint64_t builds;         /* 完整建表次数 */
    uint64_t build_rows;     /* 建表累计扫描行数（一次性 O(count)） */
    uint64_t hits;           /* 哈希路径命中次数 */
    uint64_t misses;         /* 哈希路径未命中次数（完整索引下直接判不存在） */
    uint64_t fallback_lookups; /* 索引不可用而退回线性扫的次数 */
    uint64_t linear_steps;   /* 退回线性扫的逐行比较总步数（目标 0） */
} STFS_ALIGN8 stfs_meta_subj_idx_t;

typedef struct stfs_meta_dir_idx_slot {
    const void    *owner;     /* = ctx：显式记录归属卷（同一条纪律；表已在 ctx 内，仍是同键的一部分） */
    stfs_subject_t dir;       /* 所属目录主体（键的一部分） */
    uint64_t       mount_seq; /* 跨挂载必须失效（键的一部分；见 §20 的教训） */
    uint64_t       built_at;  /* 建表时的 objects_written（**仅诊断**，不当有效键） */
    uint32_t       count;
    uint32_t       valid;     /* 1 = 表内容"由完整走链得来，且之后未失效" */
    uint32_t       skipped;   /* 1 = 该目录**明确不建**（容量不足/读链失败），等失效再试 */
    uint32_t       epoch;     /* 开关世代：set(0)/关一条线后旧表自动不再同键（见 dir.c） */
    stfs_meta_dir_idx_row_t rows[STFS_META_DIR_IDX_ROWS];
    /* task-8 Phase2c：名字哈希桶（按 name_hash 低位混洗）——把 Phase2a 的 O(count) 行扫
     *   压到平均 O(1)（桶 1024、行 4096 时平均链长 ≤4）。0xFFFF = 链尾/空桶；
     *   rows[] 仍是唯一数据源，桶链只是行的链接（删除/尾行交换时同步维护）。 */
    uint16_t bucket[STFS_META_DIR_IDX_BUCKETS];
    uint16_t next[STFS_META_DIR_IDX_ROWS];
} stfs_meta_dir_idx_slot_t;

/* ==========================================================================
 * 配额（v1.9.0 能力位 `STFS_CAP_QUOTA`；API `quota_get` / `quota_set`）
 * ==========================================================================
 * 只存**上限**，不存用量：用量是派生值（主体表镜像里的 `obj_clusters`），见 `quota.c`
 * 头注释的「用量从哪来 / 不累加」两条理由。表定长内嵌上下文（与 `events[]` / 锁表同形，
 * 零动态分配）；**不落盘** ⇒ 挂载即空表、卸载即消失，挂载期不需要重建、零 I/O。
 *
 * 为什么 `gen` 不参与定位：上限属于**对象**，不随世代号走（世代号是缓存一致性粒度）。
 */
#define STFS_META_QUOTA_SLOTS 32u
typedef struct stfs_meta_quota_entry {
    stfs_subject_t subject;       /* kind VOLUME（a=b=0）或 FILE（a=FileId） */
    uint64_t       limit_bytes;   /* 0 = 无限制 */
    uint64_t       limit_inodes;  /* 0 = 无限制 */
    uint32_t       flags;         /* bit0 = 硬限制（超出即拒） */
    uint32_t       in_use;        /* 0 = 空槽 */
} stfs_meta_quota_entry_t;

/* ==========================================================================
 * I7（2026-12-15）：USN 风格变更流 —— **内存态、每挂载一份的环形日志**
 *
 * 为什么是内存态（诚实边界，不许当持久 USN 用）：
 *   · 持久 USN 要新盘上格式（日志对象 + 环回覆盖 + 截断语义 + 恢复），是独立
 *     格式工程；本切片先把"变更点 → 可查询的变更流 → 驱动 FSCTL"这条链打通，
 *     每次挂载从空环起步、journal_id 随挂载变化（调用方拿它判"是否换了一代日志"）。
 *   · 不宣称 STFS_CAP_* 能力位（stfs.h 目前没有 USN 位；不编造）。
 *   · 记录在**操作提交成功之后**入环（同一次调用返回前）；提交失败不入环。
 *   · 名字是 UTF-8 原样拷贝（≤ STFS_META_USN_NAME_BYTES）；数据类变更
 *     （写/截断/改属性）按 Windows USN 形状可无名（name_len = 0）。
 *
 * 记录原因位：与 Windows USN_REASON_* 数值一致（驱动层直接搬运）。
 * ========================================================================== */
#define STFS_META_USN_RING 32u
#define STFS_META_USN_NAME_BYTES STFS_META_DIRENT_NAME_BYTES

#define STFS_META_USN_REASON_DATA_OVERWRITE  0x00000001u
#define STFS_META_USN_REASON_DATA_EXTEND     0x00000002u
#define STFS_META_USN_REASON_DATA_TRUNCATION 0x00000004u
#define STFS_META_USN_REASON_FILE_CREATE     0x00000100u
#define STFS_META_USN_REASON_FILE_DELETE     0x00000200u
#define STFS_META_USN_REASON_RENAME_OLD_NAME 0x00001000u
#define STFS_META_USN_REASON_RENAME_NEW_NAME 0x00002000u
#define STFS_META_USN_REASON_BASIC_INFO_CHANGE 0x00008000u

/** 环里的一条（内存态；字段 8 字节对齐）。name 以 UTF-8 存、长度见 name_len。 */
typedef struct stfs_meta_usn_slot {
    uint64_t usn;            /* 单调、从 1 起、不重用 */
    uint64_t file_id;        /* FILE / FOLDER_LOG 的 subject.a（对象身份 ID） */
    uint64_t parent_id;      /* 父目录的 subject.a（根目录 = 0） */
    uint64_t timestamp_ns;   /* 宿主时钟；无钟 = 0（不猜） */
    uint32_t reason;         /* STFS_META_USN_REASON_* 位或 */
    uint32_t name_len;
    char     name[STFS_META_USN_NAME_BYTES + 1u];
} STFS_ALIGN8 stfs_meta_usn_slot_t;

/* ==========================================================================
 * F1.1b（task-164）：extent 入边引用计数表
 * ==========================================================================
 *
 * 记账方式（人类 2026-12-15 裁定 Q1 = 方案 B）：**盘上持久 side table**，
 * 计数与对象图同一次提交落盘；本段只是它的**内存形态**与算法入口（`refcount.c`）。
 * 盘上布局见 `stfs_meta_layout.h` 的 §9（引用计数表对象 + 根索引 + 分片）。
 *
 * 为什么"键 = extent"而不是簇：见 `refcount.c` 头注释（40/70 的生命周期单位就是连续区间）。
 * 为什么状态码自成一套：双释放（UNDERFLOW）与"释放后又被引用"（ZERO）是**两种不同的
 *   正确性事故**，混进 STFS_ERR_CORRUPT 就再也分不清是哪种；调用方（判据 ③/⑤）要按码断言。
 *   取值从 −1000 起，与 `stfs_status_t` 的公开错误码区间明确分开、不会撞值。
 */
typedef int32_t stfs_meta_refc_rc_t;

#define STFS_META_REFC_OK              0
#define STFS_META_REFC_INVALID       (-1000) /* 入参非法（空表/空缓冲/clusters==0/溢出） */
#define STFS_META_REFC_NO_SPACE      (-1001) /* 表容量不足（调用方走 rehome 扩容） */
#define STFS_META_REFC_UNDERFLOW     (-1002) /* 释放不存在项或僵尸项：**双释放信号** */
#define STFS_META_REFC_NOT_FOUND     (-1003) /* 查/ reap 的 extent 不在表里 */
#define STFS_META_REFC_OVERLAP       (-1004) /* 与已有 extent 重叠：同一簇两个记账单元 */
#define STFS_META_REFC_RANGE         (-1005) /* 同首簇不同长度 / 越界 */
#define STFS_META_REFC_OVERFLOW      (-1006) /* refs 计数饱和 */
#define STFS_META_REFC_TXN           (-1007) /* 事务状态/undo 容量错误 */
#define STFS_META_REFC_ZERO          (-1008) /* 对 refs==0 的僵尸项再 retain：**须先 reap** */
#define STFS_META_REFC_OUT_OF_RANGE  (-1009) /* extent 超出卷簇数上界 */

/** 一次事务最多记多少条 undo（= 一次提交里被改动的 extent 条数上限）。 */
#define STFS_META_REFC_TXN_MAX_OPS 64u
/** 引用计数表一次提交最多重写的分片数（超出即 TXN_TOO_LARGE，绝不静默丢条目）。 */
#define STFS_META_REFCOUNT_DIRTY_MAX 8u
/* 上限说明（如实）：8 片 × 255 条/片（4 KiB 簇）= 2040 条/次提交可写的分片预算。
 * 超出的调用方会收到 TXN_TOO_LARGE —— 本批先落"能证明正确"的规模，容量档位是下一步
 * （与主体表 C-46 同一演进路径：先分片、再按需增长）。 */

/** 一条 extent 的计数条目（16 B；盘上同形，见 `stfs_meta_layout.h` §9）。 */
typedef struct stfs_meta_refc_entry {
    stfs_cluster_t first;     /* 首簇（簇号 0 合法；clusters > 0） */
    uint32_t       clusters;  /* 簇数（> 0） */
    uint32_t       refs;      /* 入边引用条数；0 = 已归零、待 reap（僵尸项） */
} STFS_ALIGN8 stfs_meta_refc_entry_t;

/** 引用计数表（零动态分配：entries 由调用方给；扩容走 `rehome`）。 */
typedef struct stfs_meta_refc_table {
    stfs_meta_refc_entry_t *entries;          /* 调用方内存，按 first 升序 */
    uint32_t                capacity;         /* 条目容量 */
    uint32_t                count;            /* 已用条目数（含僵尸项） */
    uint64_t                cluster_capacity; /* 卷簇数上界；0 = 不检查（纯数据结构单测用） */
    uint32_t                dirty;            /* 1 = 自上次落盘/重建以来改过（提交时据此落盘） */
    uint32_t                reserved0;
    /* 观测计数（累计；诊断与判据读数用，不参与判定） */
    uint64_t                n_retain;
    uint64_t                n_release;
    uint64_t                n_reap;
    uint64_t                n_underflow;
} STFS_ALIGN8 stfs_meta_refc_table_t;

/** 事务 undo 记录：一次 retain/release **之前**的条目状态。 */
typedef struct stfs_meta_refc_txn_op {
    stfs_cluster_t first;
    uint32_t       clusters;
    uint32_t       old_refs;
    uint8_t        old_exists;
} stfs_meta_refc_txn_op_t;

typedef struct stfs_meta_refc_txn {
    stfs_meta_refc_table_t *table;
    stfs_meta_refc_txn_op_t ops[STFS_META_REFC_TXN_MAX_OPS];
    uint32_t                op_count;
    uint32_t                active;
} stfs_meta_refc_txn_t;

/** 重建时的一条入边（`owner` 只用于诊断：这条边从哪来）。 */
typedef struct stfs_meta_refc_edge {
    uint64_t owner;
    stfs_cluster_t first;
    uint32_t clusters;
} stfs_meta_refc_edge_t;

stfs_meta_refc_rc_t stfs_meta_refc_init(stfs_meta_refc_table_t *t, stfs_meta_refc_entry_t *entries,
                                        uint32_t capacity, uint64_t cluster_capacity);
void stfs_meta_refc_reset(stfs_meta_refc_table_t *t);
stfs_meta_refc_rc_t stfs_meta_refc_rehome(stfs_meta_refc_table_t *t, stfs_meta_refc_entry_t *entries,
                                          uint32_t capacity);
stfs_meta_refc_rc_t stfs_meta_refc_retain(stfs_meta_refc_table_t *t, stfs_cluster_t first,
                                          uint32_t clusters);
stfs_meta_refc_rc_t stfs_meta_refc_release(stfs_meta_refc_table_t *t, stfs_cluster_t first,
                                           uint32_t clusters, uint32_t *out_refs);
stfs_meta_refc_rc_t stfs_meta_refc_reap(stfs_meta_refc_table_t *t, stfs_cluster_t first,
                                        uint32_t clusters);
/* 装载专用：按盘上总数直接建立一条（refs 可为 0；不做 retain N 次）。 */
stfs_meta_refc_rc_t stfs_meta_refc_load_entry(stfs_meta_refc_table_t *t, stfs_cluster_t first,
                                             uint32_t clusters, uint32_t refs);
stfs_meta_refc_rc_t stfs_meta_refc_query(const stfs_meta_refc_table_t *t, stfs_cluster_t first,
                                         uint32_t clusters, uint32_t *out_refs);
stfs_meta_refc_rc_t stfs_meta_refc_check(const stfs_meta_refc_table_t *t);
uint32_t stfs_meta_refc_live_count(const stfs_meta_refc_table_t *t);
uint64_t stfs_meta_refc_live_clusters(const stfs_meta_refc_table_t *t);
stfs_meta_refc_rc_t stfs_meta_refc_rebuild(stfs_meta_refc_table_t *t,
                                           const stfs_meta_refc_edge_t *edges, uint32_t n_edges);
/* 事务对象**必须先零初始化**（`tx->active` 是"有没有在跑"的唯一判据；垃圾值 ⇒ TXN）。 */
stfs_meta_refc_rc_t stfs_meta_refc_txn_begin(stfs_meta_refc_txn_t *tx, stfs_meta_refc_table_t *t);
stfs_meta_refc_rc_t stfs_meta_refc_txn_retain(stfs_meta_refc_txn_t *tx, stfs_cluster_t first,
                                              uint32_t clusters);
stfs_meta_refc_rc_t stfs_meta_refc_txn_release(stfs_meta_refc_txn_t *tx, stfs_cluster_t first,
                                               uint32_t clusters, uint32_t *out_refs);
stfs_meta_refc_rc_t stfs_meta_refc_txn_commit(stfs_meta_refc_txn_t *tx);
stfs_meta_refc_rc_t stfs_meta_refc_txn_rollback(stfs_meta_refc_txn_t *tx);

/* task-210（2026-12-16）：**提交点组提交**（commit group）的内部布局。设计单
 * docs/COMMIT-GROUP-DESIGN-2026-12-16.md；实现/收口点/判据见 docs/COMMIT-GROUP-LANDING-2026-12-16.md。
 * 默认 STFS_COMMIT_GROUP_N=1 ⇒ 关（cg_on=0，提交路径一个分支都不进 ⇒ 与引入前逐字相同）。
 * 状态放 ctx 尾部（设计 §6.1；零子模块改动）；包内测试可用 stfs_meta_commit_group_config 覆盖。 */
#ifndef STFS_COMMIT_GROUP_N
#define STFS_COMMIT_GROUP_N 1u      /* 组宽上限（提交点数）；1 = 关（默认） */
#endif
#ifndef STFS_COMMIT_GROUP_MS
#define STFS_COMMIT_GROUP_MS 2u     /* 组边界时间（毫秒）；0 = 不看时间（只靠计数/显式收口） */
#endif
#define STFS_META_COMMIT_GROUP_MAX 16u  /* 组宽上限（STFS_COMMIT_GROUP_N 大于它即夹到它） */
#define STFS_META_CG_OBJ_MAX 24u        /* 单笔提交可携带的对象上限（≥ STFS_META_EDIT_MAX_OBJECTS，见静态断言） */
/** 组内一笔提交的一个对象：新簇（回滚要还）/ 旧簇（组关闭后回收）。 */
typedef struct stfs_meta_cg_obj {
    stfs_cluster_t new_cluster; uint32_t new_clusters;
    stfs_cluster_t old_cluster; uint32_t old_clusters;
    uint32_t       mirror;      uint32_t reserved0;
} STFS_ALIGN8 stfs_meta_cg_obj_t;
/** 组内一笔待落提交点：视图 + 槽位 + 对象两端（见 cow.c）。 */
typedef struct stfs_meta_commit_group_item {
    stfs_meta_ledger_view_t view; uint32_t slot; uint32_t object_count;
    stfs_meta_cg_obj_t      obj[STFS_META_CG_OBJ_MAX];
} STFS_ALIGN8 stfs_meta_commit_group_item_t;
/* H-27：组内旧簇退休任务（提交返回 OK 后由 file/dir/attr 手工释放的旧数据/旧映射/旧对象/blob）。
 * 有界表随组存活：cow_cg_close 在全部 D 落盘后才统一执行（E）；回滚/丢弃直接清空。 */
#define STFS_META_CG_REL_MAX 64u
#define STFS_META_CG_REL_BLOCK_FULL  1u  /* a=map_blk b=block_count：全链数据 + 映射块 */
#define STFS_META_CG_REL_BLOCK_RANGE 2u  /* a=map_blk b=block_count c=b0 d=b1：区间数据 + 映射块 */
#define STFS_META_CG_REL_MAP_ONLY    3u  /* a=map_blk b=block_count：只映射块本身 */
#define STFS_META_CG_REL_MAP3_OLD    4u  /* a=data_first b=data_clusters c=table_first d=table_clusters */
#define STFS_META_CG_REL_ATTR_BLOB   5u  /* a=cluster b=bytes：attr blob 对象 */
#define STFS_META_CG_REL_EXTENT_OLD  6u  /* a=first b=count：旧数据段退休（只释放旧簇；截断 CoW 被替换的旧末块） */
/* H-27 回滚撤销（bit31=1）：组内新分配但随组回滚应归还的簇；成功关闭时直接丢弃，回滚时执行。 */
#define STFS_META_CG_REL_UNDO_FLAG       0x80000000u
#define STFS_META_CG_REL_UNDO_NEW_EXTENT (STFS_META_CG_REL_UNDO_FLAG | 1u) /* a=first b=count */
#define STFS_META_CG_REL_UNDO_NEW_MAP    (STFS_META_CG_REL_UNDO_FLAG | 2u) /* a=map_blk b=block_count：只还片块 */
#define STFS_META_CG_REL_UNDO_NEW_BLOB   (STFS_META_CG_REL_UNDO_FLAG | 3u) /* a=cluster b=clusters */
typedef struct stfs_meta_cg_rel {
    uint32_t kind; uint32_t pad;
    uint64_t a, b, c, d;
} STFS_ALIGN8 stfs_meta_cg_rel_t;

/* H-37：改动集类型前移到 ctx 之前定义（ctx 尾部 txn_edit 要在提交时承载它，原为 txn_commit_inner
 * 栈上局部 4568 B）。纯类型搬移，字段/布局不变。 */
/** 一次提交最多重写的分片数（分片缓冲有限 ⇒ 超出即 TXN_TOO_LARGE，绝不静默丢行）。 */
#define STFS_META_SUBJECT_DIRTY_MAX 8u
/** 引用计数表一次提交的条目估算余量（用户对象 + 镜像对象的条数在 stage 时未知，留出余量）。 */
#define STFS_META_REFCOUNT_STAGE_SLACK 16u
/** 改动集对象数组容量 = 用户槽 + 三张表槽 + 脏分片 + 根索引 + 引用计数(根 + 分片)。 */
#define STFS_META_EDIT_MAX_OBJECTS                                              \
    (STFS_META_STAGE_SLOTS + STFS_META_SUBJECT_DIRTY_MAX + 1u +                  \
     STFS_META_REFCOUNT_DIRTY_MAX + 1u)
STFS_STATIC_ASSERT((uint32_t)STFS_META_EDIT_MAX_OBJECTS <= (uint32_t)STFS_META_CG_OBJ_MAX,
                   "组内单笔对象表容量必须装得下一次提交的改动集");

/** 对象提交后要回填的总账指针字段。 */
#define STFS_META_LFIELD_NONE     0u
#define STFS_META_LFIELD_SUBJECT  1u
#define STFS_META_LFIELD_SNAPSHOT 2u
#define STFS_META_LFIELD_SUBVOL   3u
#define STFS_META_LFIELD_REFCOUNT 4u   /* v4：总账的 refcount_table_cluster/clusters */

typedef struct stfs_meta_edit_object {
    stfs_meta_object_desc_t desc;
    /** 内容缓冲（容量 = content_bytes）；镜像来源对象由提交时组装。 */
    uint8_t *content;
    uint32_t content_bytes;
    uint32_t clusters;          /* 对象簇数（提交时算出） */
    uint32_t mirror;            /* STFS_META_MIRROR_* */
    uint32_t ledger_field;      /* STFS_META_LFIELD_* */
    stfs_cluster_t new_cluster; /* 提交时分配（重试复用，不重复分配） */
    uint32_t written;           /* 1 = 新版本簇已就位 */
    stfs_cluster_t old_cluster; /* 旧版本首簇（0 = 无） */
    uint32_t old_clusters;
    stfs_subject_t subject;     /* 关联主体（subject_mode != NONE 时有效） */
    uint32_t subject_mode;      /* STFS_META_SUBJ_* */
    int32_t subject_index;      /* 出参：解析后的主体表条目下标（-1 = 无） */
    /**
     * 认领式指针（> 0 有效）：把主体的对象指针指向**已经写好**的簇区间，
     * 本次不写对象（clusters 必须为 0）。用途只有一个——主体转换的收尾：
     * 目标簇是转换过程中逐簇写好的，收尾只需原子地换指针 + 递增目标世代。
     */
    stfs_cluster_t adopt_cluster;
    uint32_t adopt_clusters;
} STFS_ALIGN8 stfs_meta_edit_object_t;

typedef struct stfs_meta_edit {
    uint32_t struct_size;                      /* = sizeof(stfs_meta_edit_t) */
    uint32_t object_count;
    uint32_t write_subject_table;              /* 1 = 提交时把主体表落盘 */
    uint32_t ledger_dirty;                     /* 1 = 提交时写总账 */
    /**
     * 1 = 本次变更是**整卷结构变更**，VOLUME 主体世代 +1（`10-公共约定` §6：
     * VOLUME **仅此场景可用**）。常规元数据变更必须留 0——为省事每次提交都递增
     * VOLUME 会把"最小责任主体"退化成全局失效，直接毁掉设计目标（AC-40.4）。
     */
    uint32_t bump_volume;
    uint32_t affected_count;                   /* 提交时填充：实际世代变化的主体 */
    /**
     * 本次提交完成了一次移交：把 `pending_handover_target` 那条主体打上
     * "已实际移交"标记（目标可能尚不存在，要到应用阶段才登记，故在此传递）。
     */
    stfs_subject_t pending_handover_target;
    uint32_t pending_handover;
    uint32_t reserved0;
    stfs_meta_edit_object_t objects[STFS_META_EDIT_MAX_OBJECTS];
    stfs_subject_t affected[STFS_META_TXN_MAX_SUBJECTS];
    stfs_meta_ledger_commit_t ledger;          /* 总账字段增量（txn_id/epoch 由提交填） */
} STFS_ALIGN8 stfs_meta_edit_t;

typedef struct stfs_meta_ctx_internal {
#define STFS_META_CTX_DECL_I_(t, n, a) t n a;
    STFS_META_CONTEXT_PREFIX_FIELDS(STFS_META_CTX_DECL_I_)
#undef STFS_META_CTX_DECL_I_

    /* ---- 不透明尾部（实现状态；公开头只以 opaque[] 占位） ---- */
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
    stfs_meta_txn_t txn;
    stfs_meta_subject_table_t subject_table;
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
    uint32_t                 reserved4;
    /* --- E2：`progress_query` 的"最近一次作业进度记录"（加性；v1 无异步引擎）--------- */
    stfs_progress_t last_progress;
    uint32_t        has_last_progress;
    /* --- E2（§5.15）：卷内**事件队列**（加性；未来事件生产者的落点）------------------ */
    stfs_deferred_event_t events[STFS_META_EVENT_RING];
    uint32_t        ev_count;      /* 当前队列条数 */
    /* （ev_dropped 已并入 stats.events_dropped：原字段写而不读，属"如实上报"空转 —— 2026-12-20） */
    uint64_t        ev_next_seq;   /* 单调事件序号 */
    /* --- R-b：提交点 → 日志桥（装配层注册；**未注册 = 零行为变化**）-------------------
     * 只对 `stfs_meta_edit_commit()` 生效：在阶段 C（写新对象）之后、提交点（阶段 D）
     * 之前调用一次；返回非 OK 则**不落提交点**（与"屏障失败不落提交点"同一条纪律：
     * 日志先于提交点，崩在中间只留不可见条目）。 */
    stfs_meta_journal_hook_t journal_hook;
    void            *journal_hook_user;
    uint32_t         reserved5;
    uint32_t        reserved6;
    /* --- 字节范围锁表（API v1.9.0 的 `file_lock` / `file_unlock`）---------------------
     * **内存态、不落盘**：平台惯例（POSIX fcntl / Windows `LockFile`）是"持有者消失即释放、
     * 重挂载从空表开始" ⇒ 放进盘上格式只会在崩溃后复活一堆没有持有者的锁（比丢锁更坏）。
     *
     * 为什么内嵌定长数组而不是像 `handle_slots` 那样让调用方给指针：
     *   锁是"卷的运行时状态"，不是调用方的策略面；让调用方给缓冲会把"本卷能不能加锁"
     *   变成又一个接线项，而默认不接线的形态正好是**静默无锁**（最坏的一种"看起来支持"）。
     *   代价（如实）：每个卷上下文 +64 槽；容量边界见 `STFS_META_LOCK_SLOTS`。
     *
     * 加性字段：与其余加性字段同一前提 —— 调用方给的上下文必须**先清零**（0 = 空表 = 默认）。
     * 挂载时本层清表（`stfs_meta_volume_open` 调用 `stfs_meta_locks_reset`）。 */
    stfs_meta_lock_slot_t locks[STFS_META_LOCK_SLOTS];
    /* 锁表的**只观测**计数（v1.31.1；`lock_diag` 的唯一来源，纯观测、不参与任何判定）。
     * 与锁表同寿命：挂载期累计、`stfs_meta_locks_reset` 清零。 */
    uint32_t lock_conflict_n;      /* 读/写被锁挡下的次数（-84） */
    uint32_t lock_would_block_n;   /* `STFS_LOCK_WAIT` 被诚实拒绝的次数（-83） */
    uint32_t lock_not_locked_n;    /* 释放不存在的锁的次数（-48） */
    uint32_t lock_peak;            /* 历史峰值占用槽数（看清容量余量，不参与判定） */
    /* --- 配额（v1.9.0，尾部加性）：按责任主体的上限表 ------------------------------
     * 前提与其余加性字段一致：调用方给出的上下文必须**先清零**（0 = 空表）。
     * `quota_count` 是已用槽数：判定入口先看它 ⇒ 未设配额的卷零开销、逐字旧行为。 */
    stfs_meta_quota_entry_t quota[STFS_META_QUOTA_SLOTS];
    uint32_t                quota_count;
    uint32_t                quota_reserved0;
    /* --- 目录名内存索引表（task-35，尾部加性）：每卷自带，不再是 dir.c 的静态全局 -----
     * 用法与语义见上方 stfs_meta_dir_idx_slot_t 的注释与 dir.c 的目录名索引段。
     * 调用方给的上下文必须先清零（0 = 空表 = 默认）。 */
    stfs_meta_dir_idx_slot_t dir_idx[STFS_META_DIR_IDX_SLOTS];
    uint32_t                 dir_idx_rr;        /* 轮转游标（每卷独立；原来那份 static rr 也是全局的） */
    uint32_t                 dir_idx_reserved0;
    /* --- I7（2026-12-15，尾部加性）：USN 风格变更流（内存态；open 清零）------ */
    stfs_meta_usn_slot_t usn_ring[STFS_META_USN_RING];
    uint64_t             usn_next;        /* 下一个待分配的 USN（1 起） */
    uint64_t             usn_dropped;     /* 环满淘汰条数（可见降级） */
    uint64_t             usn_journal_id;  /* 本挂载的日志身份（非 0） */
    uint32_t             usn_head;        /* 最老一条的下标 */
    uint32_t             usn_count;       /* 当前有效条数 */
    /* --- F1.1b（task-164，尾部加性）：引用计数表的内存镜像 -----------------------
     * 开关 `refcount_on` 默认 0 = 关 ⇒ 本批与引入前**逐字相同**（不 stage、不落盘、不参与回收判据）。
     * 条目内存由调用方给（与主体表 `subject_rows` 同一条纪律：40 不做动态分配）；
     * 扩容走 `stfs_meta_refcount_rehome()`（人类 2026-12-15 裁定 Q3：允许破零分配惯例）。
     * 调用方给的 ctx 必须先清零（0 = 未启用 = 默认）。 */
    stfs_meta_refc_table_t   refcount;          /* 计数表（entries 指向 refcount_entries） */
    stfs_meta_refc_entry_t  *refcount_entries;  /* 条目内存（调用方给；NULL = 未启用） */
    uint32_t                 refcount_capacity; /* 条目容量 */
    uint32_t                 refcount_on;       /* 1 = 启用（开关；默认 0） */
    stfs_meta_refc_txn_t     refcount_txn;      /* 提交期 undo 事务 */
    uint32_t                 refcount_txn_active;
    uint32_t                 refcount_shard_count;   /* 当前盘上分片数（装载/提交后更新） */
    stfs_cluster_t           refcount_shard[STFS_META_REFCOUNT_DIRTY_MAX]; /* 各分片首簇 */
    uint32_t                 refcount_staged;  /* 本次提交排进的对象数（诊断） */
    uint32_t                 refcount_est_rows; /* 本次提交的条目**估算**（stage 定时算，fill 用来定长度） */
    /* --- task-190（件190，尾部加性）：子卷视图的**根回写** -------------------------
     * 闸门 = `STFS_META_OPEN_SUBVOL_WRITABLE`（meta.h，默认 0）。关着时下面四个字段
     * 恒为 0，提交路径一个分支都不进 ⇒ 对象数 / 提交点 / 屏障数与引入前逐字相同。
     *
     * `vol_root_cluster/clusters`：视图挂载会把 `ctx->ledger.subject_table_cluster`
     * 换成**子卷**的根（那是读面），而提交点里那一位必须仍是**主卷**的根 —— 否则
     * 一次子卷写就把整卷命名空间换成克隆的。故在视图路由**之前**记下主卷根，
     * 提交点写入时替换、写完立刻换回视图根（见 cow.c 的阶段 D / D3）。
     * `subvol_writeback` = 1 表示本次挂载是可写子卷视图（其余视图恒 0）。 */
    stfs_cluster_t           vol_root_cluster;
    uint32_t                 vol_root_clusters;
    uint32_t                 subvol_writeback;
    uint32_t                 subvol_wb_reserved0;
    /* --- task-210（尾部加性）：提交点组提交（默认关；见上方常量说明）。cg_on 启用 / cg_n 组宽 /
     * cg_ms 时间界 / cg_suspend 挂起 / cg_count 待落数 / cg_base_* 回滚基准 / cg_first_ns 组首时刻 /
     * cg_seq 组号 / cg_closes 已关组数（屏障次数读数面）/ cg_secondary_fail_n 副副本失败 / cg_rollbacks 回滚数。 */
    uint32_t cg_on; uint32_t cg_n; uint32_t cg_ms; uint32_t cg_suspend; uint32_t cg_count; uint32_t cg_base_ext_slot;
    uint64_t cg_base_mounted_seq; int64_t cg_first_ns; uint64_t cg_seq; uint64_t cg_closes;
    uint64_t cg_secondary_fail_n; uint64_t cg_rollbacks;
    stfs_meta_ledger_view_t  cg_base_ledger;
    stfs_meta_commit_group_item_t cg_items[STFS_META_COMMIT_GROUP_MAX];
    /* H-27：组内待执行旧簇退休任务（见 STFS_META_CG_REL_*）。cg_closing=1 时释放执行器直接释放
     * （不再入队）；cg_rel_overflow>0 表示任务表满：宁可泄漏也不提前释放（诊断/回归断言 0）。 */
    stfs_meta_cg_rel_t cg_rel[STFS_META_CG_REL_MAX];
    uint32_t cg_rel_n, cg_rel_overflow, cg_closing, cg_rel_reserved0;
    uint32_t create_umask, create_uid, create_gid, create_special, create_set, create_reserved0; /* ② 创建模板（内存态，不落盘） */
    /* 内容缓冲不另给：根索引/分片与主体表同一条惯例——借 obj_scratch 尾部
     * （subject.c 的 subj_root_content() 已把头部占去，引用计数接在它后面；
     *  提交期间对象读缓冲空闲）。见 refcount_store.c 的 refc_content()。 */
    /* ★C-root（2026-12-22）：每打开句柄（槽）的读元数据缓存（file.c 的 file_rd_cache_t 落在这里）。
     *   FILE_RD_CACHE_BYTES=73728 B × STFS_META_SLOT_MAX；内容格式归 file.c 私有，头只提供字节区。 */
    uint8_t file_rd_cache[STFS_META_SLOT_MAX * 270592u];
    /* F1（task-9 审计）：前 8 槽之外的 16 条元数据 LRU（无 256K dbuf）。
     *   file_rd_meta 每项 6024 B = file.c file_rd_meta_t（FILE_RD_META_BYTES）；
     *   owner/lru 与数据分开存，避免撑大前 8 槽的定长项。 */
    uint8_t file_rd_meta[16u * 6024u];
    uint64_t file_rd_meta_owner_gen[16u];
    uint32_t file_rd_meta_owner_slot[16u];
    uint32_t file_rd_meta_lru[16u];
    uint32_t file_rd_meta_clock;
    uint32_t file_rd_meta_pad;
    /* 2026-12-30（P0/F2）：单调不倒退的缓存世代号。提交成功/组入队/回滚/事务中止/批丢弃
     *   都 +1；读缓存键须同时含它，避免组回滚把 txn_id 退回后旧条目再次别名。 */
    uint64_t cache_epoch;
    /* 2026-12-30（R1/P4）：map-shard LRU 的世代号：只在回滚/中止/批丢弃/重挂载时前进，
     *   不随无关提交变化（并发拷贝的读/hash 缓存跨写提交存活；对象释放按簇范围显式失效）。 */
    uint64_t map_epoch;
    uint32_t map_clock;
    uint32_t map_pad;
    uint8_t file_map_cache[131072u];  /* file.c 的 file_map_cache_ent_t[64] 私有区 */
    uint8_t file_map_dir[12608u];     /* file.c 的 file_map_dir_chain_t[8] 逻辑块→分片目录缓存 */
    /* H-37（task-20）：txn_commit_inner 的改动集从**栈**（原帧 4880 B，edit 4568 B）移入 ctx。
     *   单卷同一时刻只有一笔提交在提交中（txn_edit_busy 重入守卫；嵌套调用如实返回
     *   TXN_CONFLICT，不覆盖在用的改动集）；生命周期覆盖
     *   txn_build_edit → stfs_meta_edit_commit → txn_absorb_edit → edit_release_mirror_new，
     *   外层返回前清零（不把暂存内容指针/镜像新簇带出一次提交）。 */
    stfs_meta_edit_t txn_edit;
    uint32_t txn_edit_busy;
    uint32_t txn_edit_pad;
    /* H-37（dir 深链）：rename / undelete / create / ensure_room / walk_entries / scope_flag_subtree
     *   的 4 KiB 目录载荷/目录表临时缓冲从**栈**移入 ctx（原帧 5384..5624 B / 3144 B / 2920 B）。
     *   同一 ctx 的写调用串行（lib_lock）且这些入口互不嵌套使用（rename/create 先调
     *   ensure_room 后才写自己的载荷；walk/scope 的调用者不再用本区），故共用一块。
     *   尾部再留 8×stfs_subject_t（320B）：rename 的 affected 输出数组（acc）用，避免与 dbuf 重叠。
     *   0 值初始化不依赖（每次使用前由调用方装载/写入）。 */
    uint8_t dir_scratch[STFS_META_DIR_CAP_BYTES + 8u * sizeof(stfs_subject_t)];
    /* ★2026-12-31（D2-(b)/task-33）：写后批量收纳触发面（默认关、纯内存、不改 pack 语义/布局）。
     *   every==0（默认）⇒ file_close 保持原「逐次关闭收纳」；
     *   every>0 ⇒ file_close 只累计合格关闭次数，满 every 次后调一次
     *   stfs_meta_pack_absorb_batch（全卷一次），随后 pending 归零。
     *   runs/members 为接线后累计观测（runs=触发次数，members=累计收纳成员数）。 */
    uint32_t pack_batch_every;
    uint32_t pack_batch_pending;
    uint32_t pack_batch_runs;
    uint32_t pack_batch_members;
    /* task-8 Phase2b：主体表 (kind,a,b)→row 哈希索引（尾部加性；零初始化 = 空/无效，
     * 首次查找懒构建；见上方 stfs_meta_subj_idx_t 注释）。 */
    stfs_meta_subj_idx_t subj_idx;
    /* task-8 Phase2c：DEAD 行池（惰性重建 + 增量维护）。旧实现在每笔 edit_apply_subjects
     *   预检时全表扫一遍找可复用 DEAD 行、并在结尾再全表扫一遍统计 dead 数（N=2486 时
     *   单次 create 两遍×约 1.25N 行）；现在只维护下表：dead_rows 为精确计数，dead_list
     *   存 DEAD 行下标（dead_pos[idx] = 位置+1）；超出行数上限时 dead_overflow=1 走慢路。 */
    uint16_t dead_list[STFS_META_SUBJ_DEAD_SLOTS];
    uint16_t dead_pos[STFS_META_SUBJ_DEAD_SLOTS];
    uint32_t dead_rows;
    uint32_t dead_list_n;
    uint32_t dead_cache_ok;
    uint32_t dead_overflow;
    /* task-8 Phase2c：脏分片提示（按改动行下标推导）。stage_chain 旧实现对全部分片重算 CRC
     *   找脏片（N=2486 时每次提交 ~455 KB 校验，是 create 残余 O(N) 主因）；现在行写入点调用
     *   stfs_meta_subject_dirty_note 记下分片号，stage_chain 只校验这些分片。提示不清空直到
     *   提交成功（chain_commit）；重载/回滚/失效时由 dirty_reset 置 ok=0 走一次全表校验。
     *   subj_dirty_flags：bit0 = overflow（脏片提示超过 8 个 ⇒ 退回全表校验并按旧口径报
     *   TXN_TOO_LARGE），bit1 = cache_ok（1 = 行镜像自上次提交/装载以来所有改动都已提示）。 */
    uint16_t subj_dirty[STFS_META_SUBJECT_DIRTY_MAX];
    uint32_t subj_dirty_n;
    uint32_t subj_dirty_flags;

    /* ★task-10（P1）：预测机与统一缓存（docs/PREDICTION-DESIGN-2026-12-30.md）。
     *   全部微架构状态、挂载清零、不落盘；默认关（STFS_PRED_ENABLE=0）。 */
    stfs_meta_pred_t pred;
} STFS_ALIGN8 stfs_meta_ctx_internal_t;
/* 包内取内部布局：公开类型指针 → 内部类型指针（布局由静态断言钉死）。 */
static inline stfs_meta_ctx_internal_t *stfs_meta_ctx_i(const stfs_meta_context_t *ctx)
{
    return (stfs_meta_ctx_internal_t *)(void *)ctx;
}

#ifndef STFS_META_NO_CTX_STATIC_ASSERT
#define STFS_META_CTX_PREFIX_ASSERT_(t, n, a) \
    STFS_STATIC_ASSERT(offsetof(stfs_meta_context_t, n) == offsetof(stfs_meta_ctx_internal_t, n), \
                       "ctx 前缀字段 " #n " 偏移与内部布局不一致");
STFS_META_CONTEXT_PREFIX_FIELDS(STFS_META_CTX_PREFIX_ASSERT_)
#undef STFS_META_CTX_PREFIX_ASSERT_
STFS_STATIC_ASSERT(sizeof(stfs_meta_context_t) == sizeof(stfs_meta_ctx_internal_t),
                   "ctx 公开尺寸与内部布局不一致（opaque 字节数漂了）");
STFS_STATIC_ASSERT(offsetof(stfs_meta_context_t, opaque) ==
                   offsetof(stfs_meta_ctx_internal_t, stage_stride),
                   "ctx 不透明区起点与内部尾部起点不一致");
STFS_STATIC_ASSERT(sizeof(stfs_meta_pred_t) <= 224u * 1024u, "pred budget (design §5.6)");
STFS_STATIC_ASSERT(offsetof(stfs_meta_context_t, opaque) + STFS_META_CONTEXT_OPAQUE_BYTES ==
                   sizeof(stfs_meta_ctx_internal_t),
                   "ctx 不透明区字节数必须恰好覆盖内部尾部（不能靠结构尾填充）");
STFS_STATIC_ASSERT(_Alignof(stfs_meta_context_t) == 8u, "ctx 对齐必须为 8");
#endif


#ifdef __cplusplus
extern "C" {
#endif

/** 上下文专属 LIFO 工作区。不得在公共入口 reset：关闭/收纳/撤出会嵌套调用。
 * 每个包装函数保存 work_used，返回后恢复；短缓冲在进入实现（任何副作用）前拒绝。 */
/** 分配一个持久唯一对象 ID（FILE/FOLDER_LOG 的 subject.a）：单调只增、不 wrap、不复用。
 * 计数器在 ledger ext（CRC 内），随创建同一次 ledger 提交原子落盘；耗尽 ⇒ NO_SPACE。 */
static inline stfs_status_t stfs_meta_obj_id_alloc(stfs_meta_context_t *ctx, uint64_t *out)
{
    if (ctx == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->ledger.next_obj_id < STFS_META_OBJ_ID_FIRST) {
        return STFS_ERR_CORRUPT;
    }
    if (ctx->ledger.next_obj_id == UINT64_MAX) {
        return STFS_ERR_NO_SPACE;   /* 耗尽：拒绝，不 wrap */
    }
    *out = ctx->ledger.next_obj_id++;
    return STFS_OK;
}

/** 段表归并（file.c）：按 first 升序的位置段原地合并物理紧邻段，返回合并后段数。 */
uint32_t stfs_meta_map_merge_adjacent(stfs_cluster_t *first, uint32_t *count, uint32_t nseg);

/*
 * ★ 2026-11-11 收窄：事件**入队**是包内挂点，不是对外契约 ⇒ 从 `meta.h` 移到这里。
 *
 * 收窄前谁在调（生产路径，符号名）：
 *   ① `stfs_meta_bad_sector_report`（`ledger.c`）—— 坏道登记成功 ⇒ 投 `BAD_SECTOR_MIGRATION_PENDING`；
 *   ② `stfs_meta_txn_commit` 的 UNCERTAIN 分支（`txn.c`）—— 投 `APPEND_UNCERTAIN_PENDING`；
 *   ③ （待落）safepath 补充工作 —— 投 `QUICK_RETRY_SUPPLEMENT_PENDING`。
 * 测试侧：`test/test_main.c` 的 `test_event_faces` 用它在**注入**两条事件（"拷贝不删除/全有或全无"那组用例）。
 *
 * 收窄后谁能调：**只有 40 包内**（`ledger.c`/`txn.c`/未来的 safepath 挂点）与**包内测试**（它们已 include 本头）。
 * 外部（50/60/70/80/驱动/工具）**不再能**入队 —— 它们只该 `event_drain`/`event_ack`。
 *
 * 判据（grep，可机械核）：`meta.h` 里不再出现 `stfs_meta_event_push`；
 *   若还有**生产**路径在调而没 include 本头 ⇒ 编译红（未声明）；
 *   ⚠️ 注意：**只有测试在调时编译不会红、语义却变了** —— 所以这条判据必须用 grep 核，不能只看编译。
 */
stfs_status_t stfs_meta_event_push(stfs_handle_t volume, const stfs_deferred_event_t *ev,
                                   stfs_seq_t *out_seq);
stfs_status_t stfs_meta_event_l4_drain(stfs_meta_context_t *ctx); /* 挂载期排空：L4→40 环（A3，2026-12-20）；失败只记 stats */
/* --- I7（2026-12-15）：USN 风格变更流（usn.c）—— 包内挂点，不对外 --- */
/** 挂载时清空变更流（内存态：每次挂载从空环起步；journal_id 随挂载换）。 */
void stfs_meta_usn_reset(stfs_meta_context_t *ctx);
/** 记一条变更（提交成功之后由各写操作调用；失败路径不得调用）。 */
void stfs_meta_usn_note(stfs_meta_context_t *ctx, uint32_t reason, uint64_t file_id,
                        uint64_t parent_id, const char *name, uint32_t name_len);


/**
 * ★ P1（2026-11-13，Lead 裁定 1）：**主体表里的这一行是不是"真目录"** —— 唯一实现。
 *
 * 为什么需要它（这就是 P1 的根因）：目录链化后，块 i>0 的"续建子项"主体是
 *   `{FOLDER_LOG, dir_a + STFS_META_DIR_EXT_SUBJECT_BASE, i}` —— 它的 **kind 与真目录完全相同**，
 *   只差 `a` 的高位（+2^62）与 `b`（块序号）。任何"扫主体表找目录"的地方若不排除它，
 *   就会拿**块主体**去当目录 `base` 调 `dir_chain_manifest` ⇒ `dir_chunk_subject()` 再叠加一次 2^62
 *   ⇒ 算出**不存在的主体** ⇒ `SUBJECT_UNKNOWN` ⇒ 被误判成"链中途断了 / CORRUPT"。
 *   （实测：`0x4000000000000001 + 0x4000000000000000 = 0x8000000000000001`，与 trace 逐位相符。）
 *
 * **只能有一份实现**：`dir_walk_entries` / `dir_recycle_walk` / `file_close` 的收纳枚举全部调它，
 *   否则"下次又漏一处"是必然的（本轮就是两处都漏）。
 * 判据：真目录的 `a` 是**对象 ID**，远小于 `STFS_META_DIR_EXT_SUBJECT_BASE`（2^62）。
 */

/* ==========================================================================
 * ★ 表面收窄（2026-11-13，Lead 批；FREEZE §S-1）：从公开头 `meta.h` 收回的 6 条
 * ==========================================================================
 * 依据（三条同时成立）：① **库外零真实消费者**（举证见 FREEZE §S-1：tools 命中全是注释，
 *   50/60/70/05/驱动/A0/B0/D0 均 0 命中）；② 不是删除而是**挪进本包内部头**，实现一行未改；
 *   ③ FREEZE 有"表面收窄"记录 ⇒ 不是破坏兼容，是把"可见性高于实际需要"的东西收回去。
 *
 * ⚠️ `stfs_meta_lease_query` **仍是公开面**（已登记 B 类，消费者=驱动）：租约对外只剩这一个入口，
 *   acquire/release 是挂载/卸载的内部动作。别以为"租约能力没了"。
 */
void stfs_meta_file_map_cache_on_free(stfs_meta_context_t *ctx, stfs_cluster_t first,
                                      uint32_t count);
void stfs_meta_file_map_cache_flush(stfs_meta_context_t *ctx);
uint64_t stfs_meta_object_release_all_deleted(stfs_handle_t volume, stfs_cluster_t obj_cluster,
                                              uint32_t obj_clusters, uint64_t file_id);

stfs_status_t stfs_meta_pack_absorb(stfs_handle_t volume, const stfs_subject_t *dir_subject,
                                    uint8_t *image, uint32_t image_bytes,
                                    uint32_t max_members, uint32_t *out_members);
/* D2-(b)：写后批量收纳触发面（显式调用；默认无调用方 ⇒ 行为不变）。
 * 一次扫描卷根+全部主体，逐个调 stfs_meta_pack_absorb；不改变 pack 语义（仍是同一收纳器），
 * 只是把「写完一批再收一次」从不可能变成可调用。 */
stfs_status_t stfs_meta_pack_absorb_batch(stfs_handle_t volume, uint8_t *image, uint32_t image_bytes,
                                          uint32_t max_members, uint32_t *out_members);
/* D2-(b)：写后批量收纳触发面配置（默认关；0=关回逐次关闭收纳并清 pending/计数器）。
 * every>0：关闭时不再逐次收纳，满 every 次合格关闭后触发一次全卷 batch（见 file_close）。
 * 只读卷配置 every>0 返回 READ_ONLY；配置只改内存，不改 pack 语义/布局、不落盘。 */
stfs_status_t stfs_meta_pack_batch_config(stfs_handle_t volume, uint32_t every);
/* 读取触发面配置与计数（诊断/测试用；任一输出指针可为 NULL）。 */
stfs_status_t stfs_meta_pack_batch_status(stfs_handle_t volume, uint32_t *out_every,
                                          uint32_t *out_pending, uint32_t *out_runs,
                                          uint32_t *out_members);

stfs_status_t stfs_meta_lease_acquire(stfs_meta_context_t *ctx,
                                      const uint8_t owner16[STFS_META_LEASE_OWNER_BYTES],
                                      uint64_t ttl_ms, uint64_t *out_epoch);

stfs_status_t stfs_meta_lease_release(stfs_meta_context_t *ctx);

/* --- 字节范围锁的**包内执行点**（v1.31.1 起；实现在 lock.c）--------------------------------
 * 为什么在内部头而不是公开头：这两个面只有 40 自己用（file.c 的读/写入口与关闭路径），
 *   「公开面只放有消费者的东西」——包外没人该直接调它们，它们不是 API，是语义的执行点。
 *   · `stfs_meta_file_lock_check`：读/写入口的**强制**检查（冲突 ⇒ `STFS_ERR_LOCK_CONFLICT`）；
 *   · `stfs_meta_lock_release_slot`：关句柄时释放该句柄持有的锁（返回释放条数，**仅取证**）。 */
stfs_status_t stfs_meta_file_lock_check(stfs_handle_t volume, stfs_handle_t file,
                                        uint64_t offset, uint64_t length, uint32_t is_write);
uint32_t stfs_meta_lock_release_slot(stfs_meta_context_t *ctx,
                                     const stfs_meta_handle_slot_t *slot);

stfs_status_t stfs_meta_object_free(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                    uint32_t clusters);

stfs_status_t stfs_meta_object_release_deleted(stfs_meta_context_t *ctx,
                                               stfs_cluster_t cluster, uint32_t clusters,
                                               uint64_t file_id, uint32_t *out_released);

static inline int stfs_meta_dir_row_is_directory(const stfs_meta_subject_entry_t *row)
{
    return (row != NULL &&
            row->subject.kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG &&
            row->obj_clusters != 0u &&
            row->subject.a < (uint64_t)STFS_META_DIR_EXT_SUBJECT_BASE) ? 1 : 0;
}

static inline void *stfs_meta_work_acquire(stfs_meta_context_t *ctx, uint32_t bytes)
{
    uint8_t *base;
    uint32_t pad, need;
    uint64_t off;

    if (ctx == NULL || ctx->stage_memory == NULL || bytes > STFS_META_WORK_BYTES) {
        return NULL;
    }
    off = (uint64_t)STFS_META_WORK_OFFSET(ctx->payload_bytes);
    if (off + STFS_META_WORK_BYTES > ctx->stage_bytes) {
        return NULL;
    }
    base = ctx->stage_memory + (size_t)off;
    pad = (uint32_t)((8u - ((uintptr_t)base & 7u)) & 7u);
    need = (bytes + 7u) & ~7u;
    if (stfs_meta_ctx_i(ctx)->work_used > STFS_META_WORK_BYTES - pad ||
        need > STFS_META_WORK_BYTES - pad - stfs_meta_ctx_i(ctx)->work_used) {
        return NULL;
    }
    base += pad + stfs_meta_ctx_i(ctx)->work_used;
    stfs_meta_ctx_i(ctx)->work_used += need;
    return base;
}

/* ==========================================================================
 * 1. 改动集（edit）：一次原子元数据变更的完整描述
 * ========================================================================== */

/** 关联主体模式。 */
#define STFS_META_SUBJ_NONE     0u /* 不触达任何主体（纯表改写） */
#define STFS_META_SUBJ_EXISTING 1u /* 主体已存在于表中：提交时世代 +1 */
#define STFS_META_SUBJ_NEW      2u /* 主体首次登记：提交时世代置 1 */

/** 对象内容来源：提交时从上下文镜像组装（镜像在"应用主体更新"之后才是终态）。 */
#define STFS_META_MIRROR_NONE     0u
#define STFS_META_MIRROR_SUBJECT  1u
#define STFS_META_MIRROR_SNAPSHOT 2u
#define STFS_META_MIRROR_SUBVOL   3u
/** C-46：主体表**分片链**的两个对象来源（根索引 / 数据分片）。 */
#define STFS_META_MIRROR_SUBJECT_ROOT  4u
#define STFS_META_MIRROR_SUBJECT_SHARD 5u
/** F1.1b：引用计数表的两个对象来源（根索引 / 数据分片；开关关时不产生）。 */
#define STFS_META_MIRROR_REFCOUNT_ROOT  6u
#define STFS_META_MIRROR_REFCOUNT_SHARD 7u



/**
 * 提交一个改动集：全包**唯一**的元数据落盘路径。
 *
 * 顺序（每一步的理由都写在这里，因为改错顺序就是破坏原子性）：
 *   A. 应用主体更新到**镜像**并预检（全做或全不做）；
 *   B. 组装镜像来源的对象内容（必须在 A 之后：主体表内容含刚递增的世代）；
 *   C. 写新对象（CoW 到新簇）——此刻没有任何指针指向它们，**不可见**；
 *      "主体 → 对象"的指针在镜像里已经换新，但**总账仍指向旧对象**；
 *   D. 写总账（**主总账 v1 是提交点**）——可见性在此翻转；
 *   E. 回收旧版本簇（有快照引用时只登记孤儿，交包 70 回收）。
 *
 * 失败语义：C 之前失败则**没有任何可见状态改变**（镜像改动由调用方回滚，
 * 例如事务的 abort）；D 的三类失败按 `10-公共约定` §4 纪律一分别回报，
 * 由调用方（txn.c）决定事务状态。
 */
stfs_status_t stfs_meta_edit_commit(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit,
                                    stfs_meta_commit_result_t *out);

/* ==========================================================================
 * task-157（2026-12-16）：**批**（batch）—— 多笔提交合成一次物理落盘
 * ==========================================================================
 *
 * 为什么要有它：`stfs_meta_edit_commit()` 每次提交都要重写主体表（根索引 + 脏分片）
 * 并写一次提交点（总账）。一次逻辑操作里若有多笔事务（典型形状：多成员文件逐成员
 * 更新同一个 FILE 主体），这份"表 + 提交点"会被重复写 N 次；写入耐久性默认开启后，
 * 每份重复还要各自配一次屏障，代价直接乘上 N。
 *
 * 批只推迟**共享的那一半**：用户对象仍按 CoW 立刻写到新簇（此刻没有任何指针指向
 * 它们 ⇒ 对外不可见），主体表镜像与提交点在 `stfs_meta_batch_end()` 时**只写一次**。
 * 批内的"可见"发生在内存镜像里（stage A/A3），所以批内后续的笔能读到前一笔——
 * 这是多成员写不被互相覆盖的前提，也是"批内可见、盘上不可见"这条边界的由来。
 *
 * 边界（谁能进批、谁必须立即提交）：见 `meta.h` 的 `stfs_meta_batch_begin` 注释。
 * 错误码全部沿用契约里**既有**的码（`STFS_ERR_BUSY` / `STFS_ERR_TXN_TOO_LARGE` /
 * `STFS_ERR_NOT_FOUND`），不新增 ABI。
 *
 * 状态是**静态登记表**（txn 的 txn→volume 登记表已于 2026-12-31 D3 随旧无卷事务形态退休删除；本批槽位表保留）：40 的
 * "零全局"指的是"句柄即 ctx 指针"，而"没有 open 卷就没有句柄"这一步必须有地方查。
 */
#define STFS_META_BATCH_SLOTS 2u          /* 历史同口径（txn 登记表已删）：少量卷 */
#define STFS_META_BATCH_MAX_OBJECTS 8u    /* 一批累积的用户对象上限（超出即 TXN_TOO_LARGE，不静默丢） */

/** 批内一个**已写就位**的用户对象（镜像里的指针已换新，尚未成为可见版本）。 */
typedef struct stfs_meta_batch_obj {
    stfs_meta_object_desc_t desc;
    stfs_cluster_t new_cluster;    /* 已写的新版本首簇（批结束时不再写一次） */
    uint32_t clusters;
    stfs_cluster_t old_cluster;    /* 被本版本取代的旧首簇（批结束时回收） */
    uint32_t old_clusters;
    stfs_subject_t subject;        /* 关联主体（仅用于统计/报告；批结束时不再当作"主体更新"） */
    uint32_t written;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_meta_batch_obj_t;

typedef struct stfs_meta_batch {
    stfs_meta_context_t *ctx;      /* NULL = 空闲槽 */
    uint32_t open;                 /* 1 = 已开始且未结束 */
    uint32_t id;                   /* 批号（进程内递增；0 表示从未开过） */
    uint32_t objects;              /* 已累积对象数 */
    uint32_t commits;              /* 批内已并入的提交笔数（判据 ③ 的读数） */
    uint32_t superseded;           /* 批内被后写覆盖、因而中间版本作废的笔数 */
    uint32_t sync;                 /* end 成功后的持久化要求（透传给设备屏障） */
    uint32_t reserved0;
    stfs_meta_batch_obj_t obj[STFS_META_BATCH_MAX_OBJECTS];
} STFS_ALIGN8 stfs_meta_batch_t;

/** 该卷当前开着的批（没有 ⇒ NULL）。 */
stfs_meta_batch_t *stfs_meta_batch_of(stfs_meta_context_t *ctx);
/**
 * 这笔改动是否**可推迟**（= 可以进批）。
 *
 * 只回答"形状上能不能"，不回答"批里还有没有位置"：后者由 deferred 路径自己
 * 如实返回 `TXN_TOO_LARGE`（容量不足与形状不符是两种事实，不能混成一个码）。
 */
uint32_t stfs_meta_batch_can_defer(stfs_meta_context_t *ctx, const stfs_meta_edit_t *edit);
/**
 * 批内的一笔提交：应用主体镜像 + 写用户对象，然后把它们记进批；
 * **不写**主体表 / 不写提交点 / 不下发屏障 / 不回收旧簇。
 *
 * 实现在 cow.c（要用 `edit_apply_subjects` / `edit_alloc_objects` 等静态原语）。
 * 返回 `STFS_OK` 时出参 `committed = 0`、`commit_seq = 0`：**尚未成为可见版本**，
 * 提交点在 `stfs_meta_batch_end()`。这不是"谎报失败"——批内的一笔本来就没有提交点。
 */
stfs_status_t stfs_meta_batch_defer_commit(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit,
                                           stfs_meta_commit_result_t *out);
/** 卷关闭时注销（未结束的批按 abort 处置：归还簇 + 镜像回到盘上）。 */
void stfs_meta_batch_detach(stfs_meta_context_t *ctx);
/** 批整体作废（批内任一笔记账失败时由 cow.c 调用：全有或全无，不保留前几笔）。 */
void stfs_meta_batch_abort_all(stfs_meta_context_t *ctx);
/*
 * ★ task-197（2026-12-16）：**批内释放守卫的读数面**。
 *
 * 判据（Lead 条件①）：批开着时不允许对盘上仍被引用的簇放手 —— 批内提交点还没落，
 * 盘上版本仍是「批开始前」的那个（判据 157-J1），它指着这些簇。守卫放在簇归还的
 * **唯一**入口 `cow.c::stfs_meta_object_release_deleted()`（不是散在各调用点）：
 * 批开着 ⇒ **零释放** + 本计数 +1（`STFS_META_BATCH_RELEASE_TRAP` 定义时直接炸）。
 *
 * 为什么是全局静态而不是 ctx 字段：批的登记表本身就是静态的（见 STFS_META_BATCH_SLOTS），
 * 而这个计数是「包内纪律有没有被破坏」的诊断量，不进公开上下文布局（零字节代价、零 ABI）。
 */
void stfs_meta_batch_note_release_violation(void);
uint32_t stfs_meta_batch_release_violation_n(void);
/** 仅测试用：把守卫计数清零（用例要读增量而不是历史）。 */
void stfs_meta_batch_release_violation_reset(void);

/* task-210（2026-12-16）：提交点组提交的包内入口（默认关：关着/无待落组 ⇒ 立刻返回、零设备 I/O）。 */
/** 覆盖本卷组宽/边界（包内测试用；n 夹到 [1,8]；ms=0 不看时间；有 pending ⇒ BUSY）。 */
stfs_status_t stfs_meta_commit_group_config(stfs_handle_t volume, uint32_t n, uint32_t ms);
uint32_t stfs_meta_commit_group_pending(const stfs_handle_t volume);   /* 当前待落提交点数（读数面） */
/** 显式收口点：组屏障 → D(1..k) → E(1..k)；失败 ⇒ 整组回滚（返回原始错误码）。 */
stfs_status_t stfs_meta_commit_group_close(stfs_handle_t volume);
stfs_status_t stfs_meta_commit_group_close_ctx(stfs_meta_context_t *ctx);   /* 已有 ctx 的包内形态 */
stfs_status_t stfs_meta_read_retire_ctx(stfs_meta_context_t *ctx);            /* W1B：读前 retire 待落提交组 */
/* 内部无 guard 实现体（写路径内部调用；公共入口带 retire guard） */
stfs_status_t dir_find_subject_any_core(stfs_handle_t volume, const stfs_subject_t *target,
                                        stfs_subject_t *out_parent, uint32_t *out_attrs_slot);
stfs_status_t stfs_meta_root_attr_get_core(stfs_handle_t volume, stfs_meta_attr_v2_t *out);
stfs_status_t stfs_meta_attr_v2_get_core(stfs_handle_t volume, stfs_handle_t handle,
                                         stfs_meta_attr_v2_t *out);
stfs_status_t stfs_meta_attr_blob_get_core(stfs_handle_t volume, stfs_handle_t handle, uint32_t which,
                                           uint8_t *buf, uint32_t cap, uint32_t *out_len);
stfs_status_t stfs_meta_subject_read_core(stfs_handle_t volume, const stfs_subject_t *subject,
                                          uint8_t *out, uint32_t cap, uint32_t *out_len,
                                          stfs_gen_t *out_gen);
void stfs_meta_commit_group_suspend(stfs_meta_context_t *ctx, uint32_t on);  /* 1=本次提交强制走同步 D/E */
/* H-27：组内旧簇退休任务队列（cow.c 实现；file.c 写路径入队，cow_cg_close 统一执行）。 */
uint32_t stfs_meta_cg_pending(const stfs_meta_context_t *ctx);
stfs_status_t stfs_meta_cg_rel_push(stfs_meta_context_t *ctx, uint32_t kind,
                                    uint64_t a, uint64_t b, uint64_t c, uint64_t d);
void stfs_meta_cg_release_exec(stfs_meta_context_t *ctx, const stfs_meta_cg_rel_t *r);
/* H-27：破坏性/多提交/无界链路径强制同步 D/E（置 suspend 并先关已有 pending 组）；成对调用。 */
stfs_status_t stfs_meta_cg_force_sync_begin(stfs_meta_context_t *ctx, uint32_t *saved_suspend);
void stfs_meta_cg_force_sync_end(stfs_meta_context_t *ctx, uint32_t saved_suspend);
/* H-27/H-33：提交前容量预检（cow.c 唯一实现；est_tasks 会超表则先关旧组并 suspend 本次同步）。 */
stfs_status_t stfs_meta_cg_precommit(stfs_meta_context_t *ctx, uint32_t est_tasks,
                                     uint32_t *saved_suspend, uint32_t *forced);
void stfs_meta_cg_precommit_end(stfs_meta_context_t *ctx, uint32_t saved_suspend, uint32_t forced);
/* H-33（create 路径 UNDO）：创建提交已成功且落在 pending 组时，登记新继承的 SD/XATTR blob 供回滚归还。 */
void stfs_meta_create_cg_undo_blobs(stfs_meta_context_t *ctx, const stfs_meta_create_ctx_t *c);

/* ==========================================================================
 * F1.1b（task-164）：引用计数表的接线面（refcount_store.c）
 * ==========================================================================
 *
 * 三层分工（改任何一层之前先看这里）：
 *   · refcount.c      —— 纯数据结构（计数语义 / 事务 / 扩容）；不碰盘、不碰 ctx。
 *   · refcount_store.c —— 盘上形态（根索引 + 分片）、挂载装载与重建、提交期 stage/fill。
 *   · cow.c/ledger.c  —— 接线点（提交路径的 retain/release、挂载顺序、回收判据）。
 *
 * 开关：`refcount_on` 默认 0。关的时候以下**全部**是 0 行为：不 stage 对象、不写盘、
 * 不改变任何回收判据 ⇒ 与引入前逐字相同（既有 4380 项检查的对照就是这条纪律的证据）。
 */

/** 启用引用计数（调用方给条目内存；容量为 0 或 entries 为 NULL ⇒ 视作未启用）。 */
stfs_status_t stfs_meta_refcount_enable(stfs_meta_context_t *ctx,
                                        stfs_meta_refc_entry_t *entries, uint32_t capacity);
/** 关闭。已落盘的表**不删**（下一个开着的会话仍能读它）。 */
void stfs_meta_refcount_disable(stfs_meta_context_t *ctx);
/** 开关状态（0 = 关）。 */
uint32_t stfs_meta_refcount_enabled(const stfs_meta_context_t *ctx);
/**
 * 动态扩容（Q3）：把条目内存换到更大的缓冲并把现有条目搬过去。全有或全无。
 * 与 `stfs_meta_refc_rehome()` 的分工：本函数负责 ctx 的簿记（容量/指针），搬运归那一层。
 */
stfs_status_t stfs_meta_refcount_rehome(stfs_meta_context_t *ctx,
                                        stfs_meta_refc_entry_t *entries, uint32_t capacity);
/**
 * 挂载期总入口：给内存 → 启用 → 装载 → （表缺失/损坏时）按对象图重建。
 * 调用点在 open 成功之后（open 的选项结构里没有"条目内存"字段；接线计划见 README）。
 */
stfs_status_t stfs_meta_refcount_attach(stfs_meta_context_t *ctx,
                                        stfs_meta_refc_entry_t *entries, uint32_t capacity);
/** 挂载期：按总账扩展的指针把表读进内存（没有表 ⇒ 空表 + OK）。 */
stfs_status_t stfs_meta_refcount_load(stfs_meta_context_t *ctx);
/**
 * 挂载期：从盘上对象图**重建**计数（与 `stfs_meta_alloc_walk_used` 同一遍历）。
 * 什么时候该重建：表指针为 0（旧卷/首次），或装载失败（表损坏）⇒ 重建后如实把表标脏，
 * 由下一次提交写回。重建是**唯一真值来源**：崩溃只会漏释放（泄漏），不会错误释放。
 */
stfs_status_t stfs_meta_refcount_rebuild(stfs_meta_context_t *ctx);
/** 提交期 A1b：把根索引 + 分片对象排进改动集（返回排进去的对象数，0 = 无需改）。 */
stfs_status_t stfs_meta_refcount_stage(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit,
                                       uint32_t *out_staged);
/** 物化一个引用计数 mirror 对象（根索引/分片）。stage B 与 fill 都调它（见实现注释）。 */
/** 物化一个引用计数 mirror 对象（根索引/分片）：stage B 与 fill 共用（长度只由 est 决定）。 */
stfs_status_t stfs_meta_refcount_build_mirror(stfs_meta_context_t *ctx,
                                              stfs_meta_edit_object_t *o,
                                              const stfs_meta_edit_t *edit);
/** 提交期 B3：把本次提交新分配的对象 extent retain 进表，并把表序列化进已分配的对象。 */
stfs_status_t stfs_meta_refcount_fill(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit);
/** 提交失败：撤销本次提交的全部计数改动（不释放任何簇）。 */
stfs_status_t stfs_meta_refcount_commit_abort(stfs_meta_context_t *ctx);
/** 提交点已过：结束 undo 事务（计数改动成为新状态）。 */
stfs_status_t stfs_meta_refcount_commit_end(stfs_meta_context_t *ctx,
                                            const stfs_meta_edit_t *edit);
/** 一条入边：retain（refs+1）。开关关 ⇒ STFS_OK 且不做任何事。 */
stfs_status_t stfs_meta_refcount_retain_edge(stfs_meta_context_t *ctx, stfs_cluster_t first,
                                             uint32_t clusters);
/**
 * 一条入边：release（refs-1）。*out_refs 回填剩余引用数；
 * 归 0 表示"提交点之后可以回收"——**调用方必须自己判 0 再放簇**（本层不放）。
 */
stfs_status_t stfs_meta_refcount_release_edge(stfs_meta_context_t *ctx, stfs_cluster_t first,
                                              uint32_t clusters, uint32_t *out_refs);
/* 冻结视图的逐 extent 边回调（retain/release 各用一次）；见 ledger.c 该函数头注释。 */
typedef stfs_status_t (*stfs_meta_refcount_edge_fn)(void *cookie, stfs_cluster_t first,
                                                    uint32_t count);
stfs_status_t stfs_meta_refcount_walk_root(stfs_meta_context_t *ctx, stfs_cluster_t root,
                                           uint32_t clusters, stfs_meta_refcount_edge_fn fn,
                                           void *cookie, uint32_t *out_extents);
/** 冻结视图整棵：retain 全部边（建快照/建 COW 克隆）——开关关时零行为。 */
stfs_status_t stfs_meta_refcount_retain_root(stfs_meta_context_t *ctx, stfs_cluster_t root,
                                             uint32_t clusters);
/** 冻结视图整棵：release 全部边，归 0 的才真回收（销毁快照/克隆）。 */
stfs_status_t stfs_meta_refcount_release_root(stfs_meta_context_t *ctx, stfs_cluster_t root,
                                              uint32_t clusters);
/** 诊断读数：活条目数 / 覆盖簇数（判据 ①④ 的读数面）。 */
uint32_t stfs_meta_refcount_live_count(const stfs_meta_context_t *ctx);
uint64_t stfs_meta_refcount_live_clusters(const stfs_meta_context_t *ctx);
/** 表的不变量自检（挂载重建后、提交前各跑一次）。 */
stfs_status_t stfs_meta_refcount_check(const stfs_meta_context_t *ctx);

stfs_status_t stfs_meta_used_bitmap_write(stfs_meta_context_t *ctx);   /* v5/task-226 读点外的写点：volume_close 干净卸载算位图→写对象→提交指针→回收旧对象（开关/读侧见 meta.h） */

/* ==========================================================================
 * 2. 对象与 CoW（cow.c）
 * ========================================================================== */

/**
 * 组装对象内容缓冲：写头（含 CRC32C）+ 拷载荷 + 尾部零填充到整簇。
 * @param content_bytes 调用方缓冲容量（≥ clusters × payload_bytes）
 */
stfs_status_t stfs_meta_object_build(const stfs_meta_object_desc_t *desc,
                                     const uint8_t *payload, uint32_t payload_len,
                                     uint8_t *content, uint32_t content_bytes,
                                     uint32_t payload_bytes, uint32_t *out_clusters);
/** 把已备好的内容按簇落盘（每簇由包 30 封簇头 CRC32C）。 */
stfs_status_t stfs_meta_object_write_prepared(stfs_meta_context_t *ctx,
                                              stfs_cluster_t cluster, uint32_t clusters,
                                              const uint8_t *content);
/** 对象头校验（魔数/版本/尺寸/长度/CRC32C 与期望类型）。 */
stfs_status_t stfs_meta_object_head_check(const stfs_meta_object_head_t *head,
                                          uint32_t expected_kind,
                                          uint32_t payload_bytes);
/** 表容器头校验（魔数/版本/容量/类型/载荷长度逐项相符）。 */
stfs_status_t stfs_meta_table_head_check(const stfs_meta_table_head_t *head,
                                         uint32_t expected_kind, uint32_t entry_bytes,
                                         uint32_t expected_capacity,
                                         uint32_t payload_len);
/**
 * 上式的**魔数参数化核**（B2 步骤 2 · 小步 ①）：判据逐字不变，只是魔数由调用方给。
 *
 * 为什么这样做：pack 成员表容器头（`STFS_META_PACK_MAGIC`）与元数据表容器头
 * `STFS_META_TABLE_MAGIC` **形制完全相同**（同一 48 B、同一 `struct_size`/`version`/
 * `reserved0`/`capacity` 纪律），差别只在魔数。抽核 ⇒ **一条判据、一处实现**，
 * pack 侧不复制任何校验（判据只增不减：旧函数委托本核，行为逐字不变）。
 */
stfs_status_t stfs_meta_table_head_check_magic(const stfs_meta_table_head_t *head,
                                               uint64_t expected_magic, uint32_t expected_kind,
                                               uint32_t entry_bytes,
                                               uint32_t expected_capacity,
                                               uint32_t payload_len);

/* ==========================================================================
 * 3. 分配与回收
 * ========================================================================== */

/** 写路径闸门：只读挂载 / 宿主声明写保护。 */
stfs_status_t stfs_meta_write_allowed(const stfs_meta_context_t *ctx);
/** 经"紧急保留闸门（INV-8）→宿主分配回调"取一段连续簇。 */
stfs_status_t stfs_meta_alloc_clusters(stfs_meta_context_t *ctx, uint32_t clusters,
                                       uint32_t purpose, stfs_cluster_t *out_cluster);
/** 同上，但带**主体**（放置偏好的查表键；0 = 卷级）：查得到偏好且宿主有
 *  `alloc_clusters_near` 时先走近放置通道，未采纳/无通道则退回旧通道（照样发得出去）。 */
stfs_status_t stfs_meta_alloc_clusters_for(stfs_meta_context_t *ctx, uint64_t subject_id,
                                          uint32_t clusters, uint32_t purpose,
                                          stfs_cluster_t *out_cluster);
/** 当前时间（纳秒）；宿主未提供时钟时返回 0（不猜）。 */
int64_t stfs_meta_now_ns(const stfs_meta_context_t *ctx);
/** 是否存在活跃快照（决定旧版本簇能否立即回收：引用计数归包 70，本层不猜）。 */
uint32_t stfs_meta_has_snapshots(const stfs_meta_context_t *ctx);

/* ==========================================================================
 * 4. 元数据表
 * ========================================================================== */

/** 从总账指针装载三张表到上下文镜像；指针为 0 视为"尚未建立"。 */
stfs_status_t stfs_meta_tables_load(stfs_meta_context_t *ctx);

/** B4-②：游标遍历含回收站条目（只跳空洞）；out_off = 条目在视图内的偏移。 */
stfs_status_t stfs_meta_dirview_next_raw(const stfs_meta_dirview_t *v, uint32_t *cursor,
                                         stfs_meta_dirent_t *out, uint32_t *out_off);

/**
 * B4-①：把**读面**（主体表根）切到快照 / 子卷冻结的根对象上（挂载期调用一次）。
 *
 * 入参二选一（都非 0 ⇒ INVALID_ARG）：`snap != 0` 走快照表，`subvol != 0` 走子卷表。
 * 语义：改 `ctx->ledger.subject_table_cluster/clusters` 后**重载主体表链**，
 * 于是后续一切名字解析/内容读取都落在那份冻结的元数据上（CoW 保证旧簇仍有效）。
 * 挂载标志由调用方设置成**只读**——视图挂载不写（见 `ledger.c` 6a 的长注释）。
 * 失败码：`NOT_FOUND`（id 不存在/未激活）、`RECOVERY_REQUIRED`（冻结的根缺失）、
 * `NOT_SUPPORTED`（根簇号超出总账视图的 u32 表达域）、`INVALID_ARG`（两个都给）。
 */
stfs_status_t stfs_meta_mount_view_route(stfs_meta_context_t *ctx,
                                         stfs_snapshot_id_t snap,
                                         stfs_subvol_id_t subvol);
/** 建立三张空表（空卷首次读写挂载；整卷结构变更，递增 VOLUME 世代）。 */
stfs_status_t stfs_meta_tables_create(stfs_meta_context_t *ctx,
                                      stfs_meta_commit_result_t *out);

/** 主体表：按主体查条目下标（不存在返回 STFS_ERR_SUBJECT_UNKNOWN）。
 *  task-8 Phase2b：优先走 (kind,a,b)→row 哈希索引（完整索引下未命中 O(1) 直答）；
 *  索引不可用/超过 STFS_META_SUBJ_IDX_ROWS 时退回线性扫（仍正确）。 */
stfs_status_t stfs_meta_subject_index(const stfs_meta_context_t *ctx,
                                      const stfs_subject_t *subject,
                                      uint32_t *out_index);
/** 主体表哈希索引：批量改行（装载/回滚/批丢弃/视图切根）后整表作废，下一次查找懒重建。 */
void stfs_meta_subject_index_invalidate(stfs_meta_context_t *ctx);
/** 主体表哈希索引增量维护：新行/复用行分配了键（仅在索引有效时更新；失败/越界则作废自愈）。 */
void stfs_meta_subject_index_note_add(stfs_meta_context_t *ctx,
                                      const stfs_subject_t *subject,
                                      uint32_t row_index);
/** 主体表哈希索引增量维护：复用 DEAD 行前移除旧键（未找到则作废自愈）。 */
void stfs_meta_subject_index_note_remove(stfs_meta_context_t *ctx,
                                         const stfs_subject_t *subject,
                                         uint32_t row_index);

/* --- C-46：主体表分片链（subject.c 实现；cow.c 的提交路径共用）-------------------
 * 盘上 = 根索引对象（分片首簇数组）+ 每片 1 簇的数据分片；内存 = 调用方给的行镜像
 * + 调用方给的分片索引。一次提交只重写"脏分片 + 根索引"。
 */
/** 挂接行镜像与分片索引内存（未提供时取暂存区主体槽）；设置 rows_capacity。 */
stfs_status_t stfs_meta_subject_mirror_attach(stfs_meta_context_t *ctx);
/** 每片行数（按簇载荷推导：4 KiB 簇 ⇒ 33 行）。 */
uint32_t stfs_meta_subject_rows_per_shard(const stfs_meta_context_t *ctx);
/** 按当前总行数推导分片数（`ceil(rows / 每片行数)`）。 */
uint32_t stfs_meta_subject_shard_count_of(const stfs_meta_context_t *ctx, uint32_t rows);
/** 从盘上根索引（或 v1 单对象整表）装载行到镜像。 */
stfs_status_t stfs_meta_subject_chain_load(stfs_meta_context_t *ctx);

/** ★2026-12-02（性能开关，C3）：目录枚举是否退回"每页走整链"的旧路径。
 *  0 = 新路径（默认，分页 O(1)）；1 = 旧路径（逐字旧行为，用于回退证明与对拍）。 */
void stfs_meta_dir_enum_set_legacy(int on);

/**
 * ★2026-12-15（判据③a · task-67 A，C3 可关）：纯追加快路把旧末块的「写新字节 + 改 used」
 * 合成**一次**整簇写（`file_append_fast_impl` 步骤 ③/④）。
 *   0 = 关（**默认**，逐字旧行为：两次簇内范围写 = 2 次 RMW 读 + 2 次整簇写/批）；
 *   1 = 开（`io_scratch` ≥ payload_bytes 时：整载荷读回旧簇 → 改块头 + 填字节 →
 *       len == payload_bytes 整簇快路写；闸门不成立时仍走旧两写）。
 * 只在包内（测试与内部）使用 ⇒ 按 header_surface 的 C 类规则放包内头、公开面一字不动。
 * 实测/论证见 `docs/CRITERIA-3a-AUDIT-2026-12-08.md` §4 #2 与 `docs/CRITERIA-3a-TASK67-2026-12-15.md`。
 */
void stfs_meta_append_tail_merge_set(int on);

/* ★2026-12-03：链长缓存"结转"——链长没变（条目写入）时把已校验长度按当前写计数重新盖章。
 * 见 dir.c 的实现注释；没有有效条目时什么都不做。 */
void stfs_meta_dir_chain_cache_carry(stfs_meta_context_t *ctx, const stfs_subject_t *base);

/* H-44 P1-2：清扫 DEAD 行的 dst 回收暂存（清 dst 提交成功后才还簇）；挂载/重试/渗透入口调用。 */
stfs_status_t stfs_meta_dead_stash_reclaim(stfs_meta_context_t *ctx);

/* ==========================================================================
 * ★2026-12-03：目录名内存索引（dir.c 实现；**只在包内**，不进公开头）
 * ==========================================================================
 * 为什么放这里而不放 meta.h：meta.h 是**公开面**，门禁 header_surface 把
 *   "公开头新增导出名"当判据 C 处理。本索引的消费者**全部在 40 包内**
 *   （dir.c / file.c / 40 自己的测试），没有跨包调用者 ⇒ 只登记在包内头，
 *   公开面一字不动（否则门禁 header_surface 会红）。
 *
 * 语义（与设计稿 §3 一致，实现细节见 dir.c 的注释）：
 *   · set(on)：C3 开关。0（默认先关）= 不建表、不查表 ⇒ 行为逐字等于引入前；
 *   · invalidate(ctx, dir)：**该目录**内容已变，在**提交成功之后**调用；
 *     只清标志，不释放内存（内存是静态的，留给下次重建）；
 *   · flush(ctx)：本上下文**全部**目录索引作废（批量改动 / 收尾用）。
 */
/** 默认档（C3 的唯一事实源）：1 = 开、0 = 关。改这一处即可整体切换默认行为。
 *  ★ 2026-12-03 收口：影子对照（0 处不一致）与 6 条变异负对照（全红）都通过之后，这里取 1
 *    —— 索引**默认开**。关掉只需把本行改成 0（格式/行为回退到引入前，无残留状态）。 */
#ifndef STFS_DIR_IDX_DEFAULT
#define STFS_DIR_IDX_DEFAULT 1
#endif

void stfs_meta_dir_index_set(int on);
/** ★第二条查找线（(主体, 属性槽)）的独立开关（C3）：0 = 只走全链扫描（逐字旧行为）。
 *  默认档由 STFS_DIR_SUBJ_IDX_DEFAULT 一处决定；两条线分开拨是刻意的——它们的
 *  收益/风险不对等（名字线覆盖创建/查找，属性线覆盖 stat/属性读写），读数也要分开量。 */
#ifndef STFS_DIR_SUBJ_IDX_DEFAULT
#define STFS_DIR_SUBJ_IDX_DEFAULT 1
#endif
void stfs_meta_dir_subj_index_set(int on);
/** 测试/容量实验用：把每目录行数上限改成 rows（0 = 一律不建索引）。
 *  生产路径不调用它；存在的理由是设计 §9.4 要求"容量给 0 / 给 1 ⇒ 不建、仍走扫描"可判。
 *  它只影响**之后**新建的表（已建的表要在失效后才按新上限重建）。 */
void stfs_meta_dir_index_set_capacity(uint32_t rows);
void stfs_meta_dir_index_invalidate(stfs_meta_context_t *ctx, const stfs_subject_t *dir);
/** 维护（不是失效）：该目录**刚成功插入一条活条目** ⇒ 把这一行追加进表（表无效时什么都不做；
 *  装不下/偏移超界时自己作废，绝不追加半个表）。**必须在提交成功之后调用。** */
void stfs_meta_dir_index_note_remove(stfs_meta_context_t *ctx, const stfs_subject_t *dir,
                                     uint32_t subject_a, uint32_t attrs_slot);
void stfs_meta_dir_index_note_insert(stfs_meta_context_t *ctx, const stfs_subject_t *dir,
                                  uint32_t name_hash, uint32_t subject_a, uint32_t chunk,
                                  uint32_t off, uint32_t attrs_slot);
void stfs_meta_dir_index_flush(stfs_meta_context_t *ctx);
/* task-8 Phase2c：DEAD 行池维护（subject.c 唯一实现；状态改 DEAD/复活处成对调用）。 */
void stfs_meta_subject_dead_notify(stfs_meta_context_t *ctx, uint32_t row_index);
void stfs_meta_subject_dead_retire(stfs_meta_context_t *ctx, uint32_t row_index);
void stfs_meta_subject_dead_reset(stfs_meta_context_t *ctx);
void stfs_meta_subject_dead_sync(stfs_meta_context_t *ctx);
/* task-8 Phase2c：脏分片提示（行写入点调用 dirty_note；提交成功/装载后 dirty_commit_ok）。 */
#define STFS_META_SUBJ_DIRTY_F_OVERFLOW 1u
#define STFS_META_SUBJ_DIRTY_F_OK       2u
void stfs_meta_subject_dirty_reset(stfs_meta_context_t *ctx);
void stfs_meta_subject_dirty_note(stfs_meta_context_t *ctx, uint32_t row_index);
/** 把当前镜像的**脏分片**排进改动集（阶段 A 之后、分配之前调用）。 */
stfs_status_t stfs_meta_subject_stage_chain(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit);
/**
 * 在"换指针"之后把每个脏分片的内容物化到对象内容缓冲。
 * 必须在 `edit_swap_subject_pointers`（cow.c 阶段 A3）之后、阶段 B 之前调用，
 * 否则分片行里的 `obj_cluster` 是过期值（新建主体为 0）。见 t13-rootcause.md。
 */
stfs_status_t stfs_meta_subject_rematerialize(stfs_meta_context_t *ctx,
                                              const stfs_meta_edit_t *edit);
/** 提交成功后把新分片簇号写回内存索引（失败不调用）。 */
void stfs_meta_subject_chain_commit(stfs_meta_context_t *ctx, const stfs_meta_edit_t *edit);
/** 把主体表的当前镜像排进改动集（CoW 写成一个新对象）。 */
stfs_status_t stfs_meta_subject_table_stage(stfs_meta_context_t *ctx,
                                            stfs_meta_edit_t *edit);
/** 快照表 / 子卷表同上。 */
stfs_status_t stfs_meta_snapshot_table_stage(stfs_meta_context_t *ctx,
                                             stfs_meta_edit_t *edit);
stfs_status_t stfs_meta_subvol_table_stage(stfs_meta_context_t *ctx,
                                           stfs_meta_edit_t *edit);
/** 总账字段增量的初始化（从当前视图取值，供改动集在此基础上改）。 */
void stfs_meta_ledger_edit_from_view(const stfs_meta_ledger_view_t *view,
                                     stfs_meta_ledger_commit_t *out);

/** 事务范围 → 允许的主体种类位图（`1u << stfs_subject_kind_t`）。 */
uint32_t stfs_meta_scope_kinds(uint32_t scope);

/* --- 名字闸门（件187，2026-12-16）：**规则实现**在 `ledger.c`，策略面**已公开** --------
 *
 * 2026-12-16 第二笔（Lead 派单）：策略结构 / 原因码 / `_ex` 入口从本头**搬进 `meta.h`** ——
 *   因为 Windows 适配层（A0 的 `path_win.c`）与驱动都要问「这个名字合不合法」，
 *   而规则只能有一份（「保留设备名/非法字符只有一张表」）。
 * 本头只留**包内**那个薄包装 `stfs_meta_check_name`：六处建名入口（file/dir/snapshot/subvol）
 *   调的就是它，调用点零改动。
 */
stfs_status_t stfs_meta_check_name(const char *name, uint32_t max_bytes);

/* ==========================================================================
 * 5. 可见性边界（提交前不可见）的单一实现
 * ========================================================================== */

/**
 * 判定"某主体的当前可见版本"。
 *
 * 可见性边界是**提交**：未提交的暂存内容不在任何可读路径上（它们只存在于
 * `ctx->stage_memory`，且没有任何镜像/指针引用），因此"读到旧版本"是默认行为，
 * 不需要额外加锁或快照隔离。本函数把这条语义集中在一处，避免各读路径各自解释。
 */
stfs_status_t stfs_meta_subject_visible_ref(const stfs_meta_context_t *ctx,
                                            const stfs_subject_t *subject,
                                            stfs_cluster_t *out_cluster,
                                            uint32_t *out_clusters,
                                            stfs_gen_t *out_gen);
/**
 * ★ R9：写「file_id → 目录项」反向指针的**唯一实现**（建文件/改名/移动共用）。
 * 只写主体表行；提交由调用方所在的同一次事务负责。
 */
void stfs_meta_subject_reverse_ptr_set(stfs_meta_context_t *ctx, const stfs_subject_t *subject,
                                       uint32_t parent_folder_id, uint32_t attrs_slot);

/* ==========================================================================
 * 6. 镜像里"下一个可用条目下标"与容量检查（快照表 / 子卷表共用）
 * ========================================================================== */

/** 在表里找未使用条目（capacity 满返回 -1）。 */
int32_t stfs_meta_table_free_slot_snapshot(const stfs_meta_context_t *ctx);
int32_t stfs_meta_table_free_slot_subvol(const stfs_meta_context_t *ctx);
/** 按 ID 找条目（找不到返回 -1）。 */
int32_t stfs_meta_snapshot_find(const stfs_meta_context_t *ctx, stfs_snapshot_id_t id);
int32_t stfs_meta_subvol_find(const stfs_meta_context_t *ctx, stfs_subvol_id_t id);

/* ==========================================================================
 * 40 内部实现面（2026-11-11 从 meta.h 收窄到这里）
 * ==========================================================================
 * 为什么收窄：这 46 条是 40 的内部实现面（编解码 / 访问器 / 内部链），
 *   对外没有语义；留在公开头只会让每个外部读者以为「我也可以用」。
 *   判据（可机械核）：公开头里这 46 个名字 grep = 0 命中（注释里也不许写）+ 包测试 2779/0 零回归。
 *
 * 收窄前谁在调：只有 40 包内（file.c / dir.c / names.c / attrs.c / cow.c / ledger.c / txn.c / subject.c）
 *   与包内测试（test/test_main.c 已 include 本头 ⇒ 测试一行未改）。
 * 收窄后谁能调：40 包内 + 包内测试。外部（50/60/70/80/驱动/工具）不可见。
 *
 * 特别保留在公开头的（不许跟着收）：7 条待接线 + ctx 解析入口（50 的 _ex 靠它）+
 *   ledger 装载入口与视图类型（50 恢复的唯一事实源）+ subject 查询/移交两面 +
 *   context / journal_hook / commit_fact 三个借用类型。
 */

/** 初始化一个**空文件**载荷（§5.14 的文件头；无数据块）。返回写入字节数（0 = 失败）。 */
uint32_t stfs_meta_filehead_init(uint8_t *payload, uint32_t payload_cap);
/** 行的规范 CRC32C（覆盖 `[0, 44)`；**唯一**计算处）。 */
uint32_t stfs_meta_pack_row_crc(const stfs_meta_pack_row_t *row);
/**
 * 把一行**编码**成 48 B（顺带算 CRC 并写进 `crc32c`）。返回写入字节数（0 = 失败）。
 * 判据（结构自洽，**只增不减**）：`buf/row != NULL`；`cap >= 48`；**`flags` 必须恰为
 * `STFS_META_PACK_ROW_FLAG_USED`**（本函数只编**在用行**；空闲行的规范形是**整行 48 B 全 0**，
 * 由写侧 memset 产生、**不经**本函数 ⇒ 不存在"半个空闲行"这种中间态）；`reserved0/1 == 0`；
 * `slot_bytes == 16 + data_len + gap_bytes`（u64 算，不溢出）；`data_len > 0`。
 */
uint32_t stfs_meta_pack_row_encode(uint8_t *buf, uint32_t cap,
                                   const stfs_meta_pack_row_t *row);
/**
 * **解码**一行并逐条校验（不足 48 B 或空指针 ⇒ `INVALID_ARG`；其余不符 ⇒ `CORRUPT`）。
 * 两种规范形，**没有第三种**：
 *   · **空闲行**：48 B **全 0** ⇒ 出参填 0（`flags` 无 USED 位）；任何"非全 0 但无 USED 位"的行 ⇒ `CORRUPT`；
 *   · **在用行**：CRC32C(`[0,44)`) 必须相符；`flags == USED`；`reserved0/1 == 0`；
 *     `slot_bytes == 16 + data_len + gap_bytes`；`data_len > 0`。
 * **绝不返回半份行、绝不跳过坏行**（坏行 ⇒ 明确红）。
 */
stfs_status_t stfs_meta_pack_row_decode(const uint8_t *buf, uint32_t len,
                                        stfs_meta_pack_row_t *out);
/**
 * 载荷空间偏移 →（跨了几簇, 簇内偏移）。**唯一折算点**（`4088` 不是 2 的幂 ⇒ 不是移位）。
 * `payload_bytes == 0` 或 `off >= 载荷空间` ⇒ 如实失败（`INVALID_ARG`）。
 */
stfs_status_t stfs_meta_pack_off_to_pos(uint32_t payload_bytes, uint64_t off,
                                        uint64_t *out_cluster_delta,
                                        uint32_t *out_in_cluster);
/** 上一式的**逆**（用于写侧排槽后回填 `slot_off`）。 */
stfs_status_t stfs_meta_pack_pos_to_off(uint32_t payload_bytes, uint64_t cluster_delta,
                                        uint32_t in_cluster, uint64_t *out_off);
/**
 * ★ **单一推导点** `pack_member_locate`：在 pack 成员表里按 `file_id` 找成员槽。
 *
 * `table` = 行数组首字节（= pack 载荷偏移 `STFS_META_PACK_ROW0_OFF` 处），`rows` = 行数。
 * 逐行解码：**任何一行坏 ⇒ `CORRUPT`**（不许跳过坏行继续找 —— 那是静默）；行内槽必须落在载荷空间内，
 * 且 `slot_off + slot_bytes <= 载荷空间`（越界 ⇒ `CORRUPT`）；`flags & 1` 为 0 的行视为"不在用"。
 * **身份唯一性**：整表扫完，同一个 `file_id` 出现两次 ⇒ `CORRUPT`（命中后不停、继续扫完再定论）。
 * 找不到 ⇒ `NOT_FOUND`（**不是** `CORRUPT`：查无此人 ≠ 结构坏了）。
 */
stfs_status_t stfs_meta_pack_locate_in_rows(const uint8_t *table, uint32_t rows,
                                            uint32_t payload_bytes, uint64_t file_id,
                                            stfs_meta_pack_row_t *out);
/**
 * 打包资格（§4 已裁：「槽 ≤ 半包 且 M ≥ 2」，内联档不打包）：`data_len` 是否够格进 pack。
 * 判据两条同时成立：① `data_len > 1992`（`STFS_META_FILE_PAYLOAD_DATA_BYTES`，非内联档，
 * 人类已裁冻结点）；② `16 + data_len ≤ 半包`（`G = 0` ⇒ 上界 `data_len ≤ 65,392`，4 KiB 簇）。
 * 返回 1/0；`payload_bytes == 0` ⇒ 0（不猜几何）。**`M ≥ 2` 不在这里判** —— 它是收纳器
 * "一次至少收两个成员"的**过程**判据（提案 §15.3 路线乙），不是单成员属性。
 */
uint32_t stfs_meta_pack_eligible(uint32_t payload_bytes, uint32_t data_len);
/**
 * 成员块数 `ceil(data_len / (payload_bytes − 16))`（**唯一**算法：写侧回填 `blocks` 与
 * 校验侧比对 `Σused` 共用，不许各自 ceil 一遍）。
 * `payload_bytes <= 16` / `data_len == 0` / 空指针 ⇒ `INVALID_ARG`。
 */
stfs_status_t stfs_meta_pack_blocks_for(uint32_t payload_bytes, uint32_t data_len,
                                        uint32_t *out_blocks);
/**
 * ★ **尾簇打包**的位置算（纯函数，零盘上副作用）：从槽区字节游标 `next_off` 起紧排
 * `[块头 16 B][数据 data_len B][增长空隙 gap_bytes B]`（成员之间**不留整簇**）。
 * `next_off < payload_bytes`（第 0 簇是成员表）⇒ `INVALID_ARG`；放不下 ⇒ `NO_SPACE`
 * （如实失败，**绝不截断、绝不搬家**）。出参 `out_row` 只填**几何**字段
 * （`slot_off/slot_bytes/data_len/blocks/gap_bytes/flags`，先整体清 0；`file_id/gen/crc32c` 留 0，
 * 由收纳器补 —— 补完再走 `stfs_meta_pack_row_encode()`，**CRC 仍在唯一处算**）；
 * `*out_new_next = next_off + slot_bytes` ⇒ §15.3 的"零持久游标"就活在这个字节游标上。
 */
stfs_status_t stfs_meta_pack_slot_place(uint32_t payload_bytes, uint64_t next_off,
                                        uint32_t data_len, uint32_t gap_bytes,
                                        stfs_meta_pack_row_t *out_row,
                                        uint64_t *out_new_next);
/**
 * ★ **pack 镜像组装器**（B2 步骤 3b-i；**纯内存**：零盘上副作用、零动态分配）。
 *
 * 入参：`payload_bytes`（单簇载荷，几何唯一来源）、`members/n`（成员表）、`fill/user`（数据来源）、
 *   `image/image_bytes`（**调用方提供**的镜像缓冲）、`out_rows/row_cap/out_rows_n`（行结构出参）。
 * 语义（判据先于字节）：
 *   ① `n >= 2`（`M ≥ 2` = **每个 pack 的容量判据**，提案 §16.2）；`n <= ROW_CAP(payload_bytes)`；
 *      每个成员 `subject.kind == STFS_SUBJECT_FILE`、过 `stfs_meta_pack_eligible()`、
 *      `subject.a` **互不相同**；`image_bytes >= STFS_META_PACK_SPACE_BYTES(payload_bytes)`；
 *      `out_rows != NULL ⇒ row_cap >= n`；槽位从 `payload_bytes` 起**紧排**（`G = 0`）。
 *      上述任一条不成立 ⇒ **一个字节都不写**（`INVALID_ARG` / `BUFFER_TOO_SMALL` / `NO_SPACE`）。
 *   ② 组装：对象头（走 `stfs_meta_object_build()`，**单一实现**）+ 容器头（`count = n`、
 *      `capacity = ROW_CAP`）+ 行（走 `stfs_meta_pack_row_encode()`，**单一 CRC 处**）+ 槽区数据。
 *   ③ 填充回调失败 ⇒ 立刻返回该错误码：**镜像与出参可能只写了一半** ⇒ 调用方必须**整份丢弃**
 *      （不得落盘）；本函数只保证"判据失败时零字节写入"，不保证"回调失败时镜像归零"。
 * 交付物：`image` 就是可直接交给 `stfs_meta_object_write_prepared()` 的**完整对象内容**
 *   （`32 × payload_bytes` 字节），随后可被 `stfs_meta_pack_object_check()` / `stfs_meta_pack_load()` 逐条核。
 */
stfs_status_t stfs_meta_pack_image_build(uint32_t payload_bytes,
                                         const stfs_meta_pack_in_t *members, uint32_t n,
                                         stfs_meta_pack_fill_fn fill, void *user,
                                         uint8_t *image, uint32_t image_bytes,
                                         stfs_meta_pack_row_t *out_rows, uint32_t row_cap,
                                         uint32_t *out_rows_n);
/** 就地初始化一个载荷：[头][条目区][属性槽区]；返回条目区容量（0 = 失败）。 */
uint32_t stfs_meta_dirhead_init(uint8_t *payload, uint32_t payload_cap, uint32_t attrs_cap);
/** v2 初始块头（属性槽步长 256 B；包内面，当前只供造 v2 头测试夹具）。 */
uint32_t stfs_meta_dirhead_init_v2(uint8_t *payload, uint32_t payload_cap, uint32_t attrs_cap);
/** 条目区指针（校验通过时非 NULL）。 */
/** 把条目区**已用长度**写回载荷头（结构性修改之后必须调用；本轮已为此踩过一次坑）。 */
void stfs_meta_dirhead_set_entry_bytes(uint8_t *payload, uint32_t entry_bytes);
uint8_t *stfs_meta_dirhead_entries(uint8_t *payload);
/** 属性区指针（校验通过时非 NULL；调用方应先用 validate）。 */
uint8_t *stfs_meta_dirhead_attrs(uint8_t *payload);
/** 编码一条属性记录：返回写入字节数（不足 `STFS_META_ATTR_REC_BYTES` 或字段非法 ⇒ 0）。 */
uint32_t stfs_meta_attr_encode(uint8_t *buf, uint32_t buf_len, const stfs_file_attrs_t *a);
/** 解码一条属性记录（`struct_size` 必须是 152 ⇒ 否则 `STFS_ERR_INVALID_ARG`）。 */
stfs_status_t stfs_meta_attr_decode(const uint8_t *buf, uint32_t buf_len,
                                   stfs_file_attrs_t *out);
/** 槽区初始化：把 `cap / 152` 个槽全部清零（空闲）。 */
stfs_status_t stfs_meta_attrs_area_init(uint8_t *buf, uint32_t cap, uint32_t *out_slots);
/** 找空槽：返回槽下标（满 ⇒ `STFS_ERR_NO_SPACE`）。 */
stfs_status_t stfs_meta_attrs_area_alloc(const uint8_t *buf, uint32_t cap,
                                        uint32_t *out_slot);
/** 写槽（越界 ⇒ `STFS_ERR_INVALID_ARG`）。 */
stfs_status_t stfs_meta_attrs_area_put(uint8_t *buf, uint32_t cap, uint32_t slot,
                                      const stfs_file_attrs_t *a);
/* ===== 属性面的**能力闸门**（2026-12-14，I3 语义缺陷修复）=====================
 *
 * 背景：`stfs_file_attrs_patch_t` 的 `ATTR_PATCH_COMPRESSION` / `ATTR_PATCH_ENCRYPTION`
 *   是能力位 2/3 的**写入口**，而这两位**零引擎**（`verify/capability-bits.md` 位 2/3 = 不宣称）。
 *   旧行为：`stfs_meta_file_set_attr()` 直接 `at.compression = patch->compression;` ⇒
 *   调用方写 1 能成功、`file_get_attr` 读回 1，而数据一个字节没压 ⇒ **假属性**。
 *   这比「如实不支持」坏一档：调用方据此认为压缩生效了。
 *
 * 口径（工单 #17「位与实际必须一致」的同一条）：**位不宣称 ⇒ 这条写面不存在**。
 *   拒绝码取 `STFS_ERR_NOT_SUPPORTED`：请求本身合法（不是坏参数），缺的是实现能力 ——
 *   与同函数里 `ATTR_PATCH_SIZE_BYTES ⇒ NOT_SUPPORTED` 的口径逐字一致。
 *
 * 两个判定都是**纯函数**（不读全局、不看句柄）⇒ 判定本身可单测；file.c 只负责把当前
 *   实现的能力位（`stfs_meta_impl_caps()`）喂进 `stfs_meta_attr_patch_missing_caps()`。
 */
/** mask 里**要求**的能力位（未映射的补丁位不要求任何能力位 ⇒ 返回 0）。 */
uint64_t stfs_meta_attr_patch_requires_caps(uint64_t mask);
/** mask 要求、而 `caps` **没有**宣称的能力位（0 = 全部允许写）。 */
uint64_t stfs_meta_attr_patch_missing_caps(uint64_t mask, uint64_t caps);

/* ★闸门总开关：**只给负对照**（`test/build_variant.py nogate`）。
 *   产品构建恒 1；置 0 ⇒ 逐字回到「加闸门之前」的行为（用来证明成对用例真的能红）。 */
#ifndef STFS_META_CAP_GATE
#define STFS_META_CAP_GATE 1
#endif
stfs_status_t stfs_meta_dirview_init(stfs_meta_dirview_t *v, uint8_t *buf,
                                     uint32_t used, uint32_t cap);
/** 按名字查（折叠比较，跳过墓碑）。命中时给条目与**条目偏移**（供原地改写）。 */
stfs_status_t stfs_meta_dirview_find(const stfs_meta_dirview_t *v, const char *name,
                                     stfs_meta_dirent_t *out, uint32_t *out_off);
/** 插入：折叠同名（非墓碑）⇒ `STFS_ERR_NAME_CONFLICT`；容量不足 ⇒ `STFS_ERR_NO_SPACE`。 */
stfs_status_t stfs_meta_dirview_insert(stfs_meta_dirview_t *v, const stfs_meta_dirent_t *e);
/** 打墓碑（保留槽位与哈希供整理）。找不到 ⇒ `STFS_ERR_NOT_FOUND`。 */
stfs_status_t stfs_meta_dirview_tombstone(stfs_meta_dirview_t *v, const char *name);
/** 墓碑数（供"超过阈值就整体重写"的判断）。 */
uint32_t stfs_meta_dirview_tomb_count(const stfs_meta_dirview_t *v);
/** 游标遍历（跳过墓碑）；到末尾 ⇒ `STFS_ERR_NOT_FOUND`。 */
stfs_status_t stfs_meta_dirview_next(const stfs_meta_dirview_t *v, uint32_t *cursor,
                                     stfs_meta_dirent_t *out);
/** 带长度的折叠比较（名字字节不保证 NUL 结尾时用它；D5：Unicode 15.0.0 Simple Case Folding，
 *  长度可不同（折叠可能改变 UTF-8 字节数）；非 UTF-8 回退旧 ASCII 字节折叠）。 */
uint32_t stfs_meta_name_fold_eq_n(const char *a, uint32_t alen, const char *b, uint32_t blen);
/** 带长度的旧落盘哈希（ASCII A-Z 折叠 + 原始字节 FNV-1a；磁盘 name_hash 的唯一算法，旧卷兼容）。 */
uint32_t stfs_meta_name_hash_n(const char *name, uint32_t len);
/** D5：Unicode Simple Case Folding 后的规范 UTF-8 字节 FNV-1a（内存目录索引用；纯 ASCII 与旧哈希同值）。 */
uint32_t stfs_meta_name_fold_hash_n(const char *name, uint32_t len);
uint32_t stfs_meta_name_fold_hash(const char *name);
/** 目录项名字校验：字节 ≤765 **且** UTF-16 code unit ≤255（非 BMP 码点记 2 单元）。 */
stfs_status_t stfs_meta_check_dirent_name(const char *name, uint32_t len);
/** 严格 UTF-8 解码并累计 UTF-16 code unit；非法序列 ⇒ `STFS_ERR_NAME_INVALID`。 */
stfs_status_t stfs_meta_utf16_units(const char *name, uint32_t len, uint32_t *out_units);
/** 一个条目占用的盘上字节数（含 4 字节对齐填充）。名字过长返回 0。 */
uint32_t stfs_meta_dirent_bytes(uint32_t name_len);
/** 编码：返回写入字节数（0 = 失败）。`buf_len` 不足或字段非法即失败，**不写半成品**。 */
uint32_t stfs_meta_dirent_encode(uint8_t *buf, uint32_t buf_len,
                                 const stfs_meta_dirent_t *e);
/** 解码：`name_len` 超上限 / 缓冲区不足 ⇒ `STFS_ERR_INVALID_ARG`。 */
stfs_status_t stfs_meta_dirent_decode(const uint8_t *buf, uint32_t buf_len,
                                      stfs_meta_dirent_t *out);
/** 读取指定副本（`which` = STFS_META_LEDGER_*）；该副本不可信时返回对应降级码。 */
stfs_status_t stfs_meta_ledger_read_copy(stfs_meta_context_t *ctx, uint32_t which,
                                         stfs_meta_ledger_view_t *out,
                                         stfs_meta_ledger_ext_t *out_ext);
/** 写入总账（主先、副后；主总账 v1 写入是**提交点**，见 README R-3）。 */
stfs_status_t stfs_meta_ledger_commit(stfs_meta_context_t *ctx,
                                      const stfs_meta_ledger_commit_t *edit,
                                      stfs_meta_commit_result_t *out);
/* --- task-210：组提交用的总账三步（同一条视图构造实现，见 ledger.c） --- */
/** 入队准备：校验 + 视图/槽位 + **当场推进内存账本**（盘上 ext/v1 留给组关闭写）。 */
stfs_status_t stfs_meta_ledger_commit_defer(stfs_meta_context_t *ctx,
                                            const stfs_meta_ledger_commit_t *edit,
                                            stfs_meta_ledger_view_t *out_view,
                                            uint32_t *out_slot,
                                            stfs_meta_commit_result_t *out);
/** 组关闭写一笔提交点（主副本 ext→v1 成对；成功才计 ledger_commits；副副本尽力跟随）。 */
stfs_status_t stfs_meta_ledger_commit_apply_one(stfs_meta_context_t *ctx,
                                                const stfs_meta_ledger_view_t *view,
                                                uint32_t slot,
                                                uint32_t *out_secondary_behind);
/** 组回滚：把主副本写回 base_view（ext→v1 成对；副副本跟随）。 */
stfs_status_t stfs_meta_ledger_commit_revert(stfs_meta_context_t *ctx,
                                             const stfs_meta_ledger_view_t *base_view,
                                             uint32_t *out_slot);
/* --- B2 步骤 2 · 小步 ②：pack 对象（容器头的建 / 读 / 校验 / 回收）-----------------
 *
 * 盘上分区（**obj_scratch 坐标**：`slot_off` 就是本坐标，与 §4 的分区同一坐标，不必加减 72）：
 *   `[0,72)` 对象头 · `[72,120)` 容器头（48 B，形制 = `stfs_meta_table_head_t`）·
 *   `[120, 4056)` 行数组（`ROW_CAP × 48`）· `[4056,4088)` 残余**恒 0** ·
 *   `[4088, 130816)` 槽区（**自第 1 簇起**）。
 *
 * ★ **创建接口的契约（写侧必须照做）**：`stfs_meta_pack_create()` 返回的首簇
 *   **尚未被任何指针引用** ⇒ 调用方必须**在同一事务**里让某个成员对象（`first_blk`）
 *   引用它；失败路径由调用方 `stfs_meta_pack_release()` 归还，否则崩溃后就是
 *   **无人引用的一段簇**（本仓既有纪律：新簇的失败回收走**直释放**、无脚印无冷却，
 *   `file.c::file_chain_release_segs()` 是同一先例）。
 *
 * 本小步**不**做（步骤 3/4）：成员的入表/排槽/尾簇打包、`first_blk`/`map_version` 新档读写、
 *   空隙回收（B10 脚印 + 冷却）。⇒ 本步结束时盘上**仍然没有**任何卷会用到 pack
 *   （只有单测里的那个 pack 对象），故此刻闸门无需重跑。
 */
/**
 * 校验一份 pack **对象内容**（`obj_scratch` 坐标，含对象头）逐条判据：
 *   ① 对象头：`kind == STFS_META_OBJ_PACK` 且 `cluster_count == 32` 且
 *      `payload_len == STFS_META_PACK_PAYLOAD_LEN()`（pack 是**定长单位**，三项缺一不可）；
 *   ② 容器头：走 `stfs_meta_table_head_check_magic()`（魔数 = `STFS_META_PACK_MAGIC`、
 *      `kind = STFS_META_OBJ_PACK`、条目宽 48、容量 = `ROW_CAP`、长度 = `PACK_TABLE_BYTES`）；
 *   ③ 行区自洽：`[0, count)` 必须**都是在用行**（且槽整段落在**槽区**内），
 *      `[count, cap)` 必须**整行全 0** ⇒ 不存在"前 count 行里夹空行"这种静默缝；
 *   ④ 第 0 簇行区残余 `[ROW0_OFF + cap × 48, payload_bytes)` **恒 0**。
 * 任何一条不符 ⇒ `CORRUPT`（**绝不"能读多少算多少"**）；参数/缓冲不成立 ⇒ 如实分类。
 */
stfs_status_t stfs_meta_pack_object_check(const stfs_meta_object_head_t *obj_head,
                                          const uint8_t *content, uint32_t content_bytes,
                                          uint32_t payload_bytes,
                                          stfs_meta_table_head_t *out_table);
/** 造一个**空** pack（32 连续簇）：`alloc_clusters` → 组内容 → 一次范围写 → 返回首簇。 */
stfs_status_t stfs_meta_pack_create(stfs_meta_context_t *ctx, stfs_cluster_t *out_cluster);
/** 读并校验一个 pack（期望类型**写死** pack ⇒ 拿别的对象指针来读立刻 `CORRUPT`）。 */
stfs_status_t stfs_meta_pack_load(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                  stfs_meta_object_head_t *out_head,
                                  const uint8_t **out_content,
                                  stfs_meta_table_head_t *out_table);
/** 归还一个 pack 的 32 簇（**直释放**：只在"尚未被引用"时用，见上方契约）。 */
stfs_status_t stfs_meta_pack_release(stfs_meta_context_t *ctx, stfs_cluster_t cluster);
/* --- 对象与 CoW（cow.c） --- */
/** 对象所需簇数（载荷 + 头）。 */
uint32_t stfs_meta_object_clusters_for(uint32_t payload_len, uint32_t payload_bytes);
/**
 * 读对象到 `ctx->obj_scratch` 并返回头与载荷指针。
 * 载荷指针指向调用方提供的读缓冲，**下次同上下文调用前有效**（单线程 v1）。
 */
stfs_status_t stfs_meta_object_load(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                    uint32_t clusters, uint32_t expected_kind,
                                    stfs_meta_object_head_t *out_head,
                                    const uint8_t **out_payload);
/**
 * 同上，但把**失败位置**一并上浮（协同文件 U2 / 合练 J6-a 的 40 侧那半）。
 *
 * 数据簇的簇头 CRC 由包 30 校验；失败时它在 `stfs_st_io_result_t` 里回报
 * `bad_cluster`（具体簇号）与 `bad_lba`（具体 LBA）。本入口把该结果原样交给调用方，
 * 使上层（50 的修复、B0 的只读诊断）能**定位**该处理哪一块，而不是只知道"读失败"。
 * `out_io` 可为 NULL（等价于 `stfs_meta_object_load`）；仅在失败路径被写入。
 */
stfs_status_t stfs_meta_object_load_reported(stfs_meta_context_t *ctx,
                                             stfs_cluster_t cluster, uint32_t clusters,
                                             uint32_t expected_kind,
                                             stfs_meta_object_head_t *out_head,
                                             const uint8_t **out_payload,
                                             stfs_st_io_result_t *out_io);
/* stfs_meta_txn_stage_write 于 2026-11-11 **移回公开头 meta.h**：50 的恢复测试是消费者
 * （它需要"从包外构造一个事务内容"），而 50 的公开头禁用本文件 ⇒ 留在这里会让 50 编不过。 */
/** 预算制增量转换（`budget_clusters` 为本次允许就位的簇数）；可中断续作。 */
stfs_status_t stfs_meta_subject_convert(stfs_handle_t volume,
                                        const stfs_subject_t *subject,
                                        uint64_t budget_clusters,
                                        stfs_meta_subject_convert_result_t *out);
/** 写链指针（检查 `payload` 非 NULL）。 */
void stfs_meta_dirhead_set_next_chunk(uint8_t *payload, uint32_t next_chunk);
/**
 * 初始化一个**扩展块**载荷（`STFS_META_DIR_EXT_MAGIC` + 链指针）。
 * 返回条目区容量（0 = 参数非法）。
 */
uint32_t stfs_meta_dirhead_ext_init(uint8_t *payload, uint32_t payload_cap, uint32_t attrs_cap,
                                    uint32_t next_chunk);

/*
 * 从这一行到文件末尾同样是本头的一部分（E2 目录层助手 + 释放类窗口）。
 *
 * 2026-12-09（工单 #6、#12）：extern "C" 曾在中途（第 6 节末尾）关闭过一次，于是本头后半段
 * 的包内声明拿到的是 **C++ 修饰名**，与 .c 里的 C 定义对不上 ⇒ C++ 侧链接期 undefined symbol
 * （实测：:469-723 的 45 条全覆盖探针 45/45 undefined；#6 修掉的尾部 12 条同一机理）。
 * 现在链接块**从头贯到文件末**、中途不再关闭/重开，guard 的 `#endif` 也在文件末尾 ——
 * 本头的每一条声明（含上面的 static inline 实现）都落在同一个 extern "C" 内。
 * 修法只挪预处理指令的位置：声明内容一字未改，C 预处理产物逐字节相同、COFF 段哈希相同。
 */

/* --- E2 目录层包内助手（dir.c 实现，file.c 等包内共用；**不对外**）---------------- */
/** 解析父句柄 → 目录主体（卷句柄 = 根；否则槽里取；非目录拒）。 */
stfs_status_t stfs_meta_dir_parent_subject(stfs_handle_t volume, stfs_handle_t parent,
                                           stfs_subject_t *out);
/** 读一个目录对象并建好视图（载荷读进 `buf`；缺对象时按空目录现场初始化）。 */
stfs_status_t stfs_meta_dir_load(stfs_handle_t volume, const stfs_subject_t *dsubj,
                                 uint8_t *buf, stfs_meta_dirview_t *dv,
                                 stfs_meta_dir_head_t *dh, uint32_t *out_got);
/** 同上，并带出**这一块自己的主体**（块 i>0 的主体 ≠ 目录自身主体；改写末块必须用它暂存）。 */
stfs_status_t stfs_meta_dir_load_ex(stfs_handle_t volume, const stfs_subject_t *dsubj,
                                    uint8_t *buf, stfs_meta_dirview_t *dv,
                                    stfs_meta_dir_head_t *dh, uint32_t *out_got,
                                    stfs_subject_t *out_chunk_subject);
/** 读**指定下标**的块（`out_chunk_subject` 为该块主体；调用方自行建 dirview）。 */
stfs_status_t stfs_meta_dir_load_chunk(stfs_handle_t volume, const stfs_subject_t *dsubj,
                                       uint32_t index, uint8_t *buf,
                                       stfs_meta_dir_head_t *dh,
                                       stfs_subject_t *out_chunk_subject, uint32_t *out_got);
/**
 * 一次走链同时完成「定位条目所在块」+「带回该块载荷与头」。
 *
 * 为什么要这个入口：旧路径先 find_chunk_of_entry（走一遍链、把命中块读进 buf），
 * 再 load_chunk（把**同一块**又读一遍）⇒ 同一次属性读取有两份等价的设备读。
 * find 返回时 buf 里已经是那一块了，缺的只是 chunk 头/主体/长度 ⇒ 由本入口一并带回，
 * 调用方不再重复读。语义与两次调用**逐位等价**（同一 dir_chunk_load、同一 dirhead_validate）。
 */
/** 一次走链同时完成「按名定位条目」+「带回命中块的头/主体/长度」（省一次重复读）。 */
stfs_status_t stfs_meta_dir_find_entry_loaded(stfs_handle_t volume,
                                              const stfs_subject_t *dsubj, const char *name,
                                              stfs_meta_dirent_t *out, uint32_t *out_chunk,
                                              uint8_t *buf, stfs_meta_dir_head_t *dh,
                                              stfs_subject_t *out_chunk_subject,
                                              uint32_t *out_got);
stfs_status_t stfs_meta_dir_find_chunk_loaded(stfs_handle_t volume,
                                               const stfs_subject_t *dsubj,
                                               const stfs_subject_t *subject,
                                               uint32_t attrs_slot, uint32_t *out_chunk,
                                               uint8_t *buf, stfs_meta_dir_head_t *dh,
                                               stfs_subject_t *out_chunk_subject,
                                               uint32_t *out_got);
/** 按 (主体, 属性槽) 定位条目所在块（属性槽号只在一块内唯一；硬链接必须两键一起用）。 */
stfs_status_t stfs_meta_dir_find_chunk_of_entry(stfs_handle_t volume,
                                                const stfs_subject_t *dsubj,
                                                const stfs_subject_t *subject,
                                                uint32_t attrs_slot, uint32_t *out_chunk,
                                                uint8_t *buf);

/* --- E2（容量批次）：目录链的**两个唯一实现点**（dir.c 实现；file.c / dir.c 共用）------
 *
 * 为什么抽出来：目录条目上限（实测 4 条/目录）的根因是"一块 = 一个 4 KB 载荷 +
 * 4 个属性槽"，而**文件创建路径（file.c）此前根本没接链** ⇒ 第 5 个文件仍 `NO_SPACE`。
 * 扩容规则只能有一份：所有"往目录里加条目"的路径（`dir_create` / `file_open` /
 * `dir_link` / `dir_rename` 的目标目录）都先 `ensure_room`、再用**全链**查重。
 */
/** 全链按名字查条目（`out_chunk` 带出条目所在块下标；`buf` 需 ≥ STFS_META_DIR_CAP_BYTES）。 */
stfs_status_t stfs_meta_dir_find_entry(stfs_handle_t volume, const stfs_subject_t *dsubj,
                                       const char *name, stfs_meta_dirent_t *out,
                                       uint32_t *out_chunk, uint8_t *buf);
/**
 * 保证**末块**还能再放一条条目（属性槽 + 条目区任一不够就扩一块）。
 *
 * 扩容在**自己的事务**里完成（新块 + 末块带链指针，两个用户对象，正好用满 v1 的
 * 两个用户暂存槽）。因此"扩块"与"插条目"是两次提交，中间态是**多一个空块**：
 * 对读者不可见（空块没有条目），失败也可自愈（下次插入会继续用这个空块）。
 * 代价与理由都写在此处：把两次提交换成一次需要 3 个用户暂存槽，而
 * `STFS_META_TXN_SLOTS = 2` 是冻结常量（改它＝改上下文尺寸与所有调用方的内存公式）。
 */
stfs_status_t stfs_meta_dir_ensure_room(stfs_handle_t volume, const stfs_subject_t *dsubj,
                                        const char *name);
/** 把一块标记为"已入链"（初始块 DIR1 → DIR2）：旧读者据此**明确拒收**而非静默少看。 */
void stfs_meta_dirhead_mark_chained(uint8_t *payload);

/*
 * 释放类操作的窗口（rm / purge / sweep / truncate 进入；单出口退出）。
 * 声明放在**内部头**：它们是包内辅助、没有跨包消费者 ⇒ 不进公开面
 * （公开头里放未接符号会被 wired_consumer / header_surface 棘轮抓红，那两条判据是对的）。
 * 惰性：没有调用者时 release_op_depth 恒 0 ⇒ 分配闸门行为与引入前逐字相同。
 */
void stfs_meta_release_enter(stfs_meta_context_t *ctx);
void stfs_meta_release_exit(stfs_meta_context_t *ctx);

/*
 * H-41：把宿主分配器的当前已用量同步进包 30 的空间账（`stfs_st_space_set_used`）。
 *   背景：30 的 `used_bytes` 过去只在挂载时由 ledger.c 写入一次，运行期分配/归还不再
 *   同步 ⇒ 40 的 `stfs_st_space_check` 闸门与 `volume_query.free_bytes` 长期停在挂载快照
 *   （挂载时满 ⇒ 之后删出空间仍被挡；挂载时空 ⇒ 闸门永不拦）。
 *   现在在每次宿主分配/归还成功后（以及卷信息查询前）从 `host.space_used` 取权威值刷新；
 *   宿主未提供 `space_used` 时保持旧行为（不猜）。
 */
void stfs_meta_space_sync_used(stfs_meta_context_t *ctx);

/*
 * b1350（H-41 diag 收尾）：40/30 空间闸门 NORMAL 拒绝累计数（仅诊断；进程/驱动实例内全卷累计，不落盘）。
 *   计在 stfs_meta_alloc_clusters_for 调 30 `stfs_st_space_check` 返回 NO_SPACE 且 purpose 仍为 NORMAL 时
 *   （释放窗口内 promoted EMERGENCY 的不计）；与 70 `reserve_fail_no_space`（只在 70 分配器入口计）互补。
 */
uint64_t stfs_meta_space_gate_nosp(void);

/*
 * scrub（全卷簇校验，只读报告）—— 设计与判据：`docs/SCRUB-2026-12-15.md`。
 *
 * 声明放在包内头而不是 `meta.h`：它是维护面入口、产品路径消费者仍为 0，公开面
 * 只放有真实消费者的东西（`wired_consumer` / `header_surface` 棘轮）。
 * 语义：枚举 40 拥有的已分配簇（`stfs_meta_alloc_walk_used`；保留区粗栅栏除外），
 * 逐簇走 30 的读路径验簇头 CRC32C（`STFS_VERIFY_CRC32C`，**不**用 AND_REPAIR）；
 * 只报告、不修复、不改盘上内容、不调坏道上报。
 */
#define STFS_META_SCRUB_BAD_MEDIA 1u   /* 设备读失败（介质类；可由 30 坏道通道处置） */
#define STFS_META_SCRUB_BAD_CRC   2u   /* 读到但簇头 CRC32C 不符（内容损坏，不可纠） */

typedef struct stfs_meta_scrub_bad {
    uint32_t struct_size;
    uint32_t kind;          /* STFS_META_SCRUB_BAD_* */
    uint32_t extent_kind;   /* STFS_META_USED_*（首个引用该簇的区间种类） */
    uint32_t reserved0;
    stfs_cluster_t cluster;
    uint64_t lba;           /* 该簇起始 LBA */
} STFS_ALIGN8 stfs_meta_scrub_bad_t;

/* 回调返回非 STFS_OK ⇒ 扫描停止、`result.aborted = 1`、scrub 返回同一错误码。 */
typedef stfs_status_t (*stfs_meta_scrub_bad_fn)(void *cookie,
                                                const stfs_meta_scrub_bad_t *bad);

typedef struct stfs_meta_scrub_options {
    uint32_t struct_size;   /* 0 或 = sizeof(stfs_meta_scrub_options_t) */
    uint32_t flags;         /* 必须为 0 */
    void *cookie;
    stfs_meta_scrub_bad_fn on_bad;   /* 可 NULL：只要计数与首坏簇 */
    /* 可选去重位图：≥ (cluster_count+7)/8 字节。NULL ⇒ 不去重（dedup_disabled=1）。
     * 非 NULL 时 scrub 先把前 need 字节清零，再按簇登记（共享区间只验一次）。 */
    uint8_t *visited;
    uint32_t visited_bytes;
    uint32_t reserved0;
} STFS_ALIGN8 stfs_meta_scrub_options_t;

typedef struct stfs_meta_scrub_result {
    uint32_t struct_size;
    uint32_t extents;          /* 枚举到的区间条数（含保留区） */
    uint32_t clusters_total;   /* 去重后进入校验的簇数 = clusters_ok + bad_clusters */
    uint32_t clusters_ok;      /* 簇头 CRC32C 通过 */
    uint32_t bad_clusters;     /* read_errors + crc_errors */
    uint32_t read_errors;      /* 介质类：设备读失败 */
    uint32_t crc_errors;       /* 内容类：簇头 CRC32C 不符（不可纠） */
    uint32_t dedup_dropped;    /* 被去重位图跳过的重复簇数 */
    uint32_t reserved_skipped; /* 保留区栅栏内未被校验的簇数（粗栅栏，含未写空洞） */
    uint32_t incomplete;       /* 1 = 枚举不完整（冻结视图有读不出的区间/越界簇被跳过） */
    uint32_t skipped_ranges;   /* alloc_walk 的 skipped_ranges */
    uint32_t aborted;          /* 1 = 扫描提前结束（回调拒绝/工作区不足） */
    uint32_t dedup_disabled;   /* 1 = 未提供 visited 位图 ⇒ 共享区间未去重 */
    uint32_t reserved0;
    stfs_cluster_t first_bad_cluster; /* STFS_ST_CLUSTER_NONE = 无坏簇 */
    uint64_t first_bad_lba;
    uint32_t first_bad_kind;   /* 0=无 1=MEDIA 2=CRC */
    uint32_t reserved1;
} STFS_ALIGN8 stfs_meta_scrub_result_t;

stfs_status_t stfs_meta_scrub(stfs_handle_t volume,
                              const stfs_meta_scrub_options_t *opts,
                              stfs_meta_scrub_result_t *out);

/* 配额执行点闸门（自 meta.h 表面收窄，2026-12-15）：只由 40 的写路径 / 建对象路径调用，
 * 不是外部契约面（外部面是 stfs_meta_quota_get / stfs_meta_quota_set）。
 * 写路径闸门：`add_bytes` = 本次写会让文件**增长**的字节数；0 = 不增长 ⇒ 不判。
 * 硬限制越界 ⇒ `STFS_ERR_QUOTA_EXCEEDED`；无配额/无硬限制 ⇒ `STFS_OK`。
 * 建对象闸门：文件/目录各调一次；卷级 `limit_inodes` 硬限制越界 ⇒ -71。 */
stfs_status_t stfs_meta_quota_gate_write(stfs_handle_t volume,
                                        const stfs_subject_t *file_subject,
                                        uint64_t add_bytes);
stfs_status_t stfs_meta_quota_gate_create(stfs_handle_t volume);

/* ==========================================================================
 * ★ W1B Step D · D1a：40 两段式 file_write（prepare_begin / prepare_data / commit / abort）
 *   —— 包内 SPI（05/ktbl 薄适配器与 40 测试用；公开 stfs_api_v1_t 不加）
 * ========================================================================== */
#define STFS_META_WRITE_PREP_FLAG_APPEND       1u  /* 纯追加（含尾块 CoW 重建） */
#define STFS_META_WRITE_PREP_FLAG_OVERWRITE    2u  /* 等长覆盖（新尺寸 == 旧尺寸） */
#define STFS_META_WRITE_PREP_FLAG_TAIL_REPLACE 4u  /* append 且旧尾块非块边界：尾块整块 CoW 重建 */

typedef struct stfs_meta_write_prep_result {
    uint32_t struct_size;
    uint32_t flags;               /* STFS_META_WRITE_PREP_FLAG_* */
    uint32_t reserved_clusters;   /* 已预留的数据簇数（= 新块数，token 持有） */
    uint32_t runs;                /* token 预留段数（连续簇 run） */
    uint64_t data_bytes;          /* 本次写长度 */
} stfs_meta_write_prep_result_t;

#define STFS_META_WRITE_PREP_CAP_OVERWRITE   1u  /* caps bit0: 等长覆盖 */
#define STFS_META_WRITE_PREP_CAP_APPEND      2u  /* caps bit1: 纯追加 */
#define STFS_META_WRITE_PREP_CAP_PARTIAL_TAIL 4u /* caps bit2: 尾块整块 CoW 重建 */
#define STFS_META_WRITE_PREP_CAP_SPARSE      8u  /* caps bit3: 稀疏（D1=0） */

typedef struct stfs_meta_write_prep_info {
    uint32_t struct_size;
    uint32_t caps;               /* STFS_META_WRITE_PREP_CAP_* */
    uint32_t max_write_len;      /* 单次写最大字节数（1 MiB） */
    uint32_t max_runs;           /* token 预留段表上限（64） */
    uint32_t token_bytes_hint;   /* stfs_meta_file_write_prep_bytes(max_write_len) */
    uint32_t reserved0;
} stfs_meta_write_prep_info_t;

/* 写准备能力自述（05 file_write_prep_info 适配器读它；无卷参数）。 */
stfs_status_t stfs_meta_file_write_prep_info(stfs_meta_write_prep_info_t *out);

/* 调用方需提供的 token 字节数（对最大写长度 max_write_len，返回 0 = 不支持该长度）。
 * D1 默认上限 1 MiB；token 必须 8 字节对齐、生命周期覆盖到 commit/abort 返回之后。 */
uint32_t stfs_meta_file_write_prep_bytes(uint32_t max_write_len);

/* 短锁（调用方持 lib_lock）：校验 + 快照 + 预留数据簇 + 登记 pin（40 侧无全局表，pin 由驱动维护）。
 * 失败不改任何可见状态；成功返回 RESERVED（out->flags 标明 append/overwrite/尾块重建）。
 * 未退休组存在 ⇒ STFS_ERR_BUSY；不支持的形状/稀疏/快照/引用计数 ⇒ STFS_ERR_NOT_SUPPORTED。 */
stfs_status_t stfs_meta_file_write_prepare_begin(stfs_handle_t volume,
                                                 const stfs_write_options_t *opts, void *token,
                                                 uint32_t token_bytes,
                                                 stfs_meta_write_prep_result_t *out);

/* 无锁：只碰 token 私有 scratch + 挂载期只读字段 + 30 可重入簇写；失败置 FAILED（调用方 abort）。 */
stfs_status_t stfs_meta_file_write_prepare_data(stfs_handle_t volume, void *token,
                                                const stfs_write_options_t *opts);

/* 短锁（调用方持 lib_lock）：D5 快照校验（不符 ⇒ STFS_ERR_BUSY，token 保留 DATA_READY 等 abort）；
 * 通过后复用 append/overwrite 快路径生成映射/文件头/属性并入组；成功 ⇒ COMMITTED（数据簇归文件/cg）；
 * 其余错误 ⇒ 自动释放预留簇并置 ABORTED。 */
stfs_status_t stfs_meta_file_write_commit(stfs_handle_t volume, void *token,
                                          stfs_write_result_t *out);

/* 短锁：释放预留簇 + 清 unwritten 标记；幂等（RESERVED/DATA_READY/FAILED => ABORTED，其余 no-op）。 */
void stfs_meta_file_write_abort(stfs_handle_t volume, void *token);

void stfs_meta_status_sync_volattrs(stfs_meta_context_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* STFS_META_INTERNAL_H */
