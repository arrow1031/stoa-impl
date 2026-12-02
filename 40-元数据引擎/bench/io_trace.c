/* io_trace.c — 每次写/读的设备 IO 逐条轨迹（宿主 RAM 设备，无 VM 干扰）
 * 归属：40-元数据引擎/bench/（只读观测工具，不进包 30/40 的交付源与判据）
 *
 * 目的：回答"一次 1 KB 写为什么要 54 次设备 IO"，并列出**同一份元数据被重复读**的位置。
 * 用法：stfs_io_trace.exe <case>
 *   cases: create | w1k | w4k | w64k | w1m | w4kapp | r4k | r1m4k | r1mbig
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "stfs.h"
#include "meta.h"
#include "safepath.h"
#include "storage.h"
#include "stfs_meta_layout.h"
#include "stfs_storage_layout.h"

#define T_SECTORS       200000u
#define T_CLUSTER_SIZE  4096u
#define T_PAYLOAD       (T_CLUSTER_SIZE - 8u)
#define T_STAGE_BYTES   (STFS_META_STAGE_BYTES(T_PAYLOAD))
#define T_SCRATCH_BYTES (STFS_META_OBJECT_MAX_CLUSTERS * T_PAYLOAD)
#define T_BMP_SLOTS     8u
#define TRACE_MAX       400000u

static uint8_t *g_image;
static uint8_t *g_io_scratch;
static int      g_scratch_on;   /* -S 参数：装 io_scratch（批数据写）+ io_batch_bytes */
static uint64_t g_sectors = T_SECTORS;

typedef struct { uint8_t wr; uint64_t lba; uint32_t count; } tr_t;
static tr_t    g_tr[TRACE_MAX];
static uint32_t g_nops;
static uint32_t g_over;
static int      g_rec_on;
static int      g_live;   /* -L：边跑边打印设备 IO（配合库内 [STAGE] 标记做归因） */

static stfs_status_t dev_read(stfs_sp_device_t *d, uint64_t lba, uint32_t count,
                              uint8_t *buf, uint32_t tmo, uint32_t *done, uint32_t *to)
{
    (void)d; (void)tmo;
    if (done) { *done = 0u; }
    if (to) { *to = 0u; }
    if (lba + count > g_sectors) { return STFS_ERR_INVALID_ARG; }
    if (g_rec_on) {
        if (g_nops < TRACE_MAX) { g_tr[g_nops].wr = 0u; g_tr[g_nops].lba = lba; g_tr[g_nops].count = count; g_nops++; }
        else { g_over++; }
        if (g_live) { printf("      >> R lba=%llu sec=%u\n", (unsigned long long)lba, count); }
    }
    memcpy(buf, g_image + (size_t)lba * 512u, (size_t)count * 512u);
    if (done) { *done = count; }
    return STFS_OK;
}

static stfs_status_t dev_write(stfs_sp_device_t *d, uint64_t lba, uint32_t count,
                               const uint8_t *buf, uint32_t tmo, uint32_t *done, uint32_t *to)
{
    (void)d; (void)tmo;
    if (done) { *done = 0u; }
    if (to) { *to = 0u; }
    if (lba + count > g_sectors) { return STFS_ERR_INVALID_ARG; }
    if (g_rec_on) {
        if (g_nops < TRACE_MAX) { g_tr[g_nops].wr = 1u; g_tr[g_nops].lba = lba; g_tr[g_nops].count = count; g_nops++; }
        else { g_over++; }
        if (g_live) { printf("      >> W lba=%llu sec=%u\n", (unsigned long long)lba, count); }
    }
    memcpy(g_image + (size_t)lba * 512u, buf, (size_t)count * 512u);
    if (done) { *done = count; }
    return STFS_OK;
}

static stfs_status_t dev_cap(stfs_sp_device_t *d, uint64_t *out)
{
    (void)d;
    *out = g_sectors;
    return STFS_OK;
}

/* ---- 宿主替身：bump 分配器 + 固定时钟 ---- */
typedef struct { stfs_cluster_t next; stfs_cluster_t limit; uint64_t used_bytes; uint64_t alloc_calls; } halloc_t;
static halloc_t g_alloc;

