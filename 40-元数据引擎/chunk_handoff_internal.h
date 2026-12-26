/*
 * chunk_handoff_internal.h — v4 压缩卷的**移交协议**（用户批准 → 产块落盘 → 提交点 → 释放原文）
 * ============================================================================
 * 形状（人类 P1 原话 / Lead 裁定 2026-12-16）：「缓冲区先复制压缩好再让用户决定何时移交原文」；
 * 「压缩块不可变；重压/覆盖走新分配 + 提交点」。本模块是「移交」这一步的协议机：
 *   · **用户批准闸门**：没有一份与作业/原文哈希绑定的批准记录（approved=1 + 批准人 + 时间 +
 *     记录 CRC），一个字节都不写盘（连 journal 都不读）；闸门是唯一实现点 stfs_ch_approval_gate()。
 *   · **幂等**：同一作业重放 —— 已 DONE ⇒ 零写返回 OK；中途被打断 ⇒ 先恢复（回滚或续完）再决断。
 *   · **中断可回滚**：提交点（commit_map）之前的任何失败/掉电 ⇒ 释放本次新簇、原文完好、
 *     journal 记 ROLLED_BACK；提交点之后的掉电 ⇒ 续完（释放原文簇、记 DONE）。
 *   · **每次移交留证据**：stfs_ch_result_t 抄回批准记录 + freed_staged/freed_source/readback 哈希。
 *
 * 本模块不碰设备、不分配器、不建线程：存储动作全部经调用方给的 stfs_ch_store_t 回调
 * （40/宿主 harness 实现）。它只做「顺序 + 判定 + 写前日志」：
 *
 *   ① approval gate（纯函数；不过 ⇒ NOT_APPROVED/STALE，0 次 store 调用）
 *   ② journal_read → 恢复：
 *        PREPARE / STAGED 且 map 未切换 ⇒ 回滚（free_job_run data/table → journal ROLLED_BACK）→ 重做
 *        STAGED 且 map 已切换（提交点已落）或 COMMITTED ⇒ 续完（free_run 原文 → journal DONE）
 *        DONE ⇒ 幂等返回（只读校验，零写）
 *   ③ 读原文 → stfs_cw_compress()（写侧）→ 哈希必须与批准记录绑定的一致
 *   ④ journal PREPARE（先写意图，再分配/写数据）
 *   ⑤ alloc_run(data) + alloc_run(table) → stfs_cw_bind_data_first() → write_run ×2
 *   ⑥ 从 store 读回再 stfs_cw_verify()（落盘字节逐页等于原文，才许往提交点走）
 *   ⑦ journal STAGED（记下新簇地址）→ commit_map()（**提交点**）→ journal COMMITTED
 *   ⑧ free_run(原文簇) → journal DONE → 读回（经 chunk_read 解压）整文件哈希 == 原文哈希
 *
 * store 回调约定：返回 0 = 成功；返回 STFS_CH_STORE_CRASH(-777) = 模拟掉电（引擎立即返回
 * STFS_CH_ERR_INTERRUPTED，**不做任何清理**，留给下一次调用的恢复路径）；其它负值 = 普通 I/O 失败
 * （预提交 ⇒ 引擎立刻回滚并返回 STFS_CH_ROLLED_BACK）。free_run 必须**幂等**（重复释放已空闲区间为
 * no-op）；alloc_run/free_job_run 按 (job_id, role) 记账（恢复期可释放「已分配但 PREPARE 之后没来得及
 * 写地址」的孤儿分配 —— 产品侧对应 40 的对象表/总账孤儿回收）。
 *
 * 变异负对照（默认 0；仅测试变异自证用）：
 *   STFS_CH_MUT_SKIP_APPROVAL  跳过批准闸门 ⇒ test_ch_requires_approval 必红
 *   STFS_CH_MUT_SKIP_ROLLBACK  回滚路径不释放 staged 簇 ⇒ test_ch_rollback_before_commit 必红
 *
 * 边界（本卡明确不做）：40 文件头 map3 落盘/卷头接线/驱动接线；批准的人类界面（FSCTL/工具）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_CHUNK_HANDOFF_H
#define STFS_CHUNK_HANDOFF_H

#include <stddef.h>
#include <stdint.h>

#include "chunk_write_internal.h"

/* 返回码：0 = 移交成功（DONE）；1/2 = 未移交但已收场（SKIPPED / ROLLED_BACK）；负值 = 失败。 */
#define STFS_CH_OK                    0
#define STFS_CH_SKIPPED               1   /* 写侧 SKIP（不可压缩）：不产块、不占新簇、原文不动 */
#define STFS_CH_ROLLED_BACK           2   /* 预提交失败：已回滚（原文完好、本次新簇已释放），可重跑 */
#define STFS_CH_ERR_BAD_ARG          -1
#define STFS_CH_ERR_NOT_APPROVED     -2   /* 没有有效批准记录（未批准/无批准人/无时间） */
#define STFS_CH_ERR_APPROVAL_STALE   -3   /* 批准记录与作业/原文哈希不符（记录 CRC 坏/换了原文/换了 job） */
#define STFS_CH_ERR_STORE            -4   /* 存储回调试错（非模拟掉电） */
#define STFS_CH_ERR_JOURNAL          -5   /* 写前日志损坏（魔数/CRC/长度不对） */
#define STFS_CH_ERR_VERIFY           -6   /* 读回校验失败（落盘字节不等于原文） */
#define STFS_CH_ERR_STATE            -7   /* 盘上/日志状态自相矛盾，或另一作业未收场 */
#define STFS_CH_ERR_INTERRUPTED      -8   /* 模拟掉电：本次没清理，下次调用恢复 */
#define STFS_CH_ERR_RECORD_CORRUPT   -9   /* 批准记录盘上 blob 结构不对（魔数/版本/长度/flags/保留位/尺寸） */

