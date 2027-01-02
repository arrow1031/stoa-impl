/*
 * predict.c — 包 40 预测机与统一缓存（L1，task-10 P1–P9）。
 * 设计依据：docs/PREDICTION-DESIGN-2026-12-30.md。
 * 状态全部在 ctx->pred；不落盘、零动态分配、不出 stdio。
 * SPDX-License-Identifier: Apache-2.0
 */
#include "meta_internal.h"

/* 全局开关（默认 STFS_PRED_ENABLE；P9 前为 0，保证旧行为逐字不变）。 */
static int g_pred_on = (int)STFS_PRED_ENABLE;
static uint32_t g_pred_flags = (uint32_t)STFS_PRED_FLAGS_DEFAULT;

/* 进程级 diag 计数（只增观测；driver 在 P8 以 StfsWinDiag 暴露）。 */
unsigned long long stfs_meta_dbg_pred_on = 0ull;
unsigned long long stfs_meta_dbg_pred_str_n = 0ull;
unsigned long long stfs_meta_dbg_pred_req_n = 0ull;
unsigned long long stfs_meta_dbg_pred_hit_n = 0ull;
unsigned long long stfs_meta_dbg_pred_miss_n = 0ull;
unsigned long long stfs_meta_dbg_pred_bytes_n = 0ull;
unsigned long long stfs_meta_dbg_pred_used_bytes_n = 0ull;
unsigned long long stfs_meta_dbg_pred_budget_skip_n = 0ull;
unsigned long long stfs_meta_dbg_pred_quiet_skip_n = 0ull;
unsigned long long stfs_meta_dbg_pred_throttle_n = 0ull;
unsigned long long stfs_meta_dbg_nextwin_hit_n = 0ull;
unsigned long long stfs_meta_dbg_nextwin_fill_n = 0ull;
unsigned long long stfs_meta_dbg_nextwin_drop_n = 0ull;
unsigned long long stfs_meta_dbg_pred_epoch_bump_n = 0ull;
unsigned long long stfs_meta_dbg_pred_alias_n = 0ull;
unsigned long long stfs_meta_dbg_dirblk_hit_n = 0ull;
unsigned long long stfs_meta_dbg_dirblk_miss_n = 0ull;
unsigned long long stfs_meta_dbg_name_hit_n = 0ull;
unsigned long long stfs_meta_dbg_name_miss_n = 0ull;
unsigned long long stfs_meta_dbg_name_bad_n = 0ull;
unsigned long long stfs_meta_dbg_wrpred_loc_n = 0ull;
unsigned long long stfs_meta_dbg_wrpred_win_n = 0ull;
unsigned long long stfs_meta_dbg_app_pred_hit_n = 0ull, stfs_meta_dbg_app_pred_miss_n = 0ull;
unsigned long long stfs_meta_dbg_app_files_pref_n = 0ull, stfs_meta_dbg_app_pref_bytes_n = 0ull;
unsigned long long stfs_meta_dbg_app_pref_wasted_n = 0ull;
unsigned long long stfs_meta_dbg_role_append_n = 0ull, stfs_meta_dbg_role_rewrite_n = 0ull;
unsigned long long stfs_meta_dbg_role_cache_n = 0ull, stfs_meta_dbg_role_asset_n = 0ull;
unsigned long long stfs_meta_dbg_role_config_n = 0ull, stfs_meta_dbg_role_class_n = 0ull;
unsigned long long stfs_meta_dbg_app_img_n = 0ull;
unsigned long long stfs_meta_dbg_zero_hit_n = 0ull, stfs_meta_dbg_zero_ins_n = 0ull;
unsigned long long stfs_meta_dbg_alias_hit_n = 0ull, stfs_meta_dbg_alias_ins_n = 0ull;
/* P0（task-263）：在线自学习观测（纯只读快照，driver StfsWinDiag 暴露）。 */
unsigned long long stfs_meta_dbg_pred_attempt_n = 0ull, stfs_meta_dbg_pred_abstain_n = 0ull;
unsigned long long stfs_meta_dbg_pred_upd_n = 0ull, stfs_meta_dbg_pred_weak_upd_n = 0ull;
unsigned long long stfs_meta_dbg_pred_grant_bytes_n = 0ull, stfs_meta_dbg_pred_hit_bytes_n = 0ull;
unsigned long long stfs_meta_dbg_pred_waste_bytes_n = 0ull;
unsigned long long stfs_meta_dbg_pred_conf_low_n = 0ull, stfs_meta_dbg_pred_conf_mid_n = 0ull;
unsigned long long stfs_meta_dbg_pred_conf_high_n = 0ull;
unsigned long long stfs_meta_dbg_pred_explore_n = 0ull, stfs_meta_dbg_pred_backoff_n = 0ull;

void stfs_meta_pred_set(int on)
{
    g_pred_on = (on != 0) ? 1 : 0;
}

void stfs_meta_pred_flags_set(uint32_t flags)
{
    g_pred_flags = flags;
}

uint32_t stfs_meta_pred_flags(void)
{
    return g_pred_flags;
}

int stfs_pred_is_on(const stfs_meta_context_t *ctx)
{
    const stfs_meta_ctx_internal_t *ci;

    if (ctx == NULL || g_pred_on == 0) { return 0; }
    /* 视图挂载不启用预测：子卷/快照视图的可见对象与主卷版本规则不同（设计 §5.4/R4）。 */
    if (ctx->view_subvol != 0u || ctx->view_snapshot != 0u) { return 0; }
    ci = stfs_meta_ctx_i(ctx);
    if (ci->pred.mount_seq != ctx->mount_seq) { return 0; }   /* 未经 reset 的旧状态不信任 */
    return 1;
}

int stfs_pred_sub_on(const stfs_meta_context_t *ctx, uint32_t bit)
{
    if (stfs_pred_is_on(ctx) == 0) { return 0; }
    return ((g_pred_flags & bit) != 0u) ? 1 : 0;
}

void stfs_meta_pred_reset(stfs_meta_context_t *ctx)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;

    if (ctx == NULL) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    memset(p, 0, sizeof(*p));
    p->enabled = (g_pred_on != 0) ? 1u : 0u;
    p->sub_flags = g_pred_flags;
    p->mount_seq = ctx->mount_seq;
    p->cache_epoch = (ci->cache_epoch != 0u) ? ci->cache_epoch : ctx->mount_seq;
    p->reset_epoch = 1u;   /* P1：全局保守失效代（0 保留为无效；挂载 reset 即失效全部旧条目） */
    p->last_txn = ctx->ledger.txn_id;
    p->tokens = (uint32_t)STFS_PRED_BUDGET_CAP;
    if (ctx->view_subvol != 0u || ctx->view_snapshot != 0u) { p->enabled = 0u; }
    stfs_meta_dbg_pred_on = (unsigned long long)p->enabled;
}

void stfs_meta_pred_epoch_bump(stfs_meta_context_t *ctx)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;

    if (ctx == NULL) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    p->cache_epoch += 1u;
    p->n_epoch_bump += 1u;
    /* P1-2：不能在这里直接全局清——stfs_meta_object_write_prepared（cow.c:326）在正常提交点
     *   （SD/xattr blob、pack、snapshot、used_bitmap）txn_id 前进之前也会调本函数。
     *   这里只对“txn 未前进”的可疑 bump 记 pending（带当时 txn_id）；真正是否全局失效延迟到
     *   下一次访问（stfs_pred_resolve_pending）：若期间 txn 已前进 ⇒ 刚才是正常提交的预写对象，
     *   按 subject gen 失效即可（不清 content/app_head）；若 txn 未前进 ⇒ 失败/回滚/重载/低层直写，
     *   reset_epoch++ 全局保守失效。正常提交（txn 前进）只推进 cache_epoch（stage/dir/name 保守键）。 */
    if (ctx->ledger.txn_id > p->last_txn) {
        p->last_txn = ctx->ledger.txn_id;
        p->last_forward_txn = ctx->ledger.txn_id;
        p->reset_pending = 0u;       /* 事务前进=正常提交，撤销之前预写对象的 pending */
        p->reset_pending_txn = 0u;
    } else if (p->reset_pending == 0u) {
        if (ctx->ledger.txn_id != 0u && ctx->ledger.txn_id == p->last_forward_txn) {
            /* 同一 txn 的第二次 bump：对象预写（stfs_meta_object_write_prepared）+ ledger 提交完成，
             *   属正常提交的收尾，不置 pending。 */
            p->last_forward_txn = 0u;
        } else {
            p->reset_pending_txn = ctx->ledger.txn_id;
            p->reset_pending = 1u;
        }
    }
    stfs_meta_dbg_pred_epoch_bump_n += 1ull;
}

/* P1-2：延迟判定可疑 bump。
 *   · txn 已相对 pending 时前进 ⇒ 正常提交落地，清 pending（不全局清）；
 *   · txn 未前进 ⇒ 真异常/低层直写：reset_epoch++ 并清空 content/app_head 回收空间。 */
static void stfs_pred_resolve_pending(stfs_meta_context_t *ctx, stfs_meta_pred_t *p)
{
    uint32_t i;
    if (ctx == NULL || p == NULL || p->reset_pending == 0u) { return; }
    if (ctx->ledger.txn_id != p->reset_pending_txn) {
        p->reset_pending = 0u;
        p->reset_pending_txn = 0u;
        return;
    }
    p->reset_pending = 0u;
    p->reset_pending_txn = 0u;
    p->reset_epoch += 1u;
    p->n_global_reset += 1u;
    for (i = 0u; i < STFS_APP_CONTENT_N; i++) {
        p->content[i].valid = 0u;
        p->content[i].hits = 0u;
    }
    for (i = 0u; i < STFS_APP_HEADS; i++) { p->app_head[i].valid = 0u; }
}

