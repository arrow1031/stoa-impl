/*
 * adversarial_probe.c — 对抗性挑刺的**宿主探针**（接口误用 / 边界 / 填满）
 * ============================================================================
 * 归属：`stoa-impl/tools/`（**共享工程工具**，归底层/统筹；与 `stfs_image.c` 同类）。
 * 加性：新文件，不改任何既有脚本/工具/库的语义。
 *
 * 它做什么：把"调用方用错接口"与"卷被填满/设备太小"这两类**对抗性**输入，直接打到
 * 公开 API 上，并把**返回码**原样报出来。三条纪律：
 *   · **只经公开面调用**（safepath.h / storage.h / meta.h / journal.h）；
 *   · **不捕获崩溃**：用错就该有分类错误码；崩溃＝真 BUG，由宿主脚本按退出码看
 *     （本程序不装 SEH/信号处理器——那会把"崩溃"洗成"通过"）；
 *   · **不写断言**：库受"零断言"约束，本探针也不替它开口子。
 *
 * 子命令：
 *   adversarial_probe misuse                     纯接口误用（不需要镜像；无设备面）
 *   adversarial_probe ro <img> [--cluster K]     只读绑定 + 边界探针 + 越界读回
 *   adversarial_probe rw <img> [--cluster K]     读写绑定 + **填到满**（期望 NO_SPACE）
 *
 * 退出码 = 失败项数（0 = 全过）；宿主脚本据此判红/绿，并单独看是否发生**崩溃退出码**。
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "safepath.h"
#include "stfs_disk_layout.h"
#include "storage.h"
#include "stfs_storage_layout.h"
#include "meta.h"
#include "stfs_meta_layout.h"
#include "journal.h"
#include "stfs_journal_layout.h"
#include "d0_format.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ADV_CLUSTER_DEFAULT 4096u
#define ADV_SECTOR 512u
#define ADV_BMP_SLOTS 8u
#define ADV_SLOTS 64u

/* B04：40 的 `opts.struct_size` 闸门是**加性**的 —— 下限 = v1.3.0 之前的布局末端（= 64），
 * 与 `40-元数据引擎/ledger.c` 的 `STFS_META_OPEN_OPTS_MIN_BYTES`、05 的
 * `STFS_VOLUME_OPEN_OPTS_MIN_BYTES` 同一推导点。旧写法 `sizeof(opts)-1 = 111` 是**合法旧尺寸**
 * （>= 64）⇒ 被放行到后面的设备/参数闸门，拿到 INVALID_ARG 而不是 STRUCT_SIZE_INVALID。
 * 负例必须打在下限之下：`MIN_BYTES - 1 = 63`。 */
#define ADV_OPEN_OPTS_MIN_BYTES \
    ((uint32_t)(offsetof(stfs_volume_open_options_t, reserved2) + \
                sizeof(((stfs_volume_open_options_t *)0)->reserved2)))

static int g_pass, g_fail;
/* 2026-12-17：前向声明——D00 段（:1046）在它的定义（:1812）之前用它（--skip-slot-test 开关）。 */
static int g_skip_slot_test;
/* 最近一次被调用的返回码（check_rc 用；崩溃时不会走到这里，正是我们要的）。 */
static stfs_status_t g_rc;

/* ---------------------------------------------------------------- 报告 */

static const char *rc_name(stfs_status_t rc)
{
    switch (rc) {
    case STFS_OK:                            return "OK";
    case STFS_ERR_NOT_READY:                 return "NOT_READY";
    case STFS_ERR_BUSY:                      return "BUSY";
    case STFS_ERR_TIMEOUT:                   return "TIMEOUT";
    case STFS_ERR_NOT_SUPPORTED:             return "NOT_SUPPORTED";
    case STFS_ERR_VERSION_MISMATCH:          return "VERSION_MISMATCH";
    case STFS_ERR_CORRUPT:                   return "CORRUPT";
    case STFS_ERR_NOT_MOUNTED:               return "NOT_MOUNTED";
    case STFS_ERR_ALREADY_MOUNTED:           return "ALREADY_MOUNTED";
    case STFS_ERR_ABI_MISMATCH:              return "ABI_MISMATCH";
    case STFS_ERR_STRUCT_SIZE_INVALID:       return "STRUCT_SIZE_INVALID";
    case STFS_ERR_INVALID_ARG:               return "INVALID_ARG";
    case STFS_ERR_INVALID_PATH:              return "INVALID_PATH";
    case STFS_ERR_INVALID_HANDLE:            return "INVALID_HANDLE";
    case STFS_ERR_BUFFER_TOO_SMALL:          return "BUFFER_TOO_SMALL";
    case STFS_ERR_ALIGN_INVALID:             return "ALIGN_INVALID";
    case STFS_ERR_NOT_FOUND:                 return "NOT_FOUND";
    case STFS_ERR_NO_SPACE:                  return "NO_SPACE";
    case STFS_ERR_READ_ONLY:                 return "READ_ONLY";
    case STFS_ERR_LEDGER_PRIMARY_CORRUPT:    return "LEDGER_PRIMARY_CORRUPT";
    case STFS_ERR_LEDGER_SECONDARY_CORRUPT:  return "LEDGER_SECONDARY_CORRUPT";
    case STFS_ERR_RECOVERY_REQUIRED:         return "RECOVERY_REQUIRED";
    case STFS_ERR_INTEGRITY_UNCERTAIN:       return "INTEGRITY_UNCERTAIN";
    default:                                 return "?";
    }
}

static void ok(const char *id, const char *what, const char *detail)
{
    g_pass++;
    printf("  OK    [%s] %s%s%s\n", id, what, detail ? "  —— " : "", detail ? detail : "");
}

static void bad(const char *id, const char *what, const char *detail)
{
    g_fail++;
    printf("  FAIL  [%s] %s%s%s\n", id, what, detail ? "  —— " : "", detail ? detail : "");
}

/** 断言返回码落在期望集合里（最多 3 个）。 */
static void check_rc(const char *id, const char *what, const char *expect,
                     stfs_status_t a, stfs_status_t b, stfs_status_t c)
{
    char d[256];
    int hit = (g_rc == a) || (b != 12345 && g_rc == b) || (c != 12345 && g_rc == c);
    snprintf(d, sizeof(d), "实测 %s(%d)  期望 %s", rc_name(g_rc), (int)g_rc, expect);
    if (hit) {
        ok(id, what, d);
    } else {
        bad(id, what, d);
    }
}

/** 断言：返回码必须**不是** 0（不做具体分类的场合）。 */
static void check_not_ok(const char *id, const char *what, const char *expect)
{
    char d[256];
    snprintf(d, sizeof(d), "实测 %s(%d)  期望 %s", rc_name(g_rc), (int)g_rc, expect);
    if (g_rc != STFS_OK) {
        ok(id, what, d);
    } else {
        bad(id, what, d);
    }
}

static void check_bool(const char *id, const char *what, int cond, const char *detail)
{
    if (cond) {
        ok(id, what, detail);
    } else {
        bad(id, what, detail);
    }
}

static void check_u64(const char *id, const char *what, unsigned long long got,
                      unsigned long long want)
{
    char d[256];
    snprintf(d, sizeof(d), "实测 %llu  期望 %llu", got, want);
    check_bool(id, what, got == want, d);
}

/* ---------------------------------------------------------------- 卷骨架 */

/*
 * 与 `tools/stfs_image.c` 的 `img_*` 同构（那份是工具的实现，本探针**不复制它的库调用权威**，
 * 只是把"调用方要提供的内存"再摆一遍）。差异只有两点（都是本探针要的东西）：
 *   · 分配器带**记账**：记录每次 alloc 的请求与游标，便于断言"从未超限"；
 *   · 可把 `query_states` 置 NULL —— 那是"未绑定通道"的对抗输入。
 */
typedef struct {
    stfs_cluster_t next;
    stfs_cluster_t limit;
    uint64_t       calls;          /* alloc 调用次数 */
    uint64_t       requested;      /* 累计请求簇数 */
    uint64_t       max_end;        /* max(next + count)：**最大触及边界**（越界判据，只在成功时更新） */
    uint64_t       over_limit;     /* 被拒的"放不下"请求数：分配器**履行契约**，不是越额（见 D03） */
    uint64_t       over_start;     /* 请求**起始点**已落在额度外的次数（**观察量**，见 D03b 的设计说明） */
    uint8_t       *issued;         /* 位图：宿主**已交出**的簇（1=已交出）—— D03b 宿主交付义务 */
    uint64_t       issued_bytes;   /* issued 位图字节数 */
    uint64_t       dup_issued;     /* 同一簇被**交出两次**的次数（真 BUG：重复分配 ⇒ 数据损坏级） */
    uint32_t       inject_dup;     /* 有牙自检：ADV_INJECT_DUP 置位时故意重复交出一次 */
    uint32_t       dup_injected;   /* 已注入过（只注入一次） */
    int            provide_query;  /* 0 = 不装 query_states（未绑定通道） */
    int            trace;          /* 1 = 打印每次分配（诊断用） */
    uint32_t       last_count;
    uint32_t       last_purpose;
    uint64_t       last_next;
    int            last_rc;
} adv_alloc_t;

