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
 * txn → volume 登记表（内部实现细节；对外只暴露 stfs_meta_txn_volume()，声明在 meta.h）。
 * 为什么需要：API 的无卷形态 txn_commit(txn) / txn_abort(txn) 只给序号，
 * 而 40 的实现面必须按卷；txn.id 是纯序号、盘上无回指 ⇒ 需要一张定长表（零动态分配）。
 */
#define STFS_META_TXN_REG_SLOTS 8u
typedef struct stfs_meta_txn_reg {
    stfs_meta_context_t *ctx;
    stfs_txn_id_t        txn;
} stfs_meta_txn_reg_t;
void stfs_meta_txn_reg_attach(stfs_meta_context_t *ctx);
void stfs_meta_txn_reg_detach(stfs_meta_context_t *ctx);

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


/**
 * ★ P1（2026-11-13，设计裁定 1）：**主体表里的这一行是不是"真目录"** —— 唯一实现。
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
 * ★ 表面收窄（2026-11-13，维护者 批；FREEZE §S-1）：从公开头 `meta.h` 收回的 6 条
 * ==========================================================================
 * 依据（三条同时成立）：① **库外零真实消费者**（举证见 FREEZE §S-1：tools 命中全是注释，
 *   50/60/70/05/驱动/A0/B0/D0 均 0 命中）；② 不是删除而是**挪进本包内部头**，实现一行未改；
 *   ③ FREEZE 有"表面收窄"记录 ⇒ 不是破坏兼容，是把"可见性高于实际需要"的东西收回去。
 *
 * ⚠️ `stfs_meta_lease_query` **仍是公开面**（已登记 B 类，消费者=驱动）：租约对外只剩这一个入口，
 *   acquire/release 是挂载/卸载的内部动作。别以为"租约能力没了"。
 */
uint64_t stfs_meta_object_release_all_deleted(stfs_handle_t volume, stfs_cluster_t obj_cluster,
                                              uint32_t obj_clusters, uint64_t file_id);

stfs_status_t stfs_meta_pack_absorb(stfs_handle_t volume, const stfs_subject_t *dir_subject,
                                    uint8_t *image, uint32_t image_bytes,
                                    uint32_t max_members, uint32_t *out_members);

stfs_status_t stfs_meta_lease_acquire(stfs_meta_context_t *ctx,
                                      const uint8_t owner16[STFS_META_LEASE_OWNER_BYTES],
                                      uint64_t ttl_ms, uint64_t *out_epoch);

stfs_status_t stfs_meta_lease_release(stfs_meta_context_t *ctx);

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
    if (ctx->work_used > STFS_META_WORK_BYTES - pad ||
        need > STFS_META_WORK_BYTES - pad - ctx->work_used) {
        return NULL;
    }
    base += pad + ctx->work_used;
    ctx->work_used += need;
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

/** 一次提交最多重写的分片数（分片缓冲有限 ⇒ 超出即 TXN_TOO_LARGE，绝不静默丢行）。 */
#define STFS_META_SUBJECT_DIRTY_MAX 8u
/** 改动集对象数组容量 = 用户槽 + 三张表槽 + 脏分片 + 根索引。 */
#define STFS_META_EDIT_MAX_OBJECTS (STFS_META_STAGE_SLOTS + STFS_META_SUBJECT_DIRTY_MAX + 1u)

/** 对象提交后要回填的总账指针字段。 */
#define STFS_META_LFIELD_NONE     0u
#define STFS_META_LFIELD_SUBJECT  1u
#define STFS_META_LFIELD_SNAPSHOT 2u
#define STFS_META_LFIELD_SUBVOL   3u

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

/** 主体表：按主体查条目下标（不存在返回 STFS_ERR_SUBJECT_UNKNOWN）。 */
stfs_status_t stfs_meta_subject_index(const stfs_meta_context_t *ctx,
                                      const stfs_subject_t *subject,
                                      uint32_t *out_index);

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
/** 名称校验（定长 UTF-8 字段；长度、空名、保留名）。 */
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

#ifdef __cplusplus
}
#endif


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
 * 维护者已裁冻结点）；② `16 + data_len ≤ 半包`（`G = 0` ⇒ 上界 `data_len ≤ 65,392`，4 KiB 簇）。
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
/** 带长度的折叠比较（名字字节**不保证 NUL 结尾**时用它；长度不同直接不同）。 */
uint32_t stfs_meta_name_fold_eq_n(const char *a, uint32_t alen, const char *b, uint32_t blen);
/** 带长度的折叠哈希（与 `stfs_meta_name_hash` 同算法，只按 len 截断）。 */
uint32_t stfs_meta_name_hash_n(const char *name, uint32_t len);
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

#endif /* STFS_META_INTERNAL_H */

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