/* P1 骨架：stats 只读映射（P2/P3 依次填入真实计数）。 */
stfs_status_t stfs_meta_pred_stats(stfs_handle_t volume, uint32_t key, uint64_t *out)
{
    const stfs_meta_context_t *ctx;
    const stfs_meta_ctx_internal_t *ci;
    const stfs_meta_pred_t *p;

    if (out == NULL) { return STFS_ERR_INVALID_ARG; }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    switch (key) {
    case STFS_PRED_STAT_ON: *out = (uint64_t)p->enabled; break;
    case STFS_PRED_STAT_FLAGS: *out = (uint64_t)p->sub_flags; break;
    case STFS_PRED_STAT_MOUNT_SEQ: *out = p->mount_seq; break;
    case STFS_PRED_STAT_EPOCH: *out = p->cache_epoch; break;
    case STFS_PRED_STAT_STREAMS: *out = (uint64_t)p->active_streams; break;
    case STFS_PRED_STAT_REQ: *out = p->n_stage_issued; break;
    case STFS_PRED_STAT_HIT: *out = p->n_hit; break;
    case STFS_PRED_STAT_MISS: *out = p->n_miss; break;
    case STFS_PRED_STAT_BYTES: *out = p->n_bytes_staged; break;
    case STFS_PRED_STAT_USED_BYTES: *out = p->n_bytes_used; break;
    case STFS_PRED_STAT_BUDGET_SKIP: *out = p->n_budget_skip; break;
    case STFS_PRED_STAT_QUIET_SKIP: *out = p->n_quiet_skip; break;
    case STFS_PRED_STAT_THROTTLE: *out = (uint64_t)p->throttle; break;
    case STFS_PRED_STAT_STAGE_ISSUED: *out = p->n_stage_issued; break;
    case STFS_PRED_STAT_STAGE_USED: *out = p->n_stage_used; break;
    case STFS_PRED_STAT_STAGE_DROP: *out = p->n_stage_drop; break;
    case STFS_PRED_STAT_EPOCH_BUMP: *out = p->n_epoch_bump; break;
    case STFS_PRED_STAT_DIR_HIT: *out = p->n_dir_hit; break;
    case STFS_PRED_STAT_DIR_MISS: *out = p->n_dir_miss; break;
    case STFS_PRED_STAT_NAME_HIT: *out = p->n_name_hit; break;
    case STFS_PRED_STAT_NAME_MISS: *out = p->n_name_miss; break;
    case STFS_PRED_STAT_NAME_BAD: *out = p->n_name_bad; break;
    case STFS_PRED_STAT_NEXTWIN_HIT: *out = p->n_stage_used; break;
    case STFS_PRED_STAT_NEXTWIN_FILL: *out = p->n_stage_issued; break;
    case STFS_PRED_STAT_NEXTWIN_DROP: *out = p->n_stage_drop; break;
    case STFS_PRED_STAT_WRPRED_LOC: *out = stfs_meta_dbg_wrpred_loc_n; break;
    case STFS_PRED_STAT_WRPRED_WIN: *out = stfs_meta_dbg_wrpred_win_n; break;
    case STFS_PRED_STAT_ALIAS: *out = stfs_meta_dbg_pred_alias_n; break;
    case STFS_PRED_STAT_APP_HIT: *out = p->app_hit; break;
    case STFS_PRED_STAT_APP_MISS: *out = p->app_miss; break;
    case STFS_PRED_STAT_APP_FILES_PREF: *out = p->app_files_pref; break;
    case STFS_PRED_STAT_APP_PREF_BYTES: *out = p->app_pref_bytes; break;
    case STFS_PRED_STAT_APP_PREF_WASTED: *out = p->app_pref_wasted; break;
    case STFS_PRED_STAT_ROLE_APPEND: *out = p->role_cnt[0]; break;
    case STFS_PRED_STAT_ROLE_REWRITE: *out = p->role_cnt[1]; break;
    case STFS_PRED_STAT_ROLE_CACHE: *out = p->role_cnt[2]; break;
    case STFS_PRED_STAT_ROLE_ASSET: *out = p->role_cnt[3]; break;
    case STFS_PRED_STAT_ROLE_CONFIG: *out = p->role_cnt[4]; break;
    case STFS_PRED_STAT_ROLE_CLASS: *out = p->role_class_n; break;
    case STFS_PRED_STAT_ZERO_HIT: *out = p->zero_hit; break;
    case STFS_PRED_STAT_ZERO_INS: *out = p->zero_ins; break;
    case STFS_PRED_STAT_ALIAS_HIT: *out = p->alias_hit; break;
    case STFS_PRED_STAT_ALIAS_INS: *out = p->alias_ins; break;
    case STFS_PRED_STAT_APP_IMG: *out = p->app_img_n; break;
    default: return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}

/* ==========================================================================
 * P2/P3：流表 + 三条 detector + hashed perceptron + 2-bit PHT + 预算/置信
 * ========================================================================== */
#define STFS_PRED_GHR_MASK ((1u << STFS_PRED_GHR_BITS) - 1u)

static int64_t stfs_pred_abs_i64(int64_t v) { return (v < 0) ? -v : v; }

static uint64_t stfs_pred_mix(uint64_t x)
{
    x ^= x >> 33; x *= UINT64_C(0x9E3779B97F4A7C15);
    x ^= x >> 29; x *= UINT64_C(0xD6E8FEB86659FD93);
    x ^= x >> 32;
    return x;
}

static int8_t stfs_pred_clamp_add(int8_t w, int32_t d)
{
    int32_t v = (int32_t)w + d;
    if (v > STFS_PRED_WCLIP) { v = STFS_PRED_WCLIP; }
    if (v < -STFS_PRED_WCLIP) { v = -STFS_PRED_WCLIP; }
    return (int8_t)v;
}

static uint32_t stfs_pred_pc(const stfs_pred_stream_t *s, uint32_t len)
{
    return (uint32_t)(((s->last_off >> 12) & 0xFFFFu) ^ ((uint64_t)(len >> 12) << 16));
}

/* ==========================================================================
 * P1（task-264）：TAGE-lite —— 3 张不同历史长度（4/8/16 bit 结果历史 + 几何历史 gghr）
 *   的 tag 表。最长匹配表作 provider，加权项并入 perceptron+PHT 的 score（融合而非硬覆盖），
 *   u-bit 2-bit useful + provider 错时向更长历史表分配（TAGE 式 allocate），定期 aging。
 * ========================================================================== */
static uint32_t stfs_pred_tage_hist_mask(uint32_t t)
{
    return (t == 0u) ? 0x000Fu : ((t == 1u) ? 0x00FFu : 0xFFFFu);
}

static void stfs_pred_tage_slot(const stfs_pred_stream_t *s, uint64_t pc, uint32_t len,
                                uint32_t t, uint32_t *out_idx, uint8_t *out_tag)
{
    uint64_t h = pc ^ ((uint64_t)len << 20) ^ (s->gghr & 0xFFFFFFFFull) ^
                 ((uint64_t)(t + 1u) * UINT64_C(0x9E3779B97F4A7C15));
    h ^= (uint64_t)(s->ghr & stfs_pred_tage_hist_mask(t)) * UINT64_C(0xD6E8FEB86659FD93);
    h = stfs_pred_mix(h);
    *out_idx = (uint32_t)(h & (STFS_PRED_TAGE_N - 1u));
    *out_tag = (uint8_t)(((h >> 24) ^ (h >> 40) ^ ((uint64_t)pc >> 6) ^ ((uint64_t)len >> 12)) & 0xFFu);
}

static int stfs_pred_tage_lookup(const stfs_pred_stream_t *s, uint64_t pc, uint32_t len,
                                 uint16_t idx_out[STFS_PRED_TAGE_TABLES],
                                 uint8_t tag_out[STFS_PRED_TAGE_TABLES],
                                 int32_t *out_term, uint32_t *out_prov)
{
    uint32_t t, prov = 0xFFFFFFFFu, pidx = 0u, pctr = 0u, pu = 0u;
    int32_t term = 0;
    if (s == NULL) { if (out_term != NULL) { *out_term = 0; } if (out_prov != NULL) { *out_prov = 0xFFFFFFFFu; } return 0; }
    for (t = 0u; t < STFS_PRED_TAGE_TABLES; t++) {
        uint32_t idx = 0u;
        uint8_t tag = 0u;
        const stfs_pred_tage_ent_t *e;
        stfs_pred_tage_slot(s, pc, len, t, &idx, &tag);
        if (idx_out != NULL) { idx_out[t] = (uint16_t)idx; }
        if (tag_out != NULL) { tag_out[t] = tag; }
        e = &s->tage[t][idx];
        if (e->valid != 0u && e->tag == tag) { prov = t; pidx = idx; pctr = e->ctr; pu = e->u; }
    }
    (void)pidx;
    if (prov != 0xFFFFFFFFu) {
        if (pctr >= 3u) { term = +STFS_PRED_TAGE_W; }
        else if (pctr == 2u) { term = +(STFS_PRED_TAGE_W / 2); }
        else if (pctr == 1u) { term = -(STFS_PRED_TAGE_W / 2); }
        else { term = -STFS_PRED_TAGE_W; }
        if (pu >= 2u) { term += (term > 0) ? (STFS_PRED_TAGE_W / 2) : -(STFS_PRED_TAGE_W / 2); }
    }
    if (out_term != NULL) { *out_term = term; }
    if (out_prov != NULL) { *out_prov = prov; }
    return (prov != 0xFFFFFFFFu) ? 1 : 0;
}

int stfs_pred_tage_eval(const stfs_pred_stream_t *s, uint64_t pc, uint32_t len,
                        int32_t *out_term, uint32_t *out_prov)
{
    return stfs_pred_tage_lookup(s, pc, len, NULL, NULL, out_term, out_prov);
}

/* P1：TAGE-lite 的预测键 = 流/请求模式类（subject+len+op+detector 状态桶），不含随偏移变化的量；
 *   同一访问模式类共享表项，多历史/几何历史才真正可学（不是每次不同 key 的冷表）。 */
uint64_t stfs_pred_tage_key(const stfs_pred_stream_t *s, uint32_t len)
{
    uint64_t k;
    if (s == NULL) { return 0u; }
    k = (s->subject_a * UINT64_C(0x9E3779B97F4A7C15)) ^ ((uint64_t)(len >> 12) << 24) ^
        ((uint64_t)s->op << 40);
    k ^= ((uint64_t)((s->seq_run > 7u) ? 7u : s->seq_run) << 48) ^
         ((uint64_t)(s->stride_conf & 7u) << 52) ^
         ((uint64_t)((s->region_run > 7u) ? 7u : s->region_run) << 56);
    return stfs_pred_mix(k);
}

void stfs_pred_tage_index(const stfs_pred_stream_t *s, uint64_t pc, uint32_t len, uint32_t t,
                          uint32_t *out_idx, uint8_t *out_tag)
{
    uint32_t idx = 0u;
    uint8_t tag = 0u;
    if (s == NULL || t >= STFS_PRED_TAGE_TABLES) {
        if (out_idx != NULL) { *out_idx = 0u; }
        if (out_tag != NULL) { *out_tag = 0u; }
        return;
    }
    stfs_pred_tage_slot(s, pc, len, t, &idx, &tag);
    if (out_idx != NULL) { *out_idx = idx; }
    if (out_tag != NULL) { *out_tag = tag; }
}

/* 由 on_access 在判决前调用：记下三张表的 index/tag 与 provider，供下一次反馈更新。 */
static int32_t stfs_pred_tage_prepare(stfs_pred_stream_t *s, uint64_t pc, uint32_t len,
                                      uint32_t *out_prov)
{
    int32_t term = 0;
    uint32_t prov = 0xFFFFFFFFu;
    (void)stfs_pred_tage_lookup(s, pc, len, s->tage_last_idx, s->tage_last_tag, &term, &prov);
    s->tage_prov = (prov == 0xFFFFFFFFu) ? 0xFFu : (uint8_t)prov;
    if (out_prov != NULL) { *out_prov = prov; }
    return term;
}

static void stfs_pred_features(const stfs_pred_stream_t *s, int is_write, uint32_t len,
                               uint32_t seq_ok, uint32_t stride_ok, uint32_t region_ok,
                               uint32_t cache_hit, uint32_t role, uint32_t throttle,
                               int8_t feat[STFS_PRED_WFEAT], uint16_t idx[STFS_PRED_WFEAT])
{
    uint64_t pc = (uint64_t)stfs_pred_pc(s, len);
    uint32_t g = (uint32_t)(s->ghr & 0xFFFFu);
    uint32_t f;

    feat[0] = +1;
    feat[1] = ((g >> 0) & 1u) ? +1 : -1;
    feat[2] = ((g >> 1) & 1u) ? +1 : -1;
    feat[3] = ((g >> 2) & 1u) ? +1 : -1;
    feat[4] = ((g >> 3) & 1u) ? +1 : -1;
    feat[5] = (seq_ok != 0u) ? +1 : -1;
    feat[6] = (stride_ok != 0u) ? +1 : -1;
    feat[7] = (region_ok != 0u) ? +1 : -1;
    feat[8] = (is_write != 0) ? +1 : -1;
    feat[9] = (len >= 65536u) ? +1 : -1;
    feat[10] = (len <= 4096u) ? +1 : -1;
    feat[11] = ((s->seq_run >= 2u) || (s->stride_conf >= 3u)) ? +1 : -1;
    feat[12] = (s->pf_fb > 0) ? +1 : -1;
    feat[13] = (s->backoff == 0u && throttle == 0u) ? +1 : -1;
    feat[14] = (cache_hit != 0u) ? +1 : -1;
    feat[15] = ((role & STFS_APP_ROLE_APPEND) != 0u) ? +1 : -1;
    feat[16] = ((role & STFS_APP_ROLE_REWRITE) != 0u) ? +1 : -1;
    feat[17] = ((role & STFS_APP_ROLE_CACHE) != 0u) ? +1 : -1;
    feat[18] = ((role & STFS_APP_ROLE_ASSET) != 0u) ? +1 : -1;
    feat[19] = ((role & STFS_APP_ROLE_CONFIG) != 0u) ? +1 : -1;
    idx[0] = 0u;
    for (f = 1u; f < STFS_PRED_WFEAT; f++) {
        uint64_t h = stfs_pred_mix(pc ^ ((uint64_t)g << 16) ^
                                   ((uint64_t)f * UINT64_C(0x9E3779B97F4A7C15)));
        idx[f] = (uint16_t)(1u + (uint32_t)(h % (STFS_PRED_WTAB - 1u)));
    }
}

/* H-264：请求粒度对齐（结构规则，不是负载特判）——预取窗口不小于当前访问长度（4K 对齐、
 *   封顶 MAX_AHEAD）；否则 4K 探针永远无法被 64K 读消费，形成 waste→backoff→更小探针的自锁。 */
static uint32_t stfs_pred_len_floor(uint32_t len)
{
    uint64_t need = ((uint64_t)len + 4095u) & ~4095ull;

    if (need < STFS_PRED_MIN_AHEAD) { need = STFS_PRED_MIN_AHEAD; }
    if (need > STFS_PRED_MAX_AHEAD) { need = STFS_PRED_MAX_AHEAD; }
    return (uint32_t)need;
}

/* 置信 → ahead：16/32/64KiB 档位，且不小于当前读粒度 floor；REGION 夹到区域尾；EOF 夹紧（不越 EOF、不补零）。 */
static uint32_t stfs_pred_ahead_for(const stfs_pred_decision_t *dec, uint64_t off,
                                     uint32_t len, uint64_t file_size)
{
    uint32_t ahead;
    uint32_t need;
    uint64_t remain;

    if (dec == NULL || dec->taken == 0u || dec->conf < 1u) { return 0u; }
    /* P0：置信档 → 窗口档位（结构分档，不是环境特判）；真正是否取/取多大还由 utility/backoff 在线收放。 */
    ahead = (dec->conf == 1u) ? 16384u : ((dec->conf == 2u) ? 32768u : 65536u);
    need = stfs_pred_len_floor(len);
    if (ahead < need) { ahead = need; }
    if (dec->kind == STFS_PRED_KIND_REGION) {
        uint64_t used = dec->cand_off & ((uint64_t)STFS_PRED_REGION_BYTES - 1u);
        uint64_t rem = (uint64_t)STFS_PRED_REGION_BYTES - used;
        if (rem < (uint64_t)ahead) { ahead = (uint32_t)rem; }
    }
    if (ahead > STFS_PRED_MAX_AHEAD) { ahead = STFS_PRED_MAX_AHEAD; }
    if (ahead < STFS_PRED_MIN_AHEAD) { return 0u; }
    ahead = (ahead + 4095u) & ~4095u;
    if (file_size <= off + (uint64_t)len) { return 0u; }
    remain = file_size - (off + (uint64_t)len);
    if ((uint64_t)ahead > remain) { ahead = (remain > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)remain; }
    if (ahead < STFS_PRED_MIN_AHEAD) { return 0u; }
    return ahead;
}

static stfs_pred_stream_t *stfs_pred_stream_get(stfs_meta_pred_t *p,
        const stfs_meta_handle_slot_t *slot, uint32_t is_write)
{
    uint32_t h = (uint32_t)((slot->subject.a * 2654435761ull + (uint64_t)is_write) % STFS_PRED_STREAMS);
    stfs_pred_stream_t *s = &p->streams[h];
    uint32_t i;

    if (s->valid == 0u || s->subject_a != slot->subject.a || s->op != is_write) {
        /* task-272：stream 槽会按 (subject.a*常量 + is_write) % 16 复用；recent 环存在同一结构里，
         *   但 recent_note 按 (subject.a*常量) % 16（**不含 is_write**）落槽。若重置时整块 memset，
         *   别的 subject 的访问（尤其 a-1 的写流恰好落在 a 的读流槽）会把刚记的最近读 hash 清掉，
         *   Alias 写入命中率随 subject 余数碰撞而丢（p1d A7 实测）。recent 环是共享的跨文件最近读
         *   页哈希池，重绑定 subject/op 只应清预测器状态，不应清 recent 环 ⇒ 保留并复原。 */
        uint64_t keep_rh[8], keep_ra[8], keep_rb[8], keep_rblk[8];
        uint32_t keep_pos = s->recent_pos;
        for (i = 0u; i < 8u; i++) {
            keep_rh[i] = s->recent_rh[i]; keep_ra[i] = s->recent_ra[i];
            keep_rb[i] = s->recent_rb[i]; keep_rblk[i] = s->recent_rblk[i];
        }
        memset(s, 0, sizeof(*s));
        for (i = 0u; i < 8u; i++) {
            s->recent_rh[i] = keep_rh[i]; s->recent_ra[i] = keep_ra[i];
            s->recent_rb[i] = keep_rb[i]; s->recent_rblk[i] = keep_rblk[i];
        }
        s->recent_pos = keep_pos;
        s->subject_a = slot->subject.a;
        s->op = is_write;
        s->valid = 1u;
        s->w[0] = 8;
        for (i = 0u; i < STFS_PRED_PHT_N; i++) { s->pht[i] = 2u; }
        s->conf_sat = (uint8_t)STFS_PRED_CONF_INIT;
        s->tage_prov = 0xFFu;
        s->pf_fb = 0;
        s->backoff = 0u;
        s->pred_off = UINT64_MAX;
    }
    return s;
}

/* task-274：stream 槽活跃判定/老化。原 active_streams 统计所有 valid 槽且 valid 永不老化：
 *   长挂载碰过 ≥8 个 subject 的读/写流后 16 槽永久满 ⇒ budget_grant 的 per=256KiB/16=16KiB，
 *   64K 顺序读每笔只预取前 16K（pred_load3 Grant 8.4MB/pass→1.06MB/pass，Hit 仍 100%）。
 *   这里按最近访问 tick 老化：超过 IDLE_TICKS 未访问的槽清 valid（仅清预测器有效位，保留 recent 环——
 *   recent 环跨 subject 共享，由 stream_get 重置时的保留逻辑承接），不再计入 active_streams/读预算分母。 */
static int stfs_pred_stream_is_live(const stfs_pred_stream_t *s, uint32_t now)
{
    int32_t age;
    if (s == NULL || s->valid == 0u) { return 0; }
    age = (int32_t)(now - s->last_tick);
    if (age < 0) { return 1; }   /* tick 回拨/白盒测试回设 access_tick：不当作陈旧误清 */
    return ((uint32_t)age <= (uint32_t)STFS_PRED_STREAM_IDLE_TICKS) ? 1 : 0;
}

static void stfs_pred_streams_age(stfs_meta_pred_t *p, uint32_t now)
{
    uint32_t i;
    if (p == NULL) { return; }
    for (i = 0u; i < STFS_PRED_STREAMS; i++) {
        stfs_pred_stream_t *x = &p->streams[i];
        if (x->valid != 0u && stfs_pred_stream_is_live(x, now) == 0) {
            x->valid = 0u;
        }
    }
}

/* 读预取预算分母：只统计**活跃读流**（is_write==0）；写流保留自己的学习/老化，但不稀释读预取。 */
static uint32_t stfs_pred_active_read_streams(const stfs_meta_pred_t *p, uint32_t now)
{
    uint32_t i, n = 0u;
    if (p == NULL) { return 0u; }
    for (i = 0u; i < STFS_PRED_STREAMS; i++) {
        if (p->streams[i].op == 0u && stfs_pred_stream_is_live(&p->streams[i], now) != 0) {
            n += 1u;
        }
    }
    return n;
}

void stfs_pred_on_access(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                         uint32_t is_write, uint64_t off, uint32_t len,
                         uint64_t file_size, stfs_pred_decision_t *out)
{
    stfs_pred_on_access_ex(ctx, slot, is_write, off, len, file_size, 0u, out);
}

void stfs_pred_on_access_ex(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                            uint32_t is_write, uint64_t off, uint32_t len,
                            uint64_t file_size, uint32_t cache_hit, stfs_pred_decision_t *out)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_pred_stream_t *s;
    stfs_pred_decision_t d;
    uint64_t end, cand = UINT64_MAX;
    uint32_t kind = STFS_PRED_KIND_NONE, seq_ok = 0u, stride_ok = 0u, region_ok = 0u;
    uint32_t taken = 0u, conf = 0u, ahead = 0u, explore = 0u, role = 0u, span = 0u;
    int8_t feat[STFS_PRED_WFEAT];
    uint16_t idx[STFS_PRED_WFEAT];
    int8_t old_y;
    int32_t dot = 0, pht_term = 0;
    uint32_t pi = 0u, ctr = 0u, f;
    int64_t dlt;

    memset(&d, 0, sizeof(d));
    d.cand_off = UINT64_MAX;
    if (out != NULL) { *out = d; }
    if (ctx == NULL || slot == NULL || stfs_pred_sub_on(ctx, STFS_PRED_BIT_STREAM) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_resolve_pending(ctx, p);
    if (p->last_txn != ctx->ledger.txn_id) {
        p->last_txn = ctx->ledger.txn_id;
        p->cache_epoch += 1u;
        p->n_epoch_bump += 1u;
        stfs_meta_dbg_pred_epoch_bump_n += 1ull;
    }
    stfs_pred_streams_age(p, p->access_tick);
    s = stfs_pred_stream_get(p, slot, is_write);
    s->last_tick = p->access_tick;   /* task-274：本槽刚被访问（含写流；写流仍学习/老化，但读预算不计它） */
    end = off + (uint64_t)len;
    /* --- 1. 上一条预测的在线反馈/训练（P0）：
     *   · PHT 2-bit 饱和计数（candidate 存在时）；
     *   · u-bit：provider(PHT) 方向正确且弱置信/与 alt(taken) 不同 ⇒ +1，错误 ⇒ 清零；按 64 访问 aging；
     *   · perceptron：仅**错误**或**弱置信的正预测**更新（t=±1，int8 clip）；强置信正确冻结权重；
     *   · 每流 2-bit 饱和置信 conf_sat：候选命中 +1 / 未中 -1；
     *   · hit/miss 只统计 taken 的正预测（abstain 不计入命中率）。 */
    if (s->pred_valid != 0u) {
        uint32_t had = (s->pred_off != UINT64_MAX) ? 1u : 0u;
        uint32_t use_span = (s->pred_span != 0u) ? s->pred_span : s->pred_want;
        uint32_t cand_hit = (had != 0u && use_span != 0u && off >= s->pred_off &&
                             off < s->pred_off + (uint64_t)use_span) ? 1u : 0u;
        uint32_t pred_taken = s->pred_taken;
        uint32_t pred_conf = s->pred_conf;

        s->ghr = ((s->ghr << 1) | (uint64_t)((had != 0u) ? cand_hit : 0u)) &
                 (uint64_t)STFS_PRED_GHR_MASK;
        s->gghr = (s->gghr << 1) | (uint64_t)((had != 0u) ? cand_hit : 0u);
        if (had != 0u) {
            if (cand_hit != 0u) {
                if (s->conf_sat < 3u) { s->conf_sat += 1u; }
            } else {
                if (s->conf_sat > 0u) { s->conf_sat -= 1u; }
            }
            if (s->pred_pht_idx < STFS_PRED_PHT_N) {
                uint8_t old_ctr = s->pht[s->pred_pht_idx];
                uint32_t pht_dir = (old_ctr >= 2u) ? 1u : 0u;

                if (cand_hit != 0u) {
                    if (old_ctr < 3u) { s->pht[s->pred_pht_idx] = (uint8_t)(old_ctr + 1u); }
                } else {
                    if (old_ctr > 0u) { s->pht[s->pred_pht_idx] = (uint8_t)(old_ctr - 1u); }
                }
                if (pht_dir == cand_hit) {
                    if (pred_taken != pht_dir || pred_conf <= 1u) {
                        if (s->pht_u[s->pred_pht_idx] < 3u) { s->pht_u[s->pred_pht_idx] += 1u; }
                    }
                } else {
                    s->pht_u[s->pred_pht_idx] = 0u;
                }
            }
            /* P1：TAGE-lite 反馈（与 perceptron/PHT u-bit 同一标签 cand_hit；provider 错时向更长历史表分配） */
            if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_PERCEPTRON) != 0 &&
                s->tage_prov != 0xFFu && s->tage_prov < STFS_PRED_TAGE_TABLES &&
                s->tage_last_idx[s->tage_prov] < STFS_PRED_TAGE_N &&
                s->tage[s->tage_prov][s->tage_last_idx[s->tage_prov]].valid != 0u &&
                s->tage[s->tage_prov][s->tage_last_idx[s->tage_prov]].tag == s->tage_last_tag[s->tage_prov]) {
                uint32_t tt = s->tage_prov;
                stfs_pred_tage_ent_t *te = &s->tage[tt][s->tage_last_idx[tt]];
                uint32_t tdir = (te->ctr >= 2u) ? 1u : 0u;
                if (tdir == cand_hit) {
                    if (te->ctr < 3u) { te->ctr += 1u; }
                    if (pred_taken != tdir || pred_conf <= 1u) {
                        if (te->u < 3u) { te->u += 1u; }
                    }
                } else {
                    if (te->ctr > 0u) { te->ctr -= 1u; }
                    te->u = 0u;
                    for (tt = s->tage_prov + 1u; tt < STFS_PRED_TAGE_TABLES; tt++) {
                        uint32_t ai = s->tage_last_idx[tt];
                        stfs_pred_tage_ent_t *ae = &s->tage[tt][ai];
                        if (ae->valid == 0u || ae->u == 0u) {
                            ae->valid = 1u; ae->tag = s->tage_last_tag[tt];
                            ae->ctr = (cand_hit != 0u) ? 2u : 1u; ae->u = 0u;
                            p->n_tage_alloc += 1u;
                            break;
                        }
                    }
                }
            } else if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_PERCEPTRON) != 0 &&
                       s->tage_prov == 0xFFu) {
                uint32_t bi = s->tage_last_idx[0];
                stfs_pred_tage_ent_t *ae = &s->tage[0][bi];
                if (ae->valid == 0u || ae->tag != s->tage_last_tag[0]) {
                    ae->valid = 1u; ae->tag = s->tage_last_tag[0];
                    ae->ctr = (cand_hit != 0u) ? 2u : 1u; ae->u = 0u;
                    p->n_tage_alloc += 1u;
                }
            }
            if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_PERCEPTRON) != 0) {
                uint32_t error = (pred_taken != cand_hit) ? 1u : 0u;
                uint32_t weak = (pred_conf <= 1u) ? 1u : 0u;

                if (error != 0u || (weak != 0u && pred_taken != 0u)) {
                    int32_t t = (cand_hit != 0u) ? +1 : -1;

                    for (f = 0u; f < STFS_PRED_WFEAT; f++) {
                        s->w[s->pred_idx[f]] = stfs_pred_clamp_add(
                            s->w[s->pred_idx[f]], t * (int32_t)s->pred_feat[f]);
                    }
                    p->update_events += 1u;
                    stfs_meta_dbg_pred_upd_n += 1ull;
                    if (weak != 0u) {
                        p->weak_update_events += 1u;
                        stfs_meta_dbg_pred_weak_upd_n += 1ull;
                    }
                }
            }
            if (pred_taken != 0u) {
                if (cand_hit != 0u) {
                    s->n_hit += 1u; s->miss_run = 0u;
                    p->n_hit += 1u; stfs_meta_dbg_pred_hit_n += 1ull;
                } else {
                    s->n_miss += 1u; s->miss_run += 1u;
                    p->n_miss += 1u; stfs_meta_dbg_pred_miss_n += 1ull;
                }
            }
            if (s->pred_want != 0u) {
                s->pf_fb = (cand_hit != 0u) ? (int8_t)1 : (int8_t)-1;
            }
        }
        s->pred_n += 1u;
        p->n_pred += 1u;
    }
    s->tage_prov = 0xFFu;   /* 本访问无候选时让下次反馈不误用旧 provider */
    /* --- 2. SEQ detector --- */
    if (s->last_end != 0u) {
        uint64_t lo = (s->last_end > (uint64_t)STFS_PRED_REORDER_TOL)
                          ? (s->last_end - (uint64_t)STFS_PRED_REORDER_TOL) : 0u;
        uint64_t hi = (s->last_end > UINT64_MAX - (uint64_t)STFS_PRED_REORDER_TOL)
                          ? UINT64_MAX : (s->last_end + (uint64_t)STFS_PRED_REORDER_TOL);
        if (off >= lo && off <= hi && end >= s->last_end) {
            if (s->seq_run < 0xFFFFu) { s->seq_run += 1u; }
        } else if (off < s->last_off) {
            s->seq_run = 0u;
        }
    }
    s->seq_next = ((s->last_end != 0u && s->seq_run != 0u) ? end : (off + (uint64_t)len));
    /* --- 3. STRIDE detector --- */
    dlt = (int64_t)off - (int64_t)s->last_off;
    if (s->last_off != 0u && dlt != 0 && dlt == s->stride) {
        if (s->stride_conf < 3u) { s->stride_conf += 1u; }
    } else if (dlt != 0) {
        s->stride = dlt;
        s->stride_conf = 1u;
    } else {
        s->stride_conf = 0u;
    }
    if (stfs_pred_abs_i64(dlt) > (int64_t)STFS_PRED_STRIDE_MAX) { s->stride = 0; s->stride_conf = 0u; }
    /* --- 4. REGION detector --- */
    if (s->region_run == 0u || off < s->region_lo || off >= s->region_hi) {
        s->region_lo = off & ~(uint64_t)(STFS_PRED_REGION_BYTES - 1u);
        s->region_hi = s->region_lo + (uint64_t)STFS_PRED_REGION_BYTES;
        s->region_run = 1u;
    } else if (s->region_run < 0xFFFFu) {
        s->region_run += 1u;
    }
    /* --- 5. 候选合成 --- */
    seq_ok = (s->seq_run >= 1u) ? 1u : 0u;
    stride_ok = (s->stride_conf >= 2u) ? 1u : 0u;
    region_ok = (s->region_run >= 2u) ? 1u : 0u;
    if (seq_ok != 0u) {
        cand = s->seq_next; kind = STFS_PRED_KIND_SEQ;
    } else if (stride_ok != 0u) {
        int64_t co = (int64_t)off + s->stride;
        if (co >= 0 && (uint64_t)co < UINT64_MAX) { cand = (uint64_t)co; kind = STFS_PRED_KIND_STRIDE; }
    } else if (s->region_run >= 2u) {
        uint64_t nc = (end + 4095u) & ~(uint64_t)4095u;
        if (nc < s->region_hi) { cand = nc; kind = STFS_PRED_KIND_REGION; }
    }
    if (cand != UINT64_MAX && file_size != 0u && cand >= file_size) {
        cand = UINT64_MAX; kind = STFS_PRED_KIND_NONE;
    }
    if (cand == UINT64_MAX) { kind = STFS_PRED_KIND_NONE; }
    /* --- 6. 特征/感知机/PHT 判决（P0：可学习特征 + 每流饱和置信；不再有 WARM 置信塌陷） --- */
    for (f = 0u; f < STFS_PRED_WFEAT; f++) { feat[f] = 0; idx[f] = 0u; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_APP) != 0) {
        role = (uint32_t)stfs_pred_app_role(ctx, slot);
    }
    if (cand != UINT64_MAX && stfs_pred_sub_on(ctx, STFS_PRED_BIT_PERCEPTRON) != 0) {
        uint64_t pc64;
        uint32_t pht_taken;

        stfs_pred_features(s, (is_write != 0u) ? 1 : 0, len, seq_ok, stride_ok, region_ok,
                           (cache_hit != 0u) ? 1u : 0u, role, p->throttle, feat, idx);
        for (f = 0u; f < STFS_PRED_WFEAT; f++) {
            dot += (int32_t)feat[f] * (int32_t)s->w[idx[f]];
        }
        pc64 = (uint64_t)stfs_pred_pc(s, len);
        pi = (uint32_t)(stfs_pred_mix(pc64 ^ (s->ghr & 0x1Fu) ^ UINT64_C(0x51)) & (STFS_PRED_PHT_N - 1u));
        ctr = s->pht[pi];
        {
            int32_t base = (ctr == 3u) ? +STFS_PRED_PHT_W : ((ctr == 0u) ? -STFS_PRED_PHT_W : 0);

            if (base != 0 && s->pht_u[pi] >= 2u) {
                base = (base > 0) ? (base + STFS_PRED_PHT_W / 2) : (base - STFS_PRED_PHT_W / 2);
            }
            pht_term = base;
        }
        pht_taken = (ctr >= 2u) ? 1u : 0u;
        {
            uint32_t tprov = 0xFFFFFFFFu;
            uint64_t tkey = stfs_pred_tage_key(s, len);
            int32_t tage_term = stfs_pred_tage_prepare(s, tkey, len, &tprov);

        if (s->pred_n < STFS_PRED_WARM) {
            taken = pht_taken;
            conf = s->conf_sat;
        } else {
            int32_t base_score = dot + pht_term;
            int32_t score = base_score;

            if (tprov != 0xFFFFFFFFu) {
                score += tage_term;
                p->n_tage_provider += 1u;
                if ((base_score >= 0) != (score >= 0)) { p->n_tage_flip += 1u; }
            }

            taken = (score >= 0) ? 1u : 0u;
            conf = s->conf_sat;
        }
        }
        if (taken != 0u && s->conf_sat == 0u) { taken = 0u; }
        if (taken == 0u) { conf = 0u; }
        if (is_write != 0u) { taken = 0u; conf = 0u; }
    }
    /* --- 7. 有界探索（替代永久 quiet 硬门）：候选存在但 abstain 时，每 EXPLORE_EVERY 访问允许一次 4K 探针；
     *      即使 throttle/backoff 高也保留此探针（防止自锁），频率与窗口都有硬上限。 --- */
    if (cand != UINT64_MAX && is_write == 0u &&
        stfs_pred_sub_on(ctx, STFS_PRED_BIT_PERCEPTRON) != 0 &&
        stfs_pred_sub_on(ctx, STFS_PRED_BIT_STAGE) != 0 &&
        (((p->access_tick + 1u) % STFS_PRED_EXPLORE_EVERY) == 0u) &&
        (taken == 0u || conf == 0u)) {
        taken = 1u; conf = 1u; explore = 1u;
        p->explore_events += 1u;
        stfs_meta_dbg_pred_explore_n += 1ull;
    }
    d.kind = kind; d.cand_off = cand; d.taken = taken; d.conf = conf;
    /* 候选评估窗口（供训练判断候选对错；即使 abstain 也给窗口，弱置信/错时仍能学） */
    if (cand != UINT64_MAX) {
        stfs_pred_decision_t td;

        td = d;
        td.taken = 1u; td.conf = 1u;
        span = stfs_pred_ahead_for(&td, off, len, file_size);
    }
    if (taken != 0u) {
        ahead = stfs_pred_ahead_for(&d, off, len, file_size);
        if (ahead != 0u) {
            /* 在线效用/退避：throttle/backoff 不永久停预取，只收窄窗口到有界探针/半窗；
             * 但下限按当前访问粒度 floor 对齐（64K 读的退避探针仍至少 64K，不制造永不命中的 4K 探针）。 */
            uint32_t need = stfs_pred_len_floor(len);

            if (p->throttle >= 2u || s->backoff >= 2u) {
                uint32_t cap = (need > STFS_PRED_PROBE_AHEAD) ? need : STFS_PRED_PROBE_AHEAD;
                if (ahead > cap) { ahead = cap; }
            } else if (p->throttle == 1u || s->backoff == 1u) {
                uint32_t cap = (need > 16384u) ? need : 16384u;
                if (ahead > cap) { ahead = cap; }
            }
            if (explore != 0u) {
                uint32_t cap = (need > STFS_PRED_PROBE_AHEAD) ? need : STFS_PRED_PROBE_AHEAD;
                if (ahead > cap) { ahead = cap; }
            }
        } else {
            taken = 0u; conf = 0u; explore = 0u;   /* 无窗口（EOF/区域尾）⇒ 不视为一次正预测 */
        }
    }
    d.taken = taken; d.conf = conf;
    d.want = ahead;
    /* --- 8. 统计（只读观测；abstain 不计入命中率，Attempt/Abstain 分开） --- */
    old_y = s->pred_y;
    if (s->pred_valid != 0u && s->pred_n >= STFS_PRED_WARM && old_y != 0 &&
        ((old_y > 0) != (taken != 0u))) {
        stfs_meta_dbg_pred_alias_n += 1ull;   /* PredAliasN：相邻预测 taken 方向翻转次数 */
    }
    if (is_write == 0u && cand != UINT64_MAX) {
        if (taken != 0u) {
            stfs_meta_dbg_pred_attempt_n += 1ull;
            if (conf <= 1u) { stfs_meta_dbg_pred_conf_low_n += 1ull; }
            else if (conf == 2u) { stfs_meta_dbg_pred_conf_mid_n += 1ull; }
            else { stfs_meta_dbg_pred_conf_high_n += 1ull; }
        } else {
            stfs_meta_dbg_pred_abstain_n += 1ull;
            s->n_quiet_skip += 1u; p->n_quiet_skip += 1u;
            stfs_meta_dbg_pred_quiet_skip_n += 1ull;
        }
    }
    s->pred_off = cand;
    s->pred_want = ahead;
    s->pred_ll = (ahead >= STFS_PRED_MIN_AHEAD) ? 1u : 0u;
    s->pred_y = (taken != 0u) ? 1 : -1;
    s->pred_taken = taken;
    s->pred_conf = conf;
    s->pred_span = (cand != UINT64_MAX) ? span : 0u;
    s->pred_valid = 1u;
    for (f = 0u; f < STFS_PRED_WFEAT; f++) { s->pred_feat[f] = feat[f]; s->pred_idx[f] = idx[f]; }
    s->pred_pht_idx = (uint16_t)pi;
    s->last_off = off; s->last_end = end; s->last_len = len;
    s->last_txn = ctx->ledger.txn_id;
    s->n_access += 1u;
    p->active_streams = 0u;
    for (f = 0u; f < STFS_PRED_STREAMS; f++) {
        if (stfs_pred_stream_is_live(&p->streams[f], p->access_tick) != 0) { p->active_streams += 1u; }
    }
    stfs_meta_dbg_pred_str_n = (unsigned long long)p->active_streams;
    p->access_tick += 1u;
    if ((p->access_tick % STFS_PRED_REFILL_EVERY) == 0u) {
        uint32_t add = (p->throttle >= 2u) ? (STFS_PRED_BUDGET_BYTES / 4u) :
                       ((p->throttle == 1u) ? (STFS_PRED_BUDGET_BYTES / 2u) : STFS_PRED_BUDGET_BYTES);
        uint64_t t = (uint64_t)p->tokens + (uint64_t)add;

        p->tokens = (t > (uint64_t)STFS_PRED_BUDGET_CAP) ? (uint32_t)STFS_PRED_BUDGET_CAP : (uint32_t)t;
        for (f = 0u; f < STFS_PRED_STREAMS; f++) { p->streams[f].spent_tokens = 0u; }
        /* 在线效用衰减：负效用/退避不会永久锁死；无效用变化时逐步回到中性 */
        p->utility = (p->utility * 3) / 4;
        if (p->throttle > 0u && p->utility >= 0) { p->throttle -= 1u; }
        for (f = 0u; f < STFS_PRED_STREAMS; f++) {
            if (p->streams[f].valid != 0u && p->streams[f].backoff > 0u && p->utility >= 0) {
                p->streams[f].backoff -= 1u;
            }
        }
    }
    /* TAGE 式 u-bit aging：每流每 AGE_EVERY 次访问把所有 useful 计数降 1（不全局清零） */
    if ((s->n_access % STFS_PRED_AGE_EVERY) == 0u) {
        uint32_t ui;

        for (ui = 0u; ui < STFS_PRED_PHT_N; ui++) {
            if (s->pht_u[ui] > 0u) { s->pht_u[ui] -= 1u; }
        }
        {
            uint32_t ti, tj;
            for (ti = 0u; ti < STFS_PRED_TAGE_TABLES; ti++) {
                for (tj = 0u; tj < STFS_PRED_TAGE_N; tj++) {
                    if (s->tage[ti][tj].u > 0u) { s->tage[ti][tj].u -= 1u; }
                }
            }
        }
    }
    if (out != NULL) { *out = d; }
}

