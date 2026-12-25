/*
 * test_capacity.c — 包 40（元数据引擎）· **容量批次**独立自测
 * ============================================================================
 *
 * 为什么单独编成一个可执行文件，而不是并进 `test/test_main.c`：
 *   `verify/stfs_pkg.py` 的 `tests` 是"**同一个**可执行文件的多份源"，而
 *   `test_main.c` 里已经有 `main()`（本批不得改它）——两份 `main()` 会链接冲突。
 *   因此本文件由 `build.py` 的**附加阶段**单独编译、单独运行（见 build.py 尾部
 *   `extra_tests` 段），**失败以非零退出码上报**：不允许"构造器里报错但整体返回 0"
 *   这种静默通过。
 *
 * 本文件钉住的容量语义（与 README §4.3 / §六 R-14 一致）：
 *   1. `CAP_ROWS` = 4096（原 32 ⇒ 整卷第 31 个对象 NO_SPACE）；
 *   2. `STFS_META_OBJECT_MAX_CLUSTERS` = 128 ⇒ 满容量主体表是**跨簇连续对象**
 *      （`STFS_META_SUBJECT_TABLE_FULL_CLUSTERS` = 129 簇），**不需要**簇链；
 *   3. 表的**落盘载荷按 count 编码**（48 + count×entry_bytes）：第 N 个对象时只写
 *      "头 + 已用条目"，`capacity` 仍是行数权威；
 *   4. 容量/长度字段被篡改 ⇒ **分类错误码**（CORRUPT / NO_SPACE / RECOVERY_REQUIRED），
 *      **不崩溃、不静默截断**。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * REV:2026-12-02-3 C-46：`STFS_META_SUBJECT_CAPACITY` 已从格式里**删除**（容量不再由
 * 常量决定：上限 = 盘空间 + 调用方内存）。本文件里对它的引用一律改指下面这个
 * **负对照用的标称行数**（= 旧设计里那个 4096，只用来构造"容器头 capacity/count 与实际
 * 载荷不符"的夹具）。它**不是**本格式的上限 —— 本格式没有这个常量。
 *
 * 原来这里叫 `CAP_LEGACY_*`，并在注释里说它是"v1 兼容读夹具的容量"。v1 读路径已随
 * 人类 2026-12-02 裁定退役（V1 兼容允许撤）⇒ 名字与注释一并更正：它服务的是**本格式**的
 * 容器头负对照，与任何旧格式无关。
 */
#define CAP_ROWS 4096u
/*
 * C-46 之前 `STFS_META_SUBJECT_TABLE_FULL_CLUSTERS` 是「4096 行整表」的簇数常量
 * （当时 = 121 = ceil((72 + 48 + 4096×120) / 4088)）。该常量随 `STFS_META_SUBJECT_CAPACITY`
 * 一起从格式里删除（本格式无上限），此处只作为**推导值的核对基准**保留。
 *
 * B7（地址宽度 u32→u64）：主体表条目宽度 120 → 128（`stfs_meta_subject_entry_t` 里
 * `obj_cluster` / `dst_cluster` 两个簇号各宽 4 B），于是整表簇数 121 → 129。
 */
#define CAP_FULL_CLUSTERS 129u

#include "meta.h"
#include "meta_internal.h"
#include "stfs_meta_layout.h"
#include "storage.h"
#include "safepath.h"
#include "test_device.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * B7：主体表条目在盘上的宽度。**引用唯一真源**（`stfs_meta_layout.h`）而不是写死字面量，
 * 这样宽度再变时本文件的算术自动跟随；只有「钉住宽度」的那条断言仍用字面量。
 */
#define CAP_ENTRY_BYTES ((uint32_t)STFS_META_SUBJECT_ENTRY_BYTES)

/* ==========================================================================
 * 0. 计数与断言
 * ========================================================================== */

static int g_cap_checks = 0;
static int g_cap_fails = 0;

#define CAP_CHECK(cond, msg)                                                   \
    do {                                                                       \
        g_cap_checks += 1;                                                     \
        if (!(cond)) {                                                         \
            printf("  FAIL  line %d: %s\n", __LINE__, (msg));                  \
            g_cap_fails += 1;                                                  \
        }                                                                      \
    } while (0)

#define CAP_CHECK_EQ(actual, expect, msg)                                      \
    do {                                                                       \
        long long _a = (long long)(actual);                                    \
        long long _e = (long long)(expect);                                    \
        g_cap_checks += 1;                                                     \
        if (_a != _e) {                                                        \
            printf("  FAIL  line %d: %s（实际 %lld，期望 %lld）\n", __LINE__,  \
                   (msg), _a, _e);                                             \
            g_cap_fails += 1;                                                  \
        }                                                                      \
    } while (0)

/* ==========================================================================
 * 1. 测试卷（RAM 镜像 + 20 L4 + 30 存储 + 40 上下文；宿主回调替身）
 * ========================================================================== */

#define CAP_CLUSTER_SIZE 4096u
#define CAP_PAYLOAD      (CAP_CLUSTER_SIZE - 8u)
/* 256 MiB：够装 ≥1000 个对象的 O(N²) 元数据写（宿主分配器是**只 bump 不回收**的替身，
 * 旧版本簇按"泄漏而非误覆盖"处理 —— 与 test_main.c 的替身同一语义）。 */
#define CAP_SECTORS      ((uint64_t)256u * 1024u * 1024u / 512u)
#define CAP_STAGE_BYTES  STFS_META_STAGE_BYTES(CAP_PAYLOAD)
#define CAP_SCRATCH_BYTES STFS_META_OBJ_SCRATCH_BYTES(CAP_PAYLOAD)
#define CAP_BMP_SLOTS    8u

typedef struct cap_alloc {
    stfs_cluster_t next;
    stfs_cluster_t limit;
    uint64_t allocated_clusters;
    uint64_t used_bytes;
} cap_alloc_t;

typedef struct cap_vol {
    tdev_t dev;
    uint8_t *image;
    uint8_t *stage;
    uint8_t *scratch;
    uint8_t *st_scratch;
    uint8_t *bmp;
    cap_alloc_t alloc;
    stfs_meta_context_t mctx;
    int open;
} cap_vol_t;

static stfs_status_t cap_alloc_clusters(void *cookie, uint32_t count, uint32_t purpose,
                                        stfs_cluster_t *out_cluster)
{
    cap_alloc_t *a = (cap_alloc_t *)cookie;

    (void)purpose;
    if (count == 0u || (uint64_t)a->next + count > a->limit) {
        return STFS_ERR_NO_SPACE;
    }
    *out_cluster = a->next;
    a->next = (stfs_cluster_t)(a->next + count);
    a->allocated_clusters += count;
    a->used_bytes += (uint64_t)count * CAP_CLUSTER_SIZE;
    return STFS_OK;
}

static stfs_status_t cap_free_clusters(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    (void)cookie;
    (void)cluster;
    (void)count;
    return STFS_OK; /* 只 bump：不回收（泄漏而非误覆盖），与 test_main.c 替身一致 */
}

static stfs_status_t cap_space_used(void *cookie, uint64_t *out_used, uint64_t *out_emergency)
{
    cap_alloc_t *a = (cap_alloc_t *)cookie;

    *out_used = a->used_bytes;
    *out_emergency = 0u;
    return STFS_OK;
}

static int64_t cap_now_ns(void *cookie)
{
    (void)cookie;
    return 1700000000000000000LL;
}

static int cap_vol_alloc(cap_vol_t *v)
{
    memset(v, 0, sizeof(*v));
    v->image = (uint8_t *)calloc((size_t)CAP_SECTORS, 512u);
    v->stage = (uint8_t *)malloc(CAP_STAGE_BYTES);
    v->scratch = (uint8_t *)malloc(CAP_SCRATCH_BYTES);
    v->st_scratch = (uint8_t *)malloc(CAP_CLUSTER_SIZE);
    v->bmp = (uint8_t *)malloc(CAP_BMP_SLOTS * 1024u);
    if (v->image == NULL || v->stage == NULL || v->scratch == NULL ||
        v->st_scratch == NULL || v->bmp == NULL) {
        return 0;
    }
    tdev_init(&v->dev, v->image, CAP_SECTORS);
    return 1;
}

static void cap_vol_release(cap_vol_t *v)
{
    tdev_release(&v->dev);
    free(v->image);
    free(v->stage);
    free(v->scratch);
    free(v->st_scratch);
    free(v->bmp);
    memset(v, 0, sizeof(*v));
}

static void cap_vol_wipe(cap_vol_t *v)
{
    memset(v->image, 0, (size_t)CAP_SECTORS * 512u);
    memset(&v->alloc, 0, sizeof(v->alloc));
    memset(&v->mctx, 0, sizeof(v->mctx));
    memset(v->stage, 0, CAP_STAGE_BYTES);
    memset(v->scratch, 0, CAP_SCRATCH_BYTES);
    memset(v->st_scratch, 0, CAP_CLUSTER_SIZE);
    v->open = 0;
    v->dev.read_calls = 0u;
    v->dev.write_calls = 0u;
    v->dev.sectors_read = 0u;
    v->dev.sectors_written = 0u;
    v->dev.trace_count = 0u;
    v->dev.trace_overflow = 0u;
}

static void cap_bind(cap_vol_t *v)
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
    v->mctx.storage.safe.cluster_size = CAP_CLUSTER_SIZE;
    v->mctx.storage.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    v->mctx.storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    v->mctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->mctx.storage.cluster_scratch = v->st_scratch;
    v->mctx.storage.cluster_scratch_bytes = CAP_CLUSTER_SIZE;
    v->mctx.storage.cache_memory = v->bmp;
    v->mctx.storage.cache_slots = CAP_BMP_SLOTS;
    v->mctx.storage.cache_bytes =
        (uint32_t)((uint64_t)CAP_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->mctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->mctx.storage.geometry.cluster_size = CAP_CLUSTER_SIZE;
    v->mctx.storage.geometry.segment_count = 0u;
    v->mctx.stage_memory = v->stage;
    v->mctx.stage_bytes = CAP_STAGE_BYTES;
    v->mctx.obj_scratch = v->scratch;
    v->mctx.obj_scratch_bytes = CAP_SCRATCH_BYTES;
    v->mctx.host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    v->mctx.host.cookie = &v->alloc;
    v->mctx.host.alloc_clusters = cap_alloc_clusters;
    v->mctx.host.free_clusters = cap_free_clusters;
    v->mctx.host.now_ns = cap_now_ns;
    v->mctx.host.space_used = cap_space_used;
}

static void cap_fill_req(stfs_meta_format_request_t *req, const char *label)
{
    uint32_t i;

    memset(req, 0, sizeof(*req));
    req->struct_size = (uint32_t)sizeof(*req);
    req->cluster_size = CAP_CLUSTER_SIZE;
    req->boot_entry_count = 0u;
    req->root_log_cluster = 40u;
    req->checkpoint_cluster = 41u;
    req->crossfile_start_cluster = 100u;
    req->crossfile_clusters = 64u;
    req->journal_total_bytes = 0u;
    for (i = 0; i < 16u; i++) {
        req->uuid[i] = (uint8_t)(0x20u + i);
        req->fs_type_guid[i] = (uint8_t)(0xB0u + i);
    }
    if (label != NULL) {
        memcpy(req->label, label, strlen(label) + 1u);
    }
}

static void cap_alloc_bounds(cap_vol_t *v)
{
    stfs_st_geometry_t geo;
    uint64_t clusters = 0u;
    uint32_t i;

    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    if (stfs_st_geometry_default(CAP_SECTORS, CAP_CLUSTER_SIZE, &geo) != STFS_OK) {
        v->alloc.limit = 1u;
        return;
    }
    for (i = 0; i < geo.segment_count; i++) {
        clusters += geo.segments[i].sectors / (CAP_CLUSTER_SIZE / 512u);
    }
    v->alloc.next = 1u; /* 簇 0 = "无对象"哨兵 */
    v->alloc.limit = (stfs_cluster_t)clusters;
}

