/*
 * test_lease_hint.c — 40 · v1.30.0 `lease_owner_hint` 三例（2026-12-16）
 *
 * 钉住三件事（缺一不可）：
 *   ① hint=0 ⇒ 旧行为：租约仍按 uuid^(now^txn) 派生 ⇒ 租约被占用时第二个实例 **ALREADY_MOUNTED**；
 *   ② 同 hint 二次 open ⇒ 认得出盘上租约是自己 ⇒ **成功**（不再被自己挡住）；
 *   ③ 不同 hint ⇒ owner 不同 ⇒ 仍 **ALREADY_MOUNTED**（不许放宽）。
 *
 * 独立可执行（不动 test_main.c 的 main）：由 build.py 的附加阶段用
 * `_CAPACITY_TEST_SOURCE = "test/test_lease_hint.c"` 临时替换后单独编译运行。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "meta.h"
#include "meta_internal.h"
#include "stfs_meta_layout.h"
#include "storage.h"
#include "safepath.h"
#include "test_device.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LV_CLUSTER_SIZE 4096u
#define LV_SECTORS      ((uint64_t)256u * 1024u * 1024u / 512u)
#define LV_STAGE_BYTES  STFS_META_STAGE_BYTES(LV_CLUSTER_SIZE - 8u)
#define LV_SCRATCH_BYTES STFS_META_OBJ_SCRATCH_BYTES(LV_CLUSTER_SIZE - 8u)
#define LV_BMP_SLOTS    8u

typedef struct lv_alloc {
    stfs_cluster_t next;
    stfs_cluster_t limit;
    uint64_t used_bytes;
} lv_alloc_t;

typedef struct lv_vol {
    tdev_t dev;
    uint8_t *image;                 /* 共享镜像（由 lv_share 传入，不释放） */
    uint8_t *stage;
    uint8_t *scratch;
    uint8_t *st_scratch;
    uint8_t *bmp;
    lv_alloc_t alloc;
    stfs_meta_context_t mctx;
    int open;
} lv_vol_t;

static int g_checks = 0;
static int g_fails = 0;

#define LV_CHECK(cond, msg)                                                    \
    do {                                                                       \
        g_checks += 1;                                                         \
        if (!(cond)) { printf("  FAIL line %d: %s\n", __LINE__, (msg)); g_fails += 1; } \
    } while (0)

static stfs_status_t lv_alloc_clusters(void *cookie, uint32_t count, uint32_t purpose,
                                        stfs_cluster_t *out_cluster)
{
    lv_alloc_t *a = (lv_alloc_t *)cookie;
    (void)purpose;
    if (count == 0u || (uint64_t)a->next + count > a->limit) { return STFS_ERR_NO_SPACE; }
    *out_cluster = a->next;
    a->next = (stfs_cluster_t)(a->next + count);
    a->used_bytes += (uint64_t)count * LV_CLUSTER_SIZE;
    return STFS_OK;
}

static stfs_status_t lv_free_clusters(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    (void)cookie; (void)cluster; (void)count;
    return STFS_OK;   /* 只 bump：与 test_capacity.c 同一个替身口径 */
}

static stfs_status_t lv_space_used(void *cookie, uint64_t *out_used, uint64_t *out_emergency)
{
    lv_alloc_t *a = (lv_alloc_t *)cookie;
    *out_used = a->used_bytes;
    *out_emergency = 0u;
    return STFS_OK;
}

static int64_t lv_now_ns(void *cookie)
{
    (void)cookie;
    return 1700000000000000000LL;   /* 固定时钟：让 hint=0 的旧派生可复现 */
}

static int lv_share(lv_vol_t *v, uint8_t *image)
{
    memset(v, 0, sizeof(*v));
    v->image = image;
    v->stage = (uint8_t *)malloc(LV_STAGE_BYTES);
    v->scratch = (uint8_t *)malloc(LV_SCRATCH_BYTES);
    v->st_scratch = (uint8_t *)malloc(LV_CLUSTER_SIZE);
    v->bmp = (uint8_t *)malloc(LV_BMP_SLOTS * 1024u);
    if (v->stage == NULL || v->scratch == NULL || v->st_scratch == NULL || v->bmp == NULL) { return 0; }
    tdev_init(&v->dev, v->image, LV_SECTORS);
    return 1;
}

static void lv_free(lv_vol_t *v)
{
    tdev_release(&v->dev);
    free(v->stage); free(v->scratch); free(v->st_scratch); free(v->bmp);
    memset(v, 0, sizeof(*v));
}

