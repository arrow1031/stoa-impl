/*
 * predict_internal.h — 包 40 预测机与统一缓存（L1，task-10 P1–P9）包内私有头。
 * 设计依据：docs/PREDICTION-DESIGN-2026-12-30.md（§5–§7）。
 * 全部状态落在 ctx->pred（定长、静态、不落盘、挂载清零）；零动态分配。
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_PREDICT_INTERNAL_H
#define STFS_PREDICT_INTERNAL_H

#include "meta.h"

/* --- 可调参数（集中一处；-D 可覆盖，供 build_variant 的 PRED_OFF / BUDGET_HALF 等档） --- */
#ifndef STFS_PRED_ENABLE
#define STFS_PRED_ENABLE 1                    /* P9：默认开（可 -DSTFS_PRED_ENABLE=0 回退） */
#endif
#ifndef STFS_PRED_FLAGS_DEFAULT
#define STFS_PRED_FLAGS_DEFAULT 0x1FFu        /* L1 bits 0..6 + L2a bit7(0x80) + L2b bit8(0x100) 默认开；回退降 0x07F */
#endif
#define STFS_PRED_STREAMS 16u
#define STFS_PRED_WTAB 1024u
#define STFS_PRED_WFEAT 20u
#define STFS_PRED_GHR_BITS 16u
#define STFS_PRED_PHT_N 256u
#define STFS_PRED_DIR_SLOTS 4u
#define STFS_PRED_NAME_SLOTS 128u
#define STFS_PRED_STAGES 2u
#define STFS_PRED_WIN_BYTES 65536u
#define STFS_PRED_WARM 32u
#define STFS_PRED_PHT_W 24
#define STFS_PRED_ETA 1
#define STFS_PRED_WCLIP 127
#define STFS_PRED_TH1 64
#define STFS_PRED_TH2 160
#define STFS_PRED_TH3 320
#define STFS_PRED_REORDER_TOL 4096u
#define STFS_PRED_STRIDE_MAX (16u * 1024u * 1024u)
#define STFS_PRED_REGION_BYTES 65536u
#define STFS_PRED_MIN_AHEAD 4096u
#define STFS_PRED_MAX_AHEAD 65536u
#define STFS_PRED_BUDGET_BYTES (256u * 1024u)
#define STFS_PRED_BUDGET_CAP (512u * 1024u)
#define STFS_PRED_REFILL_EVERY 64u
#define STFS_PRED_STREAM_CAP (128u * 1024u)
#define STFS_PRED_STREAM_IDLE_TICKS 256u      /* task-274：槽空闲超过这么多次访问即老化清 valid（不占 active/预算） */
#define STFS_PRED_READ_BUDGET_FLOOR (64u * 1024u) /* task-274：读预取单流预算下限（=最大 ahead；仅活跃读流分分母） */
#define STFS_PRED_MISS_QUIET 3u
#define STFS_PRED_QUIET_ACCESS 32u
/* P0（task-263）：在线自学习机制参数（与旧 quiet/throttle 硬门无关；旧宏仅保留兼容）。 */
#define STFS_PRED_EXPLORE_EVERY 16u   /* 有界探索：每 N 次访问允许一次 4K 探针（不是负载特判） */
#define STFS_PRED_AGE_EVERY 64u       /* TAGE 式 u-bit aging 周期（按流 n_access） */
#define STFS_PRED_PROBE_AHEAD 4096u   /* 探索/退避时的最小探针窗口 */
#define STFS_PRED_CONF_INIT 1u        /* 每流 2-bit 饱和置信初值（谨慎起步） */
/* P1（task-264）：TAGE-lite（3 历史长度表 × 32 项，几何历史 gghr + 结果历史 ghr） */
#define STFS_PRED_TAGE_TABLES 3u
#define STFS_PRED_TAGE_N 32u
#define STFS_PRED_TAGE_W 20

/* P1：内容捷径/app_head 改用主体表权威世代号（stfs_meta_subject_visible_ref）作 per-subject 版本键；
 *   不再被无关提交的全局 cache_epoch/txn 清空，也不依赖本地版本表（无表满淘汰/不复活问题）。 */

