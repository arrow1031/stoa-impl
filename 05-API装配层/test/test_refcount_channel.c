/*
 * test_refcount_channel.c — 包 05 · task-208：引用计数表缓冲通道（meta_mem 尾追加）
 * ============================================================================
 * 缺口（task-164 判据核对 §2）：40 的开关入口 `stfs_meta_refcount_attach` 要求调用方给
 * 条目内存（16 B/条目），而契约 `meta_mem` 没有递进来的字段 ⇒ 产品路径上 refcount 恒关、
 * `snapshot_clone(COW)` 恒被拒 -4。本文件钉的是**通道**这一段：
 *   ① `meta_mem.refcount_enable=1` + 有效缓冲 ⇒ `volume_open` 成功且 40 的
 *      `stfs_meta_refcount_enabled(ctx)==1`、表在内存里（live_count>0）、不变量自检 OK；
 *   ② `refcount_enable=0`（默认）⇒ 即使给了缓冲也**不调 attach**（enabled==0，行为逐字不变）；
 *   ③ 旧 struct_size（72，v1.31.2 之前的旧末字段）⇒ 摆在字段偏移上的哨兵 enable=1 **不被读**
 *      ⇒ enabled==0（加性承诺）；
 *   ④ struct_size 停在 refcount_enable 起点（84：覆盖指针/字节数、不覆盖 enable）⇒ 同样不读
 *      半截字段 ⇒ enabled==0；
 *   ⑤ 半给/错尺寸（NULL / bytes=0 / bytes<16 / bytes 非 16 倍数）⇒ INVALID_ARG（不猜意图）；
 *   ⑥ attach 失败（只给 1 条缓冲，装不下对象图）⇒ `volume_open` 如实上浮 BUFFER_TOO_SMALL，
 *      不静默退回「关」；随后一次正常挂载（enable=0）成功（没有半开的卷残留）。
 *
 * 诚实边界：本文件在 05 的测试夹具（verify/fixtures/stfs_mountable.c 的可挂载卷）上真挂载，
 * 走的是 `api->volume_open` = 产品路径同一个 `ea_volume_open`；驱动侧消费者见
 * windows-driver/stfs_win.c 的 `Parameters\Refcount` → `meta_mem` 填装点。
 *
 * 不带 main：由 test/test_assembly.c 的 main 调用（框架硬约定）。
 * ============================================================================ */
#include "stfs_api_assembly.h"
#include "stfs_mountable.h"
#include "meta.h"
#include <stdio.h>
#include <string.h>
#include <stddef.h>

static int rc_checks;
static int rc_fails;

#define RC_CHECK(cond, what)                                               \
    do {                                                                   \
        rc_checks++;                                                       \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));        \
            rc_fails++;                                                    \
        }                                                                  \
    } while (0)

static union {
    stfs_meta_context_t align8;
    uint8_t             raw[4u << 20];
} rc_ctx;

static union {
    uint64_t align8;
    uint8_t  bytes[512u * STFS_REFCOUNT_ENTRY_BYTES];
} rc_entries;