static stfs_status_t cap_open(cap_vol_t *v, uint32_t meta_flags, uint64_t mount_flags,
                              stfs_volume_info_t *info)
{
    stfs_volume_open_options_t opts;
    stfs_volume_info_t local;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_status_t rc;

    v->mctx.flags = meta_flags;
    v->mctx.storage.flags = 0u;
    if (v->alloc.limit == 0u) {
        cap_alloc_bounds(v);
    }
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "cap-test-device";
    opts.flags = mount_flags;
    opts.cluster_size = CAP_CLUSTER_SIZE;
    memset(&local, 0, sizeof(local));
    rc = stfs_meta_volume_open(&v->mctx, &opts, &vol, (info != NULL) ? info : &local);
    if (rc == STFS_OK) {
        v->open = 1;
    }
    return rc;
}

static stfs_status_t cap_make_rw(cap_vol_t *v, const char *label, stfs_volume_info_t *info)
{
    stfs_meta_format_request_t req;
    stfs_status_t rc;

    cap_vol_wipe(v);
    cap_bind(v);
    cap_fill_req(&req, label);
    rc = stfs_meta_ledger_format(&v->mctx, &req, NULL);
    if (rc != STFS_OK) {
        return rc;
    }
    return cap_open(v, STFS_META_OPEN_INIT_TABLES, 0u, info);
}

static void cap_close(cap_vol_t *v)
{
    if (v->open != 0) {
        (void)stfs_meta_volume_close((stfs_handle_t)(uintptr_t)&v->mctx);
        v->open = 0;
    }
}

static stfs_handle_t cap_handle(cap_vol_t *v)
{
    return (stfs_handle_t)(uintptr_t)&v->mctx;
}

/** 簇号 → 镜像字节偏移（按包 30 的分段几何独立算一遍；"簇号 × 簇大小"是错的）。
 *
 *  与 `test_main.c::t_cluster_offset` 同一算法（两侧独立复算，互为对照）：
 *  段起 LBA 必须来自 `geometry.segments[i].start_lba`——数据区被分区中部的副总账区
 *  切成多段，累加段字节数是错的（早先版本就是这么错的：篡改打空、负对照假绿）。
 */
static uint64_t cap_cluster_offset(const cap_vol_t *v, stfs_cluster_t cluster)
{
    const stfs_st_context_t *st = &v->mctx.storage;
    uint64_t base = 0u;
    uint32_t i;

    for (i = 0; i < st->segment_count; i++) {
        uint64_t count = st->segment_cluster_count[i];

        if ((uint64_t)cluster >= base && (uint64_t)cluster < base + count) {
            uint64_t lba = st->geometry.segments[i].start_lba +
                           ((uint64_t)cluster - base) * (CAP_CLUSTER_SIZE / 512u);

            return lba * 512u;
        }
        base += count;
    }
    return 0u; /* 不在数据区 */
}

/** 单主体一次提交（METADATA 范围；与 test_main.c 的同一配方）。
 *
 *  注意区分两个 kind：**主体** kind 是 `STFS_SUBJECT_FILE`（= 1），**对象** kind 是
 *  `STFS_META_OBJ_FILE`（= 5）。早先版本把两者塞进同一个变量 ⇒ 提交进去的行以对象 kind
 *  登记、读回时按主体 kind 查，一律 `SUBJECT_UNKNOWN`（自测当场抓到，已修）。
 */