typedef struct stfs_pred_tage_ent {
    uint8_t tag;
    uint8_t ctr;
    uint8_t u;
    uint8_t valid;
} stfs_pred_tage_ent_t;

/* --- L2a（task-11）：per-image 序列/角色 --- */
#define STFS_APP_IMAGES 8u
#define STFS_APP_FILES 8u
#define STFS_APP_NGRAM 16u
#define STFS_APP_HEADS 2u
#define STFS_APP_ROLE_APPEND  0x01u
#define STFS_APP_ROLE_REWRITE 0x02u
#define STFS_APP_ROLE_CACHE   0x04u
#define STFS_APP_ROLE_ASSET   0x08u
#define STFS_APP_ROLE_CONFIG  0x10u
#define STFS_APP_ROLE_ALL     0x1Fu
#define STFS_APP_ROLE_SCORE   4u

/* 子功能位（pred.sub_flags）；默认全开 L1+L2a+L2b（0x1FF；回退降 L1-only 0x07F）。 */
#define STFS_PRED_BIT_STREAM 0x001u
#define STFS_PRED_BIT_PERCEPTRON 0x002u
#define STFS_PRED_BIT_STAGE 0x004u
#define STFS_PRED_BIT_MAP 0x008u   /* 既有 file_map_cache（task-9 R1）做 A/B 门控 */
#define STFS_PRED_BIT_DIR 0x010u
#define STFS_PRED_BIT_NAME 0x020u
#define STFS_PRED_BIT_WRITE 0x040u
#define STFS_PRED_BIT_APP 0x080u
#define STFS_PRED_BIT_CONTENT 0x100u

/* 预测器种类 */
#define STFS_PRED_KIND_NONE 0u
#define STFS_PRED_KIND_SEQ 1u
#define STFS_PRED_KIND_STRIDE 2u
#define STFS_PRED_KIND_REGION 3u

/* dir_chunk_t 从 dir.c 移入本头（仅包内；字段/公开 ABI 不变），供目录块缓存条目使用。 */
typedef struct dir_chunk {
    stfs_subject_t subject;
    uint32_t payload_len;
    uint32_t entry_used;
    uint32_t entry_cap;
    uint32_t attrs_off;
    uint32_t attrs_cap;
    uint32_t next_chunk;
} dir_chunk_t;

/* P5：目录块缓存（4×4088B）与 path-target（128 条）条目。 */
typedef struct stfs_pred_dir_ent {
    stfs_subject_t subject;
    uint64_t       epoch;
    uint64_t       txn;
    uint32_t       payload_len;
    uint32_t       valid;
    uint64_t       lru;
    uint8_t        payload[STFS_META_DIR_CAP_BYTES];
    dir_chunk_t    c;
} stfs_pred_dir_ent_t;

typedef struct stfs_pred_name_ent {
    stfs_subject_t parent;
    uint32_t       name_hash;
    uint32_t       name_len;
    uint64_t       epoch;
    uint64_t       txn;
    uint32_t       subject_a;
    uint32_t       chunk;
    uint16_t       slot;
    uint16_t       attrs_slot;
    uint32_t       valid;
    uint64_t       lru;
} stfs_pred_name_ent_t;