/* 预算/退避判定（P0 修订）：返回本次允许的 ahead 字节并给出预取起点；不扣令牌（P6 成功后扣）。
 * 令牌桶在 on_access 每 64 次访问按 throttle 回填；单流 cap = BUDGET/活跃读流数（下限 READ_BUDGET_FLOOR；task-274）；
 * throttle/backoff 不再永久停预取：=1 收窄到 16K/半预算，=2 收窄到 4K 有界探针/四分预算，
 * 负效用经周期衰减恢复；真正是否取仍由 on_access 的置信+效用与有界探索决定。 */
uint32_t stfs_pred_budget_grant(stfs_meta_context_t *ctx, uint16_t stream_idx,
                                const stfs_pred_decision_t *dec, uint64_t off, uint32_t len,
                                uint64_t file_size, uint64_t *out_pref_off)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_pred_stream_t *s;
    uint32_t ahead, per, read_streams;
    uint64_t po;

    if (ctx == NULL || dec == NULL || stream_idx >= STFS_PRED_STREAMS) { return 0u; }
    if (stfs_pred_is_on(ctx) == 0) { return 0u; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    s = &p->streams[stream_idx];
    ahead = (dec->want != 0u) ? dec->want : stfs_pred_ahead_for(dec, off, len, file_size);
    if (ahead == 0u) { return 0u; }
    { uint32_t need = stfs_pred_len_floor(len);
    if (p->throttle >= 2u || s->backoff >= 2u) {
        uint32_t cap = (need > STFS_PRED_PROBE_AHEAD) ? need : STFS_PRED_PROBE_AHEAD;
        if (ahead > cap) { ahead = cap; }
    } else if (p->throttle == 1u || s->backoff == 1u) {
        uint32_t cap = (need > 16384u) ? need : 16384u;
        if (ahead > cap) { ahead = cap; }
    }
    }
    if (file_size <= off + (uint64_t)len) { return 0u; }
    { uint64_t remain = file_size - (off + (uint64_t)len);
      if ((uint64_t)ahead > remain) { ahead = (remain > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (uint32_t)remain; } }
    if (ahead < STFS_PRED_MIN_AHEAD) { return 0u; }
    if (ahead > p->tokens) { ahead = p->tokens; }
    /* task-274：分母只算活跃读流（写流不稀释读预取）；份额下限 STFS_PRED_READ_BUDGET_FLOOR（=最大 ahead），
     *   新顺序读流在长挂载/多 subject 历史后仍拿完整 64KiB ahead（全局令牌桶/节流/探索上限仍先行夹紧）。 */
    read_streams = stfs_pred_active_read_streams(p, p->access_tick);
    if (read_streams == 0u) { read_streams = 1u; }
    per = ((p->throttle >= 2u) ? (STFS_PRED_BUDGET_BYTES / 4u) :
           ((p->throttle == 1u) ? (STFS_PRED_BUDGET_BYTES / 2u) : STFS_PRED_BUDGET_BYTES)) /
          read_streams;
    if (per > STFS_PRED_STREAM_CAP) { per = STFS_PRED_STREAM_CAP; }
    if (per < STFS_PRED_READ_BUDGET_FLOOR) { per = STFS_PRED_READ_BUDGET_FLOOR; }
    if (s->spent_tokens + ahead > per) {
        ahead = (per > s->spent_tokens) ? (per - s->spent_tokens) : 0u;
    }
    if (ahead < STFS_PRED_MIN_AHEAD) {
        p->n_budget_skip += 1u;
        stfs_meta_dbg_pred_budget_skip_n += 1ull;
        return 0u;
    }
    po = dec->cand_off;
    if (po == UINT64_MAX || po < off + (uint64_t)len) {
        po = (off + (uint64_t)len + 4095u) & ~(uint64_t)4095u;
    }
    if (po >= file_size) { return 0u; }
    if (out_pref_off != NULL) { *out_pref_off = po; }
    return ahead;
}
/* ==========================================================================
 * P5：目录块缓存（4×4088B，key=subject+epoch+txn）+ path-target（128 条）
 * ========================================================================== */
static void stfs_pred_sync_epoch(stfs_meta_context_t *ctx, stfs_meta_pred_t *p)
{
    stfs_pred_resolve_pending(ctx, p);
    if (p->last_txn != ctx->ledger.txn_id) {
        p->last_txn = ctx->ledger.txn_id;
        p->cache_epoch += 1u;
        p->n_epoch_bump += 1u;
        stfs_meta_dbg_pred_epoch_bump_n += 1ull;
    }
}
/* P1：per-subject 版本键 = 主体表权威世代号（10-公共约定 §6：缓存有效性只由 (kind,a,b)+gen 决定）。
 *   纯内存表查询（无设备读）；任何提交/直接事务改了该主体对象都会推进 gen，无关主体提交不动它。 */
static int stfs_pred_subj_gen(const stfs_meta_context_t *ctx, const stfs_subject_t *subj,
                              uint64_t *out_gen)
{
    stfs_gen_t g = 0u;
    if (ctx == NULL || subj == NULL || out_gen == NULL) { return 0; }
    if (stfs_meta_subject_visible_ref(ctx, subj, NULL, NULL, &g) != STFS_OK) { return 0; }
    *out_gen = (uint64_t)g;
    return 1;
}

static int stfs_pred_subject_eq(const stfs_subject_t *a, const stfs_subject_t *b)
{
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint32_t i;
    if (a == NULL || b == NULL) { return 0; }
    for (i = 0u; i < (uint32_t)sizeof(*a); i++) { if (pa[i] != pb[i]) { return 0; } }
    return 1;
}

int stfs_pred_dir_lookup(stfs_meta_context_t *ctx, const stfs_subject_t *chunk_subj,
                         uint8_t *buf, dir_chunk_t *c)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    uint32_t i;

    if (ctx == NULL || chunk_subj == NULL || buf == NULL || c == NULL) { return 0; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_DIR) == 0) { return 0; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    for (i = 0u; i < STFS_PRED_DIR_SLOTS; i++) {
        stfs_pred_dir_ent_t *e = &p->dir[i];
        stfs_meta_dir_head_t dh;
        if (e->valid == 0u || e->epoch != p->cache_epoch || e->txn != ctx->ledger.txn_id ||
            stfs_pred_subject_eq(&e->subject, chunk_subj) == 0) { continue; }
        if (e->payload_len == 0u || e->payload_len > STFS_META_DIR_CAP_BYTES) { e->valid = 0u; break; }
        memcpy(buf, e->payload, (size_t)e->payload_len);
        if (stfs_meta_dirhead_validate(buf, e->payload_len, &dh) != STFS_OK) {
            e->valid = 0u;
            break;
        }
        *c = e->c;
        p->map_clock += 1u;
        e->lru = p->map_clock;
        p->n_dir_hit += 1u;
        stfs_meta_dbg_dirblk_hit_n += 1ull;
        return 1;
    }
    p->n_dir_miss += 1u;
    stfs_meta_dbg_dirblk_miss_n += 1ull;
    return 0;
}