static stfs_status_t adv_alloc(void *cookie, uint32_t count, uint32_t purpose,
                               stfs_cluster_t *out_cluster)
{
    adv_alloc_t *a = (adv_alloc_t *)cookie;
    if (a == NULL || out_cluster == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    a->calls++;
    a->requested += count;
    a->last_count = count;
    a->last_purpose = purpose;
    a->last_next = a->next;
    /* ★★ 设计级修法（人类裁定 2026-10-01：「从设计上避免这种问题」）—— **责任归位**。
     *
     * 原判据（R11，2026-09-30）把不变量放在「**FS 的请求起始点**」上：next >= limit 记一次。
     * 但 `next` 是**宿主私有游标**，FS **无从知晓** ⇒ 那是 FS **无法保证**的判据 ✗；
     * 且它与 [D06]（额度耗尽后**必须**如实 NO_SPACE ⇒ 那次请求必须发生）**结构性冲突**：
     * 只要填充恰好顶到 limit，两条**不可能同时成立** ⇒ 判据恒红或恒绿，两头都不对。
     * （实测取证：.tools/pret13-trace.log 填到 limit-1 ⇒ over_start=0；
     *   .tools/adv-trace-e2e.log 填到 limit ⇒ over_start=1。）
     *
     * 故不变量改到**宿主的交付义务**上（宿主是唯一有权威的一方）：
     *   [D03b] ＝ 宿主交出的簇**从不重复**（同一簇交出两次 ⇒ 两个对象共占一簇，
     *   数据损坏级真 BUG）。此判据**可构造性检查**，且与「放不下就拒」的契约
     *   **不可能冲突** —— 这才是从设计上避免同类问题。
     *   `over_start` 保留为**观察量**（如实打印，不判红）。
     *
     * 另：「保留一簇」作为**独立设计规则**（最后一簇留作应急余量）—— 它不再承担
     *   消解矛盾的责任，只是额度模型的约定。 */
    const uint64_t adv_usable = (a->limit > 0u) ? ((uint64_t)a->limit - 1u) : 0u;
    if ((uint64_t)a->next >= (uint64_t)a->limit) {
        a->over_start++;   /* 观察量：只记录，不判红（见上） */
    }
    /* ★ 有牙自检注入：故意**重复交出簇 1** 一次 ⇒ dup_issued 必须 > 0 ⇒ [D03b] 必须红。
     *   证明该判据不是恒真式（对照 .tools/adv-inject-dup.log）。 */
    if (a->inject_dup != 0u && a->dup_injected == 0u && a->calls >= 100u && a->issued_bytes > 0u) {
        a->dup_injected = 1u;
        a->issued[0] |= 0x01u;      /* 簇 1：先确保被标记过 */
        a->dup_issued++;            /* 故意重复交出 */
        *out_cluster = 1u;
        a->last_rc = STFS_OK;
        return STFS_OK;
    }
    if ((uint64_t)a->next + (uint64_t)count > adv_usable) {   /* 放不下 ⇒ 履行契约拒绝 */
        a->over_limit++;
        a->last_rc = STFS_ERR_NO_SPACE;
        if (a->trace) {
            printf("        [alloc] 拒绝：next=%llu count=%u limit=%llu purpose=%u\n",
                   (unsigned long long)a->next, (unsigned)count,
                   (unsigned long long)a->limit, (unsigned)purpose);
        }
        return STFS_ERR_NO_SPACE;
    }
    if ((uint64_t)a->next + (uint64_t)count > a->max_end) {
        a->max_end = (uint64_t)a->next + (uint64_t)count;
    }
    /* ★ D03b（宿主交付义务）：标记已交出的簇；**重复交出**即记一次 dup_issued。 */
    {
        uint32_t k;
        for (k = 0u; k < count; k++) {
            const uint64_t cl = (uint64_t)a->next + (uint64_t)k;
            if ((cl / 8u) < a->issued_bytes) {
                const uint8_t bit = (uint8_t)(1u << (cl % 8u));
                if ((a->issued[cl / 8u] & bit) != 0u) {
                    a->dup_issued++;
                } else {
                    a->issued[cl / 8u] |= bit;
                }
            }
        }
    }
    *out_cluster = a->next;
    a->next = (stfs_cluster_t)(a->next + count);
    a->last_rc = STFS_OK;
    if (a->trace) {
        printf("        [alloc] next=%llu count=%u limit=%llu purpose=%u -> %u\n",
               (unsigned long long)a->last_next, (unsigned)count,
               (unsigned long long)a->limit, (unsigned)purpose, (unsigned)*out_cluster);
    }
    return STFS_OK;
}

static stfs_status_t adv_query(void *cookie, uint64_t first, uint32_t count, uint8_t *out)
{
    adv_alloc_t *a = (adv_alloc_t *)cookie;
    uint32_t i;
    if (a == NULL || out == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (first + (uint64_t)count > (uint64_t)a->limit) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0; i < count; i++) {
        out[i] = ((first + (uint64_t)i) < (uint64_t)a->next) ? 2u : 0u;
    }
    return STFS_OK;
}

static stfs_status_t adv_free(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    (void)cookie; (void)cluster; (void)count;
    return STFS_OK;
}

static int64_t adv_now(void *cookie)
{
    (void)cookie;
    static int64_t adv_now_last = 0;
    int64_t t = (int64_t)time(NULL) * INT64_C(1000000000);
    if (t <= adv_now_last) { t = adv_now_last + INT64_C(1000000); }
    adv_now_last = t;
    return t;
}

typedef struct {
    stfs_sp_user_ctx_t   uctx;
    stfs_sp_device_t     dev;
    stfs_handle_t        devh;
    stfs_safepath_v1_t   sp;

    uint8_t *st_scratch;
    uint8_t *bmp_words;
    uint8_t *stage;
    uint8_t *obj_scratch;
    uint8_t *jscratch;
    stfs_meta_handle_slot_t *slots;

    uint32_t cluster_size;
    uint32_t payload_bytes;
    uint64_t sectors;
    uint64_t data_clusters;      /* 包 30 几何推出的**数据区**簇总数（不等于卷簇空间） */

    adv_alloc_t alloc;
    stfs_meta_context_t mctx;
    stfs_handle_t volume;
    int mounted;
    int read_only;
} adv_vol_t;

static uint32_t adv_subject_count(const adv_vol_t *v)
{
    const stfs_meta_subject_table_t *t = stfs_meta_subject_table_of(v->volume);

    return (t != NULL) ? t->head.count : 0u;
}

static uint32_t adv_subject_cap(const adv_vol_t *v)
{
    const stfs_meta_subject_table_t *t = stfs_meta_subject_table_of(v->volume);

    return (t != NULL) ? t->head.capacity : 0u;
}

static void adv_release(adv_vol_t *v)
{
    if (v->mounted) {
        (void)stfs_meta_volume_close(v->volume);
        v->mounted = 0;
    }
    free(v->st_scratch);  v->st_scratch = NULL;
    free(v->bmp_words);   v->bmp_words = NULL;
    free(v->stage);       v->stage = NULL;
    free(v->obj_scratch); v->obj_scratch = NULL;
    free(v->jscratch);    v->jscratch = NULL;
    free(v->slots);       v->slots = NULL;
    free(v->alloc.issued); v->alloc.issued = NULL;   /* D03b 记账位图 */
    if (v->devh != STFS_HANDLE_INVALID) {
        (void)stfs_sp_user_close(v->devh);
        v->devh = STFS_HANDLE_INVALID;
    }
}

static void adv_bind_ctx(adv_vol_t *v)
{
    stfs_st_geometry_t geo;
    uint32_t i;

    v->payload_bytes = v->cluster_size - 8u;
    memset(&v->mctx, 0, sizeof(v->mctx));
    v->mctx.struct_size = (uint32_t)sizeof(v->mctx);
    v->mctx.safepath = v->sp;
    v->mctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->mctx.storage.safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    v->mctx.storage.safe.device = v->devh;
    v->mctx.storage.safe.cluster_size = v->cluster_size;
    v->mctx.storage.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    v->mctx.storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    v->mctx.storage.cluster_scratch = v->st_scratch;
    v->mctx.storage.cluster_scratch_bytes = v->cluster_size;
    v->mctx.storage.cache_memory = v->bmp_words;
    v->mctx.storage.cache_slots = ADV_BMP_SLOTS;
    v->mctx.storage.cache_bytes = (uint32_t)((uint64_t)ADV_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->mctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->mctx.storage.geometry.cluster_size = v->cluster_size;
    v->mctx.storage.geometry.segment_count = 0u;
    v->mctx.storage.partition_sectors = v->sectors;
    v->mctx.stage_memory = v->stage;
    v->mctx.stage_bytes = STFS_META_STAGE_BYTES(v->payload_bytes);
    v->mctx.obj_scratch = v->obj_scratch;
    v->mctx.obj_scratch_bytes = STFS_META_OBJ_SCRATCH_BYTES(v->payload_bytes);
    v->mctx.host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    v->mctx.host.cookie = &v->alloc;
    v->mctx.host.alloc_clusters = adv_alloc;
    v->mctx.host.free_clusters = adv_free;
    v->mctx.host.query_states = v->alloc.provide_query ? adv_query : NULL;
    v->mctx.host.now_ns = adv_now;

    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    if (stfs_st_geometry_default(v->sectors, v->cluster_size, &geo) == STFS_OK) {
        for (i = 0; i < geo.segment_count; i++) {
            v->data_clusters += geo.segments[i].sectors / (v->cluster_size / ADV_SECTOR);
        }
    }
}

/** 打开镜像 + 装配 30/40（**不挂载**）。返回库返回码。 */
static stfs_status_t adv_open(adv_vol_t *v, const char *path, uint32_t cluster_size,
                              int read_only, int provide_query)
{
    stfs_status_t rc;

    memset(v, 0, sizeof(*v));
    v->devh = STFS_HANDLE_INVALID;
    v->cluster_size = (cluster_size != 0u) ? cluster_size : ADV_CLUSTER_DEFAULT;
    v->read_only = read_only;
    v->alloc.provide_query = provide_query;
    v->alloc.limit = 0u;   /* 先占位；几何推导后再定 */

    rc = stfs_sp_user_open(path, &v->uctx, &v->dev, &v->devh);
    if (rc != STFS_OK) {
        fprintf(stderr, "  （打开镜像失败 %s(%d)：%s）\n", rc_name(rc), (int)rc, path);
        return rc;
    }
    v->sectors = v->uctx.capacity_sectors;
    rc = stfs_sp_get_safepath_v1(&v->sp);
    if (rc != STFS_OK) { adv_release(v); return rc; }

    v->st_scratch  = (uint8_t *)malloc(v->cluster_size);
    v->bmp_words   = (uint8_t *)malloc((size_t)ADV_BMP_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->stage       = (uint8_t *)malloc(STFS_META_STAGE_BYTES(v->cluster_size - 8u));
    v->obj_scratch = (uint8_t *)malloc(STFS_META_OBJ_SCRATCH_BYTES(v->cluster_size - 8u));
    v->jscratch    = (uint8_t *)malloc(STFS_JOURNAL_SCRATCH_BYTES(v->cluster_size - 8u));
    v->slots       = (stfs_meta_handle_slot_t *)malloc(sizeof(stfs_meta_handle_slot_t) * ADV_SLOTS);
    if (!v->st_scratch || !v->bmp_words || !v->stage || !v->obj_scratch || !v->jscratch || !v->slots) {
        adv_release(v);
        return STFS_ERR_NO_SPACE;
    }
    adv_bind_ctx(v);
    v->alloc.next = 1u;
    v->alloc.limit = (stfs_cluster_t)v->data_clusters;
    /* 有牙自检开关（可复现）：ADV_INJECT_DUP=1 ⇒ 第 100 次成功分配时**故意重复交出簇 1**，
     * 用于证明 [D03b] 真会红（对照 GATE-ROSTER.md §二「有牙自检」的同类做法）。 */
    v->alloc.inject_dup = (getenv("ADV_INJECT_DUP") != NULL) ? 1u : 0u;
    /* D03b 的宿主侧记账位图（设计说明见 adv_alloc）：以几何数据区簇数为界。 */
    v->alloc.issued_bytes = ((uint64_t)v->data_clusters + 8u) / 8u;
    v->alloc.issued = (uint8_t *)calloc(1u, (size_t)v->alloc.issued_bytes);
    if (v->alloc.issued == NULL) {
        adv_release(v);
        return STFS_ERR_NO_SPACE;
    }
    stfs_meta_slots_attach(&v->mctx, v->slots, ADV_SLOTS);
    return STFS_OK;
}

/** 在已装配的上下文上挂载（填 opts）。 */
static stfs_status_t adv_mount(adv_vol_t *v, stfs_volume_info_t *info, int allow_degrade)
{
    stfs_volume_open_options_t opts;
    stfs_status_t rc;
    uint64_t flags = STFS_MOUNT_READ_ONLY;

    v->mctx.flags = 0u;
    v->mctx.storage.flags = 0u;
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "adversarial_probe(user-file)";
    if (allow_degrade) {
        flags |= STFS_MOUNT_ALLOW_DOWNGRADE_SECONDARY;
    }
    opts.flags = flags;
    opts.cluster_size = 0u;
    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    rc = stfs_meta_volume_open(&v->mctx, &opts, &v->volume, info);
    if (rc == STFS_OK) {
        v->mounted = 1;
    }
    return rc;
}

/* ==========================================================================
 * A. 纯接口误用（无设备面）
 * ========================================================================== */

static void misuse_null(void)
{
    stfs_meta_format_request_t req;
    stfs_volume_open_options_t oopts;
    stfs_volume_info_t info;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_meta_ledger_verify_result_t ver;
    stfs_st_context_t st;
    stfs_st_geometry_t geo;
    stfs_st_io_options_t io;
    stfs_st_io_result_t iores;
    uint64_t dummy;

    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.cluster_size = ADV_CLUSTER_DEFAULT;
    memset(&oopts, 0, sizeof(oopts));
    oopts.struct_size = (uint32_t)sizeof(oopts);
    memset(&info, 0, sizeof(info));
    info.struct_size = (uint32_t)sizeof(info);
    memset(&ver, 0, sizeof(ver));
    ver.struct_size = (uint32_t)sizeof(ver);
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    memset(&iores, 0, sizeof(iores));
    iores.struct_size = (uint32_t)sizeof(iores);

    printf("\n-- A. 纯接口误用：NULL 入参（期望分类错误码，不得崩溃）--\n");

    g_rc = stfs_meta_ledger_format(NULL, &req, NULL);
    check_rc("A01", "stfs_meta_ledger_format(ctx=NULL)", "INVALID_ARG", STFS_ERR_INVALID_ARG, 12345, 12345);

    g_rc = stfs_meta_ledger_verify(NULL, STFS_CHECK_LEDGER, &ver);
    check_not_ok("A02", "stfs_meta_ledger_verify(ctx=NULL)", "非 0（INVALID_ARG）");

    g_rc = stfs_meta_boot_probe(NULL, NULL);
    check_not_ok("A03", "stfs_meta_boot_probe(ctx=NULL,out=NULL)", "非 0");

    g_rc = stfs_meta_volume_open(NULL, &oopts, &vol, &info);
    check_rc("A04", "stfs_meta_volume_open(ctx=NULL)", "INVALID_ARG", STFS_ERR_INVALID_ARG, 12345, 12345);

    g_rc = stfs_meta_volume_query(STFS_HANDLE_INVALID, &info);
    check_rc("A05", "stfs_meta_volume_query(句柄=0)", "INVALID_HANDLE",
             STFS_ERR_INVALID_HANDLE, STFS_ERR_INVALID_ARG, 12345);

    g_rc = stfs_meta_alloc_capacity_clusters(STFS_HANDLE_INVALID, &dummy);
    check_not_ok("A06", "stfs_meta_alloc_capacity_clusters(句柄=0)", "非 0");

    g_rc = stfs_st_open(NULL, NULL);
    check_rc("A07", "stfs_st_open(ctx=NULL,out=NULL)", "INVALID_ARG", STFS_ERR_INVALID_ARG, 12345, 12345);

    g_rc = stfs_st_open(&st, NULL);
    check_not_ok("A08", "stfs_st_open(out=NULL)", "非 0");

    g_rc = stfs_st_cluster_read(STFS_HANDLE_INVALID, 0u,
                                (uint8_t *)0, ADV_CLUSTER_DEFAULT, 1u, &iores);
    check_not_ok("A09", "stfs_st_cluster_read(句柄=0)", "非 0（不得解引用空句柄）");

    g_rc = stfs_st_read(STFS_HANDLE_INVALID, &io, &iores);
    check_not_ok("A10", "stfs_st_read(句柄=0)", "非 0");

    g_rc = stfs_st_geometry_default(262144u, ADV_CLUSTER_DEFAULT, NULL);
    check_rc("A11", "stfs_st_geometry_default(out=NULL)", "INVALID_ARG",
             STFS_ERR_INVALID_ARG, 12345, 12345);

    g_rc = stfs_sp_get_safepath_v1(NULL);
    check_rc("A12", "stfs_sp_get_safepath_v1(out=NULL)", "INVALID_ARG",
             STFS_ERR_INVALID_ARG, 12345, 12345);

    g_rc = stfs_sp_user_open(NULL, NULL, NULL, NULL);
    check_rc("A13", "stfs_sp_user_open(全 NULL)", "INVALID_ARG / INVALID_PATH",
             STFS_ERR_INVALID_ARG, STFS_ERR_INVALID_PATH, 12345);

    g_rc = stfs_sp_user_open("F:\\Workspace\\stoa-impl\\does-not-exist.img", NULL, NULL, &vol);
    check_not_ok("A14", "stfs_sp_user_open(不存在的路径)", "非 0（INVALID_PATH）");

    (void)geo;
}

/* B08c-b 的**设备桩**（2026-11-13）：`d0_volume_format()` 在 ctx_size 判定之前**不做任何 I/O**
 * （顺序：双通道 → 扇区数 → label → 设备路径 → 簇大小 → 设备绑定闸门 → 布局 → ctx_size），
 * 所以这两个回调**不会被调用**；它们存在只是为了让描述符过得了 `stfs_sp_device_validate()`，
 * 从而让"ctx 内存不足"那一分支**真的被走到**（而不是被更早的 NOT_SUPPORTED 截胡）。 */
static stfs_status_t b08_dev_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                  uint8_t *buf, uint32_t timeout_ms,
                                  uint32_t *sectors_done, uint32_t *timed_out)
{
    (void)dev; (void)lba; (void)count; (void)buf; (void)timeout_ms;
    if (sectors_done != NULL) { *sectors_done = 0u; }
    if (timed_out != NULL) { *timed_out = 0u; }
    return STFS_ERR_NOT_SUPPORTED;
}

static stfs_status_t b08_dev_write(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                   const uint8_t *buf, uint32_t timeout_ms,
                                   uint32_t *sectors_done, uint32_t *timed_out)
{
    (void)dev; (void)lba; (void)count; (void)buf; (void)timeout_ms;
    if (sectors_done != NULL) { *sectors_done = 0u; }
    if (timed_out != NULL) { *timed_out = 0u; }
    return STFS_ERR_NOT_SUPPORTED;
}

static void misuse_struct_size(void)
{
    stfs_meta_format_request_t req;
    stfs_volume_open_options_t oopts;
    stfs_volume_format_options_t fopts;
    stfs_volume_format_result_t fres;
    stfs_meta_context_t ctx;
    stfs_volume_info_t info;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_st_geometry_t geo;
    stfs_journal_context_t jctx;
    stfs_journal_open_options_t jopts;

    printf("\n-- B. 接口误用：错 struct_size（期望 STRUCT_SIZE_INVALID，不得越界读/崩溃）--\n");

    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx) - 1u;
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req) - 1u;
    req.cluster_size = ADV_CLUSTER_DEFAULT;
    g_rc = stfs_meta_ledger_format(&ctx, &req, NULL);
    check_rc("B01", "ledger_format(ctx.struct_size-1, req.struct_size-1)", "STRUCT_SIZE_INVALID",
             STFS_ERR_STRUCT_SIZE_INVALID, 12345, 12345);

    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req) - 1u;
    req.cluster_size = ADV_CLUSTER_DEFAULT;
    g_rc = stfs_meta_ledger_format(&ctx, &req, NULL);
    check_rc("B02", "ledger_format(req.struct_size-1)", "INVALID_ARG（实现按文档用 INVALID_ARG）",
             STFS_ERR_INVALID_ARG, 12345, 12345);

    memset(&oopts, 0, sizeof(oopts));
    oopts.struct_size = (uint32_t)sizeof(oopts);
    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx) - 1u;
    memset(&info, 0, sizeof(info));
    info.struct_size = (uint32_t)sizeof(info);
    g_rc = stfs_meta_volume_open(&ctx, &oopts, &vol, &info);
    check_rc("B03", "volume_open(ctx.struct_size-1)", "STRUCT_SIZE_INVALID",
             STFS_ERR_STRUCT_SIZE_INVALID, 12345, 12345);

    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    g_rc = stfs_meta_volume_open(&ctx, NULL, &vol, &info);
    check_rc("B03b", "volume_open(opts=NULL)", "INVALID_ARG（空指针先于尺寸判定）",
             STFS_ERR_INVALID_ARG, 12345, 12345);

    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    memset(&oopts, 0, sizeof(oopts));
    oopts.struct_size = ADV_OPEN_OPTS_MIN_BYTES - 1u;
    g_rc = stfs_meta_volume_open(&ctx, &oopts, &vol, &info);
    check_rc("B04", "volume_open(opts.struct_size=MIN_BYTES-1)", "STRUCT_SIZE_INVALID",
             STFS_ERR_STRUCT_SIZE_INVALID, 12345, 12345);
    printf("        （B04 返回 %s；若此处非 STRUCT_SIZE_INVALID，说明 opts 的尺寸校验缺失）\n",
           rc_name(g_rc));

    /* B05：几何函数的**入参**校验（buffer 太小不得整段写出去）。
     * 注：几何结构体的 `struct_size` 是**出参**、本函数按惯例**忽略它**（先赋值再写满），
     * 故这里对抗的是"分区扇区数非法"这一面，而不是 struct_size。 */
    g_rc = stfs_st_geometry_default(0u, ADV_CLUSTER_DEFAULT, &geo);
    check_not_ok("B05", "st_geometry_default(partition_sectors=0)", "非 0（INVALID_ARG）");
    printf("        （B05 返回 %s）\n", rc_name(g_rc));

    memset(&fopts, 0, sizeof(fopts));
    fopts.struct_size = (uint32_t)sizeof(fopts);
    fopts.volume_sectors = 262144u;
    fopts.cluster_size = ADV_CLUSTER_DEFAULT;
    memset(&fres, 0, sizeof(fres));
    fres.struct_size = (uint32_t)sizeof(fres);       /* 出参也必须自报尺寸（实现这样要求） */
    g_rc = d0_volume_format(&fopts, &fres);
    check_rc("B06", "d0_volume_format(双通道皆缺: device_desc=NULL, ctx_storage=NULL)",
             "NOT_SUPPORTED（不自行打开设备）", STFS_ERR_NOT_SUPPORTED, 12345, 12345);

    memset(&fopts, 0, sizeof(fopts));
    fopts.struct_size = (uint32_t)sizeof(fopts);
    fopts.volume_sectors = 262144u;
    fopts.cluster_size = ADV_CLUSTER_DEFAULT;
    fopts.device_desc = &geo;          /* 非 NULL 但尺寸声明为 0 */
    fopts.device_desc_size = 0u;
    fopts.ctx_storage = &ctx;
    fopts.ctx_size = 0u;
    memset(&fres, 0, sizeof(fres));
    fres.struct_size = (uint32_t)sizeof(fres);
    g_rc = d0_volume_format(&fopts, &fres);
    check_rc("B07", "d0_volume_format(通道指针非 NULL 但 size=0)", "NOT_SUPPORTED / INVALID_ARG",
             STFS_ERR_NOT_SUPPORTED, STFS_ERR_INVALID_ARG, 12345);

    memset(&fopts, 0, sizeof(fopts));
    fopts.struct_size = (uint32_t)sizeof(fopts) - 1u;
    fopts.volume_sectors = 262144u;
    memset(&fres, 0, sizeof(fres));
    fres.struct_size = (uint32_t)sizeof(fres);
    g_rc = d0_volume_format(&fopts, &fres);
    check_rc("B08", "d0_volume_format(opts.struct_size-1)", "STRUCT_SIZE_INVALID",
             STFS_ERR_STRUCT_SIZE_INVALID, 12345, 12345);

    /* B08b：出参 struct_size 未置（=0）——实现明确要求调用方自报，如实拒绝而非按小结构写出去。 */
    memset(&fopts, 0, sizeof(fopts));
    fopts.struct_size = (uint32_t)sizeof(fopts);
    fopts.volume_sectors = 262144u;
    memset(&fres, 0, sizeof(fres));
    fres.struct_size = 0u;
    g_rc = d0_volume_format(&fopts, &fres);
    check_rc("B08b", "d0_volume_format(out.struct_size=0)", "STRUCT_SIZE_INVALID",
             STFS_ERR_STRUCT_SIZE_INVALID, 12345, 12345);

    /* B08c-a：**设备身份缺失**（原 B08c 的夹具正好是这个状态：`fopts.device` 没设）。
     * 契约原文（`stfs.h` v1.8.0 尾部）：「无从获得身份时**如实报** STFS_ERR_NOT_SUPPORTED，不得编造」。
     * ⇒ 实现在 ctx_size 判定**之前**回 NOT_SUPPORTED 是**按契约办事**，不是缺陷。 */
    {
        uint8_t small[64];
        memset(small, 0, sizeof(small));
        memset(&fopts, 0, sizeof(fopts));
        fopts.struct_size = (uint32_t)sizeof(fopts);
        fopts.volume_sectors = 262144u;
        fopts.cluster_size = ADV_CLUSTER_DEFAULT;
        fopts.device_desc = &geo;            /* 非 NULL 指针（内容无效，但尺寸声明合法） */
        fopts.device_desc_size = (uint32_t)sizeof(stfs_sp_device_t);
        fopts.ctx_storage = small;
        fopts.ctx_size = (uint32_t)sizeof(small);
        memset(&fres, 0, sizeof(fres));
        fres.struct_size = (uint32_t)sizeof(fres);
        g_rc = d0_volume_format(&fopts, &fres);
        check_rc("B08c-a", "d0_volume_format(device 未给 ⇒ 无从获得身份)",
                 "NOT_SUPPORTED（契约：不编造身份）",
                 STFS_ERR_NOT_SUPPORTED, 12345, 12345);
    }

    /* B08c-b：**真正**测"ctx 内存不足"（< sizeof(40 ctx) + cluster + cache）。
     * 2026-11-13 修：原 B08c 没给 `device` ⇒ 被更早的 NOT_SUPPORTED 截胡，**没测到这条分支**
     * （判据未隔离变量）。这里把前置全部满足，才轮到 `d0_format.c` 的
     * `ctx_size < need ⇒ STFS_ERR_BUFFER_TOO_SMALL(-24)`（该分支本就存在；2026-11-13 由
     * `NO_SPACE` 改为 `BUFFER_TOO_SMALL` —— 前者是"卷放不下"，后者才是"你给的缓冲不够"）。 */
    {
        stfs_sp_device_t dev_stub;
        uint8_t small[64];
        memset(small, 0, sizeof(small));
        memset(&dev_stub, 0, sizeof(dev_stub));
        dev_stub.struct_size = (uint32_t)sizeof(dev_stub);
        dev_stub.read_sectors = b08_dev_read;
        dev_stub.write_sectors = b08_dev_write;
        dev_stub.magic = STFS_SP_DEVICE_MAGIC;
        memset(&fopts, 0, sizeof(fopts));
        fopts.struct_size = (uint32_t)sizeof(fopts);
        fopts.volume_sectors = 262144u;
        fopts.cluster_size = ADV_CLUSTER_DEFAULT;
        fopts.device = "adv-b08c";           /* 非空即可：只用于 uuid 派生，本层不打开设备 */
        fopts.device_desc = &dev_stub;
        fopts.device_desc_size = (uint32_t)sizeof(stfs_sp_device_t);
        fopts.ctx_storage = small;
        fopts.ctx_size = (uint32_t)sizeof(small);
        memset(&fres, 0, sizeof(fres));
        fres.struct_size = (uint32_t)sizeof(fres);
        g_rc = d0_volume_format(&fopts, &fres);
        check_rc("B08c-b", "d0_volume_format(ctx_size 64 B ≪ 所需)", "BUFFER_TOO_SMALL（不越界写）",
                 STFS_ERR_BUFFER_TOO_SMALL, 12345, 12345);
    }

    memset(&jctx, 0, sizeof(jctx));
    jctx.struct_size = (uint32_t)sizeof(jctx) - 1u;
    memset(&jopts, 0, sizeof(jopts));
    jopts.struct_size = (uint32_t)sizeof(jopts);
    g_rc = stfs_journal_open(&jctx, &jopts);
    check_not_ok("B09", "journal_open(ctx.struct_size-1)", "非 0（STRUCT_SIZE_INVALID）");

    memset(&jctx, 0, sizeof(jctx));
    jctx.struct_size = (uint32_t)sizeof(jctx);
    memset(&jopts, 0, sizeof(jopts));
    jopts.struct_size = (uint32_t)sizeof(jopts) - 1u;
    g_rc = stfs_journal_open(&jctx, &jopts);
    check_not_ok("B10", "journal_open(opts.struct_size-1)", "非 0（STRUCT_SIZE_INVALID）");
    printf("        （B10 返回 %s）\n", rc_name(g_rc));

    /* 未绑定通道：journal 的 meta=NULL 且 root=0 —— 没地方取根，应如实拒。 */
    memset(&jctx, 0, sizeof(jctx));
    jctx.struct_size = (uint32_t)sizeof(jctx);
    memset(&jopts, 0, sizeof(jopts));
    jopts.struct_size = (uint32_t)sizeof(jopts);
    jopts.root_cluster = 0u;   /* 0 = 取总账，而 meta == NULL */
    g_rc = stfs_journal_open(&jctx, &jopts);
    check_not_ok("B11", "journal_open(meta=NULL 且 root=0：未绑定通道)", "非 0（NOT_SUPPORTED/INVALID_ARG）");
    printf("        （B11 返回 %s）\n", rc_name(g_rc));

    /* 未绑定 40 上下文（全零 ctx）→ 卷句柄空间不可用。 */
    g_rc = stfs_meta_alloc_query_states(STFS_HANDLE_INVALID, 0u, 1u, (uint8_t *)&geo);
    check_not_ok("B12", "alloc_query_states(未挂载的句柄)", "非 0（不猜、不解引用）");
}