typedef struct stfs_pred_stream {
    uint64_t subject_a;
    uint32_t op;                 /* 0=读流 1=写流 */
    uint32_t valid;
    uint64_t last_off;
    uint64_t last_end;
    uint64_t last_txn;
    uint32_t last_len;
    uint32_t last_hit;
    int64_t  stride;
    uint32_t stride_conf;
    uint32_t seq_run;
    uint64_t seq_next;
    uint64_t region_lo, region_hi;
    uint32_t region_run;
    uint64_t ghr;
    uint64_t pred_off;
    uint32_t pred_want;
    uint32_t pred_ll;
    uint32_t pred_valid;
    uint32_t pred_taken;          /* P0：上一条预测的 taken（0=abstain；命中率分母只含 taken） */
    uint32_t pred_conf;           /* P0：上一条预测的置信档 0..3（弱置信更新用） */
    uint32_t pred_span;           /* P0：候选评估窗口（即使 abstain 也评估候选对错以学习） */
    uint32_t pred_n;
    uint32_t n_access;
    uint32_t quiet;
    uint32_t miss_run;
    uint32_t spent_tokens;
    uint8_t  conf_sat;            /* P0：每流 2-bit 饱和置信 0..3（正确+1/错误-1，只在本流有候选时更新） */
    int8_t   pf_fb;               /* P0：最近预取反馈 +1=命中/可用，-1=浪费/失效 */
    uint8_t  backoff;             /* P0：每流效用退避 0..2（非永久；有界探针+衰减恢复） */
    uint8_t  conf_pad;
    uint16_t pred_idx[STFS_PRED_WFEAT];
    int8_t   pred_feat[STFS_PRED_WFEAT];
    int8_t   pred_y;
    uint16_t pred_pht_idx;
    uint16_t pred_pad;
    int8_t   w[STFS_PRED_WTAB];
    uint8_t  pht[STFS_PRED_PHT_N];
    uint8_t  pht_u[STFS_PRED_PHT_N];  /* P0：TAGE 式 2-bit useful（provider 对且 weak/alt 不同时置，错误清零，定期 aging） */
    /* P1：TAGE-lite 多历史表（几何历史 gghr + 结果历史 ghr；与 20 特征/perceptron/PHT u-bit 融合进 score） */
    uint64_t gghr;
    stfs_pred_tage_ent_t tage[STFS_PRED_TAGE_TABLES][STFS_PRED_TAGE_N];
    uint16_t tage_last_idx[STFS_PRED_TAGE_TABLES];
    uint8_t  tage_last_tag[STFS_PRED_TAGE_TABLES];
    uint8_t  tage_prov;
    uint16_t tage_pad1;
    uint64_t recent_rh[8];
    uint64_t recent_ra[8];
    uint64_t recent_rb[8];
    uint64_t recent_rblk[8];
    uint32_t recent_pos;
    uint32_t last_tick;          /* task-274：最近一次访问的 access_tick（槽老化/活跃读流判定；复用原 recent_pad 槽位，尺寸不变） */
    uint64_t n_pred, n_hit, n_miss, n_bytes_staged, n_bytes_used, n_quiet_skip;
} stfs_pred_stream_t;

/* L2a：per-image Markov 一阶/二阶转移（固定 16 项；count 饱和 16 位；不分配）。 */
typedef struct stfs_app_t1 {
    uint64_t fa, fb, ta, tb;
    uint16_t count;
    uint8_t  valid;
    uint8_t  pad;
    uint32_t lru;                /* task-277：最近使用时钟（LRU 淘汰；填现有对齐 padding，尺寸不变） */
} stfs_app_t1_t;

typedef struct stfs_app_t2 {
    uint64_t aa, ab, ba, bb, ta, tb;
    uint16_t count;
    uint8_t  valid;
    uint8_t  pad;
    uint32_t lru;                /* task-277：最近使用时钟（LRU 淘汰；填现有对齐 padding，尺寸不变） */
} stfs_app_t2_t;

/* L2a：镜像内最近访问的文件条目 + 角色证据分（scores[5]，>=4 定角色）。 */
typedef struct stfs_app_file {
    uint64_t a, b;
    uint64_t last_off, last_end, last_size;
    uint32_t reads, writes;
    uint32_t valid;
    uint32_t lru;
    uint8_t  scores[5];
    uint8_t  role_bits;
    uint8_t  last_was_write;
    uint8_t  small_rep;
    uint8_t  tail_run;
    uint8_t  rew_run;
    uint32_t hits;               /* P1：L2 有用性——该文件条目被 app_head 命中次数 */
    uint32_t misses;             /* P1：L2 有用性——预测/预取失败或浪费次数 */
} stfs_app_file_t;