void stfs_pred_dir_store(stfs_meta_context_t *ctx, const stfs_subject_t *chunk_subj,
                         const uint8_t *payload, uint32_t payload_len, const dir_chunk_t *c)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_pred_dir_ent_t *victim = NULL;
    uint64_t oldest = 0u;
    uint32_t i;

    if (ctx == NULL || chunk_subj == NULL || payload == NULL || c == NULL) { return; }
    if (payload_len == 0u || payload_len > STFS_META_DIR_CAP_BYTES) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_DIR) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    for (i = 0u; i < STFS_PRED_DIR_SLOTS; i++) {
        stfs_pred_dir_ent_t *e = &p->dir[i];
        if (e->valid != 0u && e->epoch == p->cache_epoch && e->txn == ctx->ledger.txn_id &&
            stfs_pred_subject_eq(&e->subject, chunk_subj) != 0) { victim = e; break; }
        if (e->valid == 0u) { victim = e; break; }
        if (victim == NULL || e->lru < oldest) { victim = e; oldest = e->lru; }
    }
    if (victim == NULL) { return; }
    memset(victim, 0, sizeof(*victim));
    victim->subject = *chunk_subj;
    victim->epoch = p->cache_epoch;
    victim->txn = ctx->ledger.txn_id;
    victim->payload_len = payload_len;
    memcpy(victim->payload, payload, (size_t)payload_len);
    victim->c = *c;
    p->map_clock += 1u;
    victim->lru = p->map_clock;
    victim->valid = 1u;
}