/* journal 阶段（结果/日志里的持久状态）。 */
#define STFS_CH_PHASE_NONE        0u
#define STFS_CH_PHASE_PREPARE     1u   /* 意图已记（含簇数），分配/写数据可能才开始 */
#define STFS_CH_PHASE_STAGED      2u   /* 新块已写且校验通过，提交点未落 */
#define STFS_CH_PHASE_COMMITTED   3u   /* 提交点已落（map 已指向新块），原文簇待释放 */
#define STFS_CH_PHASE_DONE        4u   /* 原文簇已释放且读回哈希一致 */
#define STFS_CH_PHASE_ROLLED_BACK 5u   /* 预提交回滚完成（原文完好） */

/* 簇角色（store 按 (job_id, role) 记账，恢复期用 free_job_run 清孤儿）。 */
#define STFS_CH_ROLE_DATA   0u
#define STFS_CH_ROLE_TABLE  1u

/* 模拟掉电返回码（store 回调返回它）：引擎立刻返回 INTERRUPTED、不做清理。 */
#define STFS_CH_STORE_CRASH -777

/* 写前日志固定长度（单条记录，覆盖写）。 */
#define STFS_CH_JOURNAL_BYTES 96u

/* 变异负对照（默认 0）。 */
#ifndef STFS_CH_MUT_SKIP_APPROVAL
#define STFS_CH_MUT_SKIP_APPROVAL 0
#endif
#ifndef STFS_CH_MUT_SKIP_ROLLBACK
#define STFS_CH_MUT_SKIP_ROLLBACK 0
#endif

/* 用户批准记录（先于一切写盘；与作业 + 原文哈希绑定）。 */
typedef struct {
    uint64_t job_id;
    uint32_t src_size;
    uint32_t src_crc32c;
    uint32_t src_fnv1a;
    uint32_t approver_id;     /* 批准人/会话 id；0 = 未记录 ⇒ 无效 */
    uint64_t approved_at_ms;  /* 批准时刻（单调/墙上时钟由调用方定）；0 = 未记录 ⇒ 无效 */
    uint32_t approved;        /* 必须 = 1（用户明确同意移交/删原文） */
    uint32_t record_crc32c;   /* 记录自身 CRC32C（stfs_ch_approval_seal 填） */
} stfs_ch_approval_t;