typedef struct stfs_app_image {
    uint32_t valid;
    uint32_t image_hash;
    uint32_t lru_tick;
    uint32_t has_last;
    uint32_t has_prev;
    uint32_t pad0;
    uint64_t last_a, last_b, prev_a, prev_b;
    stfs_app_t1_t t1[STFS_APP_NGRAM];
    stfs_app_t2_t t2[STFS_APP_NGRAM];
    stfs_app_file_t files[STFS_APP_FILES];
} stfs_app_image_t;

/* L2a：app_head 元数据预热（2 槽；只缓存文件对象头/载荷字节，不缓存用户数据）。 */
typedef struct stfs_app_head {
    uint64_t a, b;
    uint64_t epoch;              /* P1：reset_epoch（全局保守失效代） */
    uint64_t txn;                /* P1：subject gen（主体表权威世代，per-subject 版本键） */
    uint64_t lru;
    uint32_t valid;
    uint32_t got;
    uint32_t used;
    uint32_t hits;               /* P1：命中次数（有用性保留淘汰用） */
    uint32_t wastes;             /* P1：预测浪费/失败次数 */
    uint32_t image_hash;         /* task-282：本缓存头由哪个 image 预取（填 fh 前的对齐 padding；sizeof 不变） */
    stfs_meta_file_head_t fh;
    uint8_t  fbuf[STFS_META_FILE_PAYLOAD_BYTES];
} stfs_app_head_t;

/* L2b：内容捷径表（32 项；kind 1=ZERO 2=ALIAS；版本键 epoch/txn；不存页副本）。 */
#define STFS_APP_CONTENT_N 32u
#define STFS_APP_CONTENT_ZERO 1u
#define STFS_APP_CONTENT_ALIAS 2u
typedef struct stfs_app_content_ent {
    uint64_t dst_a, dst_b;
    uint64_t block_idx;
    uint64_t size;
    uint64_t epoch, txn;         /* P1：epoch=reset_epoch；txn=subject gen（主体表权威世代，per-subject 版本键） */
    uint64_t src_a, src_b, src_blk;
    uint64_t hash;
    uint64_t lru;
    uint32_t kind;
    uint32_t valid;
    uint32_t hits;               /* P1：L2 有用性——命中次数 */
    uint32_t pad2;
} stfs_app_content_ent_t;

typedef struct stfs_pred_stage {
    uint8_t  data[STFS_PRED_WIN_BYTES];
    uint32_t stream_idx;
    uint32_t data_off;   /* H-265：已消费前缀在 data[] 内的偏移（stage_take 消费后前移，避免剩余读重放旧前缀） */
    uint64_t gen64;
    uint64_t subject_a;
    uint64_t txn;
    uint64_t epoch;
    uint64_t off;
    uint32_t len;
    uint32_t valid;
    uint64_t use_tick;           /* P1：最近使用/提交时刻（多槽选槽 LRU 用） */
} stfs_pred_stage_t;