static void lv_bind(lv_vol_t *v)
{
    stfs_safepath_v1_t sp;

    memset(&v->mctx, 0, sizeof(v->mctx));
    v->mctx.struct_size = (uint32_t)sizeof(v->mctx);
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    (void)stfs_sp_get_safepath_v1(&sp);
    v->mctx.safepath = sp;
    v->mctx.storage.safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    v->mctx.storage.safe.device = (stfs_handle_t)(uintptr_t)&v->dev;
    v->mctx.storage.safe.cluster_size = LV_CLUSTER_SIZE;
    v->mctx.storage.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    v->mctx.storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    v->mctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->mctx.storage.cluster_scratch = v->st_scratch;
    v->mctx.storage.cluster_scratch_bytes = LV_CLUSTER_SIZE;
    v->mctx.storage.cache_memory = v->bmp;
    v->mctx.storage.cache_slots = LV_BMP_SLOTS;
    v->mctx.storage.cache_bytes =
        (uint32_t)((uint64_t)LV_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->mctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->mctx.storage.geometry.cluster_size = LV_CLUSTER_SIZE;
    v->mctx.stage_memory = v->stage;
    v->mctx.stage_bytes = LV_STAGE_BYTES;
    v->mctx.obj_scratch = v->scratch;
    v->mctx.obj_scratch_bytes = LV_SCRATCH_BYTES;
    v->mctx.host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    v->mctx.host.cookie = &v->alloc;
    v->mctx.host.alloc_clusters = lv_alloc_clusters;
    v->mctx.host.free_clusters = lv_free_clusters;
    v->mctx.host.now_ns = lv_now_ns;
    v->mctx.host.space_used = lv_space_used;
}

static void lv_alloc_bounds(lv_vol_t *v)
{
    stfs_st_geometry_t geo;
    uint64_t clusters = 0u;
    uint32_t i;

    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    if (stfs_st_geometry_default(LV_SECTORS, LV_CLUSTER_SIZE, &geo) != STFS_OK) { v->alloc.limit = 1u; return; }
    for (i = 0u; i < geo.segment_count; i++) {
        clusters += geo.segments[i].sectors / (LV_CLUSTER_SIZE / 512u);
    }
    v->alloc.next = 1u;
    v->alloc.limit = (stfs_cluster_t)clusters;
}

static stfs_status_t lv_open(lv_vol_t *v, uint32_t meta_flags, uint64_t hint)
{
    stfs_volume_open_options_t opts;
    stfs_volume_info_t info;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_status_t rc;

    v->mctx.flags = meta_flags;
    v->mctx.storage.flags = 0u;
    if (v->alloc.limit == 0u) { lv_alloc_bounds(v); }
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "lease-hint-test";
    opts.flags = 0u;                       /* 可写挂载 */
    opts.cluster_size = LV_CLUSTER_SIZE;
    opts.lease_owner_hint = hint;          /* ★v1.30.0 */
    memset(&info, 0, sizeof(info));
    rc = stfs_meta_volume_open(&v->mctx, &opts, &vol, &info);
    if (rc == STFS_OK) { v->open = 1; }
    return rc;
}

static void lv_close(lv_vol_t *v)
{
    if (v->open != 0) {
        (void)stfs_meta_volume_close((stfs_handle_t)(uintptr_t)&v->mctx);
        v->open = 0;
    }
}

int main(void)
{
    uint8_t *image = (uint8_t *)calloc((size_t)LV_SECTORS, 512u);
    lv_vol_t a, b, c;
    stfs_meta_format_request_t req;
    stfs_status_t rc;
    uint32_t i;

    if (image == NULL) { printf("alloc failed\n"); return 2; }

    /* 用第一个实例把卷格式化出来（带 INIT_TABLES 的可写挂载）。 */
    lv_share(&a, image);
    lv_bind(&a);
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.cluster_size = LV_CLUSTER_SIZE;
    req.root_log_cluster = 40u;
    req.checkpoint_cluster = 41u;
    req.crossfile_start_cluster = 100u;
    req.crossfile_clusters = 64u;
    for (i = 0u; i < 16u; i++) { req.uuid[i] = (uint8_t)(0x40u + i); req.fs_type_guid[i] = (uint8_t)(0xC0u + i); }
    memcpy(req.label, "LEASEHINT", sizeof("LEASEHINT"));
    rc = stfs_meta_ledger_format(&a.mctx, &req, NULL);
    LV_CHECK(rc == STFS_OK, "格式化成功");
    rc = lv_open(&a, STFS_META_OPEN_INIT_TABLES, 0x1111222233334444ull);
    LV_CHECK(rc == STFS_OK, "① 首开（hint=H）成功并持有租约");

    /* ① hint=0（旧调用方）：租约已被 H 持有 ⇒ 仍必须 ALREADY_MOUNTED（旧行为不变）。 */
    lv_share(&b, image);
    lv_bind(&b);
    b.alloc = a.alloc;
    rc = lv_open(&b, 0u, 0ull);
    LV_CHECK(rc == STFS_ERR_ALREADY_MOUNTED, "① hint=0 旧调用方仍被 ALREADY_MOUNTED 挡住（旧 salt 路径未放宽）");
    lv_close(&b);
    lv_free(&b);

    /* ③ 不同 hint：owner 不同 ⇒ 仍互斥（必须在 A 仍持有租约时测）。 */
    lv_share(&c, image);
    lv_bind(&c);
    c.alloc = a.alloc;
    rc = lv_open(&c, 0u, 0x9999888877776666ull);
    LV_CHECK(rc == STFS_ERR_ALREADY_MOUNTED, "③ 不同 hint 仍 ALREADY_MOUNTED（不许放宽）");
    lv_close(&c);
    lv_free(&c);

    /* ② 同 hint：认出盘上租约是自己的 ⇒ 必须成功（A 仍持有租约）。 */
    lv_share(&b, image);
    lv_bind(&b);
    b.alloc = a.alloc;
    rc = lv_open(&b, 0u, 0x1111222233334444ull);
    LV_CHECK(rc == STFS_OK, "② 同 hint 二次 open 成功（自识别）");
    LV_CHECK(b.open == 1, "② 第二个实例确实进入打开态");
    lv_close(&b);
    lv_free(&b);

    lv_close(&a);
    lv_free(&a);
    free(image);

    printf("lease-hint: %d 检查 / %d 失败\n", g_checks, g_fails);
    return (g_fails == 0) ? 0 : 1;
}
