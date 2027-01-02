/*
 * test_used_bitmap_channel.c — 包 05 · task-232：已用簇位图快照**写开关通道**
 * ============================================================================
 * 缺口（task-226 收口第 2 条）：40 的写开关 `stfs_meta_used_bitmap_set` 默认 0、没有任何
 * 产品路径调用者 ⇒ 驱动挂载**不写**快照、快路径每次回落慢路径（= 改前行为）。本文件钉
 * 「驱动 Parameters\UsedBitmapSnap → d->ktbl.used_bitmap_set（内核子表 ㉓，task-239 起重活）→ 40 的全局位」
 * 这一条通道，以及开关两端的行为：
 *   ① 通道本身：默认原值 0；`used_bitmap_set(1)` ⇒ 原值 0（真置位）；`set(0)` ⇒ 原值 1（真清位）。
 *   ② 默认关（改前行为）：挂 → 关 → 重挂 ⇒ `ctx->ledger.used_bitmap_cluster == 0`、
 *      `used_bitmap_clusters == 0`；产品读路径 `api->alloc_walk` 的令牌**不呈相位 6**（无快照回调慢路径）。
 *   ③ 开（通道 set(1)）：挂 → 造一笔提交（让已用集有保留区之外的段）→ 关 → 重挂 ⇒ 总账尾追加
 *      指针非 0、簇数 ∈ [1,128]；产品读路径 `api->alloc_walk` 第一页令牌**相位 6**；
 *      占用集与 40 慢路径（`stfs_meta_alloc_walk_ex`，对象图全表）**逐簇一致**；
 *      设备读次数：快路径 < 慢路径（同卷同占用集）。
 *   ④ 关回去（set(0)）⇒ 新卷挂 → 关 → 重挂：指针又为 0（开关关回去 = 不再写）。
 *
 * 诚实边界：本文件真挂载（verify/fixtures/stfs_mountable.c 的可挂载卷）并走 05 的公开面
 * `api->volume_open/volume_close/alloc_walk/dir_create` = 产品路径同一个 ea_*；驱动侧键与调用点见
 * windows-driver/stfs_win.c 的 `Parameters\UsedBitmapSnap`。
 *
 * 不带 main：由 test/test_assembly.c 的 main 调用（框架硬约定）。
 * ============================================================================ */
#include "stfs_api_assembly.h"
#include "stfs_mountable.h"
#include "meta.h"
#include <stdio.h>
#include <string.h>
#include <stddef.h>

static int ub_checks;
static int ub_fails;

#define UB_CHECK(cond, what)                                               \
    do {                                                                   \
        ub_checks++;                                                       \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));        \
            ub_fails++;                                                    \
        }                                                                  \
    } while (0)

static union {
    stfs_meta_context_t align8;
    uint8_t             raw[4u << 20];
} ub_ctx;

/* 05 的 host_alloc 通道（同 test_refcount_channel.c）：40 的建表/提交/快照写点都走这里。 */
static stfs_status_t ub_ha_alloc(void *cookie, uint32_t count, uint32_t purpose,
                                 stfs_cluster_t *out_cluster)
{
    stfs_mnt_t *m = (stfs_mnt_t *)cookie;

    (void)purpose;
    if (m == NULL || out_cluster == NULL || count == 0u) { return STFS_ERR_INVALID_ARG; }
    if (m->alloc_next + (uint64_t)count > m->alloc_limit) { return STFS_ERR_NO_SPACE; }
    *out_cluster = (stfs_cluster_t)m->alloc_next;
    m->alloc_next += (uint64_t)count;
    return STFS_OK;
}

static stfs_status_t ub_ha_free(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    stfs_mnt_t *m = (stfs_mnt_t *)cookie;

    (void)cluster;
    if (m == NULL || count == 0u) { return STFS_ERR_INVALID_ARG; }
    m->free_calls += 1u;
    return STFS_OK;
}

static int64_t ub_ha_now(void *cookie)
{
    static int64_t tick = 1700000000000000000LL;

    (void)cookie;
    tick += 1000000LL;
    return tick;
}