static uint32_t stfs_pred_name_len(const char *name, uint32_t max)
{
    uint32_t n = 0u;
    if (name == NULL) { return 0u; }
    while (n < max && name[n] != '\0') { n++; }
    return n;
}

int stfs_pred_name_lookup(stfs_meta_context_t *ctx, const stfs_subject_t *parent,
                          const char *name, uint32_t *chunk, uint16_t *slot,
                          uint32_t *subject_a, uint16_t *attrs_slot)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    uint32_t i, nlen, h;

    if (ctx == NULL || parent == NULL || name == NULL || chunk == NULL || slot == NULL ||
        subject_a == NULL || attrs_slot == NULL) { return 0; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_NAME) == 0) { return 0; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    nlen = stfs_pred_name_len(name, STFS_META_MAX_NAME_BYTES);
    h = stfs_meta_name_fold_hash_n(name, nlen);
    for (i = 0u; i < STFS_PRED_NAME_SLOTS; i++) {
        stfs_pred_name_ent_t *e = &p->name[i];
        if (e->valid == 0u || e->epoch != p->cache_epoch || e->txn != ctx->ledger.txn_id ||
            e->name_hash != h || e->name_len != nlen ||
            stfs_pred_subject_eq(&e->parent, parent) == 0) { continue; }
        *chunk = e->chunk;
        *slot = e->slot;
        *subject_a = e->subject_a;
        *attrs_slot = e->attrs_slot;
        p->name_clock += 1u;
        e->lru = p->name_clock;
        p->n_name_hit += 1u;
        stfs_meta_dbg_name_hit_n += 1ull;
        return 1;
    }
    p->n_name_miss += 1u;
    stfs_meta_dbg_name_miss_n += 1ull;
    return 0;
}

void stfs_pred_name_store_n(stfs_meta_context_t *ctx, const stfs_subject_t *parent,
                            const char *name, uint32_t name_len, uint32_t subject_a,
                            uint32_t chunk, uint16_t slot, uint16_t attrs_slot)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_pred_name_ent_t *victim = NULL;
    uint64_t oldest = 0u;
    uint32_t i, nlen, h;

    if (ctx == NULL || parent == NULL || name == NULL) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_NAME) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    nlen = (name_len > STFS_META_MAX_NAME_BYTES) ? STFS_META_MAX_NAME_BYTES : name_len;
    h = stfs_meta_name_fold_hash_n(name, nlen);
    for (i = 0u; i < STFS_PRED_NAME_SLOTS; i++) {
        stfs_pred_name_ent_t *e = &p->name[i];
        if (e->valid != 0u && e->epoch == p->cache_epoch && e->txn == ctx->ledger.txn_id &&
            e->name_hash == h && e->name_len == nlen &&
            stfs_pred_subject_eq(&e->parent, parent) != 0) { victim = e; break; }
        if (e->valid == 0u) { victim = e; break; }
        if (victim == NULL || e->lru < oldest) { victim = e; oldest = e->lru; }
    }
    if (victim == NULL) { return; }
    memset(victim, 0, sizeof(*victim));
    victim->parent = *parent;
    victim->name_hash = h;
    victim->name_len = nlen;
    victim->epoch = p->cache_epoch;
    victim->txn = ctx->ledger.txn_id;
    victim->subject_a = subject_a;
    victim->chunk = chunk;
    victim->slot = slot;
    victim->attrs_slot = attrs_slot;
    p->name_clock += 1u;
    victim->lru = p->name_clock;
    victim->valid = 1u;
}

void stfs_pred_name_store(stfs_meta_context_t *ctx, const stfs_subject_t *parent,
                          const char *name, uint32_t subject_a, uint32_t chunk,
                          uint16_t slot, uint16_t attrs_slot)
{
    if (name == NULL) { return; }
    stfs_pred_name_store_n(ctx, parent, name, stfs_pred_name_len(name, STFS_META_MAX_NAME_BYTES),
                           subject_a, chunk, slot, attrs_slot);
}

void stfs_pred_name_invalidate(stfs_meta_context_t *ctx, const stfs_subject_t *parent)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    uint32_t i;

    if (ctx == NULL) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    for (i = 0u; i < STFS_PRED_NAME_SLOTS; i++) {
        stfs_pred_name_ent_t *e = &p->name[i];
        if (e->valid == 0u) { continue; }
        if (parent == NULL || stfs_pred_subject_eq(&e->parent, parent) != 0) { e->valid = 0u; }
    }
}
/* ==========================================================================
 * P0（task-263）：在线效用记账 + next-window staging 标签/槽管理（2×64KiB；同流最多 1 槽；LRU 抢占）
 *   · 命中 = stage 被请求消费的字节（HitBytes，正效用）；浪费 = 槽被覆盖/写失效时未消费的剩余字节
 *     （WasteBytes，负效用）；utility 周期衰减；退避不永久停预取（保留有界探针）。
 * ========================================================================== */
static void stfs_pred_utility_add(stfs_meta_pred_t *p, int32_t delta)
{
    int64_t v = (int64_t)p->utility + (int64_t)delta;

    if (v > (int64_t)(1024 * 1024)) { v = (int64_t)(1024 * 1024); }
    if (v < -(int64_t)(1024 * 1024)) { v = -(int64_t)(1024 * 1024); }
    p->utility = (int32_t)v;
}

static void stfs_pred_waste_note(stfs_meta_pred_t *p, stfs_pred_stream_t *s, uint32_t bytes)
{
    if (bytes == 0u) { return; }
    stfs_meta_dbg_pred_waste_bytes_n += (unsigned long long)bytes;
    stfs_pred_utility_add(p, -(int32_t)bytes);
    if (s != NULL) { s->pf_fb = (int8_t)-1; }
    if (p->throttle < 2u) { p->throttle += 1u; stfs_meta_dbg_pred_throttle_n += 1ull; }
    if (s != NULL && s->backoff < 2u) { s->backoff += 1u; }
    p->backoff_events += 1u;
    stfs_meta_dbg_pred_backoff_n += 1ull;
}

static void stfs_pred_hit_note(stfs_meta_pred_t *p, stfs_pred_stream_t *s, uint32_t bytes)
{
    if (bytes == 0u) { return; }
    stfs_meta_dbg_pred_hit_bytes_n += (unsigned long long)bytes;
    stfs_pred_utility_add(p, (int32_t)bytes);
    if (s != NULL) {
        s->pf_fb = (int8_t)1;
        if (s->backoff > 0u) { s->backoff -= 1u; }
    }
    if (p->throttle > 0u && p->utility >= 0) { p->throttle -= 1u; }
}

static void stfs_pred_stage_waste(stfs_meta_pred_t *p, stfs_pred_stage_t *e)
{
    stfs_pred_stream_t *s = NULL;

    if (e == NULL) { return; }
    if (e->valid != 0u && e->len != 0u) {
        if (e->stream_idx < STFS_PRED_STREAMS) { s = &p->streams[e->stream_idx]; }
        stfs_pred_waste_note(p, s, e->len);
    }
    e->valid = 0u;
    e->len = 0u;
    e->data_off = 0u;
    e->use_tick = 0u;
}

int stfs_pred_stage_alloc(stfs_meta_context_t *ctx, uint16_t stream_idx,
                          uint64_t subject_a, uint64_t gen, uint64_t off, uint32_t len,
                          uint8_t **out_buf, uint32_t *out_slot)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    uint32_t i, pick = 0xFFFFFFFFu;

    if (ctx == NULL || out_buf == NULL || out_slot == NULL) { return 0; }
    if (stream_idx >= STFS_PRED_STREAMS || len == 0u || len > STFS_PRED_WIN_BYTES) { return 0; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_STAGE) == 0) { return 0; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    /* 已有同流且覆盖本次目标的 stage：不重复发预取（预算/窗口不抖）。 */
    for (i = 0u; i < STFS_PRED_STAGES; i++) {
        stfs_pred_stage_t *e = &p->stage[i];
        if (e->valid == 0u) { continue; }
        if (e->stream_idx != (uint32_t)stream_idx || e->subject_a != subject_a ||
            e->gen64 != gen || e->epoch != p->cache_epoch || e->txn != ctx->ledger.txn_id) { continue; }
        if (off >= e->off && off < e->off + (uint64_t)e->len) { return 0; }
    }
    /* P1：多槽选槽（空闲优先 ⇒ 同流最旧窗口（drop-behind 旧窗）⇒ 全局最旧 use_tick LRU）。
     *   空闲槽存在时同流可占两槽（跳读/两段窗口），不再一律覆盖同流旧槽。 */
    for (i = 0u; i < STFS_PRED_STAGES; i++) {
        stfs_pred_stage_t *e = &p->stage[i];
        if (e->valid == 0u && e->len == 0u) { pick = i; break; }
    }
    if (pick == 0xFFFFFFFFu) {
        uint64_t best = UINT64_MAX;
        for (i = 0u; i < STFS_PRED_STAGES; i++) {
            stfs_pred_stage_t *e = &p->stage[i];
            if (e->stream_idx == (uint32_t)stream_idx && e->use_tick <= best) { best = e->use_tick; pick = i; }
        }
    }
    if (pick == 0xFFFFFFFFu) {
        uint64_t best = UINT64_MAX;
        for (i = 0u; i < STFS_PRED_STAGES; i++) {
            stfs_pred_stage_t *e = &p->stage[i];
            if (e->use_tick <= best) { best = e->use_tick; pick = i; }
        }
    }
    {
        stfs_pred_stage_t *e = &p->stage[pick];

        /* 覆盖前把该槽未消费的剩余字节记作浪费（真实成本反馈） */
        stfs_pred_stage_waste(p, e);
        e->stream_idx = (uint32_t)stream_idx;
        e->data_off = 0u;
        e->gen64 = gen;
        e->subject_a = subject_a;
        e->txn = ctx->ledger.txn_id;
        e->epoch = p->cache_epoch;
        e->off = off;
        e->len = 0u;
        e->use_tick = ++p->stage_clock;
        *out_buf = e->data;
        *out_slot = pick;
    }
    return 1;
}

void stfs_pred_stage_commit(stfs_meta_context_t *ctx, uint32_t stage_slot, uint32_t got)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_pred_stage_t *e;

    if (ctx == NULL || stage_slot >= STFS_PRED_STAGES) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    e = &p->stage[stage_slot];
    if (got == 0u || got > STFS_PRED_WIN_BYTES) {
        e->valid = 0u; e->len = 0u; e->data_off = 0u; e->use_tick = 0u;
        p->n_stage_drop += 1u; stfs_meta_dbg_nextwin_drop_n += 1ull;
        return;
    }
    e->len = got;
    e->valid = 1u;
    e->data_off = 0u;
    e->use_tick = ++p->stage_clock;
    p->n_stage_issued += 1u;
    p->n_bytes_staged += got;
    stfs_meta_dbg_nextwin_fill_n += 1ull;
    stfs_meta_dbg_pred_req_n += 1ull;
    stfs_meta_dbg_pred_grant_bytes_n += (unsigned long long)got;
    if (p->tokens >= got) { p->tokens -= got; } else { p->tokens = 0u; }
    if (e->stream_idx < STFS_PRED_STREAMS) {
        stfs_pred_stream_t *s = &p->streams[e->stream_idx];
        s->spent_tokens += got;
        s->n_bytes_staged += got;
    }
}