static stfs_status_t h_alloc(void *ck, uint32_t count, uint32_t purpose, stfs_cluster_t *out)
{
    halloc_t *a = (halloc_t *)ck;
    (void)purpose;
    if (count == 0u || (uint64_t)a->next + count > a->limit) { return STFS_ERR_NO_SPACE; }
    *out = a->next;
    a->next = (stfs_cluster_t)(a->next + count);
    a->used_bytes += (uint64_t)count * T_CLUSTER_SIZE;
    a->alloc_calls += 1u;
    return STFS_OK;
}
static stfs_status_t h_free(void *ck, stfs_cluster_t cluster, uint32_t count)
{
    (void)ck;
    if (cluster == 0u || count == 0u) { return STFS_ERR_INVALID_ARG; }
    return STFS_OK;
}
static stfs_status_t h_space(void *ck, uint64_t *used, uint64_t *emg)
{
    halloc_t *a = (halloc_t *)ck;
    *used = a->used_bytes;
    *emg = 0u;
    return STFS_OK;
}
static int64_t h_now(void *ck) { (void)ck; return 1700000000000000000LL; }
static stfs_status_t h_cooled(void *ck, stfs_cluster_t c, uint32_t n, uint64_t fid,
                              uint32_t kind, const stfs_meta_cooling_gate_t *g, uint8_t *ok)
{
    (void)ck; (void)c; (void)n; (void)fid; (void)kind; (void)g;
    if (ok == NULL) { return STFS_ERR_INVALID_ARG; }
    *ok = 1u;
    return STFS_OK;
}

static stfs_meta_context_t g_mctx;
/* ★屏障计数桩：证明 40 层的提交链**真的会要求** STFS_ST_OP_FLUSH（R-16 的 C2）。
 *   判据：一次带提交点的写 ⇒ barrier_calls 恰好 +1（cow.c:1198 的 C2，每次提交一次）。 */
static unsigned g_barrier_n;
static unsigned g_barrier_sync_seen;
static unsigned g_barrier_ms_total;
static stfs_status_t bench_barrier(void *ck, uint32_t sync, uint32_t timeout_ms)
{
    (void)ck; (void)timeout_ms;
    g_barrier_n++;
    if (sync != 0u) { g_barrier_sync_seen++; }
    return STFS_OK;
}
static uint8_t *g_stage, *g_scratch, *g_st_scratch, *g_bmp;
static stfs_meta_handle_slot_t g_slots[8];