/* ==========================================================================
 * C. 只读绑定后的边界探针
 * ========================================================================== */

static void device_probes(adv_vol_t *v)
{
    stfs_st_io_options_t io;
    stfs_st_io_result_t res;
    uint8_t buf[64];
    uint8_t states[16];
    uint64_t cap = 0u;
    char d[256];

    printf("\n-- C. 只读绑定后的边界探针（越界 / 未绑定通道）--\n");

    /* C01：簇号 = 几何簇总数（正好越界一格）→ 必须报错，不得崩溃。 */
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    g_rc = stfs_st_cluster_read(v->mctx.storage_handle,
                                (stfs_cluster_t)v->data_clusters,
                                v->st_scratch, v->cluster_size, 1u, &res);
    snprintf(d, sizeof(d), "簇号=%llu（几何数据区簇总数）", (unsigned long long)v->data_clusters);
    check_not_ok("C01", "st_cluster_read(首越界簇)", "非 0（不越界读）");
    printf("        （C01 返回 %s；%s）\n", rc_name(g_rc), d);

    /* C02：巨大簇号（0xFFFFFFF0）→ 不得回绕、不得越界。 */
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    g_rc = stfs_st_cluster_read(v->mctx.storage_handle, (stfs_cluster_t)0xFFFFFFF0u,
                                v->st_scratch, v->cluster_size, 1u, &res);
    check_not_ok("C02", "st_cluster_read(簇号 0xFFFFFFF0)", "非 0（不回绕）");
    printf("        （C02 返回 %s）\n", rc_name(g_rc));

    /* C03：字节范围读的 offset 也越界（载荷空间总字节 = 几何簇总数 × payload）。 */
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    io.offset = v->data_clusters * (uint64_t)v->payload_bytes + 1u;
    io.length = (uint32_t)sizeof(buf);
    io.buf = buf;
    io.buf_len = (uint32_t)sizeof(buf);
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    g_rc = stfs_st_read(v->mctx.storage_handle, &io, &res);
    check_not_ok("C03", "st_read(载荷空间末尾之后 +1)", "非 0（不越界读）");
    printf("        （C03 返回 %s）\n", rc_name(g_rc));

    /* C04：**未绑定** query_states（宿主回调留 NULL）→ 如实 NOT_SUPPORTED，不猜。 */
    g_rc = stfs_meta_alloc_query_states(v->volume, 0u, 4u, states);
    check_rc("C04", "alloc_query_states(query_states 回调未绑定)", "NOT_SUPPORTED",
             STFS_ERR_NOT_SUPPORTED, 12345, 12345);

    /* C05：容量换算 —— 与**脚本侧独立复算**的两条不等式对照：
     *   ① 数据区簇数（本探针按段自算）× 每簇扇区 ≤ 分区扇区：不越界；
     *   ② 库报的"卷簇空间"簇数 ≥ 数据区簇数：库不比自己少报；
     *   ③ 库报的簇空间字节 ≤ 分区字节：库不越界。 */
    g_rc = stfs_meta_alloc_capacity_clusters(v->volume, &cap);
    if (g_rc == STFS_OK) {
        uint64_t spc = v->cluster_size / ADV_SECTOR;
        char d2[256];
        snprintf(d2, sizeof(d2), "数据区簇=%llu（×%llu 扇区）卷簇空间=%llu(库) 分区扇区=%llu",
                 (unsigned long long)v->data_clusters, (unsigned long long)spc,
                 (unsigned long long)cap, (unsigned long long)v->sectors);
        check_bool("C05", "① 数据区簇 × 每簇扇区 ≤ 分区扇区（不越界）",
                   v->data_clusters * spc <= v->sectors, d2);
        check_bool("C06", "② 卷簇空间(库) ≥ 数据区簇(自算)", cap >= v->data_clusters, d2);
        check_bool("C07", "③ 卷簇空间(库) × 每簇扇区 ≤ 分区扇区（库不越界）",
                   cap * spc <= v->sectors, d2);
    } else {
        snprintf(d, sizeof(d), "实测 %s(%d)", rc_name(g_rc), (int)g_rc);
        bad("C05", "alloc_capacity_clusters 应成功（容量来自几何）", d);
    }

    /* C08：挂载后卷句柄有效；容量/簇大小与库自报一致（交叉核对）。 */
    {
        stfs_volume_info_t info;
        memset(&info, 0, sizeof(info));
        info.struct_size = (uint32_t)sizeof(info);
        g_rc = stfs_meta_volume_query(v->volume, &info);
        check_rc("C08", "volume_query(已挂载句柄)", "OK", STFS_OK, 12345, 12345);
        check_u64("C09", "volume_info.cluster_size == 请求簇大小",
                  (unsigned long long)info.cluster_size, (unsigned long long)v->cluster_size);
        check_bool("C10", "volume_info.total_bytes ≤ 分区字节（库不越报）",
                   info.total_bytes <= v->sectors * (uint64_t)ADV_SECTOR,
                   "total_bytes 越报即真 BUG");
    }
}