/* 作业：原文在哪、怎么压。 */
typedef struct {
    uint64_t job_id;
    uint32_t file_size;
    uint32_t chunk_pages;           /* K ∈ {1,2,4,8} */
    uint32_t min_saving_permille;   /* 写侧省簇门槛；0 = 无条件产块；默认 250 */
    uint32_t reserved;
    uint64_t orig_first_cluster;    /* 原文当前占的簇区间（提交后释放） */
    uint32_t orig_clusters;
    uint32_t reserved2;
} stfs_ch_job_t;

/* 新映射：提交点写进文件头的内容（map_version=3 + data run + chunk table 簇区间）。 */
typedef struct {
    uint64_t job_id;
    uint32_t file_size;
    uint32_t chunk_pages;
    uint32_t data_bytes;
    uint32_t table_bytes;
    uint64_t data_first_cluster;
    uint32_t data_clusters;
    uint32_t reserved;
    uint64_t table_first_cluster;
    uint32_t table_clusters;
    uint32_t source_crc32c;
    uint32_t source_fnv1a;
    uint32_t table_crc32c;
} stfs_ch_newmap_t;

/* 存储回调（调用方实现；本模块不碰设备）。 */
typedef struct {
    void *ctx;
    int32_t (*src_read)(void *ctx, uint64_t job_id, uint32_t off, uint8_t *buf, uint32_t len);
    int32_t (*alloc_run)(void *ctx, uint64_t job_id, uint32_t role, uint32_t n, uint64_t *first);
    int32_t (*free_job_run)(void *ctx, uint64_t job_id, uint32_t role);
    int32_t (*free_run)(void *ctx, uint64_t first, uint32_t n);
    int32_t (*write_run)(void *ctx, uint64_t first, uint32_t n, const uint8_t *bytes, uint32_t byte_count);
    int32_t (*read_run)(void *ctx, uint64_t first, uint32_t n, uint8_t *bytes, uint32_t byte_count);
    int32_t (*commit_map)(void *ctx, const stfs_ch_newmap_t *m, const stfs_ch_job_t *j);
    int32_t (*map_is_new)(void *ctx, const stfs_ch_newmap_t *m, int32_t *is_new);
    int32_t (*journal_read)(void *ctx, uint8_t *buf, uint32_t cap, uint32_t *len);
    int32_t (*journal_write)(void *ctx, const uint8_t *buf, uint32_t len);
} stfs_ch_store_t;

/* 调用方给的工作缓冲（本模块不分配、不持有）。 */
typedef struct {
    uint8_t *src;        uint32_t src_cap;        /* ≥ file_size */
    uint8_t *data;       uint32_t data_cap;       /* ≥ stfs_cw_data_bytes_max(file_size) */
    uint8_t *table;      uint32_t table_cap;      /* ≥ stfs_cw_table_bytes_needed(file_size, K) */
    uint8_t *scratch;    uint32_t scratch_cap;    /* ≥ STFS_CW_SCRATCH_BYTES */
    uint8_t *page_buf;   uint32_t page_buf_cap;   /* ≥ STFS_CW_PAGE_BYTES */
    void    *lz4_workspace; uint32_t lz4_workspace_bytes; /* ≥ STFS_LZ4_WORKSPACE_BYTES 且 4 对齐 */
    uint8_t *readback;   uint32_t readback_cap;   /* ≥ file_size（提交后经读侧解回来比对） */
} stfs_ch_io_t;