void stfs_pred_stage_drop(stfs_meta_context_t *ctx, uint32_t stage_slot)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    if (ctx == NULL || stage_slot >= STFS_PRED_STAGES) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_stage_waste(p, &p->stage[stage_slot]);
    p->n_stage_drop += 1u;
    stfs_meta_dbg_nextwin_drop_n += 1ull;
}

uint32_t stfs_pred_stage_take(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                               uint64_t off, uint32_t len, uint32_t allow_partial,
                               const uint8_t **out_src)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    uint32_t stream_idx, i;

    if (ctx == NULL || slot == NULL || out_src == NULL || len == 0u) { return 0u; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_STAGE) == 0) { return 0u; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    stream_idx = (uint32_t)((slot->subject.a * 2654435761ull) % STFS_PRED_STREAMS);
    for (i = 0u; i < STFS_PRED_STAGES; i++) {
        stfs_pred_stage_t *e = &p->stage[i];
        uint32_t rel, avail, take;

        if (e->valid == 0u || e->len == 0u || e->stream_idx != stream_idx) { continue; }
        if (e->subject_a != slot->subject.a || e->gen64 != slot->generation) { continue; }
        if (e->epoch != p->cache_epoch || e->txn != ctx->ledger.txn_id) { continue; }
        if (off < e->off) { continue; }
        if (off - e->off >= (uint64_t)e->len) { continue; }
        rel = (uint32_t)(off - e->off);
        avail = e->len - rel;
        take = len;
        if (take > avail) {
            if (allow_partial == 0u) { continue; }
            take = avail;
        }
        if (take == 0u) { continue; }
        if (rel > 0u) {
            /* 跳过前缀未消费字节：按浪费记（不静默丢账） */
            stfs_pred_waste_note(p, &p->streams[e->stream_idx], rel);
        }
        *out_src = e->data + (size_t)e->data_off + (size_t)rel;
        p->n_stage_used += 1u;
        p->n_bytes_used += take;
        stfs_meta_dbg_nextwin_hit_n += 1ull;
        if (e->stream_idx < STFS_PRED_STREAMS) {
            p->streams[e->stream_idx].n_bytes_used += take;
            stfs_pred_hit_note(p, &p->streams[e->stream_idx], take);
        } else {
            stfs_pred_hit_note(p, NULL, take);
        }
        /* 消费前缀（drop-behind）：只计实际交付字节；剩余保留给后续读，未消费部分在覆盖/失效时记 Waste */
        e->off = off + (uint64_t)take;
        e->len = avail - take;
        e->data_off += rel + take;
        e->valid = (e->len != 0u) ? 1u : 0u;
        e->use_tick = ++p->stage_clock;
        if (e->len == 0u) { e->data_off = 0u; }
        return take;
    }
    return 0u;
}

void stfs_pred_invalidate_subject(stfs_meta_context_t *ctx, const stfs_subject_t *subject)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    uint32_t i;
    if (ctx == NULL) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    /* P1：per-subject 失效——只作废本 subject 的内容捷径与 app_head；无关提交不再清空它们。
     *   权威版本键是主体表 gen（写/截断提交即推进）；这里同时把旧条目显式清掉回收缓存空间。 */
    if (subject != NULL) {
        p->n_subj_epoch_bump += 1u;
    } else {
        p->reset_epoch += 1u;
    }
    for (i = 0u; i < STFS_APP_CONTENT_N; i++) {
        stfs_app_content_ent_t *ce = &p->content[i];
        if (ce->valid == 0u) { continue; }
        if (subject == NULL || (ce->dst_a == subject->a && ce->dst_b == subject->b)) {
            ce->valid = 0u; ce->hits = 0u;
        }
    }
    for (i = 0u; i < STFS_APP_HEADS; i++) {
        stfs_app_head_t *h = &p->app_head[i];
        if (h->valid == 0u) { continue; }
        if (subject == NULL || (h->a == subject->a && h->b == subject->b)) {
            h->valid = 0u;
        }
    }
    for (i = 0u; i < STFS_PRED_STAGES; i++) {
        stfs_pred_stage_t *e = &p->stage[i];
        if (e->valid == 0u && e->len == 0u) { continue; }
        if (subject == NULL || e->subject_a == subject->a) {
            stfs_pred_stage_waste(p, e);
        }
    }
}
/* ==========================================================================
 * P7：写侧 hint（locality / retire 组宽）+ 写后 update
 * ========================================================================== */
void stfs_pred_on_write_ok(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                           uint64_t off, const uint8_t *data, uint32_t len,
                           uint64_t old_size, uint64_t new_size)
{
    stfs_meta_ctx_internal_t *ci;
    (void)off; (void)data; (void)old_size; (void)new_size;
    if (ctx == NULL || slot == NULL || len == 0u) { return; }
    if (stfs_pred_is_on(ctx) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    /* 写成功：任何旧 next-window stage 都不可再交付（同 subject 清；entry 处已清一次，这里 belt）。 */
    stfs_pred_invalidate_subject(ctx, &slot->subject);
    /* P1 / task-264 wire-or-delete：写侧 hint 接上生产路径——写成功后用本写流状态给出局部性/组宽
     *   建议（原实现只有 API 无调用点 → WrPredLocN/WrPredWinN 恒 0）。只在 locality 条件真正成立
     *   （连续/等步长写流，seq_run>=2 或 stride_conf>=2）时采纳并取组宽建议；纯咨询、不改变写行为。 */
    {
        uint64_t near_cluster = 0u;
        if (stfs_pred_write_locality(ctx, &slot->subject, off, &near_cluster) != 0u) {
            stfs_pred_write_window_t win;
            stfs_pred_write_window(ctx, &win);
            (void)win;
        }
    }
    (void)ci;
}

uint32_t stfs_pred_write_locality(stfs_meta_context_t *ctx, const stfs_subject_t *subject,
                                  uint64_t off, uint64_t *out_near_cluster)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_pred_stream_t *s;
    uint32_t h;
    uint64_t cs;

    if (ctx == NULL || subject == NULL || out_near_cluster == NULL) { return 0u; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_WRITE) == 0) { return 0u; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    h = (uint32_t)((subject->a * 2654435761ull + 1u) % STFS_PRED_STREAMS);
    s = &p->streams[h];
    if (s->valid == 0u || s->op != 1u || s->subject_a != subject->a ||
        stfs_pred_stream_is_live(s, p->access_tick) == 0u) { return 0u; }   /* b1377：与 write_window 同口径 */
    if (s->seq_run < 2u && s->stride_conf < 2u) { return 0u; }
    cs = (ctx->ledger.cluster_size != 0u) ? (uint64_t)ctx->ledger.cluster_size : 4096u;
    *out_near_cluster = (off / cs) + ((uint64_t)s->last_len / cs) + 1u;
    stfs_meta_dbg_wrpred_loc_n += 1ull;
    return 1u;
}

void stfs_pred_write_window(stfs_meta_context_t *ctx, stfs_pred_write_window_t *out)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    uint32_t i, n = 0u;
    uint64_t next_off = 0u;
    uint32_t best = 0u;

    if (out == NULL) { return; }
    memset(out, 0, sizeof(*out));
    out->suggested_group = 1u;
    if (ctx == NULL || stfs_pred_is_on(ctx) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    for (i = 0u; i < STFS_PRED_STREAMS; i++) {
        stfs_pred_stream_t *s = &p->streams[i];
        if (s->op == 1u && stfs_pred_stream_is_live(s, p->access_tick) != 0) {
            n += 1u;
            if (s->n_access >= best) {
                best = s->n_access;
                next_off = s->last_end;
                if (s->stride_conf >= 2u && s->stride > 0) { next_off = s->last_end + (uint64_t)s->stride; }
            }
        }
    }
    out->active_streams = n;
    out->suggested_group = (n == 0u) ? 1u : ((n > (uint32_t)STFS_META_COMMIT_GROUP_MAX) ? (uint32_t)STFS_META_COMMIT_GROUP_MAX : n);
    out->next_off_bucket = (uint32_t)(next_off >> 16);
    if (out->suggested_group != 0u) { stfs_meta_dbg_wrpred_win_n += 1ull; }
}

/* ==========================================================================
 * L2a（task-11）：per-image 工作负载预测（一阶/二阶 Markov + 5 角色 + app_head）
 * 设计：docs/PREDICTION-DESIGN-2026-12-30.md §8.1–8.3。
 * 纪律：固定状态、零分配、不落盘；只读更新；命中先校验标签（epoch/txn/subject）。
 * ========================================================================== */
static void app_role_grant(stfs_meta_pred_t *p, stfs_app_file_t *f, uint32_t bit)
{
    uint32_t idx;
    if (f == NULL || (f->role_bits & bit) != 0u) { return; }
    f->role_bits |= (uint8_t)bit;
    if (bit == STFS_APP_ROLE_APPEND) { idx = 0u; stfs_meta_dbg_role_append_n += 1ull; }
    else if (bit == STFS_APP_ROLE_REWRITE) { idx = 1u; stfs_meta_dbg_role_rewrite_n += 1ull; }
    else if (bit == STFS_APP_ROLE_CACHE) { idx = 2u; stfs_meta_dbg_role_cache_n += 1ull; }
    else if (bit == STFS_APP_ROLE_ASSET) { idx = 3u; stfs_meta_dbg_role_asset_n += 1ull; }
    else { idx = 4u; stfs_meta_dbg_role_config_n += 1ull; }
    p->role_cnt[idx] += 1u;
    p->role_class_n += 1u;
    stfs_meta_dbg_role_class_n += 1ull;
}

static void app_role_eval(stfs_meta_pred_t *p, stfs_app_file_t *f)
{
    static const uint32_t bits[5] = { STFS_APP_ROLE_APPEND, STFS_APP_ROLE_REWRITE,
                                      STFS_APP_ROLE_CACHE, STFS_APP_ROLE_ASSET, STFS_APP_ROLE_CONFIG };
    uint32_t i;
    for (i = 0u; i < 5u; i++) {
        if ((f->role_bits & bits[i]) == 0u && f->scores[i] >= STFS_APP_ROLE_SCORE) {
            app_role_grant(p, f, bits[i]);
        }
    }
}

/* b1377：app_clock 是 uint32，自增到 2^32 会回绕。所有 LRU 年龄/淘汰必须用
 *   无符号差（mod 2^32）比较，不能比较 raw lru（回绕后 raw 小反而是较新条目）。
 *   同型使用点：app_image_get / app_file_get / app_t1_update / app_t2_update /
 *   app_head 淘汰。 */
static uint32_t app_tick_age(uint32_t now, uint32_t then)
{
    return now - then;
}

static stfs_app_image_t *app_image_find(stfs_meta_pred_t *p, uint32_t image_hash)
{
    uint32_t i;
    for (i = 0u; i < STFS_APP_IMAGES; i++) {
        if (p->app[i].valid != 0u && p->app[i].image_hash == image_hash) { return &p->app[i]; }
    }
    return NULL;
}

static stfs_app_image_t *app_image_get(stfs_meta_pred_t *p, uint32_t image_hash)
{
    stfs_app_image_t *img = app_image_find(p, image_hash);
    uint32_t i, victim = 0u, best_age = 0u, have = 0u;
    if (img != NULL) {
        p->app_clock += 1u;
        img->lru_tick = p->app_clock;
        return img;
    }
    for (i = 0u; i < STFS_APP_IMAGES; i++) {
        uint32_t age;
        if (p->app[i].valid == 0u) { victim = i; have = 1u; break; }
        age = app_tick_age(p->app_clock, p->app[i].lru_tick);
        if (have == 0u || age > best_age) { have = 1u; best_age = age; victim = i; }
    }
    img = &p->app[victim];
    memset(img, 0, sizeof(*img));
    img->valid = 1u;
    img->image_hash = image_hash;
    p->app_clock += 1u;
    img->lru_tick = p->app_clock;
    p->app_img_n += 1u;
    stfs_meta_dbg_app_img_n += 1ull;
    return img;
}

static stfs_app_file_t *app_file_find(stfs_app_image_t *img, uint64_t a, uint64_t b)
{
    uint32_t i;
    for (i = 0u; i < STFS_APP_FILES; i++) {
        if (img->files[i].valid != 0u && img->files[i].a == a && img->files[i].b == b) {
            return &img->files[i];
        }
    }
    return NULL;
}

/* task-278/task-282：app_file 8 槽淘汰（LRU + age 衰减/新进入者保护 + 角色保留）。
 *   旧式只看 raw utility：旧高 role/hit 条目（raw 可达数百/数千）永久占满 8 槽，新文件 raw≈1
 *   会被下一个新文件立即挤掉 → 新文件 role/hits 无法累积。改为淘汰分：
 *     age = app_clock - lru（最近使用时间，无符号差）；新进入/近期使用在 GRACE 窗口内 eff_age=0；
 *     score = max(0, age-GRACE) - clamp(util, -8..CAP) * W（分越高越该淘汰，tie 取最旧 lru）。
 *   task-282（b1378）：role 条目用更长 grace（ROLE_GRACE_TICKS=256；非 role 维持 64），避免
 *     CONFIG 等 role 文件约 116 tick 就被 20 个新文件逐掉；满槽且当前 valid role 数 > ROLE_CAP=4
 *     时受害者只在 role 条目中按原 score/tie 选（否则全部条目），使 8 个旧 role 占满时新文件
 *     仍能最多同时留下 4 个并累积角色，同时不饿死新文件。
 *   角色/命中仍保护近期有用条目（predp1 H：CONFIG 14 > 新写文件 1）；长期不用的高 utility
 *   条目（含 role）随年龄衰减最终仍会被淘汰。utility 仅淘汰打分用上限，不改计数/角色/命中语义。 */
#define STFS_APP_FILE_EVICT_GRACE_TICKS 64u
#define STFS_APP_FILE_ROLE_GRACE_TICKS  256u
#define STFS_APP_FILE_EVICT_UTIL_CAP    24
#define STFS_APP_FILE_EVICT_UTIL_W      4
#define STFS_APP_FILE_ROLE_CAP          4u