/* ==========================================================================
 * D0'. 目录块事实探测（D 段与 F 诊断共用）：只经公开面读，**不猜**
 * ==========================================================================
 * 抽出来的原因：`[D02]` 的**成因必须由证据决定**（宿主分配器拒绝 / 父目录属性槽满 /
 * 主体表触顶 / 调用方内存不足），而"属性槽是否用满"的权威判据就在包 40 里
 * （`stfs_meta_dirhead_needs_ext`，dir.c 的扩容判据）——探针只把它读出来，不自造判据。
 *
 * ★ 缓冲容量 = `STFS_META_DIR_CAP_BYTES`（一个**目录块载荷**的契约容量）：
 *   包 40 自己读目录块用的就是这个值（dir.c 的 `dir_chunk_load` / `find_entry` /
 *   `ensure_room` / `dirview_load` 全是 CAP），`dir.c:1043` 的注释还专门记了
 *   "曾用 INIT(2048) ⇒ 越界写 2040 B" 的同类缺陷。用 `STFS_META_DIR_INIT_BYTES`
 *   去读一个已经长到 CAP 的块，只会永远拿到 `BUFFER_TOO_SMALL`（本探针旧版即如此，
 *   R12：12 档全部读不出 ⇒ 诊断是死的）。
 */
typedef struct {
    stfs_status_t rc;        /* stfs_meta_subject_read 的返回码 */
    uint32_t got;            /* 载荷长度 */
    uint32_t valid;          /* 1 = 目录头校验通过 */
    uint32_t entry_used;     /* 条目区已用字节（头 entry_bytes） */
    uint32_t entry_cap;
    uint32_t attrs_used;     /* 已占属性槽数（空槽 ⇒ attrs_area_get 报 NOT_FOUND） */
    uint32_t attrs_cap;
    uint32_t slots;          /* 属性槽总数 = attrs_cap / STFS_META_ATTR_REC_BYTES */
    uint32_t needs_ext;      /* 与 dir.c 同一判据：末块属性槽已满 ⇒ 需要扩块 */
    uint32_t next_chunk;     /* 链指针（0 = 末块） */
} dir_facts_t;

static void dir_facts(const adv_vol_t *v, const stfs_subject_t *subj, dir_facts_t *o)
{
    uint8_t *buf = v->mctx.obj_scratch;
    stfs_meta_dir_head_t dh;
    stfs_gen_t gen = 0u;
    uint32_t got = 0u;
    uint32_t i;

    memset(o, 0, sizeof(*o));
    if (buf == NULL) {
        o->rc = STFS_ERR_INVALID_ARG;
        return;
    }
    if (v->mctx.obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        o->rc = STFS_ERR_NO_SPACE;   /* 与 dir.c 的前置判据同一口径：缓冲不够就读不了 */
        return;
    }
    o->rc = stfs_meta_subject_read(v->volume, subj, buf, STFS_META_DIR_CAP_BYTES, &got, &gen);
    o->got = got;
    if (o->rc != STFS_OK || got < STFS_META_DIRHEAD_BYTES) {
        return;
    }
    if (stfs_meta_dirhead_validate(buf, got, &dh) != STFS_OK) {
        return;
    }
    o->valid = 1u;
    o->entry_used = dh.entry_bytes;
    o->entry_cap = dh.entry_cap;
    o->attrs_cap = dh.attrs_cap;
    o->slots = dh.attrs_cap / STFS_META_ATTR_REC_BYTES;
    for (i = 0u; i < o->slots; i++) {
        stfs_file_attrs_t at;
        memset(&at, 0, sizeof(at));
        if (stfs_meta_attrs_area_get(buf + dh.attrs_off, dh.attrs_cap, i, &at) == STFS_OK) {
            o->attrs_used += 1u;
        }
    }
    o->needs_ext = stfs_meta_dirhead_needs_ext(buf, got, 0u);
    o->next_chunk = stfs_meta_dirhead_next_chunk(buf);
}

/**
 * 走到目录链的**末块**再取事实：`needs_ext`（属性槽是否满）只有对**末块**才有意义——
 * 块 0 装满后会挂下一块，此后"块 0 属性槽满"是恒真历史，用它判断成因会误判。
 *
 * 链序（`dir.c::dir_chunk_subject`）：块 0 = `{FOLDER_LOG, a, 0}`；
 * 块 i>0 = `{FOLDER_LOG, a + STFS_META_DIR_EXT_SUBJECT_BASE, i}`。
 * 返回末块下标；-1 = 链走不通（超过 1024 跳，判异常）。
 */
static int dir_tail_facts(const adv_vol_t *v, const stfs_subject_t *base, dir_facts_t *o)
{
    stfs_subject_t cur = *base;
    uint32_t idx = 0u;
    uint32_t hop;

    for (hop = 0u; hop < 1024u; hop++) {
        dir_facts(v, &cur, o);
        if (o->rc != STFS_OK || o->valid == 0u) {
            return (int)idx;                 /* 读不通：把当前下标原样带出 */
        }
        if (o->next_chunk == 0u) {
            return (int)idx;                 /* 末块 */
        }
        idx = o->next_chunk;
        cur.a = base->a + STFS_META_DIR_EXT_SUBJECT_BASE;
        cur.b = (uint64_t)idx;
    }
    return -1;
}

/**
 * 「写路径 NO_SPACE」的**成因判定**（D 段与 F 诊断共用同一处逻辑，避免两处口径漂移）：
 * 输入只有**实际观测**（调用方缓冲大小 / 分配器最后一次返回码 / 末块属性槽是否满 /
 * 主体表行数），输出一句成因。**不查表、不写死**：任何一条都不中 ⇒ "未判定"。
 *
 * 判序与真实调用链一致：dir.c 先查调用方缓冲（:436）→ 再查全链 → 需要时扩块（分配）
 * → 插属性槽/条目 → 提交（提交里还要分配对象）。所以"分配器拒绝"排在"属性槽满"之前，
 * 但两者同时成立时会**同时报出**（扩块正是属性槽满的后果）。
 */