static stfs_host_alloc_fns_t ub_hf;

static void ub_bounds(stfs_mnt_t *m)
{
    stfs_st_geometry_t geo;
    uint64_t clusters = 0u;
    uint64_t per_cluster = (uint64_t)(m->cluster_size / 512u);
    uint32_t i;

    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    if (per_cluster == 0u ||
        stfs_st_geometry_default(m->sectors, m->cluster_size, &geo) != STFS_OK) {
        m->alloc_next = 1u;
        m->alloc_limit = 1u;
        return;
    }
    for (i = 0u; i < geo.segment_count; ++i) {
        clusters += (uint64_t)geo.segments[i].sectors / per_cluster;
    }
    m->alloc_next = 1u;
    m->alloc_limit = clusters;
}

static stfs_meta_handle_slot_t ub_slots[8];

/* 造一个合法文件（走 API 产品路径：file_open CREATE）——慢路径会为每条 FILE 行读回对象，
 * 于是「快 vs 慢」的设备读次数可观测（只有目录行的话慢路径几乎不读盘）。 */
static stfs_status_t ub_make_file(const stfs_api_v1_t *api, stfs_handle_t vol, const char *name)
{
    stfs_file_open_options_t lo;
    stfs_file_attrs_t lat;
    stfs_handle_t fh = STFS_HANDLE_INVALID;
    stfs_status_t rc;

    (void)memset(&lo, 0, sizeof(lo));
    (void)memset(&lat, 0, sizeof(lat));
    lo.struct_size = (uint32_t)sizeof(lo);
    lo.dir = vol;
    lo.component = name;
    lo.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
    lo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    rc = api->file_open(vol, &lo, &fh, &lat, NULL);
    if (rc == STFS_OK && fh != STFS_HANDLE_INVALID) {
        (void)api->file_close(fh);
    }
    return rc;
}

/* 经 05 的公开面开卷：fresh=1 = 重新格式化 + 建表；fresh=0 = 在原卷上重挂（产品里驱动重挂的形状）。 */
static stfs_status_t ub_open05(const stfs_api_v1_t *api, stfs_mnt_t *m, int fresh,
                               stfs_handle_t *out_vol)
{
    stfs_volume_open_options_t vo;
    stfs_volume_info_t vi;
    stfs_volume_meta_mem_t mm;
    stfs_handle_t vh = STFS_HANDLE_INVALID;
    stfs_status_t rc;

    if (fresh != 0) {
        (void)stfs_mnt_unmount(m);
        rc = stfs_mnt_format(m, "ubchan", 40u, 41u);
        if (rc != STFS_OK) {
            *out_vol = STFS_HANDLE_INVALID;
            return rc;
        }
        ub_bounds(m);
    }
    (void)memset(&vo, 0, sizeof(vo));
    (void)memset(&vi, 0, sizeof(vi));
    (void)memset(&mm, 0, sizeof(mm));
    mm.struct_size = (uint32_t)sizeof(mm);
    mm.stage = m->stage;
    mm.stage_bytes = m->stage_bytes;
    mm.obj_scratch = m->obj_scratch;
    mm.obj_scratch_bytes = m->obj_scratch_bytes;
    vo.struct_size = (uint32_t)sizeof(vo);
    vo.device = "ubchan";
    vo.flags = (fresh != 0) ? (uint64_t)STFS_MOUNT_INIT_TABLES : 0ull;
    vo.cluster_size = m->cluster_size;
    vo.meta_mem = &mm;
    (void)memset(&ub_hf, 0, sizeof(ub_hf));
    ub_hf.struct_size = (uint32_t)sizeof(ub_hf);
    ub_hf.cookie = (void *)m;
    ub_hf.alloc_clusters = ub_ha_alloc;
    ub_hf.free_clusters = ub_ha_free;
    ub_hf.now_ns = ub_ha_now;
    vo.host_alloc = &ub_hf;
    vo.ctx_storage = (void *)ub_ctx.raw;
    vo.ctx_size = (uint32_t)sizeof(ub_ctx.raw);
    rc = api->volume_open(&vo, &vh, &vi);
    if (rc == STFS_OK) {
        /* 句柄槽表（file_open CREATE 要它；驱动也是挂载后装槽，见 05 的 slots_attach 通道）。 */
        (void)memset(ub_slots, 0, sizeof(ub_slots));
        stfs_meta_slots_attach((stfs_meta_context_t *)(void *)ub_ctx.raw, ub_slots, 8u);
    }
    *out_vol = vh;
    return rc;
}