typedef struct stfs_meta_pred {
    uint32_t enabled;
    uint32_t sub_flags;
    uint64_t mount_seq;
    uint64_t cache_epoch;
    uint64_t reset_epoch;        /* P1：全局保守失效代（回滚/失败/低层直写/挂载 reset；正常提交不推进） */
    uint64_t reset_pending_txn;  /* P1-2：可疑 epoch_bump 时的 txn_id（延迟到下一访问判定：txn 未前进才真全局失效） */
    uint64_t last_forward_txn;   /* P1-2：最近一次 txn 前进的 epoch_bump（同一 txn 的第二次 bump=提交完成） */
    uint32_t reset_pending;      /* P1-2：可疑全局失效待判定 */
    uint32_t reset_pad0;
    uint64_t n_global_reset;     /* P1-2：真正执行全局 reset 的次数（内部测试用，不新增 diag 键） */
    uint64_t last_txn;
    uint64_t stage_clock;
    uint32_t tokens;
    uint32_t access_tick;
    uint32_t active_streams;
    uint32_t throttle;
    uint16_t recent16;
    uint16_t recent_fill;
    uint32_t map_clock;
    uint32_t name_clock;
    int32_t  utility;             /* P0：在线效用（命中节省字节 - 浪费字节；周期衰减） */
    uint32_t utility_pad;
    uint32_t backoff_events;      /* P0：退避事件计数（PredBackoffN） */
    uint32_t explore_events;      /* P0：有界探索计数（PredExploreN） */
    uint32_t update_events;       /* P0：权重更新总数（PredUpdN） */
    uint32_t weak_update_events;  /* P0：弱置信更新数（PredWeakUpdN） */
    stfs_pred_stream_t streams[STFS_PRED_STREAMS];
    stfs_pred_dir_ent_t dir[STFS_PRED_DIR_SLOTS];
    stfs_pred_name_ent_t name[STFS_PRED_NAME_SLOTS];
    stfs_pred_stage_t stage[STFS_PRED_STAGES];
    stfs_app_image_t app[STFS_APP_IMAGES];
    stfs_app_head_t app_head[STFS_APP_HEADS];
    stfs_app_content_ent_t content[STFS_APP_CONTENT_N];
    uint32_t app_clock;
    uint32_t role_class_n;
    uint32_t content_clock;
    uint32_t content_pad;
    uint64_t app_img_n;
    uint64_t n_pred, n_hit, n_miss, n_stage_issued, n_stage_used, n_stage_drop;
    uint64_t n_bytes_staged, n_bytes_used;
    uint64_t n_budget_skip, n_quiet_skip, n_map_hit, n_map_miss, n_dir_hit, n_dir_miss;
    uint64_t n_name_hit, n_name_miss, n_name_bad, n_reload_drop, n_epoch_bump;
    uint64_t app_hit, app_miss, app_files_pref, app_pref_bytes, app_pref_wasted;
    uint64_t role_cnt[5], zero_hit, zero_ins, alias_hit, alias_ins;
    /* P1：内部观测（不新增 diag 键；测试/后续调参用） */
    uint64_t n_subj_epoch_bump;
    uint64_t n_content_hit, n_content_evict;
    uint64_t n_tage_provider, n_tage_alloc, n_tage_flip;
    uint64_t n_app_evict_low;
} stfs_meta_pred_t;

typedef struct stfs_pred_write_window {
    uint32_t active_streams;
    uint32_t suggested_group;
    uint32_t next_off_bucket;
} stfs_pred_write_window_t;

typedef struct stfs_pred_decision {
    uint32_t taken;
    uint32_t conf;
    uint32_t kind;
    uint64_t cand_off;
    uint32_t want;
} stfs_pred_decision_t;

/* --- 生命周期/配置（predict.c） --- */
void stfs_meta_pred_reset(stfs_meta_context_t *ctx);
void stfs_meta_pred_epoch_bump(stfs_meta_context_t *ctx);
int  stfs_pred_is_on(const stfs_meta_context_t *ctx);
int  stfs_pred_sub_on(const stfs_meta_context_t *ctx, uint32_t bit);

/* --- P2/P3: 训练/判决（predict.c） --- */
void stfs_pred_on_access(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                         uint32_t is_write, uint64_t off, uint32_t len,
                         uint64_t file_size, stfs_pred_decision_t *out);
/* P0：读入口带 cache_hit（rdc 元数据/数据缓存是否命中）供可学习特征；旧入口等价 cache_hit=0。 */
void stfs_pred_on_access_ex(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                            uint32_t is_write, uint64_t off, uint32_t len,
                            uint64_t file_size, uint32_t cache_hit, stfs_pred_decision_t *out);
uint32_t stfs_pred_budget_grant(stfs_meta_context_t *ctx, uint16_t stream_idx,
                                const stfs_pred_decision_t *dec, uint64_t off, uint32_t len,
                                uint64_t file_size, uint64_t *out_pref_off);