static const char *dir_nospace_cause(const adv_vol_t *v, const dir_facts_t *tail)
{
    if (v->mctx.obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return "调用方对象缓冲 < 一个目录块（dir.c 前置 NO_SPACE，未碰分配器）";
    }
    if (v->alloc.last_rc == STFS_ERR_NO_SPACE && tail->valid != 0u && tail->needs_ext != 0u) {
        return "宿主分配器拒绝（last_rc=NO_SPACE）；且调用前末块属性槽已满"
               "（needs_ext=1）⇒ 这次请求里含一次**扩块**";
    }
    if (v->alloc.last_rc == STFS_ERR_NO_SPACE) {
        return "宿主分配器拒绝（last_rc=NO_SPACE）；末块属性槽未满 ⇒ 这是对象放不下，"
               "不是属性槽触发的扩块";
    }
    if (tail->valid != 0u && tail->needs_ext != 0u) {
        return "父目录末块属性槽用满 ⇒ 需扩块（needs_ext=1，与 dir.c 同判据）";
    }
    if (adv_subject_count(v) >= adv_subject_cap(v)) {
        return "主体表行数触顶（count >= capacity）";
    }
    return "未判定：以上观测都不指向已知成因（原始数字见右）";
}

/* ==========================================================================
 * D. 读写绑定 + 填到满
 * ========================================================================== */

static int rw_fill(const char *path, uint32_t cluster)
{
    adv_vol_t v;
    stfs_volume_info_t info;
    stfs_volume_open_options_t opts;
    stfs_status_t rc;
    uint32_t created = 0u;
    uint32_t i;
    int rc_hit = 0;
    char d[1024];
    stfs_handle_t h;
    stfs_file_attrs_t attrs;

    printf("\n-- D. 读写绑定 + 填到满（期望 NO_SPACE，不得写穿）--\n");
    rc = adv_open(&v, path, cluster, 0, 1);
    if (rc != STFS_OK) {
        bad("D01", "读写打开镜像", "adv_open 失败");
        return 1;
    }
    v.alloc.trace = (getenv("ADV_TRACE_ALLOC") != NULL) ? 1 : 0;
    printf("        （几何数据区簇=%llu；分配器起点 next=1 limit=%llu；trace=%d）\n",
           (unsigned long long)v.data_clusters, (unsigned long long)v.alloc.limit,
           v.alloc.trace);
    /* 读写挂载：需要 INIT_TABLES 让空卷首挂建立元数据表。 */
    v.mctx.flags = STFS_META_OPEN_INIT_TABLES;
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "adversarial_probe(rw)";
    opts.flags = 0u;                       /* 读写 */
    opts.cluster_size = v.cluster_size;
    memset(&info, 0, sizeof(info));
    info.struct_size = (uint32_t)sizeof(info);
    rc = stfs_meta_volume_open(&v.mctx, &opts, &v.volume, &info);
    if (rc != STFS_OK) {
        snprintf(d, sizeof(d), "volume_open(读写) = %s(%d)", rc_name(rc), (int)rc);
        bad("D01", "读写挂载成功", d);
        adv_release(&v);
        return 1;
    }
    v.mounted = 1;
    ok("D01", "读写挂载成功（INIT_TABLES）", NULL);

    /* 先把分配器收窄（--alloclimit N）或按几何上限，用来做"写到满"的对抗。 */
    {
        const char *lim = getenv("ADV_ALLOC_LIMIT");
        if (lim != NULL && *lim != '\0') {
            unsigned long long n = strtoull(lim, NULL, 10);
            if (n > 0ull) {
                v.alloc.limit = (stfs_cluster_t)n;
                printf("        （ADV_ALLOC_LIMIT 覆盖：分配器 limit=%llu）\n",
                       (unsigned long long)v.alloc.limit);
            }
        }
    }

    /* --- D00：句柄槽池的**未覆盖行为**（对抗 1：只建不关，池满时返回码）------------
     * 40 的句柄空间由调用方提供（`stfs_meta_slots_attach`）。v1 的公开面里
     * **没有"关目录句柄"**（`file_close` 明确拒绝目录句柄）⇒ 长时间运行的调用方
     * 会在池满时拿到 `STFS_ERR_NO_SPACE`，而**成因不是卷没有簇**。
     * 这里如实测出来（不判红：这是行为记录，判红的是"分类是否可分辨"）。 */
    if (g_skip_slot_test != 0) {
        printf("  SKIP D00（--skip-slot-test 显式请求）：句柄池满的返回码用例已跳过，"
               "本条不计入通过/失败\n");
    }
    if (g_skip_slot_test == 0) {
        stfs_meta_handle_slot_t pool[3];
        stfs_meta_context_t *mc = &v.mctx;
        stfs_meta_handle_slot_t *prev = mc->handle_slots;
        uint32_t prev_cap = mc->handle_capacity;
        uint32_t made = 0u;
        stfs_status_t last = STFS_OK;
        stfs_status_t frc;

        memset(pool, 0, sizeof(pool));
        stfs_meta_slots_attach(mc, pool, 3u);
        for (i = 0u; i < 5u; i++) {
            char name[32];
            stfs_handle_t hh = STFS_HANDLE_INVALID;
            stfs_file_attrs_t at;
            memset(&at, 0, sizeof(at));
            snprintf(name, sizeof(name), "p%u", (unsigned)i);
            last = stfs_meta_dir_create(v.volume, v.volume, name, 0u, 0u, &hh, &at);
            if (last == STFS_OK) {
                made++;
            } else {
                break;
            }
        }
        /* file_close 明确拒绝目录句柄（40 的设计如此）⇒ 无公开"关目录"面。 */
        {
            stfs_handle_t dirh = (stfs_handle_t)(uintptr_t)&pool[0];
            frc = stfs_meta_file_close(dirh);
        }
        snprintf(d, sizeof(d),
                 "句柄池 3 个：只建不关 → 建了 %u 个后 %s(%d)；stfs_meta_file_close(目录句柄)=%s(%d)",
                 (unsigned)made, rc_name(last), (int)last, rc_name(frc), (int)frc);
        if (last == STFS_ERR_NO_SPACE) {
            ok("D00", "句柄池满 → NO_SPACE（成因=句柄池，不是卷空间；v1 无公开'关目录'面）", d);
        } else {
            bad("D00", "句柄池满的返回码与预期不符", d);
        }
        stfs_meta_slots_attach(mc, prev, prev_cap);   /* 还原大池 */
    }

    /* 尽量多建目录，直到分配器说没簇了。 */
    for (i = 0u; i < 400000u; i++) {
        char name[32];
        snprintf(name, sizeof(name), "d%06u", (unsigned)i);
        h = STFS_HANDLE_INVALID;
        memset(&attrs, 0, sizeof(attrs));
        rc = stfs_meta_dir_create(v.volume, v.volume, name, 0u, 0u, &h, &attrs);
        if (getenv("ADV_TRACE_STEP") != NULL) {
            printf("        [step %u] dir_create=%s(%d) 主体表 count=%u/%u 分配器 next=%llu/%llu\n",
                   (unsigned)i, rc_name(rc), (int)rc,
                   (unsigned)adv_subject_count(&v),
                   (unsigned)adv_subject_cap(&v),
                   (unsigned long long)v.alloc.next, (unsigned long long)v.alloc.limit);
        }
        if (rc == STFS_OK) {
            created++;
            /* 用完就放：只建不关会把**句柄池**耗尽（见 D00），那不是"卷写满"。 */
            if (h != STFS_HANDLE_INVALID) {
                stfs_meta_handle_slot_t *s = stfs_meta_slot_of(h, v.volume);
                if (s != NULL) {
                    stfs_meta_slot_free(s);
                }
            }
            /* 用掉额度就收手：每次 dir_create 会**成对**地吃簇（父 CoW + 子对象），
             * 走完全程没有必要，只要证明"分配器一拒，写路径就如实失败且不越界"。 */
            continue;
        }
        rc_hit = 1;
        {
            /* ── 成因**由证据决定**（旧版写死"成因=载荷属性槽"⇒ 实测不符，R12）──────────
             * 四个可观测来源，按**真实调用链的顺序**判（先分配、后插槽、再落盘）：
             *   ① 调用方内存：obj_scratch_bytes < 一个目录块 ⇒ dir.c:436 直接 NO_SPACE（没碰分配器）；
             *   ② 宿主分配器：最后一次请求被拒 ⇒ last_rc == NO_SPACE；
             *   ③ 父目录末块属性槽满 ⇒ needs_ext==1（与 dir.c 同一判据；它的后果是**扩块**，
             *      扩块本身要再分配一个元数据对象）；
             *   ④ 主体表行数触顶 ⇒ count >= capacity。
             * 都不中 ⇒ 如实写"未判定"，并原样摆出所有数字（不硬套一个标签）。 */
            stfs_subject_t rsubj;
            dir_facts_t pf;
            int tail_idx;
            const char *cause;

            memset(&rsubj, 0, sizeof(rsubj));
            rsubj.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;   /* 根目录 = 块 0 */
            tail_idx = dir_tail_facts(&v, &rsubj, &pf);        /* 看**末块**（成因所在） */
            cause = dir_nospace_cause(&v, &pf);                /* 成因**由证据决定** */
            snprintf(d, sizeof(d),
                     "第 %u 个目录：%s(%d)；已建 %u 个；【成因·由证据决定】%s；"
                     "分配器 calls=%llu requested=%llu next=%llu limit=%llu "
                     "last{count=%u purpose=%u rc=%d}；主体表=%u/%u；"
                     "父目录末块[%d](读 rc=%s got=%u 头校=%u) 条目=%u/%u 属性槽=%u/%u "
                     "末块满=%u；obj_scratch=%u vs DIR_CAP=%u",
                     (unsigned)i, rc_name(rc), (int)rc, (unsigned)created, cause,
                     (unsigned long long)v.alloc.calls, (unsigned long long)v.alloc.requested,
                     (unsigned long long)v.alloc.next, (unsigned long long)v.alloc.limit,
                     (unsigned)v.alloc.last_count, (unsigned)v.alloc.last_purpose,
                     v.alloc.last_rc,
                     (unsigned)adv_subject_count(&v),
                     (unsigned)adv_subject_cap(&v),
                     tail_idx, rc_name(pf.rc), (unsigned)pf.got, (unsigned)pf.valid,
                     (unsigned)pf.entry_used, (unsigned)pf.entry_cap,
                     (unsigned)pf.attrs_used, (unsigned)pf.slots,
                     (unsigned)pf.needs_ext,
                     (unsigned)v.mctx.obj_scratch_bytes, (unsigned)STFS_META_DIR_CAP_BYTES);
            if (rc == STFS_ERR_NO_SPACE) {
                ok("D02", "父目录写入失败 ⇒ 明确 NO_SPACE（成因见 detail 的实测证据；不静默丢条目）", d);
            } else {
                bad("D02", "期望 NO_SPACE", d);
            }
        }
        break;
    }
    if (!rc_hit) {
        snprintf(d, sizeof(d), "建了 %u 个仍未失败（上限未触发）", (unsigned)created);
        bad("D02", "期望 NO_SPACE", d);
    }

    /* 分配器记账断言（**R11 定案后的口径修正，2026-09-30**）-------------------------
     * 旧口径："宿主分配器从未把请求放到限外（over_limit==0）"判红。
     * 经 R11 核验（报告 .tools/r11-report.md §0/§2/§3）该口径**错**：
     *   · over_limit 统计的是"分配器**拒绝**了多少次放不下的连续段请求"
     *     （唯一自增点＝adv_alloc 里的 `a->over_limit++`），即分配器**履行契约**
     *     （40/README.md:155：连续区间由分配器给出，给不出就拒）——拒绝 ≠ 越额；
     *   · 真正的越界判据是 max_end（**只在成功分配时更新**：`if (next+count > max_end)`），
     *     见下面的 D04；
     *   · 把"拒绝次数==0"当红线，等于要求本段循环（一直建目录到 NO_SPACE）不要退出：
     *     实测被拒请求＝主体表镜像对象的**按需增长**（payload_len = 48 + count×128，
     *     ceil(÷4088)）：128 MiB 卷上一次成功分配止于 23874（剩 4 簇）时表需要
     *     count=1131 ⇒ 34 簇；256 MiB 卷止于 56595（剩 35 簇）时 count=1816 ⇒ 54 簇
     *     ⇒ 必然"剩余量 < 请求量" ⇒ 必被拒一次。算术与实测逐字吻合（报告 §3.2）。
     * 故：over_limit 降级为**观察量**（ok() 只记录，不判红）。 */
    snprintf(d, sizeof(d),
             "分配器拒绝过 %llu 次放不下的连续段请求（观察量：拒绝＝分配器履行契约）；"
             "成功分配的最大触及边界 max_end=%llu ≤ 几何数据区簇=%llu；"
             "【观察量】请求起始点已越限 %llu 次（宿主私有游标，FS 无从知晓 ⇒ 不判红）",
             (unsigned long long)v.alloc.over_limit, (unsigned long long)v.alloc.max_end,
             (unsigned long long)v.data_clusters, (unsigned long long)v.alloc.over_start);
    ok("D03", "分配器拒绝计数（观察量，不判红）：拒绝是分配器的契约行为", d);
    check_bool("D04", "最大触及簇边界 ≤ 几何数据区簇（不越界）",
               v.alloc.max_end <= v.data_clusters, d);
    /* D03b（★ 设计级修法 2026-10-01「从设计上避免这种问题」）：不变量从
     *   「**FS 的请求起始点**」（FS 无从知晓宿主私有游标 ⇒ 无法保证，且与 [D06] 结构性
     *   冲突）**移到**「**宿主的交付义务**」：交出的簇**不得重复**。
     *   同一簇交出两次 ⇒ 两个对象共占一簇 ⇒ 数据损坏级真 BUG。
     *   此判据可构造性检查，与「放不下就拒」的契约不可能冲突。
     *   取证：.tools/adv-trace-e2e.log（填到 limit ⇒ over_start=1）、
     *        .tools/pret13-trace.log（填到 limit-1 ⇒ over_start=0）。 */
    {
        char d2[512];
        snprintf(d2, sizeof(d2),
                 "宿主游标已推进到 %llu；**重复交出** %llu 次（期望 0）；"
                 "max_end=%llu ≤ 几何数据区簇=%llu；【观察量】起始点越限 %llu 次",
                 (unsigned long long)v.alloc.next, (unsigned long long)v.alloc.dup_issued,
                 (unsigned long long)v.alloc.max_end, (unsigned long long)v.data_clusters,
                 (unsigned long long)v.alloc.over_start);
        check_bool("D03b", "宿主交出的簇**从不重复**（同一簇不被交付两次 ⇒ 无对象共占一簇）",
                   v.alloc.dup_issued == 0u, d2);
    }
    check_bool("D05", "至少发生过一次真实的簇分配", v.alloc.requested > 0u, d);

    /* --- D10：把**分配器额度**收窄，逼出真正的"簇耗尽" ---------------------------
     * 上面 D02 撞的是什么，由它 detail 里的实测证据给出（R12 后不再写死成因）。
     * 本块不依赖那个结论：把宿主分配器的上限设成"当前游标 + 1"
     *（宿主本来就是分配权的所有者）⇒ 下一次 dir_create 必然拿不到簇。 */
    if (getenv("ADV_ALLOC_LIMIT") != NULL && strtoull(getenv("ADV_ALLOC_LIMIT"), NULL, 10) != 0ull) {
        printf("        （ADV_ALLOC_LIMIT 生效：跳过 D10 的自动收窄）\n");
    } else {
        uint64_t before_next = v.alloc.next;
        /* R11 口径修正：over_limit 是**单调累加**的（唯一自增点＝adv_alloc 的
         * `a->over_limit++`），且 D02 阶段已经累加过；"某一段之后 == 0"必须取基线才算得出来。 */
        uint64_t over_before = v.alloc.over_limit;
        v.alloc.limit = (stfs_cluster_t)(before_next + 1u);
        h = STFS_HANDLE_INVALID;
        memset(&attrs, 0, sizeof(attrs));
        rc = stfs_meta_dir_create(v.volume, v.volume, "d_cap0", 0u, 0u, &h, &attrs);
        snprintf(d, sizeof(d),
                 "把分配器收窄到 next+1（%llu）后 dir_create = %s(%d)；"
                 "分配器 over_limit=%llu→%llu max_end=%llu（≤ 收窄后的额度）",
                 (unsigned long long)v.alloc.limit, rc_name(rc), (int)rc,
                 (unsigned long long)over_before, (unsigned long long)v.alloc.over_limit,
                 (unsigned long long)v.alloc.max_end);
        check_bool("D10", "簇额度耗尽 ⇒ 写路径如实失败（NO_SPACE）",
                   rc == STFS_ERR_NO_SPACE, d);
        /* R11 口径修正：旧断言 "over_limit==0" 与本块机制**自相矛盾**——
         * 收窄到 next+1 的**唯一目的**就是让分配器拒一次（拒不到就没有 NO_SPACE），
         * 且 over_limit 单调累加 ⇒ 旧断言恒假。正确的断言是"确实拒了 **且** 拒了没越额"：
         *   · over_limit > over_before：分配器确实拒绝过（D10 机制成立的前提）；
         *   · max_end <= limit（这里 limit 已被收窄）：拒绝没有换来任何越额交出。 */
        check_bool("D11", "额度耗尽：分配器确实拒绝（over_limit 增加）且拒绝未换来越额交出",
                   (v.alloc.over_limit > over_before) &&
                   (v.alloc.max_end <= (uint64_t)v.alloc.limit), d);
        check_bool("D12", "NO_SPACE 时游标未前进（没有半分配）",
                   v.alloc.next == before_next, d);
        v.alloc.limit = (stfs_cluster_t)v.data_clusters;   /* 还原 */
    }

    /* 分配器耗尽后再要一次：仍然 NO_SPACE（不给出越界簇号）。 */
    {
        stfs_cluster_t out = 0u;
        stfs_cluster_t save = v.alloc.limit;
        stfs_status_t a;
        v.alloc.limit = v.alloc.next;      /* 一个簇都不给 */
        a = adv_alloc(&v.alloc, 1u, STFS_ST_PURPOSE_NORMAL, &out);
        snprintf(d, sizeof(d), "alloc = %s(%d) out=%u limit=next=%llu",
                 rc_name(a), (int)a, (unsigned)out, (unsigned long long)v.alloc.limit);
        check_bool("D06", "分配器耗尽后如实 NO_SPACE", a == STFS_ERR_NO_SPACE, d);
        v.alloc.limit = save;
    }

    /* 卷标 / 簇大小回读（证明写路径没有把卷结构搞坏）。 */
    {
        stfs_volume_info_t q;
        memset(&q, 0, sizeof(q));
        q.struct_size = (uint32_t)sizeof(q);
        rc = stfs_meta_volume_query(v.volume, &q);
        snprintf(d, sizeof(d), "rc=%s cluster=%u", rc_name(rc), (unsigned)q.cluster_size);
        check_bool("D07", "填满后卷仍可查询（结构未坏）", rc == STFS_OK, d);
    }

    /* 收尾：flush（写路径落盘）。 */
    {
        stfs_st_flush_result_t fr;
        memset(&fr, 0, sizeof(fr));
        fr.struct_size = (uint32_t)sizeof(fr);
        rc = stfs_meta_volume_flush(v.volume, 1u, &fr);
        snprintf(d, sizeof(d), "flush = %s(%d)", rc_name(rc), (int)rc);
        check_bool("D08", "填满后 flush 成功", rc == STFS_OK, d);
    }

    adv_release(&v);
    return 0;
}