static void bind(void)
{
    stfs_safepath_v1_t sp;
    memset(&g_mctx, 0, sizeof(g_mctx));
    g_mctx.struct_size = (uint32_t)sizeof(g_mctx);
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    (void)stfs_sp_get_safepath_v1(&sp);
    g_mctx.safepath = sp;
    g_mctx.storage.safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    g_mctx.storage.safe.device = (stfs_handle_t)0;   /* 见下：单独放设备 */
    g_mctx.storage.safe.cluster_size = T_CLUSTER_SIZE;
    g_mctx.storage.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    g_mctx.storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    g_mctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    g_mctx.storage.cluster_scratch = g_st_scratch;
    g_mctx.storage.cluster_scratch_bytes = T_CLUSTER_SIZE;
    g_mctx.storage.cache_memory = g_bmp;
    g_mctx.storage.cache_slots = T_BMP_SLOTS;
    g_mctx.storage.cache_bytes =
        (uint32_t)((uint64_t)T_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    g_mctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    g_mctx.storage.geometry.cluster_size = T_CLUSTER_SIZE;
    if (g_scratch_on != 0) {
        g_io_scratch = (uint8_t *)malloc(256u * 1024u);
        g_mctx.io_scratch = g_io_scratch;
        g_mctx.io_scratch_bytes = 256u * 1024u;
        g_mctx.io_batch_bytes = 256u * 1024u;
    }
    g_mctx.stage_memory = g_stage;
    g_mctx.stage_bytes = T_STAGE_BYTES;
    g_mctx.obj_scratch = g_scratch;
    g_mctx.obj_scratch_bytes = T_SCRATCH_BYTES;
    g_mctx.host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    g_mctx.host.cookie = &g_alloc;
    g_mctx.host.alloc_clusters = h_alloc;
    g_mctx.host.free_clusters = h_free;
    g_mctx.host.now_ns = h_now;
    g_mctx.host.space_used = h_space;
    g_mctx.host.release_cooled = h_cooled;
    g_mctx.storage.host.struct_size = (uint32_t)sizeof(stfs_st_host_fns_t);
    g_mctx.storage.host.cookie = NULL;
    g_mctx.storage.host.barrier = bench_barrier;   /* 计数桩：宿主侧证明 C2 会要屏障 */
}

static stfs_sp_device_t g_dev;

static void alloc_bounds(void)
{
    stfs_st_geometry_t geo;
    uint64_t clusters = 0u;
    uint32_t i;
    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    if (stfs_st_geometry_default(T_SECTORS, T_CLUSTER_SIZE, &geo) != STFS_OK) {
        g_alloc.limit = 1u;
        return;
    }
    for (i = 0; i < geo.segment_count; i++) {
        clusters += geo.segments[i].sectors / (T_CLUSTER_SIZE / 512u);
    }
    g_alloc.next = 1u;
    g_alloc.limit = (stfs_cluster_t)clusters;
}

/* LBA -> 分类 */
static void classify(uint64_t lba, uint32_t count, char *buf, size_t n)
{
    uint64_t base = 0u;
    uint32_t i;
    const stfs_st_context_t *st = &g_mctx.storage;
    for (i = 0; i < st->segment_count; i++) {
        uint64_t start = st->geometry.segments[i].start_lba;
        uint64_t cnt = st->geometry.segments[i].sectors;
        if (lba >= start && lba < start + cnt) {
            uint64_t cl = base + (lba - start) / (T_CLUSTER_SIZE / 512u);
            snprintf(buf, n, "DATA clu=%llu", (unsigned long long)cl);
            return;
        }
        base += st->segment_cluster_count[i];
    }
    snprintf(buf, n, "META");
}

static void dump(const char *label)
{
    uint32_t i, rd = 0u, wr = 0u;
    uint64_t srd = 0u, swr = 0u;
    char cls[64];

    printf("---- TRACE %s : %u ops (overflow %u)\n", label, g_nops, g_over);
    for (i = 0; i < g_nops; i++) {
        const uint8_t *im = g_image + (size_t)g_tr[i].lba * 512u;
        char asc[9];
        int q;
        classify(g_tr[i].lba, g_tr[i].count, cls, sizeof(cls));
        for (q = 0; q < 8; q++) { uint8_t b = im[q + 8]; asc[q] = (b >= 32 && b < 127) ? (char)b : '.'; }
        asc[8] = 0;
        printf("  %5u %c lba=%-7llu sec=%-4u %-16s [%02x%02x%02x%02x] %s\n", i + 1u,
               g_tr[i].wr ? 'W' : 'R',
               (unsigned long long)g_tr[i].lba, g_tr[i].count, cls,
               im[0], im[1], im[2], im[3], asc);
        if (g_tr[i].wr) { wr++; swr += g_tr[i].count; } else { rd++; srd += g_tr[i].count; }
    }
    printf("---- SUMMARY %s : ops=%u read=%u write=%u sectors_read=%llu sectors_written=%llu\n",
           label, g_nops, rd, wr, (unsigned long long)srd, (unsigned long long)swr);
    /* 重复访问统计：找"同一段元数据被读多次" */
    {
        uint32_t j, k, printed = 0u;
        for (j = 0; j < g_nops && printed < 12u; j++) {
            uint32_t dup = 0u;
            for (k = 0; k < g_nops; k++) {
                if (g_tr[k].lba == g_tr[j].lba && g_tr[k].count == g_tr[j].count &&
                    g_tr[k].wr == g_tr[j].wr) { dup++; }
            }
            if (dup > 1u) {
                int seen = 0;
                for (k = 0; k < j; k++) {
                    if (g_tr[k].lba == g_tr[j].lba && g_tr[k].count == g_tr[j].count &&
                        g_tr[k].wr == g_tr[j].wr) { seen = 1; break; }
                }
                if (!seen) {
                    classify(g_tr[j].lba, g_tr[j].count, cls, sizeof(cls));
                    printf("---- DUP %c lba=%llu sec=%u x%u %s\n", g_tr[j].wr ? 'W' : 'R',
                           (unsigned long long)g_tr[j].lba, g_tr[j].count, dup, cls);
                    printed++;
                }
            }
        }
    }
}

static unsigned g_barrier_base;
static void rec_reset(void) { g_nops = 0u; g_over = 0u; g_rec_on = 1; g_barrier_base = g_barrier_n; }

int main(int argc, char **argv)
{
    const char *cs = (argc > 1) ? argv[1] : "w4k";
    { int a2; for (a2 = 2; a2 < argc; a2++) { if (strcmp(argv[a2], "-S") == 0) { g_scratch_on = 1; } if (strcmp(argv[a2], "-L") == 0) { g_live = 1; } } }
    stfs_meta_format_request_t req;
    stfs_volume_open_options_t opts;
    stfs_volume_info_t info;
    stfs_file_open_options_t fo;
    stfs_write_options_t wo;
    stfs_write_result_t wr;
    stfs_buffer_segment_t seg[1];
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_handle_t fh = STFS_HANDLE_INVALID;
    stfs_status_t rc;
    uint8_t *buf;
    uint64_t bytes = 0u;
    uint32_t i;

    g_image = (uint8_t *)calloc(T_SECTORS, 512u);
    g_stage = (uint8_t *)malloc(T_STAGE_BYTES);
    g_scratch = (uint8_t *)malloc(T_SCRATCH_BYTES);
    g_st_scratch = (uint8_t *)malloc(T_CLUSTER_SIZE);
    g_bmp = (uint8_t *)malloc(T_BMP_SLOTS * 1024u);
    if (!g_image || !g_stage || !g_scratch || !g_st_scratch || !g_bmp) { printf("alloc fail\n"); return 2; }

    memset(&g_dev, 0, sizeof(g_dev));
    g_dev.struct_size = (uint32_t)sizeof(stfs_sp_device_t);
    g_dev.magic = STFS_SP_DEVICE_MAGIC;
    g_dev.read_sectors = dev_read;
    g_dev.write_sectors = dev_write;
    g_dev.capacity_sectors = dev_cap;

    bind();
    g_mctx.storage.safe.device = (stfs_handle_t)(uintptr_t)&g_dev;

    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.cluster_size = T_CLUSTER_SIZE;
    req.root_log_cluster = 40u;
    req.checkpoint_cluster = 41u;
    req.crossfile_start_cluster = 100u;
    req.crossfile_clusters = 64u;
    for (i = 0; i < 16u; i++) { req.uuid[i] = (uint8_t)(0x10u + i); req.fs_type_guid[i] = (uint8_t)(0xA0u + i); }
    memcpy(req.label, "io-trace", 9u);
    rc = stfs_meta_ledger_format(&g_mctx, &req, NULL);
    if (rc != STFS_OK) { printf("format rc=%d\n", (int)rc); return 2; }

    alloc_bounds();
    g_mctx.flags = STFS_META_OPEN_INIT_TABLES;   /* 建表：与测试夹具 tvol_make_rw 同参 */
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "bench";
    opts.cluster_size = T_CLUSTER_SIZE;
    opts.features = STFS_FEATURE_AUTO_DEFRAG;
    memset(&info, 0, sizeof(info));
    rc = stfs_meta_volume_open(&g_mctx, &opts, &vol, &info);
    if (rc != STFS_OK) { printf("open rc=%d\n", (int)rc); return 2; }
    stfs_meta_slots_attach(&g_mctx, g_slots, 8u);

    /* 建一个文件（计时/计数从这里才开始） */
    memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.dir = vol;
    fo.component = "f1";
    fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
    rc = stfs_meta_file_open(vol, &fo, &fh, NULL, NULL);
    if (rc != STFS_OK) { printf("create rc=%d\n", (int)rc); return 2; }

    if (strcmp(cs, "w1k") == 0) { bytes = 1024u; }
    else if (strcmp(cs, "w4k") == 0) { bytes = 4096u; }
    else if (strcmp(cs, "w64k") == 0) { bytes = 65536u; }
    else if (strcmp(cs, "w1m") == 0) { bytes = 1048576u; }

    memset(&wo, 0, sizeof(wo));
    wo.struct_size = (uint32_t)sizeof(wo);
    memset(&wr, 0, sizeof(wr));
    wr.struct_size = (uint32_t)sizeof(wr);

    { uint64_t bsz = (bytes != 0u) ? bytes : 1048576u;
      buf = (uint8_t *)malloc((size_t)bsz);
      for (i = 0; i < bsz; i++) { buf[i] = (uint8_t)(i * 31u + 7u); } }

    if (strcmp(cs, "r4k") == 0 || strcmp(cs, "r1m4k") == 0 || strcmp(cs, "r1mbig") == 0) {
        /* 先把文件写成 1 MB */
        wo.handle = fh;
        wo.offset = 0u;
        wo.base = buf;
        seg[0].offset = 0u;
        seg[0].length = 1048576u;
        wo.segment_count = 1u;
        wo.segments = seg;
        g_rec_on = 0;
        rc = stfs_meta_file_write(vol, &wo, &wr);
        if (rc != STFS_OK) { printf("pref write rc=%d\n", (int)rc); return 2; }
        g_rec_on = 1;
        (void)stfs_meta_volume_flush;
        rec_reset();
        {
            stfs_file_open_options_t ro;
            stfs_handle_t rh = STFS_HANDLE_INVALID;
            static uint8_t rbuf[1048576];
            uint32_t gotr = 0u;
            memset(&ro, 0, sizeof(ro));
            ro.struct_size = (uint32_t)sizeof(ro);
            ro.dir = vol;
            ro.component = "f1";
            ro.flags = 0u;
            rc = stfs_meta_file_open(vol, &ro, &rh, NULL, NULL);
            if (rc != STFS_OK) { printf("reopen rc=%d\n", (int)rc); return 2; }
            {
                stfs_read_options_t ro2;
                stfs_read_result_t rr2;
                stfs_buffer_segment_t rseg[1];
                uint64_t o2 = 0u, lim = 4096u;
                if (strcmp(cs, "r1m4k") == 0 || strcmp(cs, "r1mbig") == 0) { lim = 1048576u; }
                if (strcmp(cs, "r1mbig") == 0) { o2 = 0u; }
                do {
                    uint64_t chunk = 4096u;
                    if (strcmp(cs, "r1mbig") == 0) { chunk = 1048576u; }
                    memset(&ro2, 0, sizeof(ro2));
                    ro2.struct_size = (uint32_t)sizeof(ro2);
                    ro2.handle = rh;
                    ro2.offset = o2;
                    ro2.base = rbuf;
                    ro2.segment_count = 1u;
                    rseg[0].offset = 0u;
                    rseg[0].length = (uint32_t)chunk;
                    ro2.segments = rseg;
                    memset(&rr2, 0, sizeof(rr2));
                    rr2.struct_size = (uint32_t)sizeof(rr2);
                    rc = stfs_meta_file_read(vol, &ro2, &rr2);
                    gotr = (uint32_t)rr2.bytes_read;
                    o2 += chunk;
                } while (o2 < lim && rc == STFS_OK);
            }
            printf("read rc=%d got=%u\n", (int)rc, gotr);
        }
    } else if (strcmp(cs, "create") == 0) {
        /* 只统计"建文件"本身：上面已建，这里再建一个并统计 */
        rec_reset();
        fo.component = "f2";
        fh = STFS_HANDLE_INVALID;
        rc = stfs_meta_file_open(vol, &fo, &fh, NULL, NULL);
        printf("create rc=%d\n", (int)rc);
    } else {
        rec_reset();
        wo.handle = fh;
        wo.offset = 0u;
        wo.base = buf;
        seg[0].offset = 0u;
        seg[0].length = (uint32_t)bytes;
        wo.segment_count = 1u;
        wo.segments = seg;
        rc = stfs_meta_file_write(vol, &wo, &wr);
        printf("write %s rc=%d bytes_written=%llu\n", cs, (int)rc,
               (unsigned long long)wr.bytes_written);
    }

    printf("=== BARRIER total=%u (sync!=0: %u)  this-op=%u\n", g_barrier_n, g_barrier_sync_seen, g_barrier_n - g_barrier_base);
    dump(cs);
    printf("=== ops=%u\n", g_nops);
    return 0;
}