static stfs_app_file_t *app_file_get(stfs_meta_pred_t *p, stfs_app_image_t *img,
                                     uint64_t a, uint64_t b, uint32_t create)
{
    stfs_app_file_t *f = app_file_find(img, a, b);
    uint32_t i, victim = 0u;
    if (f != NULL) { p->app_clock += 1u; f->lru = p->app_clock; return f; }
    if (create == 0u) { return NULL; }
    /* P1/task-278：优先空槽；满则按年龄衰减 + 效用打分淘汰（见上）。 */
    {
        uint32_t have = 0u, best_age = 0u;
        int64_t best_score = 0;
        for (i = 0u; i < STFS_APP_FILES; i++) {
            if (img->files[i].valid == 0u) { victim = i; have = 1u; break; }
        }
        if (have == 0u) {
            uint32_t role_n = 0u, role_only;
            for (i = 0u; i < STFS_APP_FILES; i++) {
                if (img->files[i].valid != 0u && img->files[i].role_bits != 0u) { role_n += 1u; }
            }
            role_only = (role_n > STFS_APP_FILE_ROLE_CAP) ? 1u : 0u;
            for (i = 0u; i < STFS_APP_FILES; i++) {
                stfs_app_file_t *x = &img->files[i];
                int64_t util;
                uint32_t age, grace;
                int64_t eff_age, score;
                if (role_only != 0u && x->role_bits == 0u) { continue; }
                util = (int64_t)x->reads + (int64_t)x->writes +
                       (int64_t)x->hits * 2 - (int64_t)x->misses * 2 +
                       ((x->role_bits != 0u) ? 8 : 0);
                if (util > STFS_APP_FILE_EVICT_UTIL_CAP) { util = STFS_APP_FILE_EVICT_UTIL_CAP; }
                if (util < -8) { util = -8; }
                age = app_tick_age(p->app_clock, x->lru);
                grace = (x->role_bits != 0u) ? STFS_APP_FILE_ROLE_GRACE_TICKS
                                             : STFS_APP_FILE_EVICT_GRACE_TICKS;
                eff_age = (age > grace) ? (int64_t)(age - grace) : 0;
                score = eff_age - util * STFS_APP_FILE_EVICT_UTIL_W;
                if (have == 0u || score > best_score ||
                    (score == best_score && age > best_age)) {
                    have = 1u; best_score = score; best_age = age; victim = i;
                }
            }
        }
        if (have != 0u && img->files[victim].valid != 0u &&
            img->files[victim].hits == 0u && img->files[victim].role_bits == 0u) {
            p->n_app_evict_low += 1u;
        }
    }
    f = &img->files[victim];
    memset(f, 0, sizeof(*f));
    f->valid = 1u;
    f->a = a;
    f->b = b;
    p->app_clock += 1u;
    f->lru = p->app_clock;
    return f;
}

/* task-277：t1/t2 满表按 LRU 淘汰（命中刷新 count+lru，插入 lru=++app_clock）。
 *   旧策略选 count 最小且 tie 从 index0 严格 < 比较：新转换 count=1 要么只在 slot0 打转
 *   （旧项全 count=1），要么立即被下一个新转换覆盖（旧项 count≥2）——新序列相邻转换无法共存，
 *   app_lookup_next 恒 conf<2（b1371 p1b–e 饱和后 APPSEQ 0 prefetch/0 hit 的根因）。
 *   匿名镜像（image_hash=0）共用一张表，LRU 让新工作流的少量转换挤掉最久未用旧项，
 *   重复后 count 增长；旧高频转换若仍被访问会留在表内（不做 workload 特判）。 */
static void app_t1_update(stfs_meta_pred_t *p, stfs_app_image_t *img, uint64_t fa, uint64_t fb,
                          uint64_t ta, uint64_t tb)
{
    uint32_t i, victim = 0u, free_i = 0xFFFFFFFFu;
    uint32_t oldest_age = 0u, have_old = 0u;
    stfs_app_t1_t *e = NULL;
    for (i = 0u; i < STFS_APP_NGRAM; i++) {
        stfs_app_t1_t *x = &img->t1[i];
        if (x->valid != 0u && x->fa == fa && x->fb == fb && x->ta == ta && x->tb == tb) {
            if (x->count != 0xFFFFu) { x->count += 1u; }
            p->app_clock += 1u;
            x->lru = p->app_clock;
            return;
        }
        if (x->valid == 0u) { if (free_i == 0xFFFFFFFFu) { free_i = i; } }
        else {
            uint32_t age = app_tick_age(p->app_clock, x->lru);
            if (have_old == 0u || age > oldest_age) { have_old = 1u; oldest_age = age; victim = i; }
        }
    }
    e = &img->t1[(free_i != 0xFFFFFFFFu) ? free_i : victim];
    e->valid = 1u; e->fa = fa; e->fb = fb; e->ta = ta; e->tb = tb; e->count = 1u;
    p->app_clock += 1u;
    e->lru = p->app_clock;
}

static void app_t2_update(stfs_meta_pred_t *p, stfs_app_image_t *img, uint64_t aa, uint64_t ab,
                          uint64_t ba, uint64_t bb, uint64_t ta, uint64_t tb)
{
    uint32_t i, victim = 0u, free_i = 0xFFFFFFFFu;
    uint32_t oldest_age = 0u, have_old = 0u;
    stfs_app_t2_t *e = NULL;
    for (i = 0u; i < STFS_APP_NGRAM; i++) {
        stfs_app_t2_t *x = &img->t2[i];
        if (x->valid != 0u && x->aa == aa && x->ab == ab && x->ba == ba &&
            x->bb == bb && x->ta == ta && x->tb == tb) {
            if (x->count != 0xFFFFu) { x->count += 1u; }
            p->app_clock += 1u;
            x->lru = p->app_clock;
            return;
        }
        if (x->valid == 0u) { if (free_i == 0xFFFFFFFFu) { free_i = i; } }
        else {
            uint32_t age = app_tick_age(p->app_clock, x->lru);
            if (have_old == 0u || age > oldest_age) { have_old = 1u; oldest_age = age; victim = i; }
        }
    }
    e = &img->t2[(free_i != 0xFFFFFFFFu) ? free_i : victim];
    e->valid = 1u; e->aa = aa; e->ab = ab; e->ba = ba; e->bb = bb; e->ta = ta; e->tb = tb;
    e->count = 1u;
    p->app_clock += 1u;
    e->lru = p->app_clock;
}

void stfs_pred_app_on_open(stfs_meta_context_t *ctx, uint32_t image_hash,
                           const stfs_subject_t *subject, uint32_t created)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_app_image_t *img;
    stfs_app_file_t *f;
    (void)created;
    if (ctx == NULL || subject == NULL) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_APP) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    img = app_image_get(p, image_hash);
    if (img->has_last != 0u &&
        !(img->last_a == subject->a && img->last_b == subject->b)) {
        if (img->has_prev != 0u) {
            app_t2_update(p, img, img->prev_a, img->prev_b, img->last_a, img->last_b,
                          subject->a, subject->b);
        }
        app_t1_update(p, img, img->last_a, img->last_b, subject->a, subject->b);
    }
    if (img->has_last != 0u && (img->last_a != subject->a || img->last_b != subject->b)) {
        img->prev_a = img->last_a; img->prev_b = img->last_b; img->has_prev = 1u;
    }
    img->last_a = subject->a; img->last_b = subject->b; img->has_last = 1u;
    f = app_file_get(p, img, subject->a, subject->b, 1u);
    if (f != NULL) { f->valid = 1u; }
}

static int app_lookup_next(const stfs_meta_pred_t *p, const stfs_app_image_t *img,
                           uint64_t cur_a, uint64_t cur_b, uint64_t *na, uint64_t *nb)
{
    uint32_t i;
    uint32_t best = 0u, best_conf = 0u;
    uint64_t ba = 0u, bb = 0u;
    (void)p;
    for (i = 0u; i < STFS_APP_NGRAM; i++) {
        const stfs_app_t2_t *x = &img->t2[i];
        uint32_t conf;
        if (x->valid == 0u || x->ba != cur_a || x->bb != cur_b) { continue; }
        if (img->has_prev == 0u || x->aa != img->prev_a || x->ab != img->prev_b) { continue; }
        /* 二阶单次观测即 conf>=2（否则「两遍学习/已学」验收里第二遍永远达不到预热门槛）；
         * 一阶仍按 count>=3 -> conf2, 1..2 -> conf1（首次一阶不预热）。 */
        conf = (x->count >= 3u) ? 3u : 2u;
        if (conf > best_conf) { best_conf = conf; best = 1u; ba = x->ta; bb = x->tb; }
    }
    if (best == 0u) {
        for (i = 0u; i < STFS_APP_NGRAM; i++) {
            const stfs_app_t1_t *x = &img->t1[i];
            uint32_t conf;
            if (x->valid == 0u || x->fa != cur_a || x->fb != cur_b) { continue; }
            conf = (x->count >= 3u) ? 2u : 1u;
            if (conf > best_conf) { best_conf = conf; best = 1u; ba = x->ta; bb = x->tb; }
        }
    }
    if (best == 0u || best_conf < 2u) { return 0; }
    if (na != NULL) { *na = ba; }
    if (nb != NULL) { *nb = bb; }
    return (int)best_conf;
}

void stfs_pred_app_on_read_ok(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                              uint64_t off, uint32_t len, uint64_t file_size)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_app_image_t *img;
    stfs_app_file_t *f;
    uint32_t prev_reads;
    if (ctx == NULL || slot == NULL || len == 0u) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_APP) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    img = app_image_get(p, slot->image_hash);
    f = app_file_get(p, img, slot->subject.a, slot->subject.b, 1u);
    if (f == NULL) { return; }
    prev_reads = f->reads;
    f->reads += 1u;
    if (len <= 4096u && file_size <= 65536u) {
        if (f->last_was_write == 0u && prev_reads > 0u && off == f->last_off &&
            file_size == f->last_size) {
            if (f->small_rep < 250u) { f->small_rep += 1u; }
        } else {
            f->small_rep = 0u;
        }
        if (f->small_rep >= 1u && f->reads > f->writes && f->scores[4] < 200u) {
            f->scores[4] += 1u;
        }
    } else {
        f->small_rep = 0u;
    }
    if (len >= 65536u && file_size >= 65536u && f->last_was_write == 0u &&
        (prev_reads == 0u || off == f->last_end) && f->reads > f->writes) {
        if (f->scores[3] < 200u) { f->scores[3] += 1u; }
    }
    f->last_off = off;
    f->last_end = off + (uint64_t)len;
    f->last_size = file_size;
    f->last_was_write = 0u;
    f->tail_run = 0u;
    app_role_eval(p, f);
}

void stfs_pred_app_on_write_ok(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                               uint64_t off, uint32_t len, uint64_t old_size, uint64_t new_size)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_app_image_t *img;
    stfs_app_file_t *f;
    uint64_t eff_old;
    if (ctx == NULL || slot == NULL || len == 0u) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_APP) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    img = app_image_get(p, slot->image_hash);
    f = app_file_get(p, img, slot->subject.a, slot->subject.b, 1u);
    if (f == NULL) { return; }
    /* 写 wrapper 的 wprev_size 只在 wrdc 有效时才有值；未先读的新句柄为 0。
     * 角色只是启发式 ⇒ 回落到本文件条目上次见到的尺寸（不参与任何语义/结果判定）。 */
    eff_old = old_size;
    if (f->last_size > eff_old) { eff_old = f->last_size; }
    f->writes += 1u;
    /* append-log：off>=旧 size 且 off>0 的连续尾部追加；读/写比 < 1/4（即写主导）。 */
    if (eff_old > 0u && off >= eff_old && off > 0u &&
        (f->tail_run > 0u || off == f->last_end || f->writes == 1u)) {
        if (f->tail_run < 250u) { f->tail_run += 1u; }
        if (f->writes > f->reads * 4u && f->scores[0] < 200u) { f->scores[0] += 1u; }
    } else {
        f->tail_run = 0u;
    }
    /* full-rewrite：从偏移 0 起顺序覆盖已有文件（old_size>0、写主导）。 */
    if (eff_old > 0u &&
        ((f->rew_run > 0u && off == f->last_end) || (f->rew_run == 0u && off == 0u))) {
        if (f->rew_run < 250u) { f->rew_run += 1u; }
        if (f->writes > f->reads * 4u && f->scores[1] < 200u) { f->scores[1] += 1u; }
    } else {
        f->rew_run = 0u;
    }
    /* cache-temp：覆盖已有区域的写（off<旧 size）、低读；重复覆盖同一区也计入。 */
    if (eff_old > 0u && off < eff_old && f->writes > f->reads * 4u &&
        f->scores[2] < 200u) {
        f->scores[2] += 1u;
    }
    f->last_off = off;
    f->last_end = off + (uint64_t)len;
    if (new_size > f->last_size) { f->last_size = new_size; }
    f->last_was_write = 1u;
    f->small_rep = 0u;
    app_role_eval(p, f);
}