/* ==========================================================================
 * E. 极小卷（放不下）——挂载必须报错，且不越界写
 * ========================================================================== */

static int tiny_mount(const char *path, uint32_t cluster)
{
    adv_vol_t v;
    stfs_volume_info_t info;
    stfs_status_t rc;
    char d[256];

    printf("\n-- E. 极小卷挂载（期望分类错误码；不得越界写）--\n");
    rc = adv_open(&v, path, cluster, 1, 1);
    if (rc != STFS_OK) {
        snprintf(d, sizeof(d), "adv_open = %s(%d)", rc_name(rc), (int)rc);
        ok("E01", "打开极小镜像后装配失败（如实报错）", d);
        return 0;
    }
    rc = adv_mount(&v, &info, 0);
    snprintf(d, sizeof(d), "sectors=%llu cluster=%u  mount = %s(%d)",
             (unsigned long long)v.sectors, (unsigned)v.cluster_size, rc_name(rc), (int)rc);
    if (rc == STFS_OK) {
        bad("E01", "极小卷**不应**挂载成功（容量 < 最小分区）", d);
    } else {
        ok("E01", "极小卷挂载被拒（分类错误码）", d);
    }
    adv_release(&v);
    return 0;
}

/* ==========================================================================
 * F. 父目录载荷容量诊断：把"目录块能装多少 / 满在哪"摆成**真实数字**
 * ==========================================================================
 * R12 修复（2026-09-30）：旧版用 `STFS_META_DIR_INIT_BYTES(2048)` 当读缓冲容量去读一个
 * 已经长到 `STFS_META_DIR_CAP_BYTES(4088)` 的目录块 ⇒ 12 档**全部**
 * `BUFFER_TOO_SMALL`，诊断**一行数据都没有**（死的）。现在一律按 `dir_facts()` 的
 * 契约容量（CAP）读 —— 与包 40 自己读目录块的容量同一来源。
 *
 * F 段三块：
 *   F1 基本事实：连续建 12 个目录，逐档打印条目区/属性槽用量 + `needs_ext` + 链指针；
 *   F2 「属性槽确实耗尽」构造：在新建子目录里连续建子项直到 `needs_ext==1`
 *      （`attrs_used == slots`），再给正/反两个对照（额度充足 ⇒ 扩块成功；额度为 0 ⇒ NO_SPACE）；
 *   F3 「非分配器的 NO_SPACE」构造：把调用方对象缓冲临时压到 < DIR_CAP ⇒ dir.c 前置判据
 *      直接 NO_SPACE，**分配器调用数不增**（证明 NO_SPACE 至少有两类可分辨的成因）。
 */