/* 05 的 host_alloc 通道：调用方给回调，05 把它包成 ctx->host；40 的建表/提交走这里。 */
static stfs_status_t rc_ha_alloc(void *cookie, uint32_t count, uint32_t purpose,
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

static stfs_status_t rc_ha_free(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    stfs_mnt_t *m = (stfs_mnt_t *)cookie;

    (void)cluster;
    if (m == NULL || count == 0u) { return STFS_ERR_INVALID_ARG; }
    m->free_calls += 1u;
    return STFS_OK;
}

static int64_t rc_ha_now(void *cookie)
{
    static int64_t tick = 1700000000000000000LL;

    (void)cookie;
    tick += 1000000LL;
    return tick;
}

static stfs_host_alloc_fns_t rc_hf;

static void rc_bounds(stfs_mnt_t *m)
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

/* 重新格式化（mnt_bind 会把 ctx 清零并重填存储/宿主通道）→ 分配器边界 → 走 05 的 volume_open。 */
static stfs_status_t rc_open(const stfs_api_v1_t *api, stfs_mnt_t *m,
                             const stfs_volume_meta_mem_t *mm, stfs_handle_t *out_vol)
{
    stfs_volume_open_options_t vo;
    stfs_volume_info_t vi;
    stfs_handle_t vh = STFS_HANDLE_INVALID;
    stfs_volume_meta_mem_t mm_use;
    stfs_status_t rc;

    (void)stfs_mnt_unmount(m);
    (void)memset(rc_ctx.raw, 0, sizeof(rc_ctx.raw));
    rc = stfs_mnt_format(m, "rchannel", 40u, 41u);
    if (rc != STFS_OK) {
        *out_vol = STFS_HANDLE_INVALID;
        return rc;
    }
    rc_bounds(m);
    m->free_calls = 0u;
    (void)memset(&vo, 0, sizeof(vo));
    (void)memset(&vi, 0, sizeof(vi));
    /* 05 的 meta_mem 是**整组** per-volume 缓冲（stage/obj_scratch/io + 新尾字段）：
     * 本用例聚焦 refcount 尾字段，前置三块用夹具自己的尺寸/内存填上（与产品驱动同一形状）。 */
    if (mm != NULL) {
        mm_use = *mm;
        mm_use.stage = m->stage;
        mm_use.stage_bytes = m->stage_bytes;
        mm_use.obj_scratch = m->obj_scratch;
        mm_use.obj_scratch_bytes = m->obj_scratch_bytes;
    } else {
        (void)memset(&mm_use, 0, sizeof(mm_use));
    }
    vo.struct_size = (uint32_t)sizeof(vo);
    vo.device = "rchannel";
    vo.flags = (uint64_t)STFS_MOUNT_INIT_TABLES;
    vo.cluster_size = m->cluster_size;
    vo.meta_mem = (mm != NULL) ? &mm_use : NULL;
    memset(&rc_hf, 0, sizeof(rc_hf));
    rc_hf.struct_size = (uint32_t)sizeof(rc_hf);
    rc_hf.cookie = (void *)m;
    rc_hf.alloc_clusters = rc_ha_alloc;
    rc_hf.free_clusters = rc_ha_free;
    rc_hf.now_ns = rc_ha_now;
    vo.host_alloc = &rc_hf;
    vo.ctx_storage = (void *)rc_ctx.raw;
    vo.ctx_size = (uint32_t)sizeof(rc_ctx.raw);
    rc = api->volume_open(&vo, &vh, &vi);
    *out_vol = vh;
    return rc;
}

static void test_refcount_channel_wiring(void)
{
    RC_CHECK(stfs_ea_main_bytes() <= (uint32_t)sizeof(rc_ctx.raw), "H-16: rc_ctx.raw >= stfs_ea_main_bytes()");
    const stfs_api_v1_t *api = NULL;
    stfs_mnt_t m;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_meta_context_t *ctx;
    const uint32_t cur = (uint32_t)sizeof(stfs_volume_meta_mem_t);
    const uint32_t old72 =
        (uint32_t)offsetof(stfs_volume_meta_mem_t, refcount_entries);
    const uint32_t off_enable = (uint32_t)offsetof(stfs_volume_meta_mem_t, refcount_enable);
    const uint32_t off_subject_row = (uint32_t)offsetof(stfs_volume_meta_mem_t, subject_row);
    const uint32_t off_subject_bytes = (uint32_t)offsetof(stfs_volume_meta_mem_t, subject_row_bytes);
    const uint32_t off_reserved5 = (uint32_t)offsetof(stfs_volume_meta_mem_t, reserved5);
    uint32_t buf_bytes = (uint32_t)sizeof(rc_entries.bytes);
    stfs_status_t rc;

    printf("-- task-208：引用计数表缓冲通道（meta_mem → 05 → 40 attach） --\n");
    rc = stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &api);
    RC_CHECK(rc == STFS_OK && api != NULL && api->volume_open != NULL,
             "公开面取表（stfs_query_interface）成功");
    if (api == NULL || api->volume_open == NULL) { return; }

    RC_CHECK(cur == 104u, "① meta_mem 当前尺寸 = 104 B（88 + subject_row 指针/字节/对齐）");
    RC_CHECK(old72 == 72u, "① 旧末字段 recycle_grace_seconds 末端 = 72 B");
    RC_CHECK(off_enable == 84u && off_enable + (uint32_t)sizeof(uint32_t) == 88u,
             "① refcount_enable 位于 84..88（旧 88 B 尾部的最后一个 u32）");
    RC_CHECK(off_subject_row == 88u, "① subject_row 紧接旧 88 B 尾部（偏移 88）");
    RC_CHECK(off_subject_bytes == off_subject_row + (uint32_t)sizeof(uint8_t *) && off_subject_bytes == 96u,
             "① subject_row_bytes 紧接 subject_row 指针（offsetof 链式：88+8=96）");
    RC_CHECK(off_reserved5 == off_subject_bytes + (uint32_t)sizeof(uint32_t) && off_reserved5 == 100u &&
             cur == off_reserved5 + (uint32_t)sizeof(uint32_t),
             "① reserved5 紧接 subject_row_bytes 且结构以它收尾（100+4=104）");

    memset(&m, 0, sizeof(m));
    rc = stfs_mnt_init(&m, STFS_MNT_DEFAULT_SECTORS, STFS_MNT_DEFAULT_CLUSTER,
                       (void *)rc_ctx.raw, (uint32_t)sizeof(rc_ctx.raw));
    RC_CHECK(rc == STFS_OK, "夹具初始化");
    if (rc != STFS_OK) { return; }
    memset(rc_entries.bytes, 0, sizeof(rc_entries.bytes));

    /* ---- ① enable=1 + 有效缓冲 ⇒ 40 的开关真开着（表在内存里） ---- */
    {
        stfs_volume_meta_mem_t mm;

        memset(&mm, 0, sizeof(mm));
        mm.struct_size = cur;
        mm.refcount_entries = rc_entries.bytes;
        mm.refcount_entries_bytes = buf_bytes;
        mm.refcount_enable = 1u;
        vol = STFS_HANDLE_INVALID;
        rc = rc_open(api, &m, &mm, &vol);
        RC_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID,
                 "① enable=1 + 有效缓冲 ⇒ volume_open 成功");
        if (rc == STFS_OK && vol != STFS_HANDLE_INVALID) {
            ctx = stfs_mnt_ctx(&m);
            RC_CHECK(stfs_meta_refcount_enabled(ctx) == 1u,
                     "① 40 的 refcount_enable == 1（attach 被真的调到了）");
            printf("    · enable=1 后 live=%u\n",
                   (unsigned)stfs_meta_refcount_live_count(ctx));
            RC_CHECK(stfs_meta_refcount_live_count(ctx) > 0u,
                     "① attach 把对象图记进了表（不是空表）");
            RC_CHECK(stfs_meta_refcount_check(ctx) == STFS_OK,
                     "① 表不变量自检 OK");
            RC_CHECK(api->volume_close(vol) == STFS_OK, "① 关闭卷成功");
        }
    }

    /* ---- ② enable=0（默认）⇒ 不调 attach（即使给了缓冲） ---- */
    {
        stfs_volume_meta_mem_t mm;

        memset(&mm, 0, sizeof(mm));
        mm.struct_size = cur;
        mm.refcount_entries = rc_entries.bytes;
        mm.refcount_entries_bytes = buf_bytes;
        mm.refcount_enable = 0u;
        vol = STFS_HANDLE_INVALID;
        rc = rc_open(api, &m, &mm, &vol);
        RC_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID,
                 "② enable=0 ⇒ volume_open 照常成功");
        if (rc == STFS_OK && vol != STFS_HANDLE_INVALID) {
            ctx = stfs_mnt_ctx(&m);
            RC_CHECK(stfs_meta_refcount_enabled(ctx) == 0u,
                     "② enable=0 ⇒ 40 的开关仍关（默认行为逐字不变）");
            (void)api->volume_close(vol);
        }
    }

    /* ---- ③ 旧尺寸（72）⇒ 写在字段偏移上的哨兵 enable=1 不被读 ---- */
    {
        union {
            stfs_volume_meta_mem_t mm;
            uint8_t raw[sizeof(stfs_volume_meta_mem_t) + 8u];
        } mb;
        uint8_t *p = rc_entries.bytes;
        uint32_t b = buf_bytes;
        uint32_t en = 1u;

        memset(mb.raw, 0, sizeof(mb.raw));
        mb.mm.struct_size = old72;
        (void)memcpy(mb.raw + offsetof(stfs_volume_meta_mem_t, refcount_entries), &p, sizeof(p));
        (void)memcpy(mb.raw + offsetof(stfs_volume_meta_mem_t, refcount_entries_bytes), &b, sizeof(b));
        (void)memcpy(mb.raw + offsetof(stfs_volume_meta_mem_t, refcount_enable), &en, sizeof(en));
        vol = STFS_HANDLE_INVALID;
        rc = rc_open(api, &m, &mb.mm, &vol);
        RC_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID,
                 "③ 旧 struct_size(72) ⇒ 照常挂载（加性承诺）");
        if (rc == STFS_OK && vol != STFS_HANDLE_INVALID) {
            ctx = stfs_mnt_ctx(&m);
            RC_CHECK(stfs_meta_refcount_enabled(ctx) == 0u,
                     "③ 旧 struct_size ⇒ 哨兵 enable=1 不被读（仍是关）");
            (void)api->volume_close(vol);
        }
    }

    /* ---- ④ 声明尺寸停在 enable 起点（覆盖指针/字节数、不覆盖 enable） ---- */
    {
        union {
            stfs_volume_meta_mem_t mm;
            uint8_t raw[sizeof(stfs_volume_meta_mem_t) + 8u];
        } mb;
        uint8_t *p = rc_entries.bytes;
        uint32_t b = buf_bytes;
        uint32_t en = 1u;

        memset(mb.raw, 0, sizeof(mb.raw));
        mb.mm.struct_size = off_enable;
        (void)memcpy(mb.raw + offsetof(stfs_volume_meta_mem_t, refcount_entries), &p, sizeof(p));
        (void)memcpy(mb.raw + offsetof(stfs_volume_meta_mem_t, refcount_entries_bytes), &b, sizeof(b));
        (void)memcpy(mb.raw + offsetof(stfs_volume_meta_mem_t, refcount_enable), &en, sizeof(en));
        vol = STFS_HANDLE_INVALID;
        rc = rc_open(api, &m, &mb.mm, &vol);
        RC_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID,
                 "④ struct_size 停在 enable 起点 ⇒ 照常挂载");
        if (rc == STFS_OK && vol != STFS_HANDLE_INVALID) {
            ctx = stfs_mnt_ctx(&m);
            RC_CHECK(stfs_meta_refcount_enabled(ctx) == 0u,
                     "④ 不读半截 enable 字段（仍是关）");
            (void)api->volume_close(vol);
        }
    }

    /* ---- ⑤ 半给 / 错尺寸 ⇒ INVALID_ARG（在任何挂载尝试之前拒） ---- */
    {
        stfs_volume_meta_mem_t mm;

        memset(&mm, 0, sizeof(mm));
        mm.struct_size = cur;
        mm.refcount_enable = 1u;
        mm.refcount_entries = NULL;
        mm.refcount_entries_bytes = buf_bytes;
        vol = STFS_HANDLE_INVALID;
        rc = rc_open(api, &m, &mm, &vol);
        RC_CHECK(rc == STFS_ERR_INVALID_ARG, "⑤ enable=1 但指针 NULL ⇒ INVALID_ARG");
    }
    {
        stfs_volume_meta_mem_t mm;
        uint8_t *p = rc_entries.bytes;

        memset(&mm, 0, sizeof(mm));
        mm.struct_size = cur;
        mm.refcount_enable = 1u;
        mm.refcount_entries = p;
        mm.refcount_entries_bytes = 0u;
        vol = STFS_HANDLE_INVALID;
        rc = rc_open(api, &m, &mm, &vol);
        RC_CHECK(rc == STFS_ERR_INVALID_ARG, "⑤ enable=1 但 bytes=0 ⇒ INVALID_ARG");

        mm.refcount_entries_bytes = 8u;
        vol = STFS_HANDLE_INVALID;
        rc = rc_open(api, &m, &mm, &vol);
        RC_CHECK(rc == STFS_ERR_INVALID_ARG, "⑤ bytes=8（< 一条 16 B）⇒ INVALID_ARG");

        mm.refcount_entries_bytes = 24u;
        vol = STFS_HANDLE_INVALID;
        rc = rc_open(api, &m, &mm, &vol);
        RC_CHECK(rc == STFS_ERR_INVALID_ARG, "⑤ bytes=24（非 16 倍数）⇒ INVALID_ARG");
    }

    /* ---- ⑥ attach 失败必须如实上浮（只给 1 条缓冲，装不下对象图） ---- */
    {
        stfs_volume_meta_mem_t mm;

        memset(&mm, 0, sizeof(mm));
        mm.struct_size = cur;
        mm.refcount_entries = rc_entries.bytes;
        mm.refcount_entries_bytes = (uint32_t)STFS_REFCOUNT_ENTRY_BYTES;
        mm.refcount_enable = 1u;
        vol = STFS_HANDLE_INVALID;
        rc = rc_open(api, &m, &mm, &vol);
        RC_CHECK(rc == STFS_ERR_BUFFER_TOO_SMALL,
                 "⑥ 缓冲装不下表 ⇒ volume_open 如实上浮 BUFFER_TOO_SMALL（不静默退回关）");
        RC_CHECK(vol == STFS_HANDLE_INVALID,
                 "⑥ 失败的挂载不留下半开的卷句柄");
    }

    /* ---- ⑦ 失败之后正常挂载仍成功（没有残留状态） ---- */
    {
        stfs_volume_meta_mem_t mm;

        memset(&mm, 0, sizeof(mm));
        mm.struct_size = cur;
        vol = STFS_HANDLE_INVALID;
        rc = rc_open(api, &m, &mm, &vol);
        RC_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID,
                 "⑦ 失败之后 enable=0 的挂载照常成功");
        if (rc == STFS_OK && vol != STFS_HANDLE_INVALID) {
            ctx = stfs_mnt_ctx(&m);
            RC_CHECK(stfs_meta_refcount_enabled(ctx) == 0u,
                     "⑦ 正常挂载 refcount 仍关");
            (void)api->volume_close(vol);
        }
    }

    stfs_mnt_release(&m);
}

int stfs_run_refcount_channel_tests(int *out_checks, int *out_fails)
{
    rc_checks = 0;
    rc_fails = 0;
    test_refcount_channel_wiring();
    printf("[05-REFCOUNT208] %s 引用计数缓冲通道（开⇒attach / 关⇒不调 / 旧尺寸不读 / 半给拒 / 失败上浮），检查 %d 项，失败 %d 项\n",
           rc_fails == 0 ? "PASS" : "FAIL", rc_checks, rc_fails);
    if (out_checks != NULL) { *out_checks = rc_checks; }
    if (out_fails != NULL) { *out_fails = rc_fails; }
    return rc_fails == 0 ? 0 : 1;
}