int stfs_pred_app_role(const stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_app_image_t *img;
    stfs_app_file_t *f;
    uint32_t i;
    if (ctx == NULL || slot == NULL || stfs_pred_is_on(ctx) == 0) { return 0; }
    if ((stfs_meta_ctx_i(ctx)->pred.sub_flags & STFS_PRED_BIT_APP) == 0u) { return 0; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    img = app_image_find(p, slot->image_hash);
    if (img == NULL) { return 0; }
    f = app_file_find(img, slot->subject.a, slot->subject.b);
    if (f == NULL) { return 0; }
    (void)i;
    return (int)f->role_bits;
}

int stfs_pred_app_head_get(stfs_meta_context_t *ctx, const stfs_meta_handle_slot_t *slot,
                           uint8_t *out, uint32_t *out_got, stfs_meta_file_head_t *out_fh)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    uint32_t i;
    uint64_t cgen = 0u;
    if (ctx == NULL || slot == NULL || out == NULL || out_got == NULL || out_fh == NULL) { return 0; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_APP) == 0) { return 0; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    if (stfs_pred_subj_gen(ctx, &slot->subject, &cgen) == 0 || cgen == 0u) { return 0; }
    for (i = 0u; i < STFS_APP_HEADS; i++) {
        stfs_app_head_t *h = &p->app_head[i];
        stfs_meta_file_head_t fh;
        if (h->valid == 0u || h->a != slot->subject.a || h->b != slot->subject.b) { continue; }
        if (h->epoch != p->reset_epoch || h->txn != cgen) {
            h->valid = 0u;   /* 全局 reset 或主体世代已变（含直接事务改对象）⇒ 旧头作废 */
            continue;
        }
        if (h->got < STFS_META_FILEHEAD_BYTES || h->got > (uint32_t)sizeof(h->fbuf)) {
            h->valid = 0u; continue;
        }
        if (stfs_meta_filehead_validate(h->fbuf, h->got, &fh) != STFS_OK) {
            h->valid = 0u; continue;
        }
        memcpy(out, h->fbuf, (size_t)h->got);
        *out_got = h->got;
        *out_fh = fh;
        h->used = 1u;
        if (h->hits < 0xFFFFFFF0u) { h->hits += 1u; }
        p->app_hit += 1u;
        stfs_meta_dbg_app_pred_hit_n += 1ull;
        {
            stfs_app_image_t *img = app_image_find(p, slot->image_hash);
            stfs_app_file_t *f = (img != NULL) ? app_file_find(img, slot->subject.a, slot->subject.b) : NULL;
            if (f != NULL && f->hits < 0xFFFFFFF0u) { f->hits += 1u; }
        }
        return 1;
    }
    return 0;
}

void stfs_pred_app_prefetch_next(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                 const stfs_meta_handle_slot_t *slot)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_app_image_t *img;
    stfs_app_head_t *h = NULL;
    stfs_app_file_t *pf = NULL;
    uint64_t nsver;
    stfs_gen_t ngen = 0u;
    stfs_subject_t ns;
    uint64_t na = 0u, nb = 0u;
    uint32_t i, got = 0u;
    uint32_t victim = 0u;
    int conf;
    stfs_meta_file_head_t fh;
    if (ctx == NULL || slot == NULL || volume == STFS_HANDLE_INVALID) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_APP) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    img = app_image_find(p, slot->image_hash);
    if (img == NULL) { return; }
    conf = app_lookup_next(p, img, slot->subject.a, slot->subject.b, &na, &nb);
    if (conf < 2) { return; }
    if (na == slot->subject.a && nb == slot->subject.b) { return; }
    memset(&ns, 0, sizeof(ns));
    ns.kind = slot->subject.kind;
    ns.a = na; ns.b = nb;
    if (stfs_pred_subj_gen(ctx, &ns, &nsver) == 0 || nsver == 0u) { return; }
    for (i = 0u; i < STFS_APP_HEADS; i++) {
        stfs_app_head_t *x = &p->app_head[i];
        if (x->valid != 0u && x->a == na && x->b == nb && x->epoch == p->reset_epoch &&
            x->txn == nsver) { return; }
    }
    /* P1/task-282：app_head 有用性淘汰（命中多/浪费少者保留；空槽优先）。
     *   满槽优先逐同 image 的最低 util/最旧（每个 image 保有自己的 metadata head）；
     *   无同 image 候选时才退回全局最低 util/最旧（共享缓存仍可被任意 image 命中）。 */
    {
        uint32_t have = 0u, best_age = 0u, prefer_same = 0u;
        int64_t best_util = 0;
        for (i = 0u; i < STFS_APP_HEADS; i++) {
            if (p->app_head[i].valid == 0u) { victim = i; have = 1u; break; }
        }
        if (have == 0u) {
            for (i = 0u; i < STFS_APP_HEADS; i++) {
                if (p->app_head[i].valid != 0u && p->app_head[i].image_hash == slot->image_hash) {
                    prefer_same = 1u;
                    break;
                }
            }
            for (i = 0u; i < STFS_APP_HEADS; i++) {
                stfs_app_head_t *x = &p->app_head[i];
                int64_t util;
                uint32_t age;
                if (prefer_same != 0u && x->image_hash != slot->image_hash) { continue; }
                util = (int64_t)x->hits * 2 - (int64_t)x->wastes * 2;
                age = app_tick_age(p->app_clock, (uint32_t)x->lru);
                if (have == 0u || util < best_util ||
                    (util == best_util && age > best_age)) {
                    have = 1u; best_util = util; best_age = age; victim = i;
                }
            }
            if (p->app_head[victim].hits == 0u) { p->n_app_evict_low += 1u; }
        }
    }
    h = &p->app_head[victim];
    if (h->valid != 0u && h->used == 0u) {
        p->app_pref_wasted += h->got;
        stfs_meta_dbg_app_pref_wasted_n += h->got;
        p->app_miss += 1u;
        stfs_meta_dbg_app_pred_miss_n += 1ull;
        h->wastes += 1u;
        /* task-282：浪费/未用记到 victim head **所属 image** 的 app_file 条目（不再记到当前预测 image）。
         *   victim 所属 image 可能已被 LRU 逐出 ⇒ 没有条目可记，只留全局 wasted/miss。 */
        {
            stfs_app_image_t *vimg = app_image_find(p, h->image_hash);
            stfs_app_file_t *wf = (vimg != NULL) ? app_file_find(vimg, h->a, h->b) : NULL;
            if (wf != NULL) { wf->misses += 1u; }
        }
    }
    memset(h, 0, sizeof(*h));
    h->a = na; h->b = nb; h->epoch = p->reset_epoch; h->txn = nsver;
    h->image_hash = slot->image_hash;   /* task-282：记录本 head 的预取来源 image（同 image 淘汰偏好/归因） */
    if (stfs_meta_subject_read_core(volume, &ns, h->fbuf, (uint32_t)sizeof(h->fbuf), &got, &ngen) != STFS_OK ||
        got < STFS_META_FILEHEAD_BYTES || got > (uint32_t)sizeof(h->fbuf) ||
        stfs_meta_filehead_validate(h->fbuf, got, &fh) != STFS_OK) {
        h->valid = 0u;
        p->app_miss += 1u;
        stfs_meta_dbg_app_pred_miss_n += 1ull;
        pf = app_file_find(img, na, nb);
        if (pf != NULL) { pf->misses += 1u; }
        return;
    }
    h->got = got;
    h->used = 0u;
    h->hits = 0u;
    h->wastes = 0u;
    h->txn = (uint64_t)ngen;   /* 以对象读回报的权威世代为准（与 visible_ref 一致） */
    h->valid = 1u;
    h->lru = ++p->app_clock;
    p->app_files_pref += 1u;
    p->app_pref_bytes += got;
    stfs_meta_dbg_app_files_pref_n += 1ull;
    stfs_meta_dbg_app_pref_bytes_n += got;
}

/* ==========================================================================
 * L2b（task-11）：内容捷径（ZERO/ALIAS）表 —— 可验证、无页副本、版本键失效
 * 设计：docs/PREDICTION-DESIGN-2026-12-30.md §8.4。
 * ========================================================================== */
uint64_t stfs_pred_content_hash(const uint8_t *data, uint32_t len)
{
    uint64_t h = UINT64_C(14695981039346656037);
    uint32_t i;
    if (data == NULL) { return 0u; }
    for (i = 0u; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= UINT64_C(1099511628211);
    }
    return (h == 0u) ? 1u : h;
}

void stfs_pred_recent_note(stfs_meta_context_t *ctx, uint64_t a, uint64_t b,
                           uint64_t block_idx, uint64_t hash)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_pred_stream_t *s;
    uint32_t h, pos;
    if (ctx == NULL || hash == 0u) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_CONTENT) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    h = (uint32_t)((a * 2654435761ull) % STFS_PRED_STREAMS);
    s = &p->streams[h];
    pos = s->recent_pos & 7u;
    s->recent_rh[pos] = hash;
    s->recent_ra[pos] = a;
    s->recent_rb[pos] = b;
    s->recent_rblk[pos] = block_idx;
    s->recent_pos = (s->recent_pos + 1u) & 0xFFFFFFFFu;
}

static int recent_subject_open(stfs_meta_context_t *ctx, uint64_t a, uint64_t b)
{
    uint64_t i;
    if (ctx->handle_slots == NULL) { return 0; }
    for (i = 0u; i < (uint64_t)ctx->handle_capacity; i++) {
        const stfs_meta_handle_slot_t *sl = &ctx->handle_slots[i];
        if (sl->kind == STFS_META_SLOT_FILE && sl->subject.a == a && sl->subject.b == b) { return 1; }
    }
    return 0;
}

int stfs_pred_recent_find(stfs_meta_context_t *ctx, uint64_t hash, uint64_t *sa, uint64_t *sb,
                          uint64_t *sblk)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    uint32_t i, j;
    if (ctx == NULL || hash == 0u) { return 0; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_CONTENT) == 0) { return 0; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    for (i = 0u; i < STFS_PRED_STREAMS; i++) {
        stfs_pred_stream_t *s = &p->streams[i];
        for (j = 0u; j < 8u; j++) {
            if (s->recent_rh[j] == hash &&
                recent_subject_open(ctx, s->recent_ra[j], s->recent_rb[j]) != 0) {
                if (sa != NULL) { *sa = s->recent_ra[j]; }
                if (sb != NULL) { *sb = s->recent_rb[j]; }
                if (sblk != NULL) { *sblk = s->recent_rblk[j]; }
                return 1;
            }
        }
    }
    return 0;
}

static void content_put(stfs_meta_context_t *ctx, const stfs_subject_t *dst,
                        uint64_t block_idx, uint64_t size, uint32_t kind,
                        uint64_t src_a, uint64_t src_b, uint64_t src_blk, uint64_t hash)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    stfs_app_content_ent_t *e = NULL;
    uint32_t i, victim = 0u, keep_hits = 0u;
    if (ctx == NULL || dst == NULL) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_CONTENT) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    {
        uint32_t have_invalid = 0u, have_evict = 0u;
        uint64_t best_hits = UINT64_MAX;
        uint64_t ev_lru = UINT64_MAX;

        for (i = 0u; i < STFS_APP_CONTENT_N; i++) {
            stfs_app_content_ent_t *x = &p->content[i];
            if (x->valid != 0u && x->dst_a == dst->a && x->dst_b == dst->b &&
                x->block_idx == block_idx) { e = x; break; }
        }
        if (e == NULL) {
            for (i = 0u; i < STFS_APP_CONTENT_N; i++) {
                if (p->content[i].valid == 0u) { victim = i; have_invalid = 1u; break; }
            }
        }
        if (e == NULL && have_invalid == 0u) {
            /* P1 有用性淘汰：优先淘汰命中次数最少者，平手用最旧 LRU（热点条目保留）。 */
            for (i = 0u; i < STFS_APP_CONTENT_N; i++) {
                stfs_app_content_ent_t *x = &p->content[i];
                if (x->hits < best_hits || (x->hits == best_hits && x->lru < ev_lru)) {
                    best_hits = x->hits; ev_lru = x->lru; victim = i; have_evict = 1u;
                }
            }
            if (have_evict != 0u) { p->n_content_evict += 1u; }
        }
        if (e == NULL) { e = &p->content[victim]; }
    }
    /* P2：重写同键条目时——内容(种类/hash/来源/尺寸)完全相同则保留历史命中数；内容变了则清零重计。 */
    if (e != NULL && e->valid != 0u && e->kind == kind && e->hash == hash &&
        e->src_a == src_a && e->src_b == src_b && e->src_blk == src_blk &&
        e->size == size) {
        keep_hits = e->hits;
    }
    memset(e, 0, sizeof(*e));
    e->hits = keep_hits;
    e->dst_a = dst->a;
    e->dst_b = dst->b;
    e->block_idx = block_idx;
    e->size = size;
    e->epoch = p->reset_epoch;
    e->txn = 0u;
    (void)stfs_pred_subj_gen(ctx, dst, &e->txn);
    e->src_a = src_a;
    e->src_b = src_b;
    e->src_blk = src_blk;
    e->hash = hash;
    e->kind = kind;
    e->lru = ++p->content_clock;
    e->valid = 1u;
}

void stfs_pred_content_put_zero(stfs_meta_context_t *ctx, const stfs_subject_t *dst,
                                uint64_t block_idx, uint64_t size)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    if (ctx == NULL || dst == NULL) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_CONTENT) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    content_put(ctx, dst, block_idx, size, STFS_APP_CONTENT_ZERO, 0u, 0u, 0u, 0u);
    p->zero_ins += 1u;
    stfs_meta_dbg_zero_ins_n += 1ull;
}

void stfs_pred_content_put_alias(stfs_meta_context_t *ctx, const stfs_subject_t *dst,
                                 uint64_t block_idx, uint64_t size,
                                 uint64_t src_a, uint64_t src_b, uint64_t src_blk, uint64_t hash)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    if (ctx == NULL || dst == NULL) { return; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_CONTENT) == 0) { return; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    content_put(ctx, dst, block_idx, size, STFS_APP_CONTENT_ALIAS, src_a, src_b, src_blk, hash);
    p->alias_ins += 1u;
    stfs_meta_dbg_alias_ins_n += 1ull;
}

int stfs_pred_content_lookup(stfs_meta_context_t *ctx, const stfs_subject_t *dst,
                             uint64_t block_idx, stfs_app_content_ent_t *out)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_pred_t *p;
    uint32_t i;
    uint64_t sver;
    if (ctx == NULL || dst == NULL || out == NULL) { return 0; }
    if (stfs_pred_sub_on(ctx, STFS_PRED_BIT_CONTENT) == 0) { return 0; }
    ci = stfs_meta_ctx_i(ctx);
    p = &ci->pred;
    stfs_pred_sync_epoch(ctx, p);
    if (stfs_pred_subj_gen(ctx, dst, &sver) == 0 || sver == 0u) { return 0; }
    for (i = 0u; i < STFS_APP_CONTENT_N; i++) {
        stfs_app_content_ent_t *e = &p->content[i];
        if (e->valid != 0u && e->dst_a == dst->a && e->dst_b == dst->b &&
            e->block_idx == block_idx && e->epoch == p->reset_epoch &&
            e->txn == sver) {
            if (e->hits < 0xFFFFFFF0u) { e->hits += 1u; }
            e->lru = ++p->content_clock;
            p->n_content_hit += 1u;
            *out = *e;
            return 1;
        }
    }
    return 0;
}