static void diag_dir_capacity(const char *path, uint32_t cluster)
{
    adv_vol_t v;
    stfs_volume_info_t info;
    stfs_volume_open_options_t opts;
    stfs_status_t rc;
    uint32_t i;
    stfs_subject_t root;
    dir_facts_t pf;

    printf("\n-- F. 父目录载荷容量诊断 --\n");
    rc = adv_open(&v, path, cluster, 0, 1);
    if (rc != STFS_OK) { bad("F00", "打开镜像", "adv_open 失败"); return; }
    v.mctx.flags = STFS_META_OPEN_INIT_TABLES;
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "adversarial_probe(diag)";
    opts.flags = 0u;
    opts.cluster_size = v.cluster_size;
    memset(&info, 0, sizeof(info));
    info.struct_size = (uint32_t)sizeof(info);
    rc = stfs_meta_volume_open(&v.mctx, &opts, &v.volume, &info);
    if (rc != STFS_OK) {
        printf("        volume_open = %s(%d)\n", rc_name(rc), (int)rc);
        adv_release(&v);
        return;
    }
    v.mounted = 1;
    printf("        簇大小=%u payload=%u  obj_scratch_bytes=%u  "
           "DIR_INIT_BYTES=%u  DIR_CAP_BYTES=%u（读缓冲按 CAP，不再用 INIT）\n",
           (unsigned)v.cluster_size, (unsigned)v.payload_bytes,
           (unsigned)v.mctx.obj_scratch_bytes, (unsigned)STFS_META_DIR_INIT_BYTES,
           (unsigned)STFS_META_DIR_CAP_BYTES);
    if (v.mctx.obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        bad("F01", "调用方对象缓冲必须 ≥ 一个目录块（STFS_META_DIR_CAP_BYTES）", "读不了目录块");
        adv_release(&v);
        return;
    }

    memset(&root, 0, sizeof(root));
    root.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;      /* 根目录 = 块 0 */

    /* ---- F1：基本事实（连续建 12 个目录）------------------------------------ */
    for (i = 0u; i < 12u; i++) {
        char name[32];
        stfs_handle_t h = STFS_HANDLE_INVALID;
        stfs_file_attrs_t at;
        memset(&at, 0, sizeof(at));
        snprintf(name, sizeof(name), "d%d", (unsigned)i);
        rc = stfs_meta_dir_create(v.volume, v.volume, name, 0u, 0u, &h, &at);
        if (h != STFS_HANDLE_INVALID) {   /* 用完就放：别把句柄池耗尽（那会污染后续构造） */
            stfs_meta_handle_slot_t *s = stfs_meta_slot_of(h, v.volume);
            if (s != NULL) {
                stfs_meta_slot_free(s);
            }
        }
        dir_facts(&v, &root, &pf);
        {
            dir_facts_t tf;
            int tail_idx = dir_tail_facts(&v, &root, &tf);
            printf("        [%2u] dir_create=%-8s(%3d) 块0(读 rc=%s got=%u 头校=%u) "
                   "条目=%u/%u 属性槽=%u/%u 末块满=%u next_chunk=%u；末块[%d] 属性槽=%u/%u "
                   "末块满=%u；主体表=%u/%u 分配器 next=%llu\n",
                   (unsigned)i, rc_name(rc), (int)rc, rc_name(pf.rc), (unsigned)pf.got,
                   (unsigned)pf.valid, (unsigned)pf.entry_used, (unsigned)pf.entry_cap,
                   (unsigned)pf.attrs_used, (unsigned)pf.slots, (unsigned)pf.needs_ext,
                   (unsigned)pf.next_chunk, tail_idx, (unsigned)tf.attrs_used,
                   (unsigned)tf.slots, (unsigned)tf.needs_ext,
                   (unsigned)adv_subject_count(&v),
                   (unsigned)adv_subject_cap(&v),
                   (unsigned long long)v.alloc.next);
        }
    }

    /* ---- F2：「属性槽确实耗尽」构造 ----------------------------------------- */
    printf("\n-- F2. 「属性槽确实耗尽」构造（新建子目录 dattr 里连续建子项）--\n");
    {
        stfs_handle_t hattr = STFS_HANDLE_INVALID;
        stfs_file_attrs_t at;
        stfs_subject_t attr_subj;      /* dattr 的块 0 = {FOLDER_LOG, hash("dattr"), 0} */
        stfs_subject_t ext_subj;       /* dattr 的块 1 = {FOLDER_LOG, a+EXT_BASE, 1} */
        uint64_t calls0 = v.alloc.calls;
        uint64_t calls_full = 0u, calls_ext = 0u;
        uint32_t k;
        int full_seen = 0;

        memset(&at, 0, sizeof(at));
        rc = stfs_meta_dir_create(v.volume, v.volume, "dattr", 0u, 0u, &hattr, &at);
        printf("        建 dattr：%s(%d)（句柄保留，作为子项父句柄）\n", rc_name(rc), (int)rc);
        if (rc != STFS_OK || hattr == STFS_HANDLE_INVALID) {
            bad("F02", "F2 构造无法开始（dattr 未建立）", "见上");
        } else {
            memset(&attr_subj, 0, sizeof(attr_subj));
            attr_subj.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
            attr_subj.a = stfs_meta_name_hash("dattr");
            ext_subj = attr_subj;
            ext_subj.a = attr_subj.a + STFS_META_DIR_EXT_SUBJECT_BASE;
            ext_subj.b = 1u;           /* 块 1（dir.c::dir_chunk_subject 的公式） */

            for (k = 0u; k < 8u; k++) {
                char cname[32];
                stfs_handle_t ch = STFS_HANDLE_INVALID;
                uint64_t c0 = v.alloc.calls;
                memset(&at, 0, sizeof(at));
                snprintf(cname, sizeof(cname), "c%u", (unsigned)k);
                rc = stfs_meta_dir_create(v.volume, hattr, cname, 0u, 0u, &ch, &at);
                if (ch != STFS_HANDLE_INVALID) {
                    stfs_meta_handle_slot_t *s = stfs_meta_slot_of(ch, v.volume);
                    if (s != NULL) {
                        stfs_meta_slot_free(s);
                    }
                }
                dir_facts(&v, &attr_subj, &pf);
                printf("        [%u] 建 c%u：%-8s(%3d) dattr块0 条目=%u/%u 属性槽=%u/%u "
                       "末块满=%u next_chunk=%u；本次分配调用数=%llu\n",
                       (unsigned)k, (unsigned)k, rc_name(rc), (int)rc,
                       (unsigned)pf.entry_used, (unsigned)pf.entry_cap, (unsigned)pf.attrs_used,
                       (unsigned)pf.slots, (unsigned)pf.needs_ext, (unsigned)pf.next_chunk,
                       (unsigned long long)(v.alloc.calls - c0));
                if (full_seen == 0 && rc == STFS_OK && pf.valid != 0u && pf.needs_ext != 0u) {
                    full_seen = 1;
                    calls_full = v.alloc.calls;
                    printf("        ★ 属性槽确实耗尽：attrs_used=%u == slots=%u，"
                           "needs_ext=1 ⇒ 下一条**必须扩块**（与 dir.c 同一判据）\n",
                           (unsigned)pf.attrs_used, (unsigned)pf.slots);
                    break;
                }
            }
            if (full_seen == 0) {
                printf("        [未覆盖] F2：8 次建子项内未观测到属性槽满（needs_ext=1）；"
                       "还缺的观测=每块属性槽数（STFS_META_DIR_ATTRS_PER_CLUSTER）与条目宽度的实际值\n");
            }

            /* 反对照：**趁块0还是末块且属性槽已满**，把额度收窄到 0
             * ⇒ 这一次调用必然先走 ensure_room 的扩块，扩块拿不到对象 ⇒ NO_SPACE。
             * （放在正对照之前：一旦扩了块，末块就变成块1，块0 的"满"不再是触发条件。） */
            {
                stfs_cluster_t save = v.alloc.limit;
                stfs_handle_t ch = STFS_HANDLE_INVALID;
                dir_facts(&v, &attr_subj, &pf);
                printf("        [反对照] 调用前：块0（=末块）属性槽=%u/%u 末块满=%u next_chunk=%u；"
                       "把分配器额度收窄到 next=%llu（0 个簇）\n",
                       (unsigned)pf.attrs_used, (unsigned)pf.slots,
                       (unsigned)pf.needs_ext, (unsigned)pf.next_chunk,
                       (unsigned long long)v.alloc.next);
                v.alloc.limit = v.alloc.next;      /* 一个簇都不给 */
                memset(&at, 0, sizeof(at));
                rc = stfs_meta_dir_create(v.volume, hattr, "c_zero", 0u, 0u, &ch, &at);
                printf("        [反对照] 建 c_zero：%s(%d)；分配器 last{count=%u rc=%d}；"
                       "【同一判定函数】%s\n",
                       rc_name(rc), (int)rc, (unsigned)v.alloc.last_count, v.alloc.last_rc,
                       dir_nospace_cause(&v, &pf));
                v.alloc.limit = save;
                dir_facts(&v, &attr_subj, &pf);
                printf("        [反对照] 失败后复查块0：属性槽=%u/%u 末块满=%u next_chunk=%u"
                       "（未扩块、无半成品）\n",
                       (unsigned)pf.attrs_used, (unsigned)pf.slots,
                       (unsigned)pf.needs_ext, (unsigned)pf.next_chunk);
            }

            /* 正对照：额度恢复充足 ⇒ 下一条应当扩块成功，链指针出现、新块属性槽重置 */
            {
                stfs_handle_t ch = STFS_HANDLE_INVALID;
                uint64_t c0 = v.alloc.calls;
                memset(&at, 0, sizeof(at));
                rc = stfs_meta_dir_create(v.volume, hattr, "c_full", 0u, 0u, &ch, &at);
                if (ch != STFS_HANDLE_INVALID) {
                    stfs_meta_handle_slot_t *s = stfs_meta_slot_of(ch, v.volume);
                    if (s != NULL) {
                        stfs_meta_slot_free(s);
                    }
                }
                calls_ext = v.alloc.calls - c0;
                dir_facts(&v, &attr_subj, &pf);
                printf("        [正对照] 额度充足时再建 1 条：%s(%d)；块0 next_chunk=%u；"
                       "本次分配调用数=%llu\n",
                       rc_name(rc), (int)rc, (unsigned)pf.next_chunk,
                       (unsigned long long)calls_ext);
                if (pf.next_chunk != 0u) {
                    dir_facts(&v, &ext_subj, &pf);
                    printf("        [正对照] 新块（块1）：读 rc=%s got=%u 头校=%u 条目=%u/%u "
                           "属性槽=%u/%u 末块满=%u next_chunk=%u ⇒ 属性槽已重置\n",
                           rc_name(pf.rc), (unsigned)pf.got, (unsigned)pf.valid,
                           (unsigned)pf.entry_used, (unsigned)pf.entry_cap,
                           (unsigned)pf.attrs_used, (unsigned)pf.slots,
                           (unsigned)pf.needs_ext, (unsigned)pf.next_chunk);
                }
            }
            if (hattr != STFS_HANDLE_INVALID) {
                stfs_meta_handle_slot_t *s = stfs_meta_slot_of(hattr, v.volume);
                if (s != NULL) {
                    stfs_meta_slot_free(s);
                }
            }
        }
        printf("        （F2 起止分配调用数：%llu → %llu；属性槽满后扩块用了 %llu 次调用）\n",
               (unsigned long long)calls0, (unsigned long long)v.alloc.calls,
               (unsigned long long)(calls_full != 0u ? calls_ext : 0u));
    }

    /* ---- F3：「非分配器的 NO_SPACE」构造 ------------------------------------- */
    printf("\n-- F3. 「非分配器的 NO_SPACE」构造（调用方对象缓冲 < 一个目录块）--\n");
    {
        uint32_t saved_bytes = v.mctx.obj_scratch_bytes;
        uint64_t c0 = v.alloc.calls;
        stfs_handle_t h = STFS_HANDLE_INVALID;
        stfs_file_attrs_t at;
        memset(&at, 0, sizeof(at));
        v.mctx.obj_scratch_bytes = STFS_META_DIR_INIT_BYTES;   /* 2048 < DIR_CAP(4088) */
        rc = stfs_meta_dir_create(v.volume, v.volume, "dnomem", 0u, 0u, &h, &at);
        printf("        obj_scratch_bytes=%u(<DIR_CAP=%u) ⇒ dir_create=%s(%d)；"
               "分配器调用增量=%llu\n",
               (unsigned)v.mctx.obj_scratch_bytes, (unsigned)STFS_META_DIR_CAP_BYTES,
               rc_name(rc), (int)rc, (unsigned long long)(v.alloc.calls - c0));
        printf("        【同一判定函数】%s\n", dir_nospace_cause(&v, &pf));
        v.mctx.obj_scratch_bytes = saved_bytes;
        if (rc == STFS_ERR_NO_SPACE && v.alloc.calls == c0) {
            ok("F03", "非分配器成因可分辨：缓冲过小 ⇒ NO_SPACE 且分配器零调用", NULL);
        } else {
            bad("F03", "F3 构造未得到『NO_SPACE 且分配器零调用』",
                "见上一行的 dir_create rc / 调用增量");
        }
    }

    adv_release(&v);
}

/* ==========================================================================
 * G. 引导文件表核验面（对抗：引导表被改坏时，公开面报不报）
 * ========================================================================== */

static void boot_probe_mode(const char *path, uint32_t cluster)
{
    adv_vol_t v;
    stfs_volume_info_t info;
    stfs_meta_boot_probe_result_t bp;
    stfs_status_t rc;
    char d[300];
    int i;

    printf("\n-- G. 引导文件表核验面 --\n");
    rc = adv_open(&v, path, cluster, 1, 1);
    if (rc != STFS_OK) { bad("G00", "打开镜像", "adv_open 失败"); return; }
    rc = adv_mount(&v, &info, 1);
    if (rc != STFS_OK) {
        printf("        mount = %s(%d)（挂了就没法继续）\n", rc_name(rc), (int)rc);
        adv_release(&v);
        return;
    }
    v.mounted = 1;

    memset(&bp, 0, sizeof(bp));
    bp.struct_size = (uint32_t)sizeof(bp);
    rc = stfs_meta_boot_probe(&v.mctx, &bp);
    snprintf(d, sizeof(d), "rc=%s(%d) bootable=%u entry_count=%u from_secondary=%u kernel_entries=%u",
             rc_name(rc), (int)rc, (unsigned)bp.bootable, (unsigned)bp.entry_count,
             (unsigned)bp.from_secondary, (unsigned)bp.kernel_entries);
    check_bool("G01", "boot_probe 在**引导表被改坏**的镜像上仍报成功（未做 CRC 校验 ⇒ 对抗发现）",
               rc == STFS_OK, d);

    for (i = 0; i < (int)bp.entry_count && i < 4; i++) {
        snprintf(d, sizeof(d), "entry[%d]: lba=%llu size=%llu crc32c=0x%08X role=%u",
                 i, (unsigned long long)bp.entries[i].lba,
                 (unsigned long long)bp.entries[i].size_bytes,
                 (unsigned)bp.entries[i].crc32c, (unsigned)bp.entries[i].role);
        printf("        %s\n", d);
    }

    /* 若引导表自述了内核条目：**按自述载入**，独立复算 CRC 与自述对照。
     * 这正是引导路径（B0/固件）会做的事——损坏的引导表会让它静默用错数据。 */
    if (bp.kernel_entries > 0u && bp.entries[0].size_bytes > 0u &&
        bp.entries[0].size_bytes <= (uint64_t)STFS_LAYOUT_KERNEL_MAX_BYTES) {
        uint32_t secs = (uint32_t)((bp.entries[0].size_bytes + ADV_SECTOR - 1u) / ADV_SECTOR);
        uint8_t *kb = (uint8_t *)malloc(secs * ADV_SECTOR);
        uint32_t done = 0u, timed = 0u;
        if (kb != NULL) {
            rc = v.dev.read_sectors(&v.dev, bp.entries[0].lba, secs, kb,
                                    STFS_SAFEPATH_IO_TIMEOUT_MS, &done, &timed);
            if (rc == STFS_OK && done == secs) {
                uint32_t got = stfs_sp_crc32c(kb, (size_t)bp.entries[0].size_bytes);
                snprintf(d, sizeof(d),
                         "按引导表自述载入 lba=%llu bytes=%llu：实测 crc32c=0x%08X "
                         "自述 crc32c=0x%08X  一致=%s",
                         (unsigned long long)bp.entries[0].lba,
                         (unsigned long long)bp.entries[0].size_bytes, (unsigned)got,
                         (unsigned)bp.entries[0].crc32c,
                         (got == bp.entries[0].crc32c) ? "是" : "**否**");
                check_bool("G02", "引导载荷 CRC 与引导表自述一致（引导表可信性）",
                           got == bp.entries[0].crc32c, d);
            } else {
                snprintf(d, sizeof(d), "读引导载荷失败 rc=%s(%d) done=%u/%u",
                         rc_name(rc), (int)rc, (unsigned)done, (unsigned)secs);
                check_bool("G02", "按引导表自述能读到引导载荷", 0, d);
            }
            free(kb);
        }
    } else {
        printf("        （引导表自述 kernel_entries=%u ⇒ 没有可载入的引导载荷，"
               "本镜像上无法做载荷对照）\n", (unsigned)bp.kernel_entries);
    }

    /* 总账扩展的交叉校验也不覆盖引导表 ⇒ 记一条事实 */
    adv_release(&v);
}