/* P1：TAGE-lite 查表（最长匹配历史表作 provider；返回 1=有 provider 并把加权项写入 *out_term） */
int  stfs_pred_tage_eval(const stfs_pred_stream_t *s, uint64_t pc, uint32_t len,
                         int32_t *out_term, uint32_t *out_prov);
void stfs_pred_tage_index(const stfs_pred_stream_t *s, uint64_t pc, uint32_t len, uint32_t t,
                          uint32_t *out_idx, uint8_t *out_tag);
uint64_t stfs_pred_tage_key(const stfs_pred_stream_t *s, uint32_t len);

/* --- P5：目录块缓存 + path-target（predict.c） --- */
int  stfs_pred_dir_lookup(stfs_meta_context_t *ctx, const stfs_subject_t *chunk_subj,
                          uint8_t *buf, dir_chunk_t *c);
void stfs_pred_dir_store(stfs_meta_context_t *ctx, const stfs_subject_t *chunk_subj,
                         const uint8_t *payload, uint32_t payload_len, const dir_chunk_t *c);
int  stfs_pred_name_lookup(stfs_meta_context_t *ctx, const stfs_subject_t *parent,
                           const char *name, uint32_t *chunk, uint16_t *slot,
                           uint32_t *subject_a, uint16_t *attrs_slot);
void stfs_pred_name_store(stfs_meta_context_t *ctx, const stfs_subject_t *parent,
                          const char *name, uint32_t subject_a, uint32_t chunk,
                          uint16_t slot, uint16_t attrs_slot);
void stfs_pred_name_store_n(stfs_meta_context_t *ctx, const stfs_subject_t *parent,
                            const char *name, uint32_t name_len, uint32_t subject_a,
                            uint32_t chunk, uint16_t slot, uint16_t attrs_slot);
void stfs_pred_name_invalidate(stfs_meta_context_t *ctx, const stfs_subject_t *parent);

/* --- P6：next-window staging（predict.c 提供标签/槽；读盘动作在 file.c） --- */
int  stfs_pred_stage_alloc(stfs_meta_context_t *ctx, uint16_t stream_idx,
                           uint64_t subject_a, uint64_t gen, uint64_t off, uint32_t len,
                           uint8_t **out_buf, uint32_t *out_slot);
void stfs_pred_stage_commit(stfs_meta_context_t *ctx, uint32_t stage_slot, uint32_t got);
void stfs_pred_stage_drop(stfs_meta_context_t *ctx, uint32_t stage_slot);
/* H-264：stage 消费（支持前缀/部分命中）：返回 [off, off+len) 中可消费的字节数（0=无命中）；
 *   allow_partial=1 时最多返回 stage 剩余前缀（覆盖读的一段即可消费，剩余请求由调用方走原读）；
 *   只把实际交付字节计 HitBytes，剩余保留/未消费部分留待后续或记 Waste。 */
uint32_t stfs_pred_stage_take(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                               uint64_t off, uint32_t len, uint32_t allow_partial,
                               const uint8_t **out_src);
void stfs_pred_invalidate_subject(stfs_meta_context_t *ctx, const stfs_subject_t *subject);

/* --- P7：写侧 hint / 写后 update --- */
void stfs_pred_on_write_ok(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                           uint64_t off, const uint8_t *data, uint32_t len,
                           uint64_t old_size, uint64_t new_size);
uint32_t stfs_pred_write_locality(stfs_meta_context_t *ctx, const stfs_subject_t *subject,
                                  uint64_t off, uint64_t *out_near_cluster);
void stfs_pred_write_window(stfs_meta_context_t *ctx, stfs_pred_write_window_t *out);
extern unsigned long long stfs_meta_dbg_wrpred_loc_n, stfs_meta_dbg_wrpred_win_n;