typedef struct ub_sink {
    uint8_t *bits;
    uint32_t cap_bytes;
    uint32_t over;
} ub_sink_t;

static void ub_mark(ub_sink_t *s, uint64_t first, uint64_t count)
{
    uint64_t c;

    for (c = 0u; c < count; c++) {
        uint64_t idx = first + c;
        if ((idx >> 3) >= (uint64_t)s->cap_bytes) {
            s->over = 1u;
            continue;
        }
        s->bits[idx >> 3] = (uint8_t)(s->bits[idx >> 3] | (uint8_t)(1u << (idx & 7u)));
    }
}

static stfs_status_t ub_slow_cb(void *cookie, stfs_cluster_t first, uint32_t count,
                                const stfs_meta_used_extent_owner_t *owner)
{
    (void)owner;
    ub_mark((ub_sink_t *)cookie, (uint64_t)first, (uint64_t)count);
    return STFS_OK;
}

/* 走 05 的产品读路径（`api->alloc_walk` → ea_alloc_walk → 40 的 _ex_fast）：填占用位图 +
 * 第一页令牌相位 + 条目数；读设备读次数由调用方前后相减。 */
static stfs_status_t ub_api_fast(const stfs_api_v1_t *api, stfs_handle_t vol, uint8_t *bits,
                                 uint32_t cap_bytes, uint32_t max_entries, uint32_t *out_phase,
                                 uint32_t *out_pages, uint32_t *out_over, uint64_t *out_entries)
{
    ub_sink_t s;
    uint64_t cursor = 0u;
    uint32_t pages = 0u;
    uint64_t nent = 0u;
    stfs_status_t rc = STFS_OK;

    memset(bits, 0, cap_bytes);
    memset(&s, 0, sizeof(s));
    s.bits = bits;
    s.cap_bytes = cap_bytes;
    if (out_phase != NULL) *out_phase = 0xFFu;
    while (pages < 4096u) {
        stfs_alloc_entry_t ent[64];
        stfs_alloc_walk_options_t wo;
        stfs_alloc_walk_result_t wr;
        uint32_t i;

        if (max_entries == 0u || max_entries > 64u) break;
        (void)memset(ent, 0, sizeof(ent));
        (void)memset(&wo, 0, sizeof(wo));
        (void)memset(&wr, 0, sizeof(wr));
        wo.struct_size = (uint32_t)sizeof(wo);
        wo.entry_size = (uint32_t)sizeof(stfs_alloc_entry_t);
        wo.cursor = cursor;
        wo.max_entries = max_entries;
        wo.flags = 0u;
        wo.entries = ent;
        wr.struct_size = (uint32_t)sizeof(wr);
        rc = api->alloc_walk(vol, &wo, &wr);
        if (rc != STFS_OK) break;
        for (i = 0u; i < wr.entry_count && i < max_entries; i++) {
            ub_mark(&s, (uint64_t)ent[i].first_cluster, ent[i].cluster_count);
        }
        nent += (uint64_t)wr.entry_count;
        if (pages == 0u && out_phase != NULL) {
            *out_phase = (wr.next_cursor != 0u)
                             ? (uint32_t)((wr.next_cursor >> 60) & 0xFu)
                             : 0xFFu;
        }
        pages++;
        if (wr.next_cursor == 0u) break;
        cursor = wr.next_cursor;
    }
    if (out_pages != NULL) *out_pages = pages;
    if (out_over != NULL) *out_over = s.over;
    if (out_entries != NULL) *out_entries = nent;
    return rc;
}