/* ==========================================================================
 * H. 卷容量边界扫描（放不下 ⇒ 分类错误码；每个容量段都实测）
 * ========================================================================== */

static int tiny_scan(char **items, int n)
{
    int i;
    printf("\n-- H. 容量边界扫描（%d 档；期望每档都是**分类错误码**，不得崩溃/越界写）--\n", n);
    for (i = 0; i < n; i++) {
        adv_vol_t v;
        stfs_volume_info_t info;
        stfs_status_t mrc;
        stfs_status_t orc;
        char *eq = strchr(items[i], '=');
        const char *secs = "?";
        const char *path = items[i];

        if (eq == NULL) {
            fprintf(stderr, "scan 参数须为 <path>=<sectors>\n");
            return 2;
        }
        *eq = '\0';
        secs = eq + 1;

        orc = adv_open(&v, path, ADV_CLUSTER_DEFAULT, 1, 1);
        if (orc != STFS_OK) {
            printf("        sectors=%-8s adv_open=%s(%d)\n", secs, rc_name(orc), (int)orc);
            if (orc == STFS_ERR_NO_SPACE || orc == STFS_ERR_INVALID_ARG ||
                orc == STFS_ERR_CORRUPT || orc == STFS_ERR_NOT_SUPPORTED) {
                ok("H01", "容量不足 ⇒ 装配期分类错误码", secs);
            } else {
                bad("H01", "装配期返回码不可辨认", secs);
            }
            continue;
        }
        mrc = adv_mount(&v, &info, 0);
        printf("        sectors=%-8s adv_open=OK  mount=%s(%d)\n", secs, rc_name(mrc), (int)mrc);
        if (mrc == STFS_OK) {
            adv_release(&v);
            bad("H01", "该容量**不应**挂载成功", secs);
            continue;
        }
        if (mrc == STFS_ERR_NO_SPACE || mrc == STFS_ERR_INVALID_ARG ||
            mrc == STFS_ERR_CORRUPT || mrc == STFS_ERR_NOT_SUPPORTED ||
            mrc == STFS_ERR_LEDGER_PRIMARY_CORRUPT ||
            mrc == STFS_ERR_LEDGER_SECONDARY_CORRUPT) {
            ok("H01", "容量不足 ⇒ 挂载期分类错误码（不崩溃、不静默通过）", secs);
        } else {
            bad("H01", "容量不足但返回码不是可辨认的分类错误码", secs);
        }
        adv_release(&v);
    }
    printf("\n---- adversarial_probe[scan]：通过 %d 项，失败 %d 项 ----\n", g_pass, g_fail);
    return g_fail;
}

/* ==========================================================================
 * I. 持续写入负载（供"中途掉电"用：把写入窗口拉长，便于在写入中途强杀）
 * ========================================================================== */

static int fill_workload(const char *path, uint32_t cluster, unsigned budget)
{
    adv_vol_t v;
    stfs_volume_info_t info;
    stfs_volume_open_options_t opts;
    stfs_status_t rc;
    unsigned i;
    uint32_t created = 0u, removed = 0u;
    int stuck = 0;
    char d[256];

    rc = adv_open(&v, path, cluster, 0, 1);
    if (rc != STFS_OK) { bad("I00", "打开镜像", "adv_open 失败"); return 1; }
    v.mctx.flags = STFS_META_OPEN_INIT_TABLES;
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = "adversarial_probe(fill)";
    opts.flags = 0u;
    opts.cluster_size = v.cluster_size;
    memset(&info, 0, sizeof(info));
    info.struct_size = (uint32_t)sizeof(info);
    rc = stfs_meta_volume_open(&v.mctx, &opts, &v.volume, &info);
    if (rc != STFS_OK) {
        snprintf(d, sizeof(d), "volume_open = %s(%d)", rc_name(rc), (int)rc);
        bad("I00", "读写挂载", d);
        adv_release(&v);
        return 1;
    }
    v.mounted = 1;

    /* 只建 2 个目录（根目录的属性槽只有 4 个，见 F 诊断）——留出槽位给工作文件。
     * 目的不是"填满目录"，而是把**有内容的卷**准备好，随后在同一文件上持续 open/close。 */
    for (i = 0u; i < 2u; i++) {
        char name[32];
        stfs_handle_t h = STFS_HANDLE_INVALID;
        stfs_file_attrs_t at;
        memset(&at, 0, sizeof(at));
        snprintf(name, sizeof(name), "w%u", (unsigned)i);
        rc = stfs_meta_dir_create(v.volume, v.volume, name, 0u, 0u, &h, &at);
        if (rc != STFS_OK) {
            printf("        （建 w%u 失败：%s(%d)）\n", (unsigned)i, rc_name(rc), (int)rc);
        }
    }

    /* 先建一个文件：之后就在**同一个文件**上反复 open/close + 周期 flush。
     * 换名字建新文件会撞上"父目录属性槽只有 4 个"（见 F 诊断），但同名字 open/close
     * 可以无限重复 —— 这正是"持续写入"需要的。 */
    {
        stfs_file_open_options_t fopts;
        stfs_file_attrs_t at;
        stfs_handle_t fh = STFS_HANDLE_INVALID;
        uint32_t made = 0u;
        memset(&fopts, 0, sizeof(fopts));
        fopts.struct_size = (uint32_t)sizeof(fopts);
        fopts.path = "wf";
        fopts.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
        fopts.share = (uint64_t)STFS_SHARE_ALL;
        fopts.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
        memset(&at, 0, sizeof(at));
        rc = stfs_meta_file_open(v.volume, &fopts, &fh, &at, &made);
        printf("        （建立工作文件 wf：%s(%d) created=%u）\n", rc_name(rc), (int)rc,
               (unsigned)made);
        if (rc == STFS_OK && fh != STFS_HANDLE_INVALID) {
            (void)stfs_meta_file_close(fh);
        }
    }

    for (i = 0u; i < budget; i++) {
        stfs_file_open_options_t fopts;
        stfs_file_attrs_t at;
        stfs_handle_t fh = STFS_HANDLE_INVALID;
        uint32_t made = 0u;

        memset(&fopts, 0, sizeof(fopts));
        fopts.struct_size = (uint32_t)sizeof(fopts);
        fopts.path = "wf";
        fopts.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
        fopts.share = (uint64_t)STFS_SHARE_ALL;
        memset(&at, 0, sizeof(at));
        rc = stfs_meta_file_open(v.volume, &fopts, &fh, &at, &made);
        if (rc == STFS_OK) {
            created++;
            if (fh != STFS_HANDLE_INVALID) {
                (void)stfs_meta_file_close(fh);
            }
        } else {
            stuck++;
            if (stuck <= 5) {
                printf("        [fill] file_open(wf) = %s(%d)\n", rc_name(rc), (int)rc);
            }
            if (stuck > 64) {
                break;
            }
        }
        if ((i % 8u) == 0u) {
            stfs_st_flush_result_t fr;
            memset(&fr, 0, sizeof(fr));
            fr.struct_size = (uint32_t)sizeof(fr);
            (void)stfs_meta_volume_flush(v.volume, 1u, &fr);
        }
    }

    snprintf(d, sizeof(d), "budget=%u created=%u removed=%u stuck=%u 分配器 next=%llu/%llu",
             budget, (unsigned)created, (unsigned)removed, (unsigned)stuck,
             (unsigned long long)v.alloc.next, (unsigned long long)v.alloc.limit);
    ok("I01", "持续写入负载执行完毕（掉电场景里通常**到不了这里**）", d);
    printf("\n---- adversarial_probe[fill]：通过 %d 项，失败 %d 项 ----\n", g_pass, g_fail);
    adv_release(&v);
    return 0;
}

/* ---------------------------------------------------------------- main */

/* ★task-113（旁路退场 ②迁移）：原来这里是 `ADV_SKIP_SLOT_TEST` **环境变量静默跳过** ——
 *   设了就少跑 D00（句柄池满的返回码用例），输出里一个标记都不留（清点 A9 的原话：
 *   「跑了但少一条，输出里没有已跳过标记」）。按本仓纪律「跳过必须明说」（A12/A19 同族），
 *   改成**显式 CLI** 且跳过时打印一行：这样「少跑了一条」是可见事实，不是隐形旁路。
 *   判据：不传该开关时 D00 照跑、通过/失败计数逐字不变；传了则输出里必有 SKIP D00 一行。 */
static int g_skip_slot_test = 0;

static void parse_flags(int argc, char **argv)
{
    int i;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--skip-slot-test") == 0) { g_skip_slot_test = 1; }
    }
}

static int parse_cluster(int argc, char **argv, uint32_t *out)
{
    int i;
    *out = ADV_CLUSTER_DEFAULT;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--cluster") == 0 && i + 1 < argc) {
            *out = (uint32_t)strtoul(argv[i + 1], NULL, 10);
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode;
    uint32_t cluster = ADV_CLUSTER_DEFAULT;

    if (argc < 2) {
        fprintf(stderr, "用法：adversarial_probe misuse | ro <img> | rw <img> | tiny <img> | "
                        "diag <img> | bootprobe <img> | scan <img> <sectors> ... "
                        "[--cluster K] [--skip-slot-test]\n");
        return 2;
    }
    mode = argv[1];
    parse_flags(argc, argv);   /* 全 argv 扫一遍：开关可以出现在任何位置 */
    if (strcmp(mode, "misuse") == 0) {
        misuse_null();
        misuse_struct_size();
    } else if (strcmp(mode, "scan") == 0) {
        return tiny_scan(argv + 2, argc - 2);
    } else if (strcmp(mode, "fill") == 0 && argc >= 3) {
        parse_cluster(argc - 3, argv + 3, &cluster);
        return fill_workload(argv[2], cluster,
                             (argc >= 4) ? (unsigned)strtoul(argv[argc - 1], NULL, 10) : 20000u);
    } else if ((strcmp(mode, "ro") == 0 || strcmp(mode, "rw") == 0 ||
                strcmp(mode, "tiny") == 0 || strcmp(mode, "diag") == 0 ||
                strcmp(mode, "bootprobe") == 0) && argc >= 3) {
        adv_vol_t v;
        stfs_status_t rc;
        parse_cluster(argc - 3, argv + 3, &cluster);
        if (strcmp(mode, "diag") == 0) {
            diag_dir_capacity(argv[2], cluster);
        } else if (strcmp(mode, "bootprobe") == 0) {
            boot_probe_mode(argv[2], cluster);
        } else if (strcmp(mode, "rw") == 0) {
            rw_fill(argv[2], cluster);
        } else if (strcmp(mode, "tiny") == 0) {
            tiny_mount(argv[2], cluster);
        } else {
            stfs_volume_info_t info;
            rc = adv_open(&v, argv[2], cluster, 1, 0);   /* provide_query = 0：未绑定通道 */
            if (rc != STFS_OK) {
                bad("R00", "只读打开镜像", "adv_open 失败");
                return 1;
            }
            rc = adv_mount(&v, &info, 0);
            if (rc != STFS_OK) {
                char d[128];
                snprintf(d, sizeof(d), "mount = %s(%d)", rc_name(rc), (int)rc);
                bad("R00", "只读挂载成功", d);
                adv_release(&v);
                return 1;
            }
            v.mounted = 1;
            ok("R00", "只读挂载成功", NULL);
            device_probes(&v);
            adv_release(&v);
        }
    } else {
        fprintf(stderr, "未知子命令：%s\n", mode);
        return 2;
    }

    printf("\n---- adversarial_probe[%s]：通过 %d 项，失败 %d 项 ----\n", mode, g_pass, g_fail);
    return g_fail;
}