/* P5/P6 diag 全局计数（predict.c 定义；dir.c/driver 可 extern）。 */
extern unsigned long long stfs_meta_dbg_dirblk_hit_n, stfs_meta_dbg_dirblk_miss_n;
extern unsigned long long stfs_meta_dbg_name_hit_n, stfs_meta_dbg_name_miss_n, stfs_meta_dbg_name_bad_n;
extern unsigned long long stfs_meta_dbg_nextwin_hit_n, stfs_meta_dbg_nextwin_fill_n, stfs_meta_dbg_nextwin_drop_n;
extern unsigned long long stfs_meta_dbg_pred_attempt_n, stfs_meta_dbg_pred_abstain_n;
extern unsigned long long stfs_meta_dbg_pred_upd_n, stfs_meta_dbg_pred_weak_upd_n;
extern unsigned long long stfs_meta_dbg_pred_grant_bytes_n, stfs_meta_dbg_pred_hit_bytes_n;
extern unsigned long long stfs_meta_dbg_pred_waste_bytes_n;
extern unsigned long long stfs_meta_dbg_pred_conf_low_n, stfs_meta_dbg_pred_conf_mid_n, stfs_meta_dbg_pred_conf_high_n;
extern unsigned long long stfs_meta_dbg_pred_explore_n, stfs_meta_dbg_pred_backoff_n;

/* --- L2a：per-image 序列/角色 + app_head 元数据预热（predict.c） --- */
void stfs_pred_app_on_open(stfs_meta_context_t *ctx, uint32_t image_hash,
                           const stfs_subject_t *subject, uint32_t created);
void stfs_pred_app_on_read_ok(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                              uint64_t off, uint32_t len, uint64_t file_size);
void stfs_pred_app_on_write_ok(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                               uint64_t off, uint32_t len, uint64_t old_size, uint64_t new_size);
int  stfs_pred_app_role(const stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot);
int  stfs_pred_app_head_get(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                            uint8_t *out, uint32_t *out_got, stfs_meta_file_head_t *out_fh);
void stfs_pred_app_prefetch_next(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                 const stfs_meta_handle_slot_t *slot);
extern unsigned long long stfs_meta_dbg_app_pred_hit_n, stfs_meta_dbg_app_pred_miss_n;
extern unsigned long long stfs_meta_dbg_app_files_pref_n, stfs_meta_dbg_app_pref_bytes_n;
extern unsigned long long stfs_meta_dbg_app_pref_wasted_n;
extern unsigned long long stfs_meta_dbg_role_append_n, stfs_meta_dbg_role_rewrite_n;
extern unsigned long long stfs_meta_dbg_role_cache_n, stfs_meta_dbg_role_asset_n;
extern unsigned long long stfs_meta_dbg_role_config_n, stfs_meta_dbg_role_class_n;
extern unsigned long long stfs_meta_dbg_app_img_n;

/* --- L2b：ZERO/ALIAS 内容捷径（predict.c 表/版本校验；file.c 的 dbuf 页访问/短路） --- */
uint64_t stfs_pred_content_hash(const uint8_t *data, uint32_t len);
void stfs_pred_recent_note(stfs_meta_context_t *ctx, uint64_t a, uint64_t b,
                           uint64_t block_idx, uint64_t hash);
int  stfs_pred_recent_find(stfs_meta_context_t *ctx, uint64_t hash, uint64_t *sa, uint64_t *sb,
                           uint64_t *sblk);
void stfs_pred_content_put_zero(stfs_meta_context_t *ctx, const stfs_subject_t *dst,
                                uint64_t block_idx, uint64_t size);
void stfs_pred_content_put_alias(stfs_meta_context_t *ctx, const stfs_subject_t *dst,
                                 uint64_t block_idx, uint64_t size,
                                 uint64_t src_a, uint64_t src_b, uint64_t src_blk, uint64_t hash);
int  stfs_pred_content_lookup(stfs_meta_context_t *ctx, const stfs_subject_t *dst,
                              uint64_t block_idx, stfs_app_content_ent_t *out);
extern unsigned long long stfs_meta_dbg_zero_hit_n, stfs_meta_dbg_zero_ins_n;
extern unsigned long long stfs_meta_dbg_alias_hit_n, stfs_meta_dbg_alias_ins_n;

#endif /* STFS_PREDICT_INTERNAL_H */