/* 40 的慢路径（对象图全表）：只作占用集与设备读的参照。 */
static stfs_status_t ub_slow(const stfs_meta_context_t *ctx, uint8_t *bits, uint32_t cap_bytes,
                             uint32_t *out_over)
{
    ub_sink_t s;
    stfs_meta_used_extent_stats_t st;
    uint64_t next = 0u;
    stfs_status_t rc;

    memset(bits, 0, cap_bytes);
    memset(&s, 0, sizeof(s));
    s.bits = bits;
    s.cap_bytes = cap_bytes;
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    rc = stfs_meta_alloc_walk_ex((stfs_handle_t)(uintptr_t)ctx, 0u, ub_slow_cb, &s, 0u, &st,
                                 &next);
    if (out_over != NULL) *out_over = s.over;
    return rc;
}

static void test_used_bitmap_channel_wiring(void)
{
    UB_CHECK(stfs_ea_main_bytes() <= (uint32_t)sizeof(ub_ctx.raw), "H-16: ub_ctx.raw >= stfs_ea_main_bytes()");
    static uint8_t fast_bits[4096];
    static uint8_t slow_bits[4096];
    const stfs_api_v1_t *api = NULL;
    stfs_mnt_t m;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_meta_context_t *ctx;
    stfs_kernel_v1_t kt;
    uint32_t fi;
    uint32_t phase = 0u, pages = 0u, over = 0u, cc, nb, prev = 0xEEu;
    uint64_t r0, r_fast, r_slow, nent = 0u;
    stfs_status_t rc;

    printf("-- task-232：已用簇位图快照写开关通道（驱动 Parameters → 05 → 40 的位）--\n");
    rc = stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &api);
    UB_CHECK(rc == STFS_OK && api != NULL && api->volume_open != NULL &&
             api->volume_close != NULL && api->alloc_walk != NULL && api->file_open != NULL &&
             api->file_close != NULL,
             "公开面取表成功（volume_open/close/alloc_walk/file_open/file_close 都在）");
    if (api == NULL || api->volume_open == NULL || api->volume_close == NULL ||
        api->alloc_walk == NULL || api->file_open == NULL || api->file_close == NULL) {
        return;
    }
    /* ㉓ task-239：通道走内核子表可选项 `used_bitmap_set`（驱动走的就是同一个 d->ktbl.used_bitmap_set）。 */
    memset(&kt, 0, sizeof(kt));
    kt.struct_size = (uint32_t)sizeof(kt);
    rc = api->kernel(&kt);
    UB_CHECK(rc == STFS_OK && kt.used_bitmap_set != NULL,
             "㉓ 内核子表：used_bitmap_set 已填（05 装配面 → 40 的开关）");
    if (rc != STFS_OK || kt.used_bitmap_set == NULL) { return; }
    /* ① 通道本身：默认 0（原值回报 = 读侧观测面）/ set(1) 真置位 / set(0) 真清位 */
    prev = kt.used_bitmap_set(0u);
    UB_CHECK(prev == 0u, "① 默认 0（set(0) 回报的原值 = 0：读的是 40 的全局位）");
    prev = kt.used_bitmap_set(1u);
    UB_CHECK(prev == 0u, "① set(1)：原值 0（前态是关）");
    prev = kt.used_bitmap_set(0u);
    UB_CHECK(prev == 1u, "① set(0)：原值 1（上一句真把 40 的位置起来了）");

    memset(&m, 0, sizeof(m));
    rc = stfs_mnt_init(&m, STFS_MNT_DEFAULT_SECTORS, STFS_MNT_DEFAULT_CLUSTER,
                       (void *)ub_ctx.raw, (uint32_t)sizeof(ub_ctx.raw));
    UB_CHECK(rc == STFS_OK, "① 夹具初始化");
    if (rc != STFS_OK) { return; }

    /* ② 默认关（改前行为）：挂 → 造提交 → 关 → 重挂 ⇒ 无快照指针；alloc_walk 不呈相位 6 */
    vol = STFS_HANDLE_INVALID;
    rc = ub_open05(api, &m, 1, &vol);
    UB_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID, "② 默认关：新卷挂载成功");
    if (rc != STFS_OK || vol == STFS_HANDLE_INVALID) { return; }
    m.alloc_next = 300u;   /* 让已用集自然分成 ≥2 段（保留区 end≈164 之上再分配） */
    rc = ub_make_file(api, vol, "ub0.bin");
    UB_CHECK(rc == STFS_OK, "② 默认关：造一笔提交（file_open CREATE）");
    rc = api->volume_close(vol);
    UB_CHECK(rc == STFS_OK, "② 默认关：关卷（干净卸载）");
    vol = STFS_HANDLE_INVALID;
    rc = ub_open05(api, &m, 0, &vol);
    UB_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID, "② 默认关：重挂成功");
    if (rc != STFS_OK || vol == STFS_HANDLE_INVALID) { return; }
    ctx = stfs_mnt_ctx(&m);
    UB_CHECK(ctx != NULL && ctx->ledger.used_bitmap_cluster == 0u &&
             ctx->ledger.used_bitmap_clusters == 0u,
             "② 默认关 ⇒ 干净卸载不写快照（总账尾追加指针 = 0，改前行为）");
    cc = (uint32_t)ctx->storage.cluster_count;
    nb = (cc + 7u) / 8u;
    rc = ub_api_fast(api, vol, fast_bits, (uint32_t)sizeof(fast_bits), 64u, &phase, &pages,
                     &over, &nent);
    UB_CHECK(rc == STFS_OK, "② 默认关：api->alloc_walk 走通");
    UB_CHECK(phase != 6u, "② 无快照 ⇒ alloc_walk 回退慢路径（令牌相位不是 6）");
    rc = api->volume_close(vol);
    UB_CHECK(rc == STFS_OK, "② 默认关：关卷（收尾）");
    vol = STFS_HANDLE_INVALID;

    /* ③ 开（通道 set(1)）：挂 → 造提交 → 关（写点）→ 重挂 ⇒ 指针非 0 + 快路径相位 6 + 读数 */
    prev = kt.used_bitmap_set(1u);
    UB_CHECK(prev == 0u, "③ 通道 set(1)（原值 0 ⇒ 真置位）");
    rc = ub_open05(api, &m, 1, &vol);
    UB_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID, "③ 开：新卷挂载成功");
    if (rc != STFS_OK || vol == STFS_HANDLE_INVALID) { return; }
    m.alloc_next = 300u;
    rc = STFS_OK;
    for (fi = 0u; fi < 6u && rc == STFS_OK; fi++) {
        char nm[24];

        (void)snprintf(nm, sizeof(nm), "ub%u.bin", (unsigned)fi);
        rc = ub_make_file(api, vol, nm);
    }
    UB_CHECK(rc == STFS_OK, "③ 开：造 6 个文件（file_open CREATE；慢路径要逐 FILE 行读对象）");
    rc = api->volume_close(vol);
    UB_CHECK(rc == STFS_OK, "③ 开：关卷（干净卸载 = 写点）");
    vol = STFS_HANDLE_INVALID;
    rc = ub_open05(api, &m, 0, &vol);
    UB_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID, "③ 开：重挂成功");
    if (rc != STFS_OK || vol == STFS_HANDLE_INVALID) { return; }
    ctx = stfs_mnt_ctx(&m);
    UB_CHECK(ctx != NULL, "③ 重挂后取 40 上下文");
    if (ctx == NULL) { return; }
    printf("    · 总账尾追加指针：used_bitmap_cluster=%llu clusters=%u（txn=%llu）\n",
           (unsigned long long)ctx->ledger.used_bitmap_cluster,
           (unsigned)ctx->ledger.used_bitmap_clusters,
           (unsigned long long)ctx->ledger.txn_id);
    UB_CHECK(ctx->ledger.used_bitmap_cluster != 0u && ctx->ledger.used_bitmap_clusters >= 1u &&
             ctx->ledger.used_bitmap_clusters <= 128u,
             "③ 开 ⇒ 关卷写了快照对象（尾追加指针 1..128 簇）");
    /* 产品读路径：max_entries=1 分页 ⇒ 第一页令牌相位必须是 6（快照被采信） */
    rc = ub_api_fast(api, vol, fast_bits, (uint32_t)sizeof(fast_bits), 1u, &phase, &pages,
                     &over, &nent);
    UB_CHECK(rc == STFS_OK && pages >= 2u && phase == 6u,
             "③ 产品读路径 api->alloc_walk 走快路径（令牌相位 = 6 且分页 >1 页）");
    /* 读数：同卷同占用集，快 vs 慢的设备读次数；占用集逐簇一致 */
    r0 = (uint64_t)m.fx.read_calls;
    rc = ub_api_fast(api, vol, fast_bits, (uint32_t)sizeof(fast_bits), 64u, &phase, &pages,
                     &over, &nent);
    r_fast = (uint64_t)m.fx.read_calls - r0;
    UB_CHECK(rc == STFS_OK, "③ 快路径（整页）走通");
    UB_CHECK(over == 0u, "③ 快路径占用集未越界");
    r0 = (uint64_t)m.fx.read_calls;
    rc = ub_slow(ctx, slow_bits, (uint32_t)sizeof(slow_bits), &over);
    r_slow = (uint64_t)m.fx.read_calls - r0;
    UB_CHECK(rc == STFS_OK, "③ 慢路径（对象图全表）走通");
    printf("    · 读数：api->alloc_walk（快）= %llu 次设备读；stfs_meta_alloc_walk_ex（慢）= %llu 次\n",
           (unsigned long long)r_fast, (unsigned long long)r_slow);
    UB_CHECK(r_fast < r_slow, "③ 读数：快路径设备读 < 慢路径（同一占用集）");
    UB_CHECK(memcmp(fast_bits, slow_bits, nb) == 0,
             "③ 占用集逐簇一致（api->alloc_walk 快路径 == 40 慢路径全表）");
    rc = api->volume_close(vol);
    UB_CHECK(rc == STFS_OK, "③ 开：关卷（收尾）");
    vol = STFS_HANDLE_INVALID;

    /* ④ 关回去：新卷挂 → 关 → 重挂 ⇒ 指针又为 0（开关关 = 不再写） */
    prev = kt.used_bitmap_set(0u);
    UB_CHECK(prev == 1u, "④ 关回去 set(0)（原值 1 ⇒ 真清位）");
    rc = ub_open05(api, &m, 1, &vol);
    UB_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID, "④ 关回去：新卷挂载成功");
    if (rc == STFS_OK && vol != STFS_HANDLE_INVALID) {
        rc = api->volume_close(vol);
        UB_CHECK(rc == STFS_OK, "④ 关回去：关卷");
        vol = STFS_HANDLE_INVALID;
        rc = ub_open05(api, &m, 0, &vol);
        UB_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID, "④ 关回去：重挂成功");
        ctx = stfs_mnt_ctx(&m);
        UB_CHECK(ctx != NULL && ctx->ledger.used_bitmap_cluster == 0u &&
                 ctx->ledger.used_bitmap_clusters == 0u,
                 "④ 关回去 ⇒ 不再写快照（指针 = 0）");
        if (vol != STFS_HANDLE_INVALID) { (void)api->volume_close(vol); }
    }
    (void)kt.used_bitmap_set(0u);
    stfs_mnt_release(&m);
}

int stfs_run_used_bitmap_channel_tests(int *out_checks, int *out_fails)
{
    ub_checks = 0;
    ub_fails = 0;
    test_used_bitmap_channel_wiring();
    if (out_checks != NULL) { *out_checks = ub_checks; }
    if (out_fails != NULL) { *out_fails = ub_fails; }
    return ub_fails;
}