static stfs_status_t cap_commit_one(cap_vol_t *v, uint64_t a, uint32_t len)
{
    stfs_subject_t s;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t affected[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t buf[64];
    uint32_t i;
    stfs_status_t rc;

    if (len > sizeof(buf)) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < len; i++) {
        buf[i] = (uint8_t)(a + i);
    }
    memset(&s, 0, sizeof(s));
    s.kind = (uint32_t)STFS_SUBJECT_FILE;
    s.a = a;
    rc = stfs_meta_txn_begin(cap_handle(v), (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(cap_handle(v), &s, (uint32_t)STFS_META_OBJ_FILE,
                                       a, 0u, 0u, buf, len);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(cap_handle(v), txn, 0u, &seq, affected, &ac, NULL);
    }
    return rc;
}

/* ==========================================================================
 * 2. 纯函数层：容量常量、表容器头、目录载荷头（负对照）
 * ========================================================================== */

static void test_cap_constants(void)
{
    uint64_t need;

    printf("[cap-1] 容量常量与派生簇数\n");
    CAP_CHECK_EQ(CAP_ROWS, 4096u, "主体表容量 = 4096（原 32）");
    CAP_CHECK_EQ(STFS_META_OBJECT_MAX_CLUSTERS, 128u, "单对象簇数上限 = 128（原 2）");
    /* B7：这里**保留字面量**（不写成 CAP_ENTRY_BYTES），否则断言会变成自证同义反复。 */
    CAP_CHECK_EQ(STFS_META_SUBJECT_ENTRY_BYTES, 128u,
                 "主体表条目宽度 = 128（B7：地址宽度 u32→u64，两个簇号字段各 +4）");
    CAP_CHECK_EQ(CAP_FULL_CLUSTERS, 129u,
                 "满容量主体表 = 129 簇（跨簇连续对象，无簇链）");
    need = (uint64_t)48u + (uint64_t)CAP_ROWS * CAP_ENTRY_BYTES +
           STFS_META_OBJECT_HEAD_BYTES;
    CAP_CHECK_EQ((need + 4087u) / 4088u, 129u, "派生公式与常量一致");
}

static void test_cap_table_head_negative(void)
{
    stfs_meta_table_head_t th;
    uint32_t full = (uint32_t)(48u + CAP_ROWS * CAP_ENTRY_BYTES);

    printf("[cap-2] 表容器头：容量/长度字段的负对照（分类错误码，不静默截断）\n");
    memset(&th, 0, sizeof(th));
    th.magic = STFS_META_TABLE_MAGIC;
    th.struct_size = (uint32_t)sizeof(th);
    th.version = STFS_META_FORMAT_VERSION;
    th.kind = (uint32_t)STFS_META_OBJ_SUBJECT_TABLE;
    th.capacity = CAP_ROWS;

    /* 正对照：count=3，按 count 编码的最小载荷（48 + 3×120）必须被接受 */
    th.count = 3u;
    CAP_CHECK_EQ(stfs_meta_table_head_check(&th, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                            CAP_ENTRY_BYTES, CAP_ROWS,
                                            (uint32_t)(48u + 3u * CAP_ENTRY_BYTES)),
                 STFS_OK, "按 count 编码的最小载荷被接受");
    /* 向后兼容：旧编码写出的「整表」载荷必须仍被接受 */
    CAP_CHECK_EQ(stfs_meta_table_head_check(&th, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                            CAP_ENTRY_BYTES, CAP_ROWS, full),
                 STFS_OK, "旧编码（整表容量）载荷仍被接受");
    /* 截断：比已用前缀还短 */
    CAP_CHECK_EQ(stfs_meta_table_head_check(&th, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                            CAP_ENTRY_BYTES, CAP_ROWS,
                                            (uint32_t)(48u + 2u * CAP_ENTRY_BYTES)),
                 STFS_ERR_CORRUPT, "载荷短于已用条目 ⇒ CORRUPT");
    /* 非整条目：长度不在条目边界上 */
    CAP_CHECK_EQ(stfs_meta_table_head_check(&th, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                            CAP_ENTRY_BYTES, CAP_ROWS, 48u + 3u * CAP_ENTRY_BYTES - 1u),
                 STFS_ERR_CORRUPT, "载荷长度不在条目边界 ⇒ CORRUPT");
    /* 容量字段被篡改（布局不符） */
    th.capacity = CAP_ROWS - 1u;
    CAP_CHECK_EQ(stfs_meta_table_head_check(&th, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                            CAP_ENTRY_BYTES, CAP_ROWS,
                                            (uint32_t)(48u + 3u * CAP_ENTRY_BYTES)),
                 STFS_ERR_CORRUPT, "容量字段被篡改 ⇒ CORRUPT（不按能读多少算多少）");
    /* count > capacity */
    th.capacity = CAP_ROWS;
    th.count = CAP_ROWS + 1u;
    CAP_CHECK_EQ(stfs_meta_table_head_check(&th, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                            CAP_ENTRY_BYTES, CAP_ROWS, full),
                 STFS_ERR_CORRUPT, "count > capacity ⇒ CORRUPT");
    /* 超出真实容量：声称满容量却只有 1 簇能装下的长度（对象头校验拦下） */
    CAP_CHECK_EQ(stfs_meta_object_clusters_for(full, CAP_PAYLOAD), 129u,
                 "满容量载荷所需簇数 = 129（1 簇的对象装不下 ⇒ 对象头校验必拒）");
}

static void test_cap_dirhead_negative(void)
{
    uint8_t payload[STFS_META_DIR_INIT_BYTES + 4096u];
    stfs_meta_dir_head_t h;
    uint32_t cap = (uint32_t)STFS_META_DIR_INIT_BYTES;

    printf("[cap-3] 目录载荷头：容量字段负对照（纯函数，不依赖目录实现）\n");
    /* 目录载荷头是**自描述**的：entry_cap / attrs_cap / attrs_off 都在盘上，
     * 因此"扩容"不需要改格式；这里只钉住"篡改即分类错误码"。 */
    CAP_CHECK(stfs_meta_dirhead_init(payload, cap, 4u * STFS_META_ATTR_REC_BYTES) != 0u,
              "初始载荷可初始化");
    CAP_CHECK_EQ(stfs_meta_dirhead_validate(payload, cap, &h), STFS_OK, "初始载荷自洽");
    CAP_CHECK_EQ(h.attrs_cap, 4u * STFS_META_ATTR_REC_BYTES, "初始属性槽 = 4（实测第 5 条 NO_SPACE 的根因）");

    /* 篡改 ①：entry_bytes > entry_cap */
    payload[8] = 0xFFu;
    payload[9] = 0xFFu;
    CAP_CHECK_EQ(stfs_meta_dirhead_validate(payload, cap, &h), STFS_ERR_CORRUPT,
                 "entry_bytes > entry_cap ⇒ CORRUPT");
    payload[8] = 0u;
    payload[9] = 0u;

    /* 篡改 ②：attrs_cap 不是整槽 */
    payload[20] = 1u;
    CAP_CHECK_EQ(stfs_meta_dirhead_validate(payload, cap, &h), STFS_ERR_CORRUPT,
                 "attrs_cap 非 152 整槽 ⇒ CORRUPT");
    payload[20] = (uint8_t)((4u * STFS_META_ATTR_REC_BYTES) & 0xFFu);
    payload[21] = (uint8_t)(((4u * STFS_META_ATTR_REC_BYTES) >> 8) & 0xFFu);

    /* 篡改 ③：attrs_off 与条目区不衔接 */
    payload[16] = (uint8_t)((payload[16] + 8u) & 0xFFu);
    CAP_CHECK_EQ(stfs_meta_dirhead_validate(payload, cap, &h), STFS_ERR_CORRUPT,
                 "attrs_off 错位 ⇒ CORRUPT");
    payload[16] = (uint8_t)((payload[16] - 8u) & 0xFFu);
    CAP_CHECK_EQ(stfs_meta_dirhead_validate(payload, cap, &h), STFS_OK, "复位后仍自洽");

    /* 篡改 ④：载荷容量声明超出缓冲区（"超出真实容量"） */
    payload[12] = 0xFFu;
    payload[13] = 0xFFu;
    CAP_CHECK_EQ(stfs_meta_dirhead_validate(payload, cap, &h), STFS_ERR_CORRUPT,
                 "entry_cap 声称超出缓冲 ⇒ CORRUPT");
}

/* ==========================================================================
 * 3. 卷层：≥1000 个对象、跨挂载存续、表对象形状、负对照
 * ========================================================================== */

#define CAP_OBJECTS 1000u

static void test_cap_thousand_objects(void)
{
    cap_vol_t v;
    stfs_volume_info_t info;
    stfs_meta_ledger_verify_result_t vr;
    stfs_meta_object_head_t head;
    const uint8_t *payload = NULL;
    stfs_meta_table_head_t th;
    uint32_t i;
    uint32_t count_before;
    uint64_t expect_payload;
    stfs_status_t rc;

    printf("[cap-4] 整卷 ≥%u 个对象（容量批次的核心目标）\n", (unsigned)CAP_OBJECTS);
    if (!cap_vol_alloc(&v)) {
        CAP_CHECK(0, "测试内存分配失败");
        return;
    }
    rc = cap_make_rw(&v, "cap-obj", &info);
    CAP_CHECK_EQ(rc, STFS_OK, "格式化 + 挂载建表");
    if (rc != STFS_OK) {
        cap_vol_release(&v);
        return;
    }
    CAP_CHECK(stfs_meta_ctx_i(&(v.mctx))->subject_table.rows_capacity >= CAP_OBJECTS,
              "调用方行内存 ≥ 1000（容量不再由格式常量决定）");

    for (i = 0u; i < CAP_OBJECTS; i++) {
        /* 主体 a 唯一即可；1..1000 与 VOLUME(a=0) 不冲突 */
        rc = cap_commit_one(&v, (uint64_t)(i + 1u), 48u);
        if (rc != STFS_OK) {
            printf("  FAIL  第 %u 个对象提交失败：rc=%d\n", (unsigned)(i + 1u), (int)rc);
            g_cap_fails += 1;
            break;
        }
    }
    count_before = stfs_meta_ctx_i(&(v.mctx))->subject_table.head.count;
    CAP_CHECK(count_before >= CAP_OBJECTS, "表内主体数 ≥ 1000（含 VOLUME 内部主体）");
    printf("        · 建满 %u 个对象后表内主体数 = %u（容量 %u）\n",
           (unsigned)CAP_OBJECTS, (unsigned)count_before,
           (unsigned)CAP_ROWS);

    /* 表对象的**盘上形状**：根索引（分片指针数组）+ 每片 1 簇的数据分片 */
    rc = stfs_meta_object_load(&v.mctx, v.mctx.ledger.subject_table_cluster,
                               v.mctx.ledger.subject_table_clusters,
                               (uint32_t)STFS_META_OBJ_SUBJECT_TABLE, &head, &payload);
    CAP_CHECK_EQ(rc, STFS_OK, "读回盘上的根索引对象");
    if (rc == STFS_OK) {
        uint32_t sc = stfs_meta_subject_shard_count_of(&v.mctx, count_before);
        const stfs_meta_subject_root_t *rh =
            (const stfs_meta_subject_root_t *)(const void *)payload;

        expect_payload = (uint64_t)offsetof(stfs_meta_subject_root_t, shard) +
                         sc * (uint32_t)sizeof(stfs_cluster_t);
        CAP_CHECK_EQ(head.owner_a, (uint32_t)STFS_META_SUBJECT_ROLE_ROOT,
                     "根索引对象角色 = ROOT");
        CAP_CHECK_EQ(head.payload_len, expect_payload, "根索引载荷 = 头 + 分片指针数组");
        CAP_CHECK_EQ(head.cluster_count, v.mctx.ledger.subject_table_clusters,
                     "総账里的簇数与对象自述一致");
        memcpy(&th, payload, sizeof(th));
        CAP_CHECK_EQ(th.count, sc, "根索引 count = 分片数");
        CAP_CHECK(th.capacity >= sc, "根索引 capacity ≥ 分片数");
        CAP_CHECK_EQ(rh->total_rows, count_before, "根索引 total_rows = 全表行数");
        printf("        · 根索引：%u 簇 / 载荷 %u B / 分片数 %u / 全表行数 %u\n",
               (unsigned)head.cluster_count, (unsigned)head.payload_len,
               (unsigned)sc, (unsigned)rh->total_rows);
    }

    /* 跨挂载存续：关闭 → 重挂载 → 计数与抽查内容仍在 */
    cap_close(&v);
    rc = cap_open(&v, 0u, 0u, &info);
    CAP_CHECK_EQ(rc, STFS_OK, "重挂载（不建表）");
    if (rc == STFS_OK) {
        stfs_subject_t s;
        uint8_t buf[64];
        uint32_t got = 0u;
        stfs_gen_t gen = 0u;

        CAP_CHECK_EQ(stfs_meta_ctx_i(&(v.mctx))->subject_table.head.count, count_before, "重挂载后主体数不变");
        memset(&s, 0, sizeof(s));
        s.kind = (uint32_t)STFS_SUBJECT_FILE;
        s.a = 500u;
        rc = stfs_meta_subject_read(cap_handle(&v), &s, buf, sizeof(buf), &got, &gen);
        CAP_CHECK_EQ(rc, STFS_OK, "重挂载后抽查第 500 个主体可读");
        CAP_CHECK_EQ(got, 48u, "抽查对象载荷长度一致");
        if (rc == STFS_OK && got == 48u) {
            int same = 1;
            uint32_t k;
            for (k = 0u; k < 48u; k++) {
                if (buf[k] != (uint8_t)(500u + k)) {
                    same = 0;
                }
            }
            CAP_CHECK(same, "抽查对象内容逐字节一致");
        }
    }

    /* ledger 核验：主/副/交叉三项 */
    memset(&vr, 0, sizeof(vr));
    vr.struct_size = (uint32_t)sizeof(vr);
    rc = stfs_meta_ledger_verify(&v.mctx, (uint32_t)STFS_CHECK_METADATA, &vr);
    CAP_CHECK_EQ(rc, STFS_OK, "ledger_verify（METADATA 档）");
    CAP_CHECK_EQ(vr.primary_ok, 1u, "primary_ok = 1");
    CAP_CHECK_EQ(vr.secondary_ok, 1u, "secondary_ok = 1");
    CAP_CHECK_EQ(vr.txn_id_match, 1u, "txn_id_match = 1");
    CAP_CHECK_EQ(vr.subject_table_ok, 1u, "subject_table_ok = 1");

    /* 满容量的**上一半**还必须能继续建（证明"不是到 1000 就止"） */
    for (i = 0u; i < 100u; i++) {
        rc = cap_commit_one(&v, (uint64_t)(10000u + i), 48u);
        if (rc != STFS_OK) {
            printf("  FAIL  继续建第 %u 个对象失败：rc=%d\n", (unsigned)i, (int)rc);
            g_cap_fails += 1;
            break;
        }
    }
    CAP_CHECK_EQ(stfs_meta_ctx_i(&(v.mctx))->subject_table.head.count, count_before + 100u,
                 "继续建 100 个对象后计数正确（仍能继续）");

    cap_close(&v);
    cap_vol_release(&v);
}

static void test_cap_no_space_and_tamper(void)
{
    cap_vol_t v;
    stfs_volume_info_t info;
    stfs_status_t rc;
    uint64_t writes_before;
    stfs_cluster_t tbl;
    uint64_t cbase;
    uint32_t count_saved;

    printf("[cap-5] 负对照：容量满 / 容量字段被篡改\n");
    if (!cap_vol_alloc(&v)) {
        CAP_CHECK(0, "测试内存分配失败");
        return;
    }

    /* --- ① 容量用满：**零设备写**的 NO_SPACE，不静默截断 --- */
    rc = cap_make_rw(&v, "cap-full", &info);
    CAP_CHECK_EQ(rc, STFS_OK, "卷准备（容量负对照）");
    if (rc == STFS_OK) {
        /* 就地伪造"调用方行内存已满"（上限 = 调用方给的 rows_capacity，不再是 4096）：
         * 不真建满，否则测试要跑很久、且按 O(N²) 的 bump 替身要吃掉几十 GB 镜像。 */
        count_saved = stfs_meta_ctx_i(&(v.mctx))->subject_table.head.count;
        stfs_meta_ctx_i(&(v.mctx))->subject_table.head.count = stfs_meta_ctx_i(&(v.mctx))->subject_table.rows_capacity;
        writes_before = v.dev.write_calls;
        rc = cap_commit_one(&v, 7777u, 32u);
        CAP_CHECK_EQ(rc, STFS_ERR_NO_SPACE, "超出调用方行内存 ⇒ NO_SPACE（分类错误码）");
        CAP_CHECK_EQ(v.dev.write_calls, writes_before, "超出容量时**零设备写**（不半提交）");
        /* 失败提交后实现把镜像重同步回盘上可见状态（txn 状态 ABORTED）⇒ 新事务可用，
         * 且"退回真实计数"后能继续写入（不留悬挂事务、不留半新半旧的镜像）。 */
        CAP_CHECK_EQ(stfs_meta_ctx_i(&(v.mctx))->subject_table.head.count, count_saved,
                     "失败提交后镜像重同步回盘上状态（伪造的计数被覆盖）");
        rc = cap_commit_one(&v, 8888u, 32u);
        CAP_CHECK_EQ(rc, STFS_OK, "容量恢复后仍能提交（无悬挂事务）");
    }
    cap_close(&v);

    /* --- ② 改盘上的容量字段 ⇒ CORRUPT --- */
    rc = cap_make_rw(&v, "cap-tamper", &info);
    CAP_CHECK_EQ(rc, STFS_OK, "卷准备（篡改负对照）");
    if (rc != STFS_OK) {
        cap_vol_release(&v);
        return;
    }
    rc = cap_commit_one(&v, 1u, 32u);
    CAP_CHECK_EQ(rc, STFS_OK, "预置一个对象");
    tbl = v.mctx.ledger.subject_table_cluster;
    cbase = cap_cluster_offset(&v, tbl);
    CAP_CHECK(cbase != 0u, "表对象簇号可换算成镜像偏移（换算失败会使下面的篡改打空）");
    cap_close(&v);

    /* capacity 字段：簇头 8 B + 对象头 72 B + 表头内偏移 24 = +104 */
    {
        uint32_t bad = 4095u;
        uint32_t before = 0u, after = 0u;
        uint8_t bytes[4];

        tdev_peek(&v.dev, cbase + 8u + 72u + 24u, &before, 4u);
        CAP_CHECK_EQ(before, (uint32_t)((CAP_PAYLOAD -
                                          offsetof(stfs_meta_subject_root_t, shard)) /
                                          (uint32_t)sizeof(stfs_cluster_t)),
                     "篡改前：盘上容量字段 = 根索引槽数（几何推导）");
        bytes[0] = (uint8_t)(bad & 0xFFu);
        bytes[1] = (uint8_t)((bad >> 8) & 0xFFu);
        bytes[2] = (uint8_t)((bad >> 16) & 0xFFu);
        bytes[3] = (uint8_t)((bad >> 24) & 0xFFu);
        tdev_poke(&v.dev, cbase + 8u + 72u + 24u, bytes, 4u);
        tdev_peek(&v.dev, cbase + 8u + 72u + 24u, &after, 4u);
        CAP_CHECK_EQ(after, bad, "篡改后：盘上容量字段确实 = 4095（篡改真的落盘）");
    }
    rc = cap_open(&v, 0u, 0u, &info);
    CAP_CHECK_EQ(rc, STFS_ERR_CORRUPT, "盘上容量字段被篡改 ⇒ CORRUPT");
    cap_close(&v);
    cap_vol_release(&v);
}

static void test_cap_payload_len_tamper(void)
{
    cap_vol_t v;
    stfs_volume_info_t info;
    stfs_status_t rc;
    stfs_cluster_t tbl;
    uint64_t cbase;
    uint8_t cl[CAP_CLUSTER_SIZE];
    stfs_meta_object_head_t *oh;
    uint32_t k;

    printf("[cap-6] 负对照：对象头 payload_len 篡改（超容量 / 截断）\n");
    if (!cap_vol_alloc(&v)) {
        CAP_CHECK(0, "测试内存分配失败");
        return;
    }
    rc = cap_make_rw(&v, "cap-len", &info);
    CAP_CHECK_EQ(rc, STFS_OK, "卷准备（长度负对照）");
    if (rc != STFS_OK) {
        cap_vol_release(&v);
        return;
    }
    for (k = 0u; k < 4u; k++) {
        rc = cap_commit_one(&v, (uint64_t)(k + 1u), 32u);
        CAP_CHECK_EQ(rc, STFS_OK, "预置对象");
    }
    tbl = v.mctx.ledger.subject_table_cluster;
    cbase = cap_cluster_offset(&v, tbl);
    cap_close(&v);

    /* ① 声称载荷 = 满容量（524 336 B）而对象只有 1 簇 ⇒ 对象头校验必拒。
     *    为"只测长度校验、不测 CRC"，重算对象头 CRC32C。 */
    tdev_peek(&v.dev, cbase, cl, CAP_CLUSTER_SIZE);
    oh = (stfs_meta_object_head_t *)(void *)(cl + 8u);
    oh->payload_len = 48u + CAP_ROWS * CAP_ENTRY_BYTES; /* 524 336 */
    oh->crc32c = stfs_sp_crc32c(cl + 8u, offsetof(stfs_meta_object_head_t, crc32c));
    stfs_st_cluster_seal(cl, CAP_CLUSTER_SIZE);
    tdev_poke(&v.dev, cbase, cl, CAP_CLUSTER_SIZE);
    rc = cap_open(&v, 0u, 0u, &info);
    CAP_CHECK_EQ(rc, STFS_ERR_CORRUPT, "payload_len 声称超出对象簇容量 ⇒ CORRUPT");
    cap_close(&v);

    /* ② 截断：payload_len = 48（丢掉了已用条目）而 count=5 ⇒ 下界校验必拒 */
    tdev_peek(&v.dev, cbase, cl, CAP_CLUSTER_SIZE);
    oh = (stfs_meta_object_head_t *)(void *)(cl + 8u);
    oh->payload_len = 48u;
    oh->crc32c = stfs_sp_crc32c(cl + 8u, offsetof(stfs_meta_object_head_t, crc32c));
    stfs_st_cluster_seal(cl, CAP_CLUSTER_SIZE);
    tdev_poke(&v.dev, cbase, cl, CAP_CLUSTER_SIZE);
    rc = cap_open(&v, 0u, 0u, &info);
    CAP_CHECK_EQ(rc, STFS_ERR_CORRUPT, "载荷被截断到短于已用条目 ⇒ CORRUPT");
    cap_close(&v);

    cap_vol_release(&v);
}

static void test_cap_ext_cluster_count_tamper(void)
{
    cap_vol_t v;
    stfs_volume_info_t info;
    stfs_status_t rc;
    uint64_t secondary;
    uint64_t lbas[2];
    uint32_t k, slot;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    stfs_meta_ledger_ext_t *ext;

    printf("[cap-7] 负对照：总账扩展里的表簇数越界（链/指针越界）\n");
    if (!cap_vol_alloc(&v)) {
        CAP_CHECK(0, "测试内存分配失败");
        return;
    }
    rc = cap_make_rw(&v, "cap-ext", &info);
    CAP_CHECK_EQ(rc, STFS_OK, "卷准备（扩展负对照）");
    if (rc != STFS_OK) {
        cap_vol_release(&v);
        return;
    }
    rc = cap_commit_one(&v, 1u, 32u);
    CAP_CHECK_EQ(rc, STFS_OK, "预置一个对象");
    cap_close(&v);

    secondary = stfs_layout_secondary_ledger_lba((uint64_t)CAP_SECTORS);
    lbas[0] = (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA;
    lbas[1] = secondary;
    for (k = 0u; k < 2u; k++) {
        for (slot = 0u; slot < STFS_META_LEDGER_EXT_SLOTS; slot++) {
            uint64_t off = (lbas[k] + 1u + slot) * 512u;
            uint32_t bad = 0xFFFFu;
            uint32_t crc;

            tdev_peek(&v.dev, off, sec, sizeof(sec));
            ext = (stfs_meta_ledger_ext_t *)(void *)sec;
            ext->subject_table_clusters = bad; /* 远超 MAX_CLUSTERS ⇒ 交叉校验必拒 */
            crc = stfs_sp_crc32c(sec, offsetof(stfs_meta_ledger_ext_t, crc32c));
            ext->crc32c = crc;
            tdev_poke(&v.dev, off, sec, sizeof(sec));
        }
    }
    rc = cap_open(&v, 0u, 0u, &info);
    /* 两种收场都算"分类、不静默"：要么挂载被拒（错误码），要么挂载成功但表指针不可信
     * （tables_present = 0）且写路径一律 RECOVERY_REQUIRED。 */
    if (rc != STFS_OK) {
        CAP_CHECK(rc == STFS_ERR_CORRUPT || rc == STFS_ERR_INVALID_ARG ||
                      rc == STFS_ERR_LEDGER_PRIMARY_CORRUPT,
                  "扩展越界 ⇒ 分类错误码（非静默）");
        printf("        · 挂载被拒：rc=%d\n", (int)rc);
    } else {
        stfs_txn_id_t txn = 0u;
        CAP_CHECK_EQ(v.mctx.status.tables_present, 0u, "扩展不可信 ⇒ tables_present = 0");
        rc = stfs_meta_txn_begin(cap_handle(&v), (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn,
                                 NULL);
        CAP_CHECK_EQ(rc, STFS_ERR_RECOVERY_REQUIRED, "表不可信时写路径 ⇒ RECOVERY_REQUIRED");
        printf("        · 挂载成功但 tables_present=0，写路径 RECOVERY_REQUIRED\n");
        cap_close(&v);
    }
    cap_vol_release(&v);
}

/* ==========================================================================
 * 3b. 单目录容量：块链按需增长（**无固定块数上限**）+ 链指针负对照
 * ========================================================================== */
/*
 * 背景（容量裁定）：旧实现"单目录 = 1 个 2048 B 初始块 + 4 个属性槽"⇒ 第 5 个条目
 * `NO_SPACE`；中间版本又用 `STFS_META_DIR_MAX_CHUNKS = 64` 把目录封在 256 条。
 * 本条用例钉住：**300 条**（需 ≥75 块）能建、能全链枚举、名字逐条正确；
 * 链指针越界/回环 ⇒ 分类错误码（CORRUPT），不崩溃、不静默少看。
 *
 * **按名查找一律走公开 `stfs_meta_dir_enum`**（见 `cap_enum_find`）：原来这 7 处调包内
 * `stfs_meta_dir_find_entry` ⇒ 公开枚举坏了它们照样绿。条目直接建在**根目录**，
 * 这样 `close`/`open` 之后仍能用卷句柄（= 根目录句柄）继续枚举/按名查。
 * （子目录在重挂载后也能枚举：父目录枚举拿 subject → `stfs_meta_slot_alloc` 取句柄，
 *   meta.h:2265；驱动按这个范式逐级走路径，stfs_win.c:8967。本用例只钉公开**枚举**面，
 *   不把「重新取子目录句柄」这另一件事混进同一条判据。）
 */
#define CAP_DIR_ENTRIES 300u
#define CAP_DIR_SLOTS   512u
#define CAP_ENUM_PAGE   128u

/** 在**上下文镜像**里找主体 `{kind, a, b}` 的对象首簇与簇数（找不到返回 0）。 */
static int cap_subject_obj_cluster(cap_vol_t *v, uint32_t kind, uint64_t a, uint32_t b,
                                   stfs_cluster_t *out_cluster, uint32_t *out_clusters)
{
    uint32_t i;

    for (i = 0u; i < stfs_meta_ctx_i(&(v->mctx))->subject_table.head.count; i++) {
        const stfs_meta_subject_entry_t *e = &stfs_meta_ctx_i(&(v->mctx))->subject_table.entries[i];

        if (e->subject.kind == kind && e->subject.a == a && e->subject.b == b) {
            *out_cluster = (stfs_cluster_t)e->obj_cluster;
            *out_clusters = e->obj_clusters;
            return 1;
        }
    }
    return 0;
}

/**
 * 读/写某个目录块头里的**链指针**（`reserved0`，载荷第 28 字节）。
 *
 * 盘上布局：`[8 B 簇头][72 B 对象头][载荷]` ⇒ 链指针在簇内偏移
 * `8 + 72 + 28 = 108`。写回时**重算簇头 CRC32C**（否则读路径先报簇头校验失败，
 * 测不到链指针的判据）。
 */
static uint32_t cap_dir_link_word(cap_vol_t *v, stfs_cluster_t cluster, int write,
                                  uint32_t value)
{
    const uint32_t off = STFS_STORAGE_CLUSTER_HEAD_BYTES +
                         (uint32_t)sizeof(stfs_meta_object_head_t) + 28u;
    uint64_t base = cap_cluster_offset(v, cluster);
    uint8_t *cl = (uint8_t *)malloc(CAP_CLUSTER_SIZE);
    uint32_t old;

    if (cl == NULL || base == 0u) {
        free(cl);
        return 0u;
    }
    tdev_peek(&v->dev, base, cl, CAP_CLUSTER_SIZE);
    old = (uint32_t)cl[off] | ((uint32_t)cl[off + 1u] << 8) |
          ((uint32_t)cl[off + 2u] << 16) | ((uint32_t)cl[off + 3u] << 24);
    if (write != 0) {
        cl[off + 0u] = (uint8_t)(value & 0xffu);
        cl[off + 1u] = (uint8_t)((value >> 8) & 0xffu);
        cl[off + 2u] = (uint8_t)((value >> 16) & 0xffu);
        cl[off + 3u] = (uint8_t)((value >> 24) & 0xffu);
        stfs_st_cluster_seal(cl, CAP_CLUSTER_SIZE);
        tdev_poke(&v->dev, base, cl, CAP_CLUSTER_SIZE);
    }
    free(cl);
    return old;
}

/**
 * **公开面按名查找**：用 `stfs_meta_dir_enum` 顺序枚举（一页 = 一块），在条目名里找 `name`。
 *
 * 为什么容量断言必须走这里：本文件原来用包内的 `stfs_meta_dir_find_entry` 按名查，
 * 于是**公开枚举坏了这 7 条照样绿** —— 那正是「绕过公共入口」的旁路，使用者真正走的
 * 入口（A0 的目录枚举 / 05 的装配）没有任何容量断言在看。公开枚举是顺序面，按名查
 * 只能「枚举 + 比对」，但结论仍是「名字在不在、落在第几块」，等价强度不变。
 *
 * 返回：`STFS_OK` + 命中页号（= 块号，本实现一页恰一块）；全链枚举完未见 ⇒ `NOT_FOUND`；
 *       枚举自身报错（如坏链 ⇒ CORRUPT）原样上抛。
 */
static stfs_status_t cap_enum_find(stfs_handle_t volume, const char *name,
                                   uint32_t *out_page)
{
    stfs_dir_enum_options_t q;
    stfs_dir_enum_result_t r;
    stfs_dir_entry_t ents[CAP_ENUM_PAGE];
    stfs_cursor_t cur;
    uint32_t page = 0u;
    uint32_t k;
    uint32_t nlen = (uint32_t)strlen(name);

    if (out_page != NULL) {
        *out_page = 0u;
    }
    memset(&cur, 0, sizeof(cur));
    for (k = 0u; k < 4096u; k++) {
        stfs_status_t rc;
        uint32_t i;

        memset(&q, 0, sizeof(q));
        q.struct_size = (uint32_t)sizeof(q);
        q.handle = volume;
        q.max_entries = CAP_ENUM_PAGE;
        q.cursor = (k == 0u) ? NULL : &cur;
        memset(&r, 0, sizeof(r));
        r.struct_size = (uint32_t)sizeof(r);
        r.entries = ents;
        rc = stfs_meta_dir_enum(volume, &q, &r);
        if (rc == STFS_ERR_NOT_FOUND) {
            break;
        }
        if (rc != STFS_OK) {
            return rc;
        }
        for (i = 0u; i < r.entry_count; i++) {
            if (ents[i].name_len == nlen && ents[i].name != NULL &&
                memcmp(ents[i].name, name, nlen) == 0) {
                if (out_page != NULL) {
                    *out_page = page;
                }
                return STFS_OK;
            }
        }
        if (r.cursor.more == 0u) {
            break;
        }
        cur = r.cursor;
        page++;
    }
    return STFS_ERR_NOT_FOUND;
}

/**
 * 公开枚举的**全链完整性读数**（链指针损坏的负对照用；返回枚举自己的错误码）：
 * `*out_seen` = 枚举到的活条目数；`*out_good` = 名字良构为 e000..e299 且各只出现一次的条数。
 * 调用方判据：要么如实 `CORRUPT`，要么 `STFS_OK` 且 seen==300 && good==300 ——
 * **坏链不得让公开枚举静默少看/错看**（丢了/串了条目才是假绿）。
 */
static stfs_status_t cap_enum_full(stfs_handle_t volume, uint32_t *out_seen,
                                   uint32_t *out_good)
{
    stfs_dir_enum_options_t q;
    stfs_dir_enum_result_t r;
    stfs_dir_entry_t ents[CAP_ENUM_PAGE];
    uint8_t once[CAP_DIR_ENTRIES];
    stfs_cursor_t cur;
    uint32_t seen = 0u;
    uint32_t good = 0u;
    uint32_t k;
    uint32_t i;

    *out_seen = 0u;
    *out_good = 0u;
    memset(once, 0, sizeof(once));
    memset(&cur, 0, sizeof(cur));
    for (k = 0u; k < 4096u; k++) {
        stfs_status_t rc;

        memset(&q, 0, sizeof(q));
        q.struct_size = (uint32_t)sizeof(q);
        q.handle = volume;
        q.max_entries = CAP_ENUM_PAGE;
        q.cursor = (k == 0u) ? NULL : &cur;
        memset(&r, 0, sizeof(r));
        r.struct_size = (uint32_t)sizeof(r);
        r.entries = ents;
        rc = stfs_meta_dir_enum(volume, &q, &r);
        if (rc == STFS_ERR_NOT_FOUND) {
            break;
        }
        if (rc != STFS_OK) {
            return rc;
        }
        for (i = 0u; i < r.entry_count; i++) {
            uint32_t idx;

            seen++;
            if (ents[i].name_len != 4u || ents[i].name == NULL ||
                ents[i].name[0] != 'e' || ents[i].name[1] < '0' ||
                ents[i].name[1] > '9' || ents[i].name[2] < '0' ||
                ents[i].name[2] > '9' || ents[i].name[3] < '0' ||
                ents[i].name[3] > '9') {
                continue;
            }
            idx = (uint32_t)(ents[i].name[1] - '0') * 100u +
                  (uint32_t)(ents[i].name[2] - '0') * 10u +
                  (uint32_t)(ents[i].name[3] - '0');
            if (idx < CAP_DIR_ENTRIES && once[idx] == 0u) {
                once[idx] = 1u;
                good += 1u;
            }
        }
        if (r.cursor.more == 0u) {
            break;
        }
        cur = r.cursor;
    }
    *out_seen = seen;
    *out_good = good;
    return STFS_OK;
}

static void test_cap_dir_chain(void)
{
    cap_vol_t v;
    stfs_volume_info_t info;
    stfs_meta_handle_slot_t *slots = NULL;
    stfs_dir_enum_options_t eo;
    stfs_dir_enum_result_t er;
    stfs_dir_entry_t *ents = NULL;
    uint8_t *flags = NULL;
    stfs_cursor_t cur;
    stfs_subject_t root_subj;
    stfs_handle_t one_child = STFS_HANDLE_INVALID;
    stfs_cluster_t c0 = 0u, c1 = 0u;
    uint32_t c0n = 0u, c1n = 0u;
    uint32_t created = 0u, seen = 0u, badname = 0u, distinct = 0u, pages = 0u;
    uint32_t old0 = 0u, old1 = 0u;
    uint32_t i, k, ci = 0u;
    uint64_t loads0 = 0u, loads1 = 0u;
    stfs_status_t prc_oob = STFS_ERR_NOT_READY, erc_oob = STFS_ERR_NOT_READY;
    stfs_status_t lrc_oob = STFS_ERR_NOT_READY;
    stfs_status_t prc_gap = STFS_ERR_NOT_READY, erc_gap = STFS_ERR_NOT_READY;
    uint32_t seen_oob = 0u, good_oob = 0u, seen_gap = 0u;
    stfs_status_t rc;

    printf("[cap-8] 单目录 ≥%u 条（每块 4 属性槽 ⇒ 需 ≥%u 块；旧实现 64 块封顶 = 256 条）\n",
           (unsigned)CAP_DIR_ENTRIES, (unsigned)(CAP_DIR_ENTRIES / 4u));
    if (!cap_vol_alloc(&v)) {
        CAP_CHECK(0, "测试内存分配失败");
        return;
    }
    rc = cap_make_rw(&v, "cap-dir", &info);
    CAP_CHECK_EQ(rc, STFS_OK, "卷准备（目录链容量）");
    if (rc != STFS_OK) {
        cap_vol_release(&v);
        return;
    }
    slots = (stfs_meta_handle_slot_t *)malloc(sizeof(stfs_meta_handle_slot_t) * CAP_DIR_SLOTS);
    ents = (stfs_dir_entry_t *)malloc(sizeof(stfs_dir_entry_t) * CAP_ENUM_PAGE);
    flags = (uint8_t *)malloc(CAP_DIR_ENTRIES);
    if (slots == NULL || ents == NULL || flags == NULL) {
        CAP_CHECK(0, "测试内存分配失败（目录链）");
        free(slots); free(ents); free(flags);
        cap_close(&v);
        cap_vol_release(&v);
        return;
    }
    memset(flags, 0, CAP_DIR_ENTRIES);
    stfs_meta_slots_attach(&v.mctx, slots, CAP_DIR_SLOTS);

    /* 300 条**直接建在根目录**：卷句柄即根目录句柄，公开枚举在 close/open 之后仍能枚举根；
     * 子目录的句柄要经「父枚举 → subject → stfs_meta_slot_alloc」两步（meta.h:2265），
     * 那是另一条判据；这里让每个断言的输入都只有「公开枚举」一个面。 */
    for (i = 0u; rc == STFS_OK && i < CAP_DIR_ENTRIES; i++) {
        char nm[8];
        stfs_handle_t child = STFS_HANDLE_INVALID;

        (void)snprintf(nm, sizeof(nm), "e%03u", (unsigned)i);
        rc = stfs_meta_dir_create(cap_handle(&v), cap_handle(&v), nm, 0u, 0u, &child, NULL);
        if (rc != STFS_OK) {
            printf("  FAIL  第 %u 个子目录创建失败：rc=%d\n", (unsigned)(i + 1u), (int)rc);
            g_cap_fails += 1;
            break;
        }
        if (i == 0u) {
            one_child = child;              /* 空目录（后面做 LEGACY=1 空 ≠ 损坏的负对照） */
        }
        created++;
    }
    g_cap_checks += 1;
    CAP_CHECK_EQ(created, CAP_DIR_ENTRIES, "300 个条目全部创建成功（无固定块数上限）");

    /* 全链枚举：一页 = 一块（实现按块边界分页），逐条核对名字 */
    memset(&cur, 0, sizeof(cur));
    memset(&er, 0, sizeof(er));
    er.struct_size = (uint32_t)sizeof(er);
    er.entries = ents;
    memset(&eo, 0, sizeof(eo));
    eo.struct_size = (uint32_t)sizeof(eo);
    eo.handle = cap_handle(&v);          /* 根目录（= 卷句柄） */
    eo.max_entries = CAP_ENUM_PAGE;
    eo.want_subjects = 0u;
    loads0 = stfs_meta_ctx_i(&(v.mctx))->stats.dir_chunk_loads;
    for (k = 0u; k < 4096u; k++) {
        eo.cursor = (k == 0u) ? NULL : &cur;
        rc = stfs_meta_dir_enum(cap_handle(&v), &eo, &er);
        if (rc == STFS_ERR_NOT_FOUND) {
            break;
        }
        if (rc != STFS_OK) {
            printf("  FAIL  链上枚举失败：rc=%d\n", (int)rc);
            g_cap_fails += 1;
            break;
        }
        pages += 1u;
        seen += er.entry_count;
        for (i = 0u; i < er.entry_count; i++) {
            uint32_t idx;
            if (ents[i].name_len != 4u || ents[i].name[0] != 'e' ||
                ents[i].name[1] < '0' || ents[i].name[1] > '9' ||
                ents[i].name[2] < '0' || ents[i].name[2] > '9' ||
                ents[i].name[3] < '0' || ents[i].name[3] > '9') {
                badname += 1u;
                continue;
            }
            idx = (uint32_t)(ents[i].name[1] - '0') * 100u +
                  (uint32_t)(ents[i].name[2] - '0') * 10u +
                  (uint32_t)(ents[i].name[3] - '0');
            if (idx < CAP_DIR_ENTRIES) {
                flags[idx] += 1u;
            } else {
                badname += 1u;
            }
        }
        if (er.cursor.more == 0u) {
            break;
        }
        cur = er.cursor;
    }
    loads1 = stfs_meta_ctx_i(&(v.mctx))->stats.dir_chunk_loads;
    for (i = 0u; i < CAP_DIR_ENTRIES; i++) {
        if (flags[i] == 1u) {
            distinct += 1u;
        }
    }
    CAP_CHECK_EQ(seen, CAP_DIR_ENTRIES, "全链枚举到的活条目数 = 300（不多不少）");
    CAP_CHECK_EQ(badname, 0u, "所有条目名都良构（e000..e299，无空名/串名）");
    CAP_CHECK_EQ(distinct, CAP_DIR_ENTRIES, "300 个名字互不重复且各出现一次");
    printf("        · 枚举页数 = %u（每页一块）· 活条目 = %u · 块读 = %llu（每页恰一次）\n",
           (unsigned)pages, (unsigned)seen, (unsigned long long)(loads1 - loads0));
    CAP_CHECK(pages == CAP_DIR_ENTRIES / 4u && (loads1 - loads0) == (uint64_t)pages,
              "枚举 75 页 / 块读 75 次（按链导航 + 校验没引来额外 I/O；旧 64 块上限确已拆除）");

    /* ★回归（旁路清点 #1）：LEGACY=1 只改「每页先走整链」的成本，不改结论 ——
     * 正常目录仍 rc=0 且首块条目数与默认路径相同；空目录仍 rc=0 / 0 条（空 ≠ 损坏）。 */
    {
        stfs_dir_enum_options_t lq;
        stfs_dir_enum_result_t lr;
        stfs_dir_entry_t lents[CAP_ENUM_PAGE];
        uint8_t lflags[CAP_DIR_ENTRIES];
        stfs_cursor_t lcur;
        stfs_status_t lrc = STFS_OK;
        uint32_t lpages = 0u, lseen = 0u, lbad = 0u, ldistinct = 0u;
        stfs_status_t lrc_e = STFS_OK;

        memset(&lq, 0, sizeof(lq));
        lq.struct_size = (uint32_t)sizeof(lq);
        lq.max_entries = CAP_ENUM_PAGE;
        lq.handle = cap_handle(&v);
        memset(lflags, 0, sizeof(lflags));
        memset(&lcur, 0, sizeof(lcur));
        stfs_meta_dir_enum_set_legacy(1);
        for (k = 0u; k < 4096u; k++) {
            lq.cursor = (k == 0u) ? NULL : &lcur;
            memset(&lr, 0, sizeof(lr));
            lr.struct_size = (uint32_t)sizeof(lr);
            lr.entries = lents;
            lrc = stfs_meta_dir_enum(cap_handle(&v), &lq, &lr);
            if (lrc != STFS_OK) {
                break;
            }
            lpages += 1u;
            lseen += lr.entry_count;
            for (i = 0u; i < lr.entry_count; i++) {
                uint32_t idx;
                if (lents[i].name_len != 4u || lents[i].name[0] != 'e' ||
                    lents[i].name[1] < '0' || lents[i].name[1] > '9' ||
                    lents[i].name[2] < '0' || lents[i].name[2] > '9' ||
                    lents[i].name[3] < '0' || lents[i].name[3] > '9') {
                    lbad += 1u;
                    continue;
                }
                idx = (uint32_t)(lents[i].name[1] - '0') * 100u +
                      (uint32_t)(lents[i].name[2] - '0') * 10u +
                      (uint32_t)(lents[i].name[3] - '0');
                if (idx < CAP_DIR_ENTRIES) {
                    lflags[idx] += 1u;
                } else {
                    lbad += 1u;
                }
            }
            if (lr.cursor.more == 0u) {
                break;
            }
            lcur = lr.cursor;
        }
        stfs_meta_dir_enum_set_legacy(0);
        for (i = 0u; i < CAP_DIR_ENTRIES; i++) {
            if (lflags[i] == 1u) {
                ldistinct += 1u;
            }
        }
        printf("        · LEGACY=1 全链：rc=%d · %u 页 / %u 条 / 良构 %u / 去重 %u（默认 %u 页 / %u 条）\n",
               (int)lrc, (unsigned)lpages, (unsigned)lseen, (unsigned)lbad,
               (unsigned)ldistinct, (unsigned)pages, (unsigned)seen);
        CAP_CHECK(lrc == STFS_OK && lpages == pages && lseen == seen &&
                  lbad == badname && ldistinct == distinct,
                  "LEGACY=1 与默认路逐字一致（页数 / 条目数 / 名字良构 / 去重）");

        lq.handle = one_child;
        lq.cursor = NULL;                      /* 别带上全链那次的游标 */
        memset(&lr, 0, sizeof(lr));
        lr.struct_size = (uint32_t)sizeof(lr);
        lr.entries = lents;
        stfs_meta_dir_enum_set_legacy(1);
        lrc_e = stfs_meta_dir_enum(cap_handle(&v), &lq, &lr);
        stfs_meta_dir_enum_set_legacy(0);
        printf("        · LEGACY=1 空目录：rc=%d / %u 条\n",
               (int)lrc_e, (unsigned)lr.entry_count);
        CAP_CHECK(lrc_e == STFS_OK && lr.entry_count == 0u,
                  "LEGACY=1 空目录：rc=0 且 0 条（空目录 ≠ 坏链）");
    }

    /* 全链按名查找（**走公开 dir_enum**）：首条、末条可命中，未建的名字必须 NOT_FOUND。
     * 这三处原先调包内 `stfs_meta_dir_find_entry` —— 公开枚举坏了它们照样绿。 */
    memset(&root_subj, 0, sizeof(root_subj));
    root_subj.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;   /* 根目录主体 = {FOLDER_LOG, 0, 0} */
    CAP_CHECK_EQ(cap_enum_find(cap_handle(&v), "e000", &ci), STFS_OK,
                 "公开枚举按名找到 e000（dir_enum 顺序面等价于按名查）");
    CAP_CHECK_EQ(ci, 0u, "e000 落在块 0（枚举页 0）");
    CAP_CHECK_EQ(cap_enum_find(cap_handle(&v), "e299", &ci), STFS_OK,
                 "公开枚举按名找到 e299（链尾可达，无静默截断）");
    CAP_CHECK(ci >= CAP_DIR_ENTRIES / 4u - 1u,
              "e299 落在末块（枚举页 ≥74，链确实按需长到 ≥75 块）");
    CAP_CHECK_EQ(cap_enum_find(cap_handle(&v), "eXXX", &ci), STFS_ERR_NOT_FOUND,
                 "公开枚举全链未见未建名字 eXXX ⇒ NOT_FOUND");

    /* 取出块 0 / 块 1 的对象首簇（后面做链指针负对照要用） */
    {
        int have0 = cap_subject_obj_cluster(&v, (uint32_t)STFS_SUBJECT_FOLDER_LOG, root_subj.a,
                                            root_subj.b, &c0, &c0n);
        int have1 = cap_subject_obj_cluster(&v, (uint32_t)STFS_SUBJECT_FOLDER_LOG,
                                            root_subj.a + STFS_META_DIR_EXT_SUBJECT_BASE, 1u, &c1,
                                            &c1n);
        CAP_CHECK(have0 != 0 && c0n > 0u, "镜像里能定位块 0 的对象簇");
        CAP_CHECK(have1 != 0 && c1n > 0u, "镜像里能定位块 1 的对象簇");
    }
    cap_close(&v);

    /* --- 负对照①：链指针**越界** / **中途缺块** ⇒ 按名解析与公开枚举都必须 CORRUPT ---
     * 越界 = 0xFFFFFFF0（远超卷的簇数 ⇒ 导航的防呆上限当场判坏）；
     * 中途缺块 = 999（卷内有这个下标，但块对象不存在 ⇒ 由「块首却读不到」判坏）。
     * 两处都必须**明确 CORRUPT**，不许再「当链尾、少看」。 */
    old0 = cap_dir_link_word(&v, c0, 0, 0u);
    cap_dir_link_word(&v, c0, 1, 0xFFFFFFF0u);
    rc = cap_open(&v, 0u, 0u, &info);
    CAP_CHECK_EQ(rc, STFS_OK, "越界链指针下仍能挂载（只读判定在目录层）");
    if (rc == STFS_OK) {
        stfs_path_resolve_result_t pr;
        stfs_dir_enum_options_t lq;
        stfs_dir_enum_result_t lr;
        stfs_dir_entry_t lents[4];

        memset(&pr, 0, sizeof(pr));
        pr.struct_size = (uint32_t)sizeof(pr);
        prc_oob = stfs_meta_path_resolve(cap_handle(&v), cap_handle(&v), "e000", &pr);
        erc_oob = cap_enum_full(cap_handle(&v), &seen_oob, &good_oob);
        memset(&lq, 0, sizeof(lq));
        lq.struct_size = (uint32_t)sizeof(lq);
        lq.handle = cap_handle(&v);
        lq.max_entries = 4u;
        memset(&lr, 0, sizeof(lr));
        lr.struct_size = (uint32_t)sizeof(lr);
        lr.entries = lents;
        stfs_meta_dir_enum_set_legacy(1);
        lrc_oob = stfs_meta_dir_enum(cap_handle(&v), &lq, &lr);
        stfs_meta_dir_enum_set_legacy(0);
    }
    cap_close(&v);

    /* 中途缺块：先复原再写 999（链声明了一个不存在的块） */
    cap_dir_link_word(&v, c0, 1, old0);
    cap_dir_link_word(&v, c0, 1, 999u);
    rc = cap_open(&v, 0u, 0u, &info);
    if (rc == STFS_OK) {
        stfs_path_resolve_result_t pr;
        stfs_dir_enum_options_t gq;
        stfs_dir_enum_result_t gr;
        stfs_dir_entry_t gents[4];
        stfs_status_t g0;

        memset(&pr, 0, sizeof(pr));
        pr.struct_size = (uint32_t)sizeof(pr);
        prc_gap = stfs_meta_path_resolve(cap_handle(&v), cap_handle(&v), "e000", &pr);
        memset(&gq, 0, sizeof(gq));
        gq.struct_size = (uint32_t)sizeof(gq);
        gq.handle = cap_handle(&v);
        gq.max_entries = 4u;
        memset(&gr, 0, sizeof(gr));
        gr.struct_size = (uint32_t)sizeof(gr);
        gr.entries = gents;
        g0 = stfs_meta_dir_enum(cap_handle(&v), &gq, &gr);   /* 第 0 页（块 0）仍应正常 */
        gq.cursor = &gr.cursor;
        erc_gap = stfs_meta_dir_enum(cap_handle(&v), &gq, &gr); /* 第 1 页（声明 999）⇒ CORRUPT */
        seen_gap = (g0 == STFS_OK && erc_gap == STFS_ERR_CORRUPT) ? 1u : 0u;
    }
    cap_close(&v);
    cap_dir_link_word(&v, c0, 1, old0);            /* 复原 */
    printf("        · 坏链①：越界 → path=%d / 枚举=%d(seen=%u,good=%u) / LEGACY=%d；"
           "缺块 → path=%d / 枚举第2页=%d\n",
           (int)prc_oob, (int)erc_oob, (unsigned)seen_oob, (unsigned)good_oob,
           (int)lrc_oob, (int)prc_gap, (int)erc_gap);
    CAP_CHECK(prc_oob == STFS_ERR_CORRUPT && erc_oob == STFS_ERR_CORRUPT &&
              lrc_oob == STFS_ERR_CORRUPT && prc_gap == STFS_ERR_CORRUPT &&
              erc_gap == STFS_ERR_CORRUPT && seen_gap == 1u,
              "越界 / 中途缺块 ⇒ 按名解析与公开枚举都 CORRUPT（第 0 页仍可列，不许静默少看）");

    /* --- 负对照②：链指针**非递增（回环/自指）** ⇒ 按名解析 CORRUPT；枚举同上不得少看 --- */
    old1 = cap_dir_link_word(&v, c1, 0, 0u);
    cap_dir_link_word(&v, c1, 1, 1u);              /* 块 1 指回块 1：违反严格递增 */
    rc = cap_open(&v, 0u, 0u, &info);
    if (rc == STFS_OK) {
        stfs_path_resolve_result_t pr;
        uint32_t eseen = 0u, egood = 0u;
        stfs_status_t prc, erc;

        memset(&pr, 0, sizeof(pr));
        pr.struct_size = (uint32_t)sizeof(pr);
        prc = stfs_meta_path_resolve(cap_handle(&v), cap_handle(&v), "e299", &pr);
        erc = cap_enum_full(cap_handle(&v), &eseen, &egood);
        printf("        · 坏链②（回环）：path=%d / 默认枚举=%d(seen=%u)\n",
               (int)prc, (int)erc, (unsigned)eseen);
        CAP_CHECK(prc == STFS_ERR_CORRUPT && erc == STFS_ERR_CORRUPT,
                  "链指针回环 ⇒ 按名解析与公开枚举都 CORRUPT（不再静默读完 300 条）");
    }
    cap_close(&v);
    cap_dir_link_word(&v, c1, 1, old1);            /* 复原 */

    /* --- 复原后必须**健康如初**（证明负对照改的就是链指针，且没有残留损坏） --- */
    rc = cap_open(&v, 0u, 0u, &info);
    CAP_CHECK_EQ(rc, STFS_OK, "复原链指针后重挂载");
    if (rc == STFS_OK) {
        CAP_CHECK_EQ(cap_enum_find(cap_handle(&v), "e299", &ci), STFS_OK,
                     "复原后公开枚举仍按名找到链尾 e299（负对照可逆）");
        CAP_CHECK_EQ(cap_enum_find(cap_handle(&v), "e000", &ci), STFS_OK,
                     "复原后公开枚举仍按名找到链头 e000");
    }
    cap_close(&v);

    stfs_meta_slots_attach(&v.mctx, NULL, 0u);
    free(slots);
    free(ents);
    free(flags);
    cap_vol_release(&v);
}

/* ==========================================================================
 * 3c. 主体表**分片边界**：首片装满 → 第 r+1 个主体 → 重挂载仍逐行可读
 * ========================================================================== */
/*
 * 为什么单独钉这个边界：每片行数 = (簇载荷 − 48 B) / `STFS_META_SUBJECT_ENTRY_BYTES`(128 B) = **31**（4 KiB 簇），
 * 所以"第 32 个主体"恰好是**第一次跨片**。这一处历史连踩两坑（且都只在
 * "真从盘上重读分片链"时暴露）：
 *   ① 分片载荷的物化早于"主体 → 对象指针换新"⇒ 盘上分片行里 `obj_cluster == 0`；
 *   ② `chain_load` 里根索引视图 `rh` 指向 `obj_scratch`，读第 s≥1 片时被分片载荷冲掉。
 * 因此断言必须**跨 `close`/`open`**，并**逐行**比对 `obj_cluster`/`obj_clusters`、
 * 再抽查首片与次片的载荷字节——只看内存镜像（不重载）测不出这两条。
 *
 * 另一条同样钉在这里的**宿主契约**（`tools/stfs_use.c::vol_watermark` 的对照面）：
 * 分片对象**只**由根索引可达（总账只指根索引、行镜像里没有它们）⇒ 任何"从盘上
 * 元数据重建分配位图"的宿主都必须把 `subject_chain.slots[0..shard_count)` 算进在用集，
 * 否则会把仍在用的分片簇发出去（历史实测 2026-09-30，4 KiB 簇、**当时每片 33 行的旧宽度**：
 * 写满 4 条目录项后 `watermark: next=41` 恰等于分片 0 的簇号 ⇒ 首片装满后不再重写 ⇒ 重挂载 CORRUPT；
 * **B8 复算后每片 31 行**（机器钉在 `test_cap_shard_boundary` 的
 * `CAP_CHECK_EQ(r, STFS_META_SUBJECT_SHARD_ROWS(CAP_PAYLOAD), …)`），跨片点 = 第 **32** 个主体）。
 */

typedef struct cap_row_snap {
    uint32_t kind;
    uint64_t a;
    uint64_t b;
    uint32_t obj_cluster;
    uint32_t obj_clusters;
} cap_row_snap_t;

/** 把当前**内存镜像**逐行快照下来（重挂载后逐字段比对）。 */
static void cap_snap_rows(const cap_vol_t *v, cap_row_snap_t *out)
{
    uint32_t i;

    for (i = 0u; i < stfs_meta_ctx_i(&(v->mctx))->subject_table.head.count; i++) {
        const stfs_meta_subject_entry_t *e = &stfs_meta_ctx_i(&(v->mctx))->subject_table.entries[i];

        out[i].kind = e->subject.kind;
        out[i].a = e->subject.a;
        out[i].b = e->subject.b;
        out[i].obj_cluster = e->obj_cluster;
        out[i].obj_clusters = e->obj_clusters;
    }
}

static void test_cap_shard_boundary(void)
{
    cap_vol_t v;
    stfs_volume_info_t info;
    stfs_meta_object_head_t head;
    stfs_meta_table_head_t th;
    const uint8_t *payload = NULL;
    cap_row_snap_t *snap = NULL;
    uint32_t r, rows_cap, base_rows, i, mismatch = 0u, zero_obj = 0u, shard_rows[2];
    stfs_status_t rc;

    printf("[cap-9] 主体表**分片边界**：首片装满 → 第 %u 个主体 → 重挂载仍逐行可读\n",
           (unsigned)(STFS_META_SUBJECT_SHARD_ROWS(CAP_PAYLOAD) + 1u));
    if (!cap_vol_alloc(&v)) {
        CAP_CHECK(0, "测试内存分配失败");
        return;
    }
    rc = cap_make_rw(&v, "cap-shard", &info);
    CAP_CHECK_EQ(rc, STFS_OK, "卷准备（分片边界）");
    if (rc != STFS_OK) {
        cap_vol_release(&v);
        return;
    }
    r = stfs_meta_subject_rows_per_shard(&v.mctx);
    rows_cap = stfs_meta_ctx_i(&(v.mctx))->subject_table.rows_capacity;
    CAP_CHECK_EQ(r, (uint32_t)STFS_META_SUBJECT_SHARD_ROWS(CAP_PAYLOAD),
                 "每片行数 = 由簇载荷推导（4 KiB 簇 = 31；旧宽度 120 B 时是 33）");
    CAP_CHECK(rows_cap > r + 2u, "调用方行内存装得下两片以上（容量只受调用方内存约束）");
    snap = (cap_row_snap_t *)malloc(sizeof(cap_row_snap_t) * (size_t)(r + 2u));
    if (snap == NULL) {
        CAP_CHECK(0, "测试内存分配失败（行快照）");
        cap_close(&v);
        cap_vol_release(&v);
        return;
    }

    /* --- ① 把首片**装满**（表内已有 VOLUME 一行） -------------------------- */
    base_rows = stfs_meta_ctx_i(&(v.mctx))->subject_table.head.count;
    CAP_CHECK(base_rows >= 1u, "建表后表内已有内部主体（VOLUME）");
    for (i = base_rows; i < r; i++) {
        rc = cap_commit_one(&v, (uint64_t)(1000u + i), 48u);
        if (rc != STFS_OK) {
            printf("  FAIL  填满首片时第 %u 个主体失败：rc=%d\n", (unsigned)i, (int)rc);
            g_cap_fails += 1;
            break;
        }
    }
    CAP_CHECK_EQ(stfs_meta_ctx_i(&(v.mctx))->subject_table.head.count, r, "首片恰好装满（行数 = 每片行数）");
    CAP_CHECK_EQ(stfs_meta_ctx_i(&(v.mctx))->subject_chain.shard_count, 1u, "装满首片后仍只有 1 片");
    CAP_CHECK(stfs_meta_subject_shard_count_of(&v.mctx, r) == 1u, "shard_count_of(满首片) == 1");
    cap_snap_rows(&v, snap);
    for (i = 0u; i < r; i++) {
        if (snap[i].obj_clusters != 0u && snap[i].obj_cluster == 0u) {
            zero_obj += 1u; /* obj_clusters != 0 却首簇 = 0 ⇒ 指针丢失 */
        }
    }
    CAP_CHECK_EQ(zero_obj, 0u, "首片内每行的 (首簇, 簇数) 成对自洽（无 obj_cluster==0 的半行）");

    /* --- ② 建**第 r+1 个**主体：第一次跨片 --------------------------------- */
    rc = cap_commit_one(&v, 5000u, 48u);
    CAP_CHECK_EQ(rc, STFS_OK, "建第 r+1 个主体（触发新分片）");
    CAP_CHECK_EQ(stfs_meta_ctx_i(&(v.mctx))->subject_table.head.count, r + 1u, "表内行数 = 每片行数 + 1");
    CAP_CHECK_EQ(stfs_meta_ctx_i(&(v.mctx))->subject_chain.shard_count, 2u, "首片满后**按需长出新分片**（2 片）");
    CAP_CHECK(stfs_meta_ctx_i(&(v.mctx))->subject_chain.slots[0].cluster != 0u, "分片 0 有对象首簇");
    CAP_CHECK(stfs_meta_ctx_i(&(v.mctx))->subject_chain.slots[1].cluster != 0u, "分片 1 有对象首簇");
    CAP_CHECK(stfs_meta_ctx_i(&(v.mctx))->subject_chain.slots[0].cluster != stfs_meta_ctx_i(&(v.mctx))->subject_chain.slots[1].cluster,
              "两片不共用同一个簇（不重叠）");

    /* 盘上形状：根索引（1 簇）记 2 个分片首簇；两片各自 1 簇、owner_b = 片号 */
    rc = stfs_meta_object_load(&v.mctx, v.mctx.ledger.subject_table_cluster,
                               v.mctx.ledger.subject_table_clusters,
                               (uint32_t)STFS_META_OBJ_SUBJECT_TABLE, &head, &payload);
    CAP_CHECK_EQ(rc, STFS_OK, "读回盘上的根索引对象");
    if (rc == STFS_OK) {
        const stfs_meta_subject_root_t *rh =
            (const stfs_meta_subject_root_t *)(const void *)payload;

        memcpy(&th, payload, sizeof(th));
        CAP_CHECK_EQ(head.owner_a, (uint32_t)STFS_META_SUBJECT_ROLE_ROOT, "根索引角色 = ROOT");
        CAP_CHECK_EQ(th.count, 2u, "根索引 count = 2 个分片");
        CAP_CHECK_EQ(rh->total_rows, r + 1u, "根索引 total_rows = 全表行数");
        CAP_CHECK_EQ(rh->shard[0], stfs_meta_ctx_i(&(v.mctx))->subject_chain.slots[0].cluster,
                     "根索引 shard[0] == 内存索引");
        CAP_CHECK_EQ(rh->shard[1], stfs_meta_ctx_i(&(v.mctx))->subject_chain.slots[1].cluster,
                     "根索引 shard[1] == 内存索引");
        shard_rows[0] = r;
        shard_rows[1] = (r + 1u) - r;
    } else {
        shard_rows[0] = 0u;
        shard_rows[1] = 0u;
    }
    for (i = 0u; i < 2u; i++) {
        stfs_meta_object_head_t sh;
        const uint8_t *shp = NULL;
        stfs_cluster_t cl = stfs_meta_ctx_i(&(v.mctx))->subject_chain.slots[i].cluster;

        rc = stfs_meta_object_load(&v.mctx, cl, 1u, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                   &sh, &shp);
        CAP_CHECK_EQ(rc, STFS_OK, "分片对象可读（1 簇）");
        if (rc != STFS_OK) {
            continue;
        }
        memcpy(&th, shp, sizeof(th));
        CAP_CHECK_EQ(sh.owner_a, (uint32_t)STFS_META_SUBJECT_ROLE_SHARD, "分片角色 = SHARD");
        CAP_CHECK_EQ(sh.owner_b, i, "分片片号 = owner_b");
        CAP_CHECK_EQ(th.capacity, r, "分片容量 = 每片行数");
        if (shard_rows[i] != 0u) {
            CAP_CHECK_EQ(th.count, shard_rows[i], "分片已用行数与全表行数推导一致");
        }
    }

    /* --- ③ 快照当前镜像，然后**重挂载**（真从盘上重读分片链） ---------------- */
    cap_snap_rows(&v, snap);
    cap_close(&v);
    rc = cap_open(&v, 0u, 0u, &info);
    CAP_CHECK_EQ(rc, STFS_OK, "重挂载（不建表）：分片链可读");
    if (rc == STFS_OK) {
        stfs_subject_t s;
        uint8_t buf[64];
        uint32_t got = 0u;
        stfs_gen_t gen = 0u;
        uint32_t k;

        CAP_CHECK_EQ(stfs_meta_ctx_i(&(v.mctx))->subject_table.head.count, r + 1u, "重挂载后行数不变");
        CAP_CHECK_EQ(stfs_meta_ctx_i(&(v.mctx))->subject_chain.shard_count, 2u, "重挂载后分片数不变");
        for (k = 0u; k < r + 1u; k++) {
            const stfs_meta_subject_entry_t *e = &stfs_meta_ctx_i(&(v.mctx))->subject_table.entries[k];

            if (e->subject.kind != snap[k].kind || e->subject.a != snap[k].a ||
                e->subject.b != snap[k].b || e->obj_cluster != snap[k].obj_cluster ||
                e->obj_clusters != snap[k].obj_clusters) {
                mismatch += 1u;
            }
        }
        CAP_CHECK_EQ(mismatch, 0u,
                     "重挂载后**逐行**（kind/a/b + 对象首簇 + 簇数）与快照一致");
        /* 跨片抽查：首片第 1 行（a=1001）与次片唯一一行（a=5000）的载荷必须读得出来 */
        memset(&s, 0, sizeof(s));
        s.kind = (uint32_t)STFS_SUBJECT_FILE;
        s.a = 1001u;
        got = 0u;
        rc = stfs_meta_subject_read(cap_handle(&v), &s, buf, sizeof(buf), &got, &gen);
        CAP_CHECK_EQ(rc, STFS_OK, "重挂载后首片主体可读");
        CAP_CHECK_EQ(got, 48u, "首片主体载荷长度一致");
        memset(&s, 0, sizeof(s));
        s.kind = (uint32_t)STFS_SUBJECT_FILE;
        s.a = 5000u;
        got = 0u;
        rc = stfs_meta_subject_read(cap_handle(&v), &s, buf, sizeof(buf), &got, &gen);
        CAP_CHECK_EQ(rc, STFS_OK, "重挂载后**次片**主体可读（跨片指针不丢）");
        CAP_CHECK_EQ(got, 48u, "次片主体载荷长度一致");
        if (rc == STFS_OK && got == 48u) {
            int same = 1;
            for (k = 0u; k < 48u; k++) {
                if (buf[k] != (uint8_t)(5000u + k)) {
                    same = 0;
                }
            }
            CAP_CHECK(same, "次片主体内容逐字节一致");
        }
    }

    free(snap);
    cap_close(&v);
    cap_vol_release(&v);
}
/* ============================================================================
 * cap-slot：STFS_META_SLOT_MAX = 8 —— 满额 8 / 超限 9 的边界
 *
 * 为什么要这条（2026-11-10 覆盖率审计）：本常量在测试源里**零引用** ⇒ 满额路径
 * 从没被执行过。纪律：**必须打印实测条目数**，不打印 = 没测。
 * ========================================================================== */
static void test_cap_slot_max_boundary(void)
{
    cap_vol_t                 v;
    stfs_volume_info_t        info;
    stfs_meta_handle_slot_t  *slots;
    stfs_handle_t             made[STFS_META_SLOT_MAX + 2u];
    uint32_t                  i, ok = 0u;
    stfs_status_t             rc;
    stfs_status_t             rc_over = STFS_OK;

    printf("[cap-slot] STFS_META_SLOT_MAX=%u ⇒ 满额 %u / 超限 %u\n",
           (unsigned)STFS_META_SLOT_MAX, (unsigned)STFS_META_SLOT_MAX,
           (unsigned)(STFS_META_SLOT_MAX + 1u));
    if (!cap_vol_alloc(&v)) {
        CAP_CHECK(0, "测试内存分配失败（slot 边界）");
        return;
    }
    rc = cap_make_rw(&v, "cap-slot", &info);
    CAP_CHECK_EQ(rc, STFS_OK, "卷准备（slot 边界）");
    if (rc != STFS_OK) {
        cap_vol_release(&v);
        return;
    }
    slots = (stfs_meta_handle_slot_t *)malloc(sizeof(stfs_meta_handle_slot_t) * STFS_META_SLOT_MAX);
    if (slots == NULL) {
        CAP_CHECK(0, "测试内存分配失败（slots）");
        cap_close(&v);
        cap_vol_release(&v);
        return;
    }
    stfs_meta_slots_attach(&v.mctx, slots, STFS_META_SLOT_MAX);
    for (i = 0u; i < STFS_META_SLOT_MAX + 1u; i++) {
        char nm[16];
        stfs_handle_t child = STFS_HANDLE_INVALID;

        (void)snprintf(nm, sizeof(nm), "s%u", (unsigned)i);
        rc = stfs_meta_dir_create(cap_handle(&v), cap_handle(&v), nm, 0u, 0u, &child, NULL);
        if (rc == STFS_OK) {
            made[ok++] = child;
        } else if (i < STFS_META_SLOT_MAX) {
            printf("  FAIL  满额前就失败：n=%u rc=%d\n", (unsigned)(i + 1u), (int)rc);
        } else {
            rc_over = rc;
        }
    }
    printf("  [cap-slot] 实测 metric n_ok=%u（上限 %u），超限 rc=%d\n",
           (unsigned)ok, (unsigned)STFS_META_SLOT_MAX, (int)rc_over);
    CAP_CHECK_EQ(ok, STFS_META_SLOT_MAX, "满额条目数 == STFS_META_SLOT_MAX（实测值见上一行）");
    CAP_CHECK(rc_over != STFS_OK, "超限第 9 个必须失败（不许越界写）");
    for (i = 0u; i < ok; i++) {
        stfs_meta_handle_slot_t *sl = stfs_meta_slot_of(made[i], cap_handle(&v));
        if (sl != NULL) {
            stfs_meta_slot_free(sl);
        }
    }
    free(slots);
    cap_close(&v);
    cap_vol_release(&v);
}

/* ==========================================================================
 * 4. main
 * ========================================================================== */

/* ==========================================================================
 * 3c. 回归：目录里最后一条活条目被删掉之后，枚举必须停（2026-12-15 挂死）
 * ==========================================================================
 * 现场：ls 在「删掉目录里唯一文件」之后永久不返回（只读挂载，30 s+ 超时）。
 * 原因：新路导航在末块且没有活条目时只置 cont_after=0，随后 local=0 且 n==0
 * 继续循环 ⇒ 重读同一块（ci 不变）⇒ 死循环。末块没有下一块可看，必须停。
 * 判据是「它在有限步内返回」：返回即说明没有转圈（改前挂死在这里；只留结构化
 * 兜底时会报 CORRUPT ⇒ 下面的 OK 断言红）。
 */
static void test_cap_enum_all_tombstone_tail(void)
{
    cap_vol_t v;
    stfs_volume_info_t info;
    stfs_meta_handle_slot_t *slots = NULL;
    stfs_dir_enum_options_t eo;
    stfs_dir_enum_result_t er;
    stfs_dir_entry_t ents[CAP_ENUM_PAGE];
    stfs_subject_t affected[8];
    uint32_t ac = 0u;
    stfs_handle_t dh = STFS_HANDLE_INVALID;
    stfs_handle_t xh = STFS_HANDLE_INVALID;
    uint64_t loads0;
    stfs_status_t rc;

    printf("[cap-9] 末块全是墓碑：枚举必须停下来（2026-12-15 挂死回归）\n");
    if (!cap_vol_alloc(&v)) {
        CAP_CHECK(0, "测试内存分配失败");
        return;
    }
    rc = cap_make_rw(&v, "cap-tomb", &info);
    CAP_CHECK_EQ(rc, STFS_OK, "卷准备（末块墓碑）");
    if (rc != STFS_OK) {
        cap_vol_release(&v);
        return;
    }
    slots = (stfs_meta_handle_slot_t *)malloc(sizeof(stfs_meta_handle_slot_t) * CAP_DIR_SLOTS);
    if (slots == NULL) {
        CAP_CHECK(0, "测试内存分配失败（槽）");
        cap_close(&v);
        cap_vol_release(&v);
        return;
    }
    stfs_meta_slots_attach(&v.mctx, slots, CAP_DIR_SLOTS);
    stfs_meta_dir_enum_set_legacy(0);          /* 新路（默认） */

    rc = stfs_meta_dir_create(cap_handle(&v), cap_handle(&v), "d", 0u, 0u, &dh, NULL);
    CAP_CHECK_EQ(rc, STFS_OK, "建目录 d（拿句柄）");
    rc = stfs_meta_dir_create(cap_handle(&v), dh, "x", 0u, 0u, &xh, NULL);
    CAP_CHECK_EQ(rc, STFS_OK, "d 里建子目录 x（目录块的唯一活条目）");
    ac = 8u;
    memset(affected, 0, sizeof(affected));
    rc = stfs_meta_dir_remove(cap_handle(&v), dh, "x", 0u, 0u, affected, &ac);
    CAP_CHECK_EQ(rc, STFS_OK, "删掉 x（末块只剩墓碑）");

    memset(&er, 0, sizeof(er));
    er.struct_size = (uint32_t)sizeof(er);
    er.entries = ents;
    memset(&eo, 0, sizeof(eo));
    eo.struct_size = (uint32_t)sizeof(eo);
    eo.handle = dh;
    eo.max_entries = CAP_ENUM_PAGE;
    loads0 = stfs_meta_ctx_i(&(v.mctx))->stats.dir_chunk_loads;
    rc = stfs_meta_dir_enum(cap_handle(&v), &eo, &er);   /* 改前：这里死循环 */
    CAP_CHECK_EQ(rc, STFS_OK, "末块全墓碑：枚举返回 OK（不是挂死、不是 CORRUPT）");
    CAP_CHECK_EQ(er.entry_count, 0u, "末块全墓碑：本页 0 条");
    CAP_CHECK_EQ(er.cursor.more, 0u, "末块全墓碑：more=0（没有下一块）");
    CAP_CHECK(stfs_meta_ctx_i(&(v.mctx))->stats.dir_chunk_loads - loads0 <= 2u,
              "末块全墓碑：只读了一次块（没有转圈重读）");
    printf("        · 块读增量 = %llu\n",
           (unsigned long long)(stfs_meta_ctx_i(&(v.mctx))->stats.dir_chunk_loads - loads0));

    /* 负对照：再枚举一次仍然 OK/0 条（不依赖上一次调用残留的状态）。 */
    rc = stfs_meta_dir_enum(cap_handle(&v), &eo, &er);
    CAP_CHECK_EQ(rc, STFS_OK, "再枚举一次：仍返回 OK（幂等，不是只第一次才不挂）");
    CAP_CHECK_EQ(er.entry_count, 0u, "再枚举一次：仍 0 条");

    free(slots);
    cap_close(&v);
    cap_vol_release(&v);
}


int main(void)
{
    printf("=== 包 40 容量批次自测（test_capacity.c）===\n");
    printf("主体表容量 = %u（旧 32）· 单对象簇数上限 = %u（旧 2）· "
           "满容量表 = %u 簇\n\n",
           (unsigned)CAP_ROWS,
           (unsigned)STFS_META_OBJECT_MAX_CLUSTERS,
           (unsigned)CAP_FULL_CLUSTERS);

    test_cap_constants();
    test_cap_table_head_negative();
    test_cap_dirhead_negative();
    test_cap_thousand_objects();
    test_cap_no_space_and_tamper();
    test_cap_payload_len_tamper();
    test_cap_ext_cluster_count_tamper();
    test_cap_dir_chain();
    test_cap_enum_all_tombstone_tail();
    test_cap_shard_boundary();
    test_cap_slot_max_boundary();

    printf("\n容量批次自测：%d 项检查 / %d 失败\n", g_cap_checks, g_cap_fails);
    return (g_cap_fails == 0) ? 0 : 1;
}