/* 移交结果 + 证据（批准记录抄回、回滚/释放读数、读回哈希）。 */
typedef struct {
    uint32_t phase;                  /* 结束时盘上 journal 阶段（STFS_CH_PHASE_*） */
    int32_t  last_error;             /* 失败时的具体错误码（0 = 无） */
    uint32_t approval_ok;            /* 1 = 批准闸门通过 */
    stfs_ch_approval_t approval;     /* 批准的抄本（每次移交的批准记录） */
    uint32_t recovered;              /* 1 = 开头从残留状态恢复过（回滚或续完） */
    uint32_t rolled_back;            /* 1 = 发生过预提交回滚 */
    uint32_t idempotent;             /* 1 = 作业早已 DONE（本次零写） */
    uint32_t staged_clusters;        /* 本次/恢复遇到的 staging 簇数（data+table） */
    uint32_t freed_staged_clusters;  /* 回滚释放的 staging 簇数 */
    uint32_t freed_source_clusters;  /* 提交后释放的原文簇数 */
    uint32_t data_clusters;
    uint32_t table_clusters;
    uint32_t orig_clusters;
    uint32_t data_bytes;
    uint32_t table_bytes;
    uint32_t verify_pages;
    uint32_t saved_permille;
    uint32_t source_crc32c;
    uint32_t source_fnv1a;
    uint32_t table_crc32c;
    uint32_t readback_crc32c;        /* 移交后经读侧解回来重算的整文件 CRC32C */
    uint32_t readback_fnv1a;
    uint32_t readback_ok;            /* 1 = 读回哈希与批准记录（原文）逐位相同 */
} stfs_ch_result_t;

/* 批准记录的 CRC32C（覆盖除 record_crc32c 外的全部字段；固定编码，不含结构体 padding）。 */
uint32_t stfs_ch_approval_crc(const stfs_ch_approval_t *a);

/* 填 record_crc32c（调用方填完其余字段后调一次）。 */
void stfs_ch_approval_seal(stfs_ch_approval_t *a);

/* 批准闸门（唯一实现点；纯函数）：0 = 通过；NOT_APPROVED / APPROVAL_STALE。 */
int32_t stfs_ch_approval_gate(const stfs_ch_job_t *job, const stfs_ch_approval_t *a);

/* 批准记录**盘上固定 64 B 记录**（task-241；布局见 docs/COMPRESS-APPROVAL-RECORD-2026-12-20.md，
 * 小端序、不含结构体 padding）：
 *   0..4   'S','T','F','A'        魔数
 *   4..6   version = 1 (u16)      6..8 record_bytes = 64 (u16)
 *   8..12  flags = 0 (u32)        12..16 reserved = 0 (u32)
 *   16..24 job_id (u64)           24..28 src_size (u32)      28..32 src_crc32c (u32)
 *   32..36 src_fnv1a (u32)        36..40 approver_id (u32)   40..48 approved_at_ms (u64)
 *   48..52 approved (u32)         52..56 record_crc32c (u32)  56..64 reserved_tail = 0 (u64)
 * 字段页的完整性只走**内存记录那一条 CRC**（record_crc32c = stfs_ch_approval_crc(其余字段)；
 * 不另算第二份 CRC）；结构字段逐条核。 */
#define STFS_CH_APPROVAL_RECORD_BYTES 64u

/* 编码到 out（容量 ≥ 64）；0 = OK；BAD_ARG = 空指针/容量不足；
 * APPROVAL_STALE = 记录自己没封口/字段被改（record_crc32c != crc）⇒ 不落盘。 */
int32_t stfs_ch_approval_encode(const stfs_ch_approval_t *a, uint8_t *out, uint32_t out_bytes);

/* 读回并校验：0 = OK（out 可直接喂 stfs_ch_approval_gate）；
 * RECORD_CORRUPT = 结构不对/长度 != 64；APPROVAL_STALE = 字段 CRC 不配（记录被改/过期）。 */
int32_t stfs_ch_approval_decode(const uint8_t *in, uint32_t in_bytes, stfs_ch_approval_t *out);

/* 恢复（不重做作业）：读 journal + 问 map 真相 —— 预提交 ⇒ 回滚（释放 staging 簇、记 ROLLED_BACK）；
 * 已提交 ⇒ 续完（释放原文簇、记 DONE）；DONE/ROLLED_BACK/无记录 ⇒ 无事。幂等。 */
int32_t stfs_ch_recover(const stfs_ch_store_t *st, const stfs_ch_job_t *job, stfs_ch_result_t *out);

/* 移交（完整协议，可重入/幂等）：见文件头 ①..⑧。out 必有证据（批准记录随时抄回）。 */
int32_t stfs_ch_run(const stfs_ch_store_t *st, const stfs_ch_job_t *job,
                    const stfs_ch_approval_t *approval,
                    const stfs_ch_io_t *io, stfs_ch_result_t *out);

#endif /* STFS_CHUNK_HANDOFF_H */
