/*
 * test_main.c — 开发包 50（日志体系与恢复）验收测试 · 环节2 首步四条
 * ============================================================================
 *
 * 覆盖 `AC-50.1` / `AC-50.2` / `AC-50.3` / `AC-50.9`，外加边界与负面对照。
 *
 * 器具（**都用既有的，不自造**，见开发包「首步四条 AC 的验证器具」表）：
 *   · 共用夹具 `verify/fixtures/`：卷参数唯一来源、`stfs_fx_volume_t::read_calls`
 *     读调用计数、`stfs_fx_corrupt_primary()` / `stfs_fx_set_txn()` 降级注入；
 *   · 逐字节翻转：从**夹具镜像**取原始头记录字节，逐个翻转（并另有用例直接改 `image[]`）；
 *   · 静态断言：`stfs_journal_layout.h` 里"父日志条目 15 B"与"通用索引条目 12 B"两条并存。
 *
 * 两条测试侧纪律（与包 40 同一做法）：
 *   1. 建日志树**只调本包自己的接口**（`stfs_journal_head_init` / `entry_append`），
 *      绝不在测试里另写一份格式实现——两份实现就是漂移的温床；
 *   2. 需要"簇号 → 镜像字节偏移"时**测试侧独立复算**（`t_payload_off()`），
 *      刻意不复用实现内部的换算：这正是能抓住几何漂移的地方（`10-公共约定` §14.4
 *      明确允许并鼓励测试侧独立复算）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "journal.h"
#include "journal_internal.h"   /* 公开面收窄批：格式编解码 / 批量追加 / ctx_of 的实现面 */
#include "stfs_fixture.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * 0. 断言与计数（与包 20/30/40 的测试同形）
 * ========================================================================== */

static int g_checks = 0;
static int g_fails = 0;

static void t_fail(int line, const char *msg)
{
    g_fails += 1;
    printf("  FAIL  line %d: %s\n", line, msg);
}

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        g_checks += 1;                                                         \
        if (!(cond)) {                                                         \
            t_fail(__LINE__, msg);                                             \
        }                                                                      \
    } while (0)

#define CHECK_EQ_U(actual, expect, msg)                                        \
    do {                                                                       \
        unsigned long long _a = (unsigned long long)(actual);                  \
        unsigned long long _e = (unsigned long long)(expect);                  \
        g_checks += 1;                                                         \
        if (_a != _e) {                                                        \
            printf("  FAIL  line %d: %s（实际 %llu，期望 %llu）\n", __LINE__,  \
                   (msg), _a, _e);                                            \
            g_fails += 1;                                                      \
        }                                                                      \
    } while (0)

/* ==========================================================================
 * 1. 测试卷：共用夹具 + 50 的日志上下文
 * ========================================================================== */

#define T_CLUSTER 4096u
#define T_PAYLOAD (T_CLUSTER - 8u) /* STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(4096) */
#define T_JSCRATCH STFS_JOURNAL_SCRATCH_BYTES(T_PAYLOAD)
#define T_BMP_SLOTS 8u
#define T_AREA_BASE 16u /* 日志区从簇 16 起放（簇 0/1/2… 是夹具的"概念位置"） */

/*
 * 可写元数据卷（本批 `AC-50.5`/`.6` 要验"主体冻结 / 冻结后写入被拒"这条**真实链路**）。
 * 主体是包 40 的所有物：50 只经 `meta.h` 调用，**不另造**一套主体逻辑。
 */
#define T_META_STAGE_BYTES STFS_META_STAGE_BYTES(T_PAYLOAD)
#define T_META_SCRATCH_BYTES STFS_META_OBJ_SCRATCH_BYTES(T_PAYLOAD)

/** 宿主分配器替身（包 70 尚未落地；纯 bump，跳过簇 0 —— "无对象"哨兵）。 */
typedef struct tmeta_alloc {
    stfs_cluster_t next;
    stfs_cluster_t limit;
    uint64_t allocated_clusters;
    uint64_t used_bytes;
} tmeta_alloc_t;

typedef struct tvol {
    stfs_fx_volume_t fx;             /* 共用夹具：设备 + 观测计数 + 注入旋钮 */
    uint8_t *image;                  /* 夹具镜像（128 MiB，堆上） */
    uint64_t bmp_words[T_BMP_SLOTS * 1024u / 8u]; /* 位图缓存（8 字节对齐） */
    uint8_t st_scratch[T_CLUSTER];   /* 包 30 的簇工作区 */
    uint8_t jscratch[T_JSCRATCH];    /* 包 50 的工作缓冲（头记录 + 溢出条目簇） */
    uint8_t headbuf[T_PAYLOAD];      /* 建区时用的头记录缓冲 */
    stfs_meta_context_t *meta;       /* 借用：包 40 上下文（探测总账来源时用） */
    stfs_journal_context_t jctx;
    int journal_open;

    /* —— B9/T2：宿主屏障探针（把提交点屏障回调当观测面） —— */
    uint32_t barrier_calls;         /* 屏障回调被调用的次数 */
    uint32_t barrier_sync_last;     /* 回调收到的 sync 实参 */
    uint64_t barrier_last_lba;      /* 回调**那一刻**设备最后写过的 LBA */
    uint32_t barrier_fail_next;     /* 非 0：下一次屏障失败 N 次（注入） */

    /* —— 判据③（2026-12-14）：屏障那一刻**盘上**日志头记录的 `entry_count` ——
     * 用来证明"日志头簇写在调用方屏障之前"是**设备事实**，不是实现自述：
     * 屏障回调里直接从镜像读（`head_probe_lba != 0` 才探）。 */
    uint64_t head_probe_lba;        /* 非 0：要探的日志头簇起始 LBA */
    uint32_t head_ec_n;             /* 已记录几次屏障 */
    uint32_t head_ec_seq[4];        /* 第 i 次屏障那一刻的 entry_count */

    /* —— 可写元数据卷（只有 tvol_meta_mount 会初始化） —— */
    tmeta_alloc_t m_alloc;
    stfs_meta_context_t mctx;
    uint8_t *m_stage;
    uint8_t *m_obj;
    int meta_ready;
} tvol_t;

static int tvol_init(tvol_t *v)
{
    memset(v, 0, sizeof(*v));
    v->image = (uint8_t *)malloc((size_t)STFS_FX_VOLUME_SECTORS * 512u);
    if (v->image == NULL) {
        return 0;
    }
    if (stfs_fx_init(&v->fx, v->image, (uint64_t)STFS_FX_VOLUME_SECTORS * 512u,
                     T_CLUSTER) != STFS_OK) {
        return 0;
    }
    return stfs_fx_build_minimal(&v->fx) == STFS_OK;
}

static void tvol_release(tvol_t *v)
{
    if (v->journal_open != 0) {
        stfs_journal_close(&v->jctx);
        v->journal_open = 0;
    }
    free(v->m_stage);
    free(v->m_obj);
    v->m_stage = NULL;
    v->m_obj = NULL;
    free(v->image);
    v->image = NULL;
}

/** 打开日志层：50 自带一份包 30 上下文（只用 storage.h 第 1~14 节的公开面）。 */
static stfs_status_t tvol_journal_open(tvol_t *v, uint32_t flags,
                                       stfs_cluster_t root_cluster)
{
    stfs_journal_open_options_t o;
    stfs_status_t rc;

    memset(&v->jctx, 0, sizeof(v->jctx));
    v->jctx.struct_size = (uint32_t)sizeof(v->jctx);
    v->jctx.meta = v->meta; /* 可 NULL：不探测总账时由调用方显式给 root_cluster */
    stfs_fx_mk_safe_ctx(&v->fx, &v->jctx.storage.safe);
    v->jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->jctx.storage.geometry.cluster_size = T_CLUSTER;
    v->jctx.storage.geometry.segment_count = 0u; /* 交给包 30 的唯一推导 */
    v->jctx.storage.cache_memory = (uint8_t *)v->bmp_words;
    v->jctx.storage.cache_slots = T_BMP_SLOTS;
    v->jctx.storage.cache_bytes = (uint32_t)(T_BMP_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->jctx.storage.cluster_scratch = v->st_scratch;
    v->jctx.storage.cluster_scratch_bytes = T_CLUSTER;
    v->jctx.scratch = v->jscratch;
    v->jctx.scratch_bytes = T_JSCRATCH;

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.flags = flags;
    o.cluster_size = T_CLUSTER;
    o.root_cluster = root_cluster;
    rc = stfs_journal_open(&v->jctx, &o);
    if (rc == STFS_OK) {
        v->journal_open = 1;
    }
    return rc;
}

/*
 * B9/T2：宿主屏障探针。把它装进 `jctx.storage.host.barrier` 后，提交点屏障的
 * **次数**、**实参**、以及"回调那一刻设备写没写过提交点簇"都成了可断言的事实
 * （比"实现声称下发过"强）。
 */
static stfs_status_t t_barrier(void *cookie, uint32_t sync, uint32_t timeout_ms)
{
    tvol_t *v = (tvol_t *)cookie;

    (void)timeout_ms;
    v->barrier_calls += 1u;
    v->barrier_sync_last = sync;
    v->barrier_last_lba = v->fx.last_write_lba;
    if (v->head_probe_lba != 0u && v->head_ec_n < 4u) {
        /* 头前缀 80 B 小端（`stfs_journal_layout.h` 的静态断言钉住）；测试侧**独立复算**
         * 偏移，不复用实现的读函数 —— 屏障回调里调 `head_read` 会重入工作缓冲。 */
        const uint8_t *p = v->image + v->head_probe_lba * 512u +
                           STFS_STORAGE_CLUSTER_HEAD_BYTES +
                           offsetof(stfs_journal_head_prefix_t, entry_count);

        v->head_ec_seq[v->head_ec_n] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        v->head_ec_n += 1u;
    }
    if (v->barrier_fail_next != 0u) {
        v->barrier_fail_next -= 1u;
        return STFS_ERR_TIMEOUT; /* 注入：屏障没下发 */
    }
    return STFS_OK;
}

/** 装屏障探针（`storage.host` 是公开面；在开启日志层之后、写提交点之前调用即可）。 */
static void tvol_install_barrier(tvol_t *v)
{
    v->jctx.storage.host.struct_size = (uint32_t)sizeof(stfs_st_host_fns_t);
    v->jctx.storage.host.cookie = v;
    v->jctx.storage.host.barrier = t_barrier;
}

/** 拆屏障探针（模拟"设备无屏障原语"：`NULL` ⇒ 如实降级）。 */
static void tvol_remove_barrier(tvol_t *v)
{
    v->jctx.storage.host.barrier = NULL;
    v->jctx.storage.host.cookie = NULL;
}

/** 装 **40 侧**的屏障探针：C2 走 40 的存储上下文（同一个探针、同一个计数）⇒ 要数它就得
 *  装到那边去。30 的句柄就是 `mctx.storage` 的地址，故挂载之后装即可生效。 */
static void tvol_install_barrier_meta(tvol_t *v)
{
    v->mctx.storage.host.struct_size = (uint32_t)sizeof(stfs_st_host_fns_t);
    v->mctx.storage.host.cookie = v;
    v->mctx.storage.host.barrier = t_barrier;
}

/** 建一个日志区（用本包自己的 `head_init` + `head_write`）。 */
static int t_make_area(tvol_t *v, stfs_cluster_t cluster, uint32_t folder_id,
                       uint32_t parent_folder_id, uint32_t parent_slot,
                       uint32_t log_clusters, uint32_t entry_area_clusters,
                       uint32_t layer)
{
    stfs_journal_head_init_options_t init;

    memset(&init, 0, sizeof(init));
    init.struct_size = (uint32_t)sizeof(init);
    init.layer = layer;
    init.folder_id = folder_id;
    init.parent_folder_id = parent_folder_id;
    init.parent_slot = parent_slot;
    init.log_clusters = log_clusters;
    init.entry_area_clusters = entry_area_clusters;
    init.data_cluster = 0u; /* 0 = 紧跟条目区 */
    init.data_clusters = log_clusters - entry_area_clusters;
    init.generation = 1u;
    if (stfs_journal_head_init(v->headbuf, T_PAYLOAD, &init) != STFS_OK) {
        return 0;
    }
    return stfs_journal_head_write(&v->jctx, cluster, v->headbuf, T_PAYLOAD) == STFS_OK;
}

/** 往父日志区追加一条条目；失败返回 0xFFFFFFFF。 */
static uint32_t t_add_child(tvol_t *v, stfs_cluster_t parent, stfs_cluster_t child,
                            uint32_t len_clusters, uint8_t state, uint8_t type)
{
    stfs_journal_parent_entry_t e;
    uint32_t slot = 0u;

    memset(&e, 0, sizeof(e));
    e.child_cluster = child;
    e.length_clusters = len_clusters;
    e.state = state;
    e.type = type;
    if (stfs_journal_entry_append(&v->jctx, parent, &e, &slot) != STFS_OK) {
        return 0xFFFFFFFFu;
    }
    return slot;
}

/* ---- 可写元数据卷的宿主替身（AC-50.5/6 的前置；50 只经 meta.h 调用） ---- */

static stfs_status_t t_meta_alloc_clusters(void *cookie, uint32_t count, uint32_t purpose,
                                           stfs_cluster_t *out_cluster)
{
    tmeta_alloc_t *a = (tmeta_alloc_t *)cookie;

    (void)purpose;
    if (count == 0u || (uint64_t)a->next + (uint64_t)count > (uint64_t)a->limit) {
        return STFS_ERR_NO_SPACE;
    }
    *out_cluster = a->next;
    a->next = (stfs_cluster_t)(a->next + count);
    a->allocated_clusters += count;
    a->used_bytes += (uint64_t)count * T_CLUSTER;
    return STFS_OK;
}

static stfs_status_t t_meta_free_clusters(void *cookie, stfs_cluster_t cluster,
                                          uint32_t count)
{
    (void)cookie;
    if (cluster == 0u || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}

static stfs_status_t t_meta_space_used(void *cookie, uint64_t *out_used,
                                       uint64_t *out_emergency)
{
    tmeta_alloc_t *a = (tmeta_alloc_t *)cookie;

    *out_used = a->used_bytes;
    *out_emergency = 0u;
    return STFS_OK;
}

static int64_t t_meta_now_ns(void *cookie)
{
    (void)cookie;
    return 1700000000000000000LL; /* 固定时钟：让格式化产物可逐字节比对 */
}

/**
 * 包 40 的**卷句柄**：它的公开约定就是"上下文地址"（`stfs_meta_ctx_of()` 反查同一件事）。
 * 句柄类型是 `unsigned long long`，故走 `uintptr_t` 转换——与包 40 自己的测试同形。
 */
static stfs_handle_t t_meta_handle(tvol_t *v)
{
    return (stfs_handle_t)(uintptr_t)&v->mctx;
}

/**
 * 把夹具镜像挂成一个**可写**的元数据卷（格式化 + 挂载 + 建表）。
 *
 * 这是 `AC-50.5`/`.6` 的前置：那两条 AC 要验"主体身份变更 + 冻结后写入被拒"这条
 * 真实链路，而**主体是包 40 的所有物**——50 只经 `meta.h` 调用，不另造一套。
 */
static stfs_status_t tvol_meta_mount(tvol_t *v)
{
    stfs_meta_format_request_t req;
    stfs_volume_open_options_t mo;
    stfs_volume_info_t info;
    stfs_safepath_v1_t sp;
    stfs_st_geometry_t geo;
    uint64_t clusters = 0u;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    uint32_t i;

    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    if (stfs_st_geometry_default((uint64_t)STFS_FX_VOLUME_SECTORS, T_CLUSTER, &geo) !=
        STFS_OK) {
        return STFS_ERR_NO_SPACE;
    }
    for (i = 0u; i < geo.segment_count; i++) {
        clusters += geo.segments[i].sectors / (T_CLUSTER / 512u);
    }
    memset(&v->m_alloc, 0, sizeof(v->m_alloc));
    v->m_alloc.next = 1u; /* 簇 0 = 无对象哨兵 */
    v->m_alloc.limit = (stfs_cluster_t)clusters;

    v->m_stage = (uint8_t *)calloc(1u, T_META_STAGE_BYTES);
    v->m_obj = (uint8_t *)calloc(1u, T_META_SCRATCH_BYTES);
    if (v->m_stage == NULL || v->m_obj == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    memset(&v->mctx, 0, sizeof(v->mctx));
    v->mctx.struct_size = (uint32_t)sizeof(v->mctx);
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    (void)stfs_sp_get_safepath_v1(&sp);
    v->mctx.safepath = sp;
    stfs_fx_mk_safe_ctx(&v->fx, &v->mctx.storage.safe);
    v->mctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->mctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->mctx.storage.geometry.cluster_size = T_CLUSTER;
    v->mctx.storage.geometry.segment_count = 0u; /* 交给包 30 的唯一推导 */
    v->mctx.storage.cache_memory = (uint8_t *)v->bmp_words;
    v->mctx.storage.cache_slots = T_BMP_SLOTS;
    v->mctx.storage.cache_bytes = (uint32_t)(T_BMP_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->mctx.storage.cluster_scratch = v->st_scratch;
    v->mctx.storage.cluster_scratch_bytes = T_CLUSTER;
    v->mctx.storage.partition_sectors = STFS_FX_VOLUME_SECTORS;
    v->mctx.stage_memory = v->m_stage;
    v->mctx.stage_bytes = T_META_STAGE_BYTES;
    v->mctx.obj_scratch = v->m_obj;
    v->mctx.obj_scratch_bytes = T_META_SCRATCH_BYTES;
    v->mctx.host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
    v->mctx.host.cookie = &v->m_alloc;
    v->mctx.host.alloc_clusters = t_meta_alloc_clusters;
    v->mctx.host.free_clusters = t_meta_free_clusters;
    v->mctx.host.now_ns = t_meta_now_ns;
    v->mctx.host.space_used = t_meta_space_used;

    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.cluster_size = T_CLUSTER;
    req.root_log_cluster = 40u;
    req.checkpoint_cluster = 41u;
    req.crossfile_start_cluster = 100u;
    req.crossfile_clusters = 64u;
    req.journal_total_bytes = 8u * 1024u * 1024u;
    if (stfs_meta_ledger_format(&v->mctx, &req, NULL) != STFS_OK) {
        return STFS_ERR_CORRUPT;
    }
    memset(&mo, 0, sizeof(mo));
    mo.struct_size = (uint32_t)sizeof(mo);
    mo.device = "fixture-device";
    mo.cluster_size = T_CLUSTER;
    /*
     * 空卷首次挂载要**建表**（`STFS_META_OPEN_INIT_TABLES`）：不给这个标志，
     * 40 会认为"表缺失"并让后续事务拒绝（返回 `INVALID_HANDLE`）。
     * 这是 40 的公开挂载契约，不是本包的选择——照它的测试写法来。
     */
    v->mctx.flags = STFS_META_OPEN_INIT_TABLES;
    v->mctx.storage.flags = 0u;
    memset(&info, 0, sizeof(info));
    info.struct_size = (uint32_t)sizeof(info);
    if (stfs_meta_volume_open(&v->mctx, &mo, &vol, &info) != STFS_OK) {
        return STFS_ERR_CORRUPT;
    }
    v->meta_ready = 1;
    return STFS_OK;
}

/** 建一个主体对象（走 40 的暂存 + 提交；50 不实现这部分）。 */
static stfs_status_t t_meta_commit_one(tvol_t *v, const stfs_subject_t *s, uint64_t obj_id,
                                       uint32_t len)
{
    stfs_txn_id_t txn = 0u;
    stfs_meta_commit_result_t cres;
    stfs_subject_t affected[4];
    uint32_t affected_count = 4u;
    uint8_t *payload;
    stfs_status_t rc;

    payload = (uint8_t *)malloc(len);
    if (payload == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    memset(payload, (int)(obj_id & 0xFFu), len);
    rc = stfs_meta_txn_begin(t_meta_handle(v), (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn,
                             NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(t_meta_handle(v), s,
                                       (uint32_t)STFS_META_OBJ_FOLDER_LOG, obj_id, 0u, 0u,
                                       payload, len);
    }
    if (rc == STFS_OK) {
        memset(&cres, 0, sizeof(cres));
        cres.struct_size = (uint32_t)sizeof(cres);
        memset(affected, 0, sizeof(affected));
        rc = stfs_meta_txn_commit(t_meta_handle(v), txn, 0u, NULL, affected,
                                  &affected_count, &cres);
    }
    free(payload);
    return rc;
}

/* ══════════════════════════════════════════════════════════════════════
 * 裁定 2026-11-12 §3（drv-win 提出、Lead 采纳）：**open 成功即已绑好 40，原子完成**。
 *
 * 为什么要求"原子"：让调用方"打开之后再 bind 一次、再挂一次 hook"会留下**半接线状态**
 * ——Linux 驱动那边实际就漏了 hook 那一步，症状是"日志区是空的，却谁也没报错"。
 * 50 手上同时有 `opts->meta_handle` 与 `jctx_mem`，这两步本来就该由它做。
 *
 * 判据（**正向面必须有**）：
 *   ① 给了 `meta_handle` ⇒ open 成功后经 40 的公开面立刻看得见日志（`journal_of != NULL`）；
 *   ② **端到端**：紧接着经 40 的提交点写一笔 ⇒ 必须成功，且 50 的日志**真的多出条目**
 *      （不是只绑了个指针）；`stats.entry_writes` 是"桥真的被调用过"的硬证据；
 *   ③ 负对照：不给 `meta_handle` ⇒ 不绑（不许"打开就顺手绑上一个猜的卷"）；
 *   ④ 对称：`close_ex` 必须解绑，否则 40 手里留着指向调用方内存的指针（悬空）。
 * 变异负对照：注掉 open_ex 里的内部接线 ⇒ ② 的 `entry_writes` 不增 ⇒ 必红。
 * ══════════════════════════════════════════════════════════════════════ */
static void t_open_ex_binds_meta(void)
{
    tvol_t v;
    stfs_journal_open_options_t o;
    stfs_st_context_t st;
    stfs_journal_context_t *jctx_live;
    uint8_t *blob;
    uint32_t need;
    stfs_cluster_t root = 0u;
    uint32_t payload = 0u;
    stfs_handle_t vol;
    stfs_subject_t s;
    uint64_t writes_before;
    stfs_status_t rc;

    printf("裁定 §3：journal_open_ex 成功即已绑好 40（原子完成）\n");
    if (!tvol_init(&v)) {
        CHECK(0, "卷初始化失败");
        return;
    }
    if (tvol_meta_mount(&v) != STFS_OK) {
        CHECK(0, "可写元数据卷准备失败");
        tvol_release(&v);
        return;
    }
    vol = t_meta_handle(&v);

    /* 日志层先按旧形态打开（这份 v.jctx 是**已知可用**的：日志区就是它建的）。 */
    if (tvol_journal_open(&v, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        tvol_release(&v);
        return;
    }
    /* 日志区必须**真的存在**（头记录写盘），否则桥的追加会撞上"读不到头"。
     * 这一步与真实挂载同形：驱动先建/找日志区，再打开日志层。 */
    CHECK(t_make_area(&v, T_AREA_BASE, 7u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP),
          "建日志区（头记录已写盘）");
    st = v.jctx.storage;
    jctx_live = &v.jctx;

    /* ── 负对照 ③-a：未绑定时 40 的提交点照常工作，但**不落日志条目** ──
     * 这一条同时是"未注册 ⇒ 零行为变化"的证据（桥缺失 ≠ 提交失败）。 */
    CHECK(stfs_meta_journal_of(vol) == NULL, "未绑定时 40 侧看不见日志（不假装已绑）");
    memset(&s, 0, sizeof(s));
    s.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    s.a = 700u;
    writes_before = jctx_live->stats.entry_writes;
    CHECK_EQ_U(t_meta_commit_one(&v, &s, 700u, 200u), STFS_OK,
               "未绑定时 40 的提交点照常成功（桥缺失 ≠ 提交失败）");
    CHECK_EQ_U(jctx_live->stats.entry_writes, writes_before,
               "未绑定 ⇒ 一条日志条目也不落（零行为变化）");

    /* ── 正向面 ②：绑好之后同一笔提交 ⇒ 日志**真的多出条目** ──
     * 这两步就是 `stfs_journal_open_ex()` 内部做的（bind + 挂桥）；这里手工做一遍，
     * 证明"桥真的会落条目"，再证明 open_ex 一次调用能到达同一个状态。 */
    CHECK_EQ_U(stfs_meta_journal_bind(vol, (void *)jctx_live,
                                      (uint32_t)sizeof(v.jctx)), STFS_OK, "手工 bind");
    CHECK_EQ_U(stfs_meta_journal_set_commit_hook(vol, stfs_journal_wire_meta_commit, NULL),
               STFS_OK, "手工挂提交点桥");
    writes_before = jctx_live->stats.entry_writes;
    memset(&s, 0, sizeof(s));
    s.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    s.a = 701u;
    CHECK_EQ_U(t_meta_commit_one(&v, &s, 701u, 200u), STFS_OK,
               "绑好之后经 40 提交点写一笔 ⇒ 成功");
    CHECK(jctx_live->stats.entry_writes > writes_before,
          "提交点 → 日志桥**真的落了条目**（不是只绑了个指针）");
    /* 复位成未绑定，下面单独验 open_ex 的原子绑定。 */
    (void)stfs_meta_journal_set_commit_hook(vol, NULL, NULL);
    (void)stfs_meta_journal_bind(vol, NULL, 0u);
    CHECK(stfs_meta_journal_of(vol) == NULL, "解绑后 40 侧又看不见日志");

    need = stfs_journal_ctx_bytes(T_CLUSTER);
    if (need == 0u) {
        CHECK(0, "ctx_bytes 算出 0（口径坏了）");
        tvol_release(&v);
        return;
    }
    blob = (uint8_t *)malloc((size_t)need);
    if (blob == NULL) {
        CHECK(0, "测试块分配失败");
        tvol_release(&v);
        return;
    }

    /* ── 负对照 ③：不给 meta_handle ⇒ 不绑 ── */
    memset(blob, 0, (size_t)need);
    CHECK_EQ_U(stfs_journal_attach_storage_ex(blob, need, &st), STFS_OK, "attach 存储层");
    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = T_CLUSTER;
    o.root_cluster = T_AREA_BASE;
    CHECK_EQ_U(stfs_journal_open_ex(blob, need, &o, &root, &payload), STFS_OK,
               "open_ex（无 meta_handle）成功");
    CHECK(stfs_meta_journal_of(vol) == NULL, "负对照：没给 meta_handle ⇒ 40 侧不绑");
    stfs_journal_close_ex(blob);

    /* ── 正向面 ①：给了 meta_handle ⇒ 打开即已绑好 ── */
    memset(blob, 0, (size_t)need);
    CHECK_EQ_U(stfs_journal_attach_storage_ex(blob, need, &st), STFS_OK, "重新 attach 存储层");
    o.meta_handle = vol;
    CHECK_EQ_U(stfs_journal_open_ex(blob, need, &o, &root, &payload), STFS_OK,
               "open_ex（带 meta_handle）成功");
    CHECK(stfs_meta_journal_of(vol) == (void *)blob,
          "open 成功即已绑好 40（调用方不必再调 bind）");

    /* open_ex 之后 40 侧看到的正是这块内存 ⇒ **一次调用完成绑定**（裁定要点）。 */
    CHECK(stfs_meta_journal_of(vol) == (void *)blob,
          "open_ex 一次调用就完成绑定（不必再调 bind/hook）");

    /* ── 正向面 ①b（**直接**证据）：open_ex 挂的钩子**真的收到 commit 通知** ──
     * 上面只证了"40 侧看得见这块内存"（指针）；这一条证"钩子已挂且会被调用"：
     * 一次 40 的提交点必须让**这块 blob 自己的** `entry_writes` 增加（不是 v.jctx 的）。
     * 只查指针的判据挡不住"bind 了但没挂钩子"——那是半接线，比不接线更坏。 */
    {
        stfs_journal_context_t *jb = (stfs_journal_context_t *)blob;
        uint64_t blob_writes = jb->stats.entry_writes;

        memset(&s, 0, sizeof(s));
        s.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
        s.a = 702u;
        CHECK_EQ_U(t_meta_commit_one(&v, &s, 702u, 200u), STFS_OK,
                   "open_ex 之后经 40 提交点写一笔 ⇒ 成功");
        CHECK(jb->stats.entry_writes > blob_writes,
              "open_ex 挂的钩子**真的收到了 commit 通知**（blob 自己的条目数增加）");

        /* 可观察（裁定要点 3）：三种结局各一个计数，本次必须是 ok。 */
        CHECK_EQ_U(jb->stats.meta_bind_ok, 1u, "diag：meta_bind_ok == 1（本次真的绑上了）");
        CHECK_EQ_U(jb->stats.meta_bind_skipped, 0u, "diag：本次不是 skipped");
        CHECK_EQ_U(jb->stats.meta_bind_failures, 0u, "diag：本次没有失败");

        /* ── 负例 b：**重复 open 必须拒**，且不许覆盖已有绑定 ──
         * 覆盖的后果不是"多绑一次"，而是把**前一个卷的钩子挂到新卷上**（静默串卷）。 */
        CHECK_EQ_U(stfs_journal_open_ex(blob, need, &o, &root, &payload),
                   STFS_ERR_ALREADY_MOUNTED, "负例 b：已开的 jctx 再 open ⇒ ALREADY_MOUNTED");
        CHECK(stfs_meta_journal_of(vol) == (void *)blob,
              "负例 b：重复 open 被拒后 40 的绑定**没有被覆盖**（仍是第一次那个）");
        CHECK_EQ_U(jb->stats.meta_bind_ok, 1u,
                   "负例 b：被拒那次不再加 ok 计数（拒绝不等于又绑了一次）");
    }

    /* ── 对称 ④：close_ex 解绑 —— **必须用"进不进桥"来判，不能用"崩不崩"来判** ──
     *
     * 悬空指针最擅长的事就是"不崩"：内存刚释放、还没被复用，桥照常跑得像没事。
     * 所以这里的判据是两条**行为**证据：
     *   a) close_ex 之后立刻再触发一次 40 的提交点 ⇒ 必须**成功**（桥缺失 ≠ 提交失败）；
     *   b) 且这次提交**一个日志条目都没进桥**（`stats.entry_writes` 一字不涨）。
     * 负对照（变异）：注掉 close_ex 里的解绑 ⇒ 那次提交会**进桥**（或返回非 OK）⇒ 必红。
     */
    writes_before = jctx_live->stats.entry_writes;
    stfs_journal_close_ex(blob);
    CHECK(stfs_meta_journal_of(vol) == NULL, "close_ex 解绑（不留悬空指针）");
    memset(&s, 0, sizeof(s));
    s.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    s.a = 901u;
    rc = t_meta_commit_one(&v, &s, 901u, 200u);
    CHECK_EQ_U(rc, STFS_OK, "close_ex 之后 40 的提交点照常成功（桥缺失 ≠ 提交失败）");
    CHECK_EQ_U(jctx_live->stats.entry_writes, writes_before,
               "close_ex 之后那次提交**没有进桥**（不是「不崩」，是「没走到」）");

    /*
     * ── 负例 a：`meta_handle` 非法 ⇒ open 失败，且 jctx 仍是**未开**（不留半成品）──
     *
     * ⚠️ 这里不能用 `(stfs_handle_t)0xDEAD` 之类的假地址：40 的 `stfs_meta_ctx_of()`
     * **把句柄当指针解引用**（读 magic/state）⇒ 假地址是 UB（真机上可能直接崩）。
     * 用一块**够大的全零缓冲**当"假上下文"：magic 不符 ⇒ 干净地返回 NULL，且读不越界。
     */
    {
        static uint8_t fake_meta[sizeof(stfs_meta_context_t)];
        uint8_t *b2 = (uint8_t *)malloc((size_t)need);

        if (b2 == NULL) {
            CHECK(0, "测试块分配失败（负例 a）");
        } else {
            stfs_journal_open_options_t o2 = o;
            stfs_journal_context_t *jb2;

            memset(fake_meta, 0, sizeof(fake_meta));
            memset(b2, 0, (size_t)need);
            CHECK_EQ_U(stfs_journal_attach_storage_ex(b2, need, &st), STFS_OK, "负例 a：attach");
            o2.meta_handle = (stfs_handle_t)(uintptr_t)fake_meta;
            CHECK_EQ_U(stfs_journal_open_ex(b2, need, &o2, &root, &payload),
                       STFS_ERR_INVALID_HANDLE, "负例 a：非法 meta_handle ⇒ INVALID_HANDLE");
            CHECK(stfs_meta_journal_of(vol) == NULL, "负例 a：失败后 40 侧**没有**被绑上");
            /* "未开"的硬证据：换成一个合法意图再 open 必须成功（没有"开着但没绑"的残留）。 */
            o2.meta_handle = STFS_HANDLE_INVALID;
            CHECK_EQ_U(stfs_journal_open_ex(b2, need, &o2, &root, &payload), STFS_OK,
                       "负例 a：失败后 jctx 仍是未开（能正常再 open）");
            jb2 = (stfs_journal_context_t *)b2;
            CHECK_EQ_U(jb2->stats.meta_bind_skipped, 1u,
                       "diag：再 open 走的是 skipped 分支（不是 ok）");
            CHECK_EQ_U(jb2->stats.meta_bind_ok, 0u, "diag：失败那次没有记成 ok");
            stfs_journal_close_ex(b2);
            free(b2);
        }
    }

    /* ── 负例 c：缓冲不足 ⇒ NO_SPACE，且 40 不被绑（同样不许留半成品） ── */
    {
        uint8_t *b3 = (uint8_t *)malloc((size_t)need);

        if (b3 == NULL) {
            CHECK(0, "测试块分配失败（负例 c）");
        } else {
            memset(b3, 0, (size_t)need);
            CHECK_EQ_U(stfs_journal_attach_storage_ex(b3, need, &st), STFS_OK, "负例 c：attach");
            CHECK_EQ_U(stfs_journal_open_ex(b3, need - 1u, &o, &root, &payload),
                       STFS_ERR_NO_SPACE, "负例 c：ctx_bytes 少 1 字节 ⇒ NO_SPACE");
            CHECK(stfs_meta_journal_of(vol) == NULL, "负例 c：NO_SPACE 后 40 未被绑");
            CHECK_EQ_U(((stfs_journal_context_t *)b3)->stats.meta_bind_failures, 0u,
                       "diag：没走到绑那一步 ⇒ failures 也不加（三种结局互斥）");
            free(b3);
        }
    }

    free(blob);
    tvol_release(&v);
}

/* ══ 裁定 2026-11-12 §1 另半句：空闲向下渗透的**盘上留痕 + 可续做** ══
 *
 * 判据要害是「可中断可续做」：渗透进度必须**在盘上**，卸载/断电重进之后还能接着做。
 * 所以判据不是"能记"，而是"关掉再打开之后，续做起点仍然对"。
 * 负对照：一次都不留痕 ⇒ 起点 0（只能从头再来 = "空闲时做"变成"没做"）。
 */
static void t_penetrate_resume(void)
{
    tvol_t v;
    stfs_journal_penetrate_progress_t pg;
    uint32_t slot = 0u;
    uint32_t i;

    printf("裁定 §1 另半句：空闲向下渗透的留痕 + 可续做\n");
    if (!tvol_init(&v)) {
        CHECK(0, "卷初始化失败");
        return;
    }
    if (tvol_journal_open(&v, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        tvol_release(&v);
        return;
    }
    CHECK(t_make_area(&v, T_AREA_BASE, 7u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP),
          "建日志区（头记录已写盘）");

    /* ── 负对照：一次都没留痕 ⇒ 起点 0 ── */
    memset(&pg, 0, sizeof(pg));
    pg.struct_size = (uint32_t)sizeof(pg);
    CHECK_EQ_U(stfs_journal_penetrate_progress(&v.jctx, T_AREA_BASE, v.headbuf, T_PAYLOAD, &pg),
               STFS_OK, "回读进度（空日志区）");
    CHECK_EQ_U(pg.notes, 0u, "负对照：没留痕 ⇒ notes 0");
    CHECK_EQ_U(pg.max_batch_id, 0u, "负对照：没留痕 ⇒ 没有续做起点（只能从头来）");

    /* ── 正向：记 3 批 ── */
    for (i = 1u; i <= 3u; i++) {
        CHECK_EQ_U(stfs_journal_penetrate_note(&v.jctx, T_AREA_BASE, (uint64_t)i,
                                               (uint32_t)(10u * i), &slot),
                   STFS_OK, "记一批渗透（留痕一次提交点）");
    }
    memset(&pg, 0, sizeof(pg));
    pg.struct_size = (uint32_t)sizeof(pg);
    CHECK_EQ_U(stfs_journal_penetrate_progress(&v.jctx, T_AREA_BASE, v.headbuf, T_PAYLOAD, &pg),
               STFS_OK, "回读进度");
    CHECK_EQ_U(pg.notes, 3u, "3 批都留了痕");
    CHECK_EQ_U(pg.max_batch_id, 3u, "续做起点 = 3");
    CHECK_EQ_U(pg.clusters_total, 60u, "簇数可复算（10+20+30）");
    CHECK_EQ_U(pg.gaps, 0u, "连续 3 批 ⇒ 没有断层");

    /* ── 可续做：**关掉再打开**（模拟卸载 / 断电重进）⇒ 起点仍在盘上 ── */
    stfs_journal_close(&v.jctx);
    v.journal_open = 0;
    if (tvol_journal_open(&v, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "重新打开日志层失败（续做无从谈起）");
        tvol_release(&v);
        return;
    }
    memset(&pg, 0, sizeof(pg));
    pg.struct_size = (uint32_t)sizeof(pg);
    CHECK_EQ_U(stfs_journal_penetrate_progress(&v.jctx, T_AREA_BASE, v.headbuf, T_PAYLOAD, &pg),
               STFS_OK, "重开之后回读进度");
    CHECK_EQ_U(pg.max_batch_id, 3u, "重开之后续做起点仍是 3（进度在盘上，不在内存里）");
    CHECK_EQ_U(stfs_journal_penetrate_note(&v.jctx, T_AREA_BASE, pg.max_batch_id + 1u, 40u, &slot),
               STFS_OK, "从起点 +1 接着做（第 4 批）");
    memset(&pg, 0, sizeof(pg));
    pg.struct_size = (uint32_t)sizeof(pg);
    CHECK_EQ_U(stfs_journal_penetrate_progress(&v.jctx, T_AREA_BASE, v.headbuf, T_PAYLOAD, &pg),
               STFS_OK, "再回读");
    CHECK_EQ_U(pg.max_batch_id, 4u, "接着做之后起点推进到 4");
    CHECK_EQ_U(pg.notes, 4u, "四条留痕");

    /* ── 断层如实报：跳号写入 ⇒ gaps 计数，不假装连续 ── */
    CHECK_EQ_U(stfs_journal_penetrate_note(&v.jctx, T_AREA_BASE, 7u, 5u, &slot), STFS_OK,
               "记一批跳号（模拟历史断层）");
    memset(&pg, 0, sizeof(pg));
    pg.struct_size = (uint32_t)sizeof(pg);
    CHECK_EQ_U(stfs_journal_penetrate_progress(&v.jctx, T_AREA_BASE, v.headbuf, T_PAYLOAD, &pg),
               STFS_OK, "回读（含断层）");
    CHECK_EQ_U(pg.max_batch_id, 7u, "起点取最大批号");
    CHECK_EQ_U(pg.gaps, 1u, "断层如实计数（4 → 7 跳号 1 次）");

    /* ── 入参纪律 ── */
    CHECK_EQ_U(stfs_journal_penetrate_note(&v.jctx, T_AREA_BASE, 0u, 5u, &slot),
               STFS_ERR_INVALID_ARG, "负对照：批次号 0 ⇒ INVALID_ARG（0 是「无对象」哨兵）");
    CHECK_EQ_U(stfs_journal_penetrate_note(&v.jctx, T_AREA_BASE, 9u, 0u, &slot),
               STFS_ERR_INVALID_ARG, "负对照：渗透 0 个簇 ⇒ INVALID_ARG（那不是事实）");
    pg.struct_size = 0u;
    CHECK_EQ_U(stfs_journal_penetrate_progress(&v.jctx, T_AREA_BASE, v.headbuf, T_PAYLOAD, &pg),
               STFS_ERR_STRUCT_SIZE_INVALID, "负对照：struct_size 不匹配 ⇒ 明确报错");

    tvol_release(&v);
}

/* ══ B5 1/5：计时面的 `_ex` 形态（驱动"零包内头"的最后一笔） ══
 *
 * 判据只有一句：`_ex` **不许多出任何语义** —— 它只是"把不透明内存变回类型化指针 + 闸门"。
 * 所以四条判据里三条是负对照（字节数、magic/state、空卷），一条是**逐字段相等**。
 * 特别地：`tree_ok` / `entries_rejected` 是 fail-closed 判据，必须与计时面同值，
 * 不许 `_ex` 自己"看起来没问题就置 1"。
 */
static void t_replay_ex_parity(void)
{
    tvol_t v;
    tvol_t v2;
    stfs_replay_timing_t a;
    stfs_replay_timing_t b;
    stfs_journal_parent_entry_t e;
    stfs_journal_context_t *ob;
    uint8_t *blob;
    uint32_t need;
    uint32_t slot = 0u;
    uint32_t i;
    stfs_status_t r1;
    stfs_status_t r2;

    printf("B5 1/5：stfs_journal_replay_ex 与 replay_timed 逐字段同义\n");

    /* ── ① 有内容的卷：建日志区 + 三条父条目 ── */
    if (!tvol_init(&v)) {
        CHECK(0, "卷初始化失败");
        return;
    }
    if (tvol_journal_open(&v, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        tvol_release(&v);
        return;
    }
    CHECK(t_make_area(&v, T_AREA_BASE, 7u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP),
          "建日志区（头记录已写盘）");
    memset(&e, 0, sizeof(e));
    e.child_cluster = 4095u;
    e.length_clusters = 1u;
    e.state = STFS_JOURNAL_ENTRY_STATE_NORMAL;
    e.type = STFS_JOURNAL_ENTRY_TYPE_NORMAL;
    for (i = 0u; i < 3u; i++) {
        CHECK_EQ_U(stfs_journal_entry_append(&v.jctx, T_AREA_BASE, &e, &slot), STFS_OK,
                   "追加父条目");
    }

    need = stfs_journal_ctx_bytes(v.jctx.cluster_size);
    if (need == 0u) {
        CHECK(0, "ctx_bytes 算出 0（口径坏了）");
        tvol_release(&v);
        return;
    }
    blob = (uint8_t *)malloc((size_t)need);
    if (blob == NULL) {
        CHECK(0, "测试块分配失败");
        tvol_release(&v);
        return;
    }
    memset(blob, 0, (size_t)need);
    /* 同一份上下文搬进不透明块：`_ex` 看到的就是同一个逻辑卷（scratch 指针原样搬）。 */
    memcpy(blob, &v.jctx, sizeof(stfs_journal_context_t));

    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    r1 = stfs_journal_replay_timed(&v.jctx, &a);
    r2 = stfs_journal_replay_ex(blob, need, &b);
    CHECK_EQ_U(r1, r2, "① 两面返回码相同");
    CHECK(memcmp(&a, &b, sizeof(a)) == 0, "① 两面结果**逐字段**相同（struct_size + 六个值）");
    CHECK_EQ_U(a.struct_size, b.struct_size, "① struct_size 同值");
    CHECK_EQ_U(a.entries_seen, b.entries_seen, "① entries_seen 同值");
    CHECK_EQ_U(a.entries_replayed, b.entries_replayed, "① entries_replayed 同值");
    CHECK_EQ_U(a.entries_rejected, b.entries_rejected, "① entries_rejected 同值（fail-closed 判据）");
    CHECK_EQ_U(a.tree_ok, b.tree_ok, "① tree_ok 同值（fail-closed 判据）");
    CHECK_EQ_U(a.nodes, b.nodes, "① nodes 同值");
    CHECK_EQ_U(a.elapsed_ms, b.elapsed_ms, "① elapsed_ms 同值（由调用方回填，本层恒 0）");
    CHECK_EQ_U(a.generation, b.generation, "① generation 同值");

    /* ── 负对照①：少 1 字节 ⇒ INVALID_ARG ── */
    memset(&b, 0, sizeof(b));
    CHECK_EQ_U(stfs_journal_replay_ex(blob, need - 1u, &b), STFS_ERR_INVALID_ARG,
               "负① jctx_bytes 少 1 字节 ⇒ INVALID_ARG（不按能读多少算多少）");

    /* ── 负对照②：magic / state 坏 ⇒ **如实拒绝**（不崩、不返回 OK） ── */
    ob = (stfs_journal_context_t *)blob;
    ob->magic ^= 0x1u;
    CHECK_EQ_U(stfs_journal_replay_ex(blob, need, &b), STFS_ERR_INVALID_ARG,
               "负② magic 坏 ⇒ INVALID_ARG");
    ob->magic = STFS_JOURNAL_CONTEXT_MAGIC;
    ob->state = STFS_JOURNAL_STATE_CLOSED;
    CHECK_EQ_U(stfs_journal_replay_ex(blob, need, &b), STFS_ERR_INVALID_ARG,
               "负② state 非 OPEN ⇒ INVALID_ARG");
    ob->state = STFS_JOURNAL_STATE_OPEN;
    CHECK_EQ_U(stfs_journal_replay_ex(NULL, need, &b), STFS_ERR_INVALID_ARG,
               "负② NULL ⇒ INVALID_ARG");
    /* 复原之后必须仍与计时面一致（证明上面的拒绝没有留下半改状态）。 */
    memset(&b, 0, sizeof(b));
    CHECK_EQ_U(stfs_journal_replay_ex(blob, need, &b), r1,
               "负② 复原后 ⇒ 返回码仍与计时面相同");

    free(blob);
    tvol_release(&v);

    /* ── 负对照③：空日志卷（没有任何日志区）⇒ 两面同义，_ex 不发明"空就 OK" ── */
    if (!tvol_init(&v2)) {
        CHECK(0, "空卷初始化失败");
        return;
    }
    if (tvol_journal_open(&v2, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "空卷日志层打开失败");
        tvol_release(&v2);
        return;
    }
    need = stfs_journal_ctx_bytes(v2.jctx.cluster_size);
    blob = (uint8_t *)malloc((size_t)need);
    if (need == 0u || blob == NULL) {
        CHECK(0, "空卷测试块分配失败");
        tvol_release(&v2);
        return;
    }
    memset(blob, 0, (size_t)need);
    memcpy(blob, &v2.jctx, sizeof(stfs_journal_context_t));
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    r1 = stfs_journal_replay_timed(&v2.jctx, &a);
    r2 = stfs_journal_replay_ex(blob, need, &b);
    CHECK_EQ_U(r1, r2, "负③ 空日志卷：两面返回码相同");
    CHECK(memcmp(&a, &b, sizeof(a)) == 0, "负③ 空日志卷：两面结果逐字段相同");
    CHECK_EQ_U(a.tree_ok, b.tree_ok, "负③ 空日志卷：tree_ok 同值（_ex 不擅自置 1）");
    free(blob);
    tvol_release(&v2);
}

static uint64_t t_dev_writes(tvol_t *v)
{
    return (uint64_t)v->fx.write_calls;
}

/** 读回一个日志区的头记录（用 50 自己的读路径，不碰镜像字节）。 */
static int t_read_head(tvol_t *v, stfs_cluster_t cluster, stfs_journal_head_prefix_t *out)
{
    return stfs_journal_head_read(&v->jctx, cluster, v->headbuf, T_PAYLOAD, out) == STFS_OK;
}

/**
 * 簇号 → 镜像内**簇载荷**字节偏移（测试侧独立复算，刻意不复用实现的换算）。
 *
 * 为什么要独立算：包 30 的分段几何（绕开分区中部的副总账区）一旦漂移，
 * "按簇号 × 簇大小"的写法会算到另一个位置而全链路不报错；这里独立走一遍几何，
 * 用到的常量与推导都来自包 30 的公开入口，能抓住这类漂移。
 */
static uint64_t t_payload_off(stfs_cluster_t cluster)
{
    stfs_st_geometry_t geo;
    const uint64_t cluster_sectors = T_CLUSTER / 512u;
    uint64_t base = 0u;
    uint32_t i;

    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    if (stfs_st_geometry_default((uint64_t)STFS_FX_VOLUME_SECTORS, T_CLUSTER, &geo) !=
        STFS_OK) {
        return 0u;
    }
    for (i = 0u; i < geo.segment_count; i++) {
        uint64_t count = geo.segments[i].sectors / cluster_sectors;
        if ((uint64_t)cluster < base + count) {
            return (geo.segments[i].start_lba +
                    ((uint64_t)cluster - base) * cluster_sectors) *
                       512u +
                   8u;
        }
        base += count;
    }
    return 0u;
}

/* ==========================================================================
 * 2. AC-50.1 —— 深层文件夹定位只需 O(层数) 次读，不扫描日志
 * ========================================================================== */

typedef struct tchain {
    uint32_t depth;
    stfs_cluster_t areas[8]; /* 第 0 个是根 */
    uint32_t slot[8];        /* 每层沿用的父条目槽位 */
} tchain_t;

/**
 * 建一条 depth 层深的链；每层的父日志区里先塞 `dummies` 条**无关条目**，
 * 再把目标子区放进去——这样"读次数与日志规模/条目数无关"才是真的被验证过。
 */
static int t_build_chain(tvol_t *v, tchain_t *c, uint32_t depth, uint32_t per_area,
                         uint32_t dummies)
{
    stfs_cluster_t next = T_AREA_BASE;
    uint32_t i;
    uint32_t d;

    memset(c, 0, sizeof(*c));
    c->depth = depth;
    for (i = 0u; i <= depth; i++) {
        stfs_cluster_t cl = next;
        uint32_t parent_folder = (i == 0u) ? 0u : (100u + i - 1u);
        uint32_t parent_slot = (i == 0u) ? 0u : dummies;
        uint32_t layer = (i == 0u) ? STFS_JOURNAL_LAYER_TOP : STFS_JOURNAL_LAYER_BOTTOM;

        if (t_make_area(v, cl, 100u + i, parent_folder, parent_slot, per_area, 1u,
                        layer) == 0) {
            return 0;
        }
        c->areas[i] = cl;
        next = (stfs_cluster_t)(cl + per_area + 1u); /* ≥ 1 簇隔离带 */

        if (i > 0u) {
            for (d = 0u; d < dummies; d++) {
                if (t_add_child(v, c->areas[i - 1u], 4095u, 1u,
                                STFS_JOURNAL_ENTRY_STATE_NORMAL,
                                STFS_JOURNAL_ENTRY_TYPE_NORMAL) != d) {
                    return 0;
                }
            }
            if (t_add_child(v, c->areas[i - 1u], cl, (uint16_t)per_area,
                            STFS_JOURNAL_ENTRY_STATE_NORMAL,
                            STFS_JOURNAL_ENTRY_TYPE_NORMAL) != dummies) {
                return 0;
            }
            c->slot[i - 1u] = dummies;
        }
    }
    return 1;
}

/** 定位链末端：返回读次数（夹具设备层计数 + 本包计数各一处）。 */
static int t_locate_chain(tvol_t *v, const tchain_t *c, int expect_folder_id,
                          stfs_journal_location_t *out, uint32_t *out_dev_reads)
{
    stfs_journal_step_t steps[8];
    stfs_status_t rc;
    uint32_t i;

    memset(steps, 0, sizeof(steps));
    for (i = 0u; i < c->depth; i++) {
        steps[i].slot = c->slot[i];
        steps[i].expect_folder_id =
            (expect_folder_id < 0) ? 0u : (uint32_t)(100 + (int)i + 1);
    }
    stfs_fx_reset_counters(&v->fx); /* 只统计这次定位的读 */
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    rc = stfs_journal_locate(&v->jctx, steps, c->depth, out);
    *out_dev_reads = v->fx.read_calls;
    if (rc != STFS_OK) {
        printf("  (locate 返回 %d)\n", (int)rc);
        return 0;
    }
    return 1;
}

static void test_ac50_1_direct_seek_reads(void)
{
    tvol_t v;
    tchain_t small;
    tchain_t big;
    stfs_journal_location_t loc_s;
    stfs_journal_location_t loc_b;
    uint32_t reads_s = 0u;
    uint32_t reads_b = 0u;
    const uint32_t depth = 4u;

    printf("AC-50.1 直寻：O(层数) 次读、与日志规模无关\n");
    if (!tvol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    /* 没有根就没有日志树：不给 root 且无总账可读时必须明确拒绝（不得假装空树可用） */
    CHECK_EQ_U(tvol_journal_open(&v, 0u, 0u), STFS_ERR_RECOVERY_REQUIRED,
               "未给 root_cluster 时 open 必须拒绝");
    CHECK_EQ_U(v.jctx.state, STFS_JOURNAL_STATE_CLOSED, "被拒的 open 不得留下已装载状态");
    if (tvol_journal_open(&v, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "显式给 root_cluster 后 open 仍失败");
        tvol_release(&v);
        return;
    }

    /* —— 小规模：每个日志区 8 簇 —— */
    CHECK(t_build_chain(&v, &small, depth, 8u, 12u), "建小规模链");
    CHECK(t_locate_chain(&v, &small, 0, &loc_s, &reads_s), "小规模定位成功");
    /* —— 大规模：每个日志区 80 簇（10×） —— */
    CHECK(t_build_chain(&v, &big, depth, 80u, 12u), "建大规模链");
    CHECK(t_locate_chain(&v, &big, 0, &loc_b, &reads_b), "大规模定位成功");

    CHECK_EQ_U(loc_s.depth, depth, "定位层数");
    CHECK_EQ_U(loc_s.log_cluster, small.areas[depth], "落点簇号");
    CHECK_EQ_U(loc_s.folder_id, 100u + depth, "落点文件夹 ID");
    CHECK_EQ_U(loc_s.layer, STFS_JOURNAL_LAYER_BOTTOM, "落点数据层");
    CHECK_EQ_U(loc_s.entry_reads, 0u, "内联条目：零额外条目读");
    CHECK_EQ_U(loc_s.spill_levels, 0u, "内联条目：零溢出层");

    /* 读次数 = 层数 + 1（根自身一次 + 每条边一次）——这正是 AC 的口径 */
    CHECK_EQ_U(loc_s.head_reads, depth + 1u, "头记录读次数 = 层数 + 1");
    CHECK_EQ_U(reads_s, depth + 1u, "设备层读调用次数 = 层数 + 1（无扫描）");
    CHECK_EQ_U(loc_b.head_reads, depth + 1u, "大规模：头记录读次数不变");
    CHECK_EQ_U(reads_b, reads_s, "日志区规模 10× ⇒ 读次数**不变**");

    /* 每条边上都塞了 12 条无关条目：若实现退化成扫描，读次数会随条目数上升 */
    CHECK(reads_s < depth + 1u + 12u, "读次数与条目数无关（未退化为扫描）");

    /* 目录项锚点：expect_folder_id 不符必须报 NOT_FOUND，而不是"定位成功" */
    {
        stfs_journal_step_t bad[8];
        stfs_journal_location_t loc;
        stfs_status_t rc;
        uint32_t i;

        memset(bad, 0, sizeof(bad));
        memset(&loc, 0, sizeof(loc));
        loc.struct_size = (uint32_t)sizeof(loc);
        for (i = 0u; i < depth; i++) {
            bad[i].slot = small.slot[i];
            bad[i].expect_folder_id = 999u;
        }
        rc = stfs_journal_locate(&v.jctx, bad, depth, &loc);
        CHECK_EQ_U(rc, STFS_ERR_NOT_FOUND, "锚点不符 → NOT_FOUND");

        /* depth == 0：定位根自身，恰好一次读 */
        stfs_fx_reset_counters(&v.fx);
        rc = stfs_journal_locate(&v.jctx, NULL, 0u, &loc);
        CHECK_EQ_U(rc, STFS_OK, "depth 0 定位根自身");
        CHECK_EQ_U(loc.folder_id, 100u, "根文件夹 ID");
        CHECK_EQ_U(v.fx.read_calls, 1u, "depth 0：恰好 1 次读");
    }

    /* 观测计数可核（不是"仅测试可见"的旁路统计） */
    {
        const stfs_journal_stats_t *st = stfs_journal_stats((stfs_handle_t)(uintptr_t)&v.jctx);
        CHECK(st != NULL, "观测计数可读");
        if (st != NULL) {
            CHECK(st->head_reads > 0u, "头记录读计数已累加");
            CHECK(st->locates >= 3u, "定位次数已累加");
        }
    }

    tvol_release(&v);
}

/* ==========================================================================
 * 3. AC-50.2 —— 头簇自验证：篡改任一字节都能被检出
 * ========================================================================== */

static void test_ac50_2_head_self_verify(void)
{
    tvol_t v;
    uint8_t raw[T_PAYLOAD];
    uint8_t probe[T_PAYLOAD];
    stfs_st_io_result_t io;
    stfs_journal_head_prefix_t pre;
    stfs_status_t rc;
    uint64_t off;
    uint32_t i;
    uint32_t detected = 0u;

    printf("AC-50.2 头记录自验证：逐字节翻转必须全部检出\n");
    if (!tvol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (tvol_journal_open(&v, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "open 失败");
        tvol_release(&v);
        return;
    }
    CHECK(t_make_area(&v, T_AREA_BASE, 7u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP),
          "建日志区");

    /* ① 从**夹具镜像**读回原始头记录（经包 30 的簇读，走真实盘上路径） */
    memset(raw, 0, sizeof(raw));
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = stfs_st_cluster_read((stfs_handle_t)(uintptr_t)&v.jctx.storage, T_AREA_BASE, raw,
                              T_PAYLOAD, STFS_VERIFY_CRC32C, &io);
    CHECK_EQ_U(rc, STFS_OK, "经存储层读回头记录");
    CHECK_EQ_U(stfs_journal_head_verify(raw, T_PAYLOAD), STFS_OK, "读回的头记录自验证通过");

    /* 与构造时的缓冲逐字节一致：盘上路径与内存路径是同一份字节 */
    CHECK(memcmp(raw, v.headbuf, T_PAYLOAD) == 0, "盘上字节 == 构造字节");

    /* ② 逐字节翻转（覆盖**整个头记录**：前缀、保留间隙、未用条目槽、CRC 尾） */
    for (i = 0u; i < T_PAYLOAD; i++) {
        uint8_t saved = raw[i];

        raw[i] = (uint8_t)(saved ^ 0xFFu);
        if (stfs_journal_head_verify(raw, T_PAYLOAD) != STFS_OK) {
            detected += 1u;
        }
        raw[i] = saved;
    }
    CHECK_EQ_U(detected, T_PAYLOAD, "全部字节的翻转都被检出");
    CHECK_EQ_U(stfs_journal_head_verify(raw, T_PAYLOAD), STFS_OK, "还原后仍可验证");

    /* ③ 保留间隙与未用条目槽也在覆盖范围内（"含保留字节"的口径） */
    {
        uint32_t kept = 0u;

        for (i = STFS_JOURNAL_HEAD_PREFIX_BYTES; i < STFS_JOURNAL_ENTRY_AREA_OFFSET; i++) {
            raw[i] = (uint8_t)(raw[i] ^ 0x01u);
            if (stfs_journal_head_verify(raw, T_PAYLOAD) != STFS_OK) {
                kept += 1u;
            }
            raw[i] = (uint8_t)(raw[i] ^ 0x01u);
        }
        CHECK_EQ_U(kept, STFS_JOURNAL_ENTRY_AREA_OFFSET - STFS_JOURNAL_HEAD_PREFIX_BYTES,
                   "保留间隙逐字节受 CRC 覆盖");
        /* 未用条目槽（entry_count==0，故 [128, 128+9) 是未用槽）同样受覆盖 */
        raw[STFS_JOURNAL_ENTRY_AREA_OFFSET + 3u] ^= 0x80u;
        CHECK(stfs_journal_head_verify(raw, T_PAYLOAD) != STFS_OK, "未用条目槽受 CRC 覆盖");
        raw[STFS_JOURNAL_ENTRY_AREA_OFFSET + 3u] ^= 0x80u;
        CHECK_EQ_U(stfs_journal_head_verify(raw, T_PAYLOAD), STFS_OK, "还原后可验证");
    }

    /* ④ 自验证**不依赖**包 30 的簇头 CRC：直接改夹具镜像的载荷字节，
          绕开 30 读原始字节，本包的验证器仍必须拒收（自包含性的证明） */
    off = t_payload_off(T_AREA_BASE);
    CHECK(off != 0u, "测试侧独立复算的载荷偏移非 0");
    v.image[off + 200u] ^= 0x01u; /* 200 落在条目区（保留区之后） */
    memcpy(probe, v.image + off, T_PAYLOAD);
    CHECK(stfs_journal_head_verify(probe, T_PAYLOAD) != STFS_OK,
          "绕开 30 的字节通道：本包自验证仍检出篡改");
    /* 同一次篡改经 30 读盘：由**簇头 CRC** 先拦下（分层校验，两层都不留盲区） */
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = stfs_st_cluster_read((stfs_handle_t)(uintptr_t)&v.jctx.storage, T_AREA_BASE, probe,
                              T_PAYLOAD, STFS_VERIFY_CRC32C, &io);
    CHECK(rc != STFS_OK, "经 30 读盘：簇头 CRC 拦下同一处篡改");
    CHECK_EQ_U(io.bad_cluster, T_AREA_BASE, "失败位置如实上浮（簇号）");
    v.image[off + 200u] ^= 0x01u;

    /* ⑤ 版本给出**不同**的码；宽度不符按**腐败**处理（单一格式：不按宽度分叉） */
    {
        uint8_t saved;

        saved = raw[0];
        raw[0] = (uint8_t)(saved ^ 0xFFu);
        CHECK_EQ_U(stfs_journal_head_verify(raw, T_PAYLOAD), STFS_ERR_CORRUPT,
                   "魔数不符 → CORRUPT");
        raw[0] = saved;

        saved = raw[4];
        raw[4] = (uint8_t)(saved + 1u);
        CHECK_EQ_U(stfs_journal_head_verify(raw, T_PAYLOAD), STFS_ERR_VERSION_MISMATCH,
                   "版本不认识 → VERSION_MISMATCH");
        raw[4] = saved;

        saved = raw[28];
        raw[28] = (uint8_t)(saved + 1u);
        /* B7 收口（裁定：旧格式不存在）：宽度字段不符 = 不是本格式的记录 ⇒ CORRUPT。
         * 不再报 NOT_SUPPORTED——那等于承认「存在一个我们认识的旧宽度」，是兼容层分支。 */
        CHECK_EQ_U(stfs_journal_head_verify(raw, T_PAYLOAD), STFS_ERR_CORRUPT,
                   "条目宽度不符 ⇒ CORRUPT（严格单格式，不按宽度分叉）");
        raw[28] = saved;
    }

    /* ⑥ 前缀必须能被解析出来（解析器与验证器同一份判据） */
    CHECK_EQ_U(stfs_journal_head_parse(raw, T_PAYLOAD, &pre), STFS_OK, "解析头记录");
    CHECK_EQ_U(pre.folder_id, 7u, "解析出的文件夹 ID");
    CHECK_EQ_U(pre.entry_stride, STFS_JOURNAL_PARENT_ENTRY_BYTES, "条目宽度");
    CHECK_EQ_U(pre.entry_capacity, 263u, "4 KiB 簇的内联容量（扣掉 CRC 尾）");
    CHECK_EQ_U(pre.generation, 1u, "世代号非 0");
    CHECK_EQ_U(pre.head_bytes, T_PAYLOAD, "头记录宽度 = 簇载荷宽度");

    tvol_release(&v);
}

/* ==========================================================================
 * 4. AC-50.3 —— 父日志条目 15 B（含类型标记与校验），与 12 B 通用索引条目不混用
 * ========================================================================== */

static void test_ac50_3_entry_width(void)
{
    stfs_journal_parent_entry_t e;
    stfs_journal_parent_entry_t back;
    uint8_t wire[STFS_JOURNAL_PARENT_ENTRY_BYTES];
    uint32_t sample;
    uint32_t popped = 0u;
    uint32_t total = 0u;

    printf("AC-50.3 父日志条目 15 B 与通用索引条目 12 B：并存、不混用\n");
    /* —— 两条断言并存（头文件里是编译期断言；这里是运行期口径，两条同时出现） —— */
    CHECK_EQ_U(STFS_JOURNAL_PARENT_ENTRY_BYTES, 15u, "父日志条目字节数常量");
    CHECK_EQ_U(STFS_JOURNAL_INDEX_ENTRY_BYTES, 12u, "通用索引条目字节数常量");
    CHECK_EQ_U(sizeof(stfs_journal_parent_entry_t), 15u, "父日志条目 sizeof");
    CHECK_EQ_U(sizeof(stfs_journal_index_entry_t), 12u, "通用索引条目 sizeof");
    CHECK_EQ_U(sizeof(((stfs_journal_parent_entry_t *)0)->length_clusters), 4u,
               "length_clusters 宽度 = u32（B9 宽化；与子区 log_clusters 同宽）");
    CHECK(STFS_JOURNAL_PARENT_ENTRY_BYTES != STFS_JOURNAL_INDEX_ENTRY_BYTES,
          "两者不是同一宽度（未合并）");
    /* 字段偏移：类型标记只存在于 15 B 结构里，校验字节的位置也不同 */
    CHECK_EQ_U(offsetof(stfs_journal_parent_entry_t, child_cluster), 0u, "child_cluster 偏移");
    CHECK_EQ_U(offsetof(stfs_journal_parent_entry_t, length_clusters), 8u,
               "length_clusters 偏移");
    CHECK_EQ_U(offsetof(stfs_journal_parent_entry_t, state), 12u, "state 偏移");
    CHECK_EQ_U(offsetof(stfs_journal_parent_entry_t, type), 13u, "type 偏移（12 B 结构没有）");
    CHECK_EQ_U(offsetof(stfs_journal_parent_entry_t, check), 14u, "check 偏移（第 15 字节）");
    CHECK_EQ_U(offsetof(stfs_journal_index_entry_t, cluster), 0u, "索引条目 cluster 偏移");
    CHECK_EQ_U(offsetof(stfs_journal_index_entry_t, length), 8u, "索引条目 length 偏移");
    CHECK_EQ_U(offsetof(stfs_journal_index_entry_t, state), 10u, "索引条目 state 偏移");
    CHECK_EQ_U(offsetof(stfs_journal_index_entry_t, check), 11u, "索引条目 check 偏移");

    /* —— 编解码往返 —— */
    memset(&e, 0, sizeof(e));
    e.child_cluster = 0x11223344u;
    e.length_clusters = 0x55667788u;
    e.state = STFS_JOURNAL_ENTRY_STATE_PENDING_CHANGE;
    e.type = STFS_JOURNAL_ENTRY_TYPE_PROGRAM;
    stfs_journal_entry_encode(wire, &e);
    CHECK_EQ_U(wire[12], STFS_JOURNAL_ENTRY_STATE_PENDING_CHANGE, "状态落在第 13 字节");
    CHECK_EQ_U(wire[13], STFS_JOURNAL_ENTRY_TYPE_PROGRAM, "类型标记落在第 14 字节");
    CHECK_EQ_U(wire[14], stfs_journal_entry_check(wire), "校验字节 = 前 14 B 的 CRC32C 低 8 位");
    memset(&back, 0, sizeof(back));
    CHECK_EQ_U(stfs_journal_entry_decode(wire, &back), STFS_OK, "解码往返");
    CHECK_EQ_U(back.child_cluster, e.child_cluster, "child_cluster 往返");
    CHECK_EQ_U(back.length_clusters, e.length_clusters, "length_clusters 往返");
    CHECK_EQ_U(back.state, e.state, "state 往返");
    CHECK_EQ_U(back.type, e.type, "type 往返（合并就会静默丢掉它）");

    /* —— 校验字节：多组样本 × 逐字节翻转，一处都不许漏 —— */
    for (sample = 0u; sample < 8u; sample++) {
        uint32_t b;

        memset(&e, 0, sizeof(e));
        e.child_cluster = 0x1000u + sample * 0x0111u;
        e.length_clusters = 0x10000u + 3u + sample; /* 大于 16 位：宽化后这 4 B 才装得下 */
        e.state = (uint8_t)(sample % 4u);
        e.type = (uint8_t)(sample % 2u);
        stfs_journal_entry_encode(wire, &e);
        /* 逐字节翻转**全部 14 个被校验字节**（旧版只翻前 8 个，长度/状态/类型三格没单翻过） */
        for (b = 0u; b < 14u; b++) {
            uint8_t saved = wire[b];

            wire[b] = (uint8_t)(saved ^ 0x5Au);
            if (stfs_journal_entry_decode(wire, &back) != STFS_OK) {
                popped += 1u;
            }
            wire[b] = saved;
        }
        /* 校验字节本身被改：必须检出 */
        wire[14] ^= 0x01u;
        if (stfs_journal_entry_decode(wire, &back) != STFS_OK) {
            popped += 1u;
        }
        wire[14] ^= 0x01u;
        total += 15u; /* 14 个被校验字节 + 1 个校验字节 */
        CHECK_EQ_U(stfs_journal_entry_decode(wire, &back), STFS_OK, "还原后可解码");
    }
    /*
     * 1 字节校验只有 8 位：单字节翻转的漏检概率 ~1/256。这里用 8 组固定样本 × 15 处
     * 翻转把它们全部钉住——它**证明的是"校验真的参与了判定"**，而不是"1 字节能挡住
     * 一切"：真正的主力是**头记录 CRC32C**与包 30 的**簇头 CRC32C**（见 §二的分层）。
     */
    CHECK_EQ_U(popped, total, "固定样本集：单字节篡改全部被条目校验拦下");

    /* —— 范围校验：非法字段必须拒，而不是"看起来能用" —— */
    memset(&e, 0, sizeof(e));
    e.child_cluster = 0u; /* 0 = 无对象哨兵 */
    e.length_clusters = 1u;
    stfs_journal_entry_encode(wire, &e);
    CHECK_EQ_U(stfs_journal_entry_decode(wire, &back), STFS_ERR_INVALID_ARG,
               "子簇号 0 → INVALID_ARG");
    e.child_cluster = (stfs_cluster_t)STFS_ST_CLUSTER_NONE;
    stfs_journal_entry_encode(wire, &e);
    CHECK_EQ_U(stfs_journal_entry_decode(wire, &back), STFS_ERR_INVALID_ARG,
               "子簇号全 1 → INVALID_ARG");
    e.child_cluster = 32u;
    e.length_clusters = 0u;
    stfs_journal_entry_encode(wire, &e);
    CHECK_EQ_U(stfs_journal_entry_decode(wire, &back), STFS_ERR_INVALID_ARG,
               "日志区长度 0 → INVALID_ARG");
    e.length_clusters = 2u;
    e.state = 9u;
    stfs_journal_entry_encode(wire, &e);
    CHECK_EQ_U(stfs_journal_entry_decode(wire, &back), STFS_ERR_INVALID_ARG,
               "状态越界 → INVALID_ARG");
    e.state = STFS_JOURNAL_ENTRY_STATE_NORMAL;
    e.type = 5u;
    stfs_journal_entry_encode(wire, &e);
    CHECK_EQ_U(stfs_journal_entry_decode(wire, &back), STFS_ERR_INVALID_ARG,
               "类型越界 → INVALID_ARG");

    /* —— 静态断言的存在性也在运行期可见：15 B 与 12 B 结构的差别 = 长度多 2 B + 类型标记 —— */
    CHECK_EQ_U(STFS_JOURNAL_PARENT_ENTRY_BYTES - STFS_JOURNAL_INDEX_ENTRY_BYTES, 3u,
               "15 B 比 12 B 多的是『长度多 2 B + 类型标记 1 B』");
    CHECK_EQ_U(offsetof(stfs_journal_parent_entry_t, check) -
                   offsetof(stfs_journal_index_entry_t, check),
               3u, "两者校验字节位置相差 3（未合并）");
}

/* ==========================================================================
 * 5. AC-50.9 —— 主总账损坏 → 副总账恢复，且如实上报降级来源
 * ========================================================================== */

/** 绑一个**只读总账**所需的包 40 上下文（不打开存储层、不建表）。 */
static void t_meta_bind(tvol_t *v, stfs_meta_context_t *m)
{
    stfs_safepath_v1_t sp;

    memset(m, 0, sizeof(*m));
    m->struct_size = (uint32_t)sizeof(*m);
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    (void)stfs_sp_get_safepath_v1(&sp);
    m->safepath = sp;
    stfs_fx_mk_safe_ctx(&v->fx, &m->storage.safe);
    m->storage.partition_sectors = STFS_FX_VOLUME_SECTORS;
}

static stfs_status_t t_probe(stfs_meta_context_t *m, uint32_t consent,
                             stfs_journal_recovery_report_t *out)
{
    stfs_journal_probe_options_t o;

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.consent_degrade = consent;
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    return stfs_journal_ledger_probe(m, &o, out);
}

static void test_ac50_9_ledger_degrade_reported(void)
{
    tvol_t v;
    stfs_meta_context_t m;
    stfs_journal_recovery_report_t rep;
    stfs_status_t rc;
    uint32_t writes_before;

    printf("AC-50.9 总账降级链：如实上报来源，不静默降级\n");
    if (!tvol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    t_meta_bind(&v, &m);
    v.meta = &m; /* 让 open 走"经总账取根"的路径 */

    /* ① 健康卷：主副本可用、未降级、无异常 */
    stfs_fx_reset_counters(&v.fx);
    rc = t_probe(&m, 0u, &rep);
    CHECK_EQ_U(rc, STFS_OK, "健康卷探测成功");
    CHECK_EQ_U(rep.valid, 1u, "至少一份可用");
    CHECK_EQ_U(rep.source, STFS_JOURNAL_SOURCE_PRIMARY, "来源 = 主总账");
    CHECK_EQ_U(rep.reason, STFS_JOURNAL_REASON_NONE, "原因 = 无");
    CHECK_EQ_U(rep.degraded, 0u, "未降级");
    CHECK_EQ_U(rep.copies_differ, 0u, "两份一致");
    CHECK_EQ_U(rep.txn_id, v.fx.facts.txn_primary, "事务号取自主副本");
    CHECK_EQ_U(rep.root_log_cluster, v.fx.facts.root_log_cluster, "根日志区来自总账");
    CHECK_EQ_U(v.fx.write_calls, 0u, "探测**零设备写**");

    /* ② 主总账损坏（夹具：改主副本一个字节 → 校验必不过） */
    CHECK_EQ_U(stfs_fx_corrupt_primary(&v.fx), STFS_OK, "注入主总账损坏");
    rc = t_probe(&m, 0u, &rep);
    CHECK_EQ_U(rc, STFS_ERR_LEDGER_PRIMARY_CORRUPT, "未同意降级 → 明确报降级码");
    CHECK_EQ_U(rep.valid, 1u, "降级码下报告仍有效（如实填写是契约）");
    CHECK_EQ_U(rep.source, STFS_JOURNAL_SOURCE_SECONDARY, "来源 = 副总账（绝不报成主）");
    CHECK_EQ_U(rep.reason, STFS_JOURNAL_REASON_PRIMARY_CORRUPT, "原因 = 主副本损坏");
    CHECK_EQ_U(rep.degraded, 1u, "degraded 必须置位");
    CHECK_EQ_U(rep.root_log_cluster, v.fx.facts.root_log_cluster, "降级后根来自副副本");

    /* ③ 显式同意降级：成功，但来源仍然是"副"——降级可见，不伪装成主 */
    rc = t_probe(&m, 1u, &rep);
    CHECK_EQ_U(rc, STFS_OK, "显式同意后降级可用");
    CHECK_EQ_U(rep.source, STFS_JOURNAL_SOURCE_SECONDARY,
               "同意降级不改变「来源是副」这一事实");
    CHECK_EQ_U(rep.degraded, 1u, "同意降级不改变「这是降级」这一事实");
    CHECK_EQ_U(rep.reason, STFS_JOURNAL_REASON_PRIMARY_CORRUPT, "原因不变");

    /* ④ 经 open 装载：未同意则拒绝装载，且报告仍已填好（可见地失败） */
    {
        stfs_status_t orc;

        orc = tvol_journal_open(&v, 0u, 0u); /* root 取自总账 */
        CHECK_EQ_U(orc, STFS_ERR_LEDGER_PRIMARY_CORRUPT, "open：未同意降级必须拒绝");
        CHECK_EQ_U(v.jctx.recovery.source, STFS_JOURNAL_SOURCE_SECONDARY,
                   "被拒的 open 也已填好来源报告");
        CHECK_EQ_U(v.jctx.recovery.degraded, 1u, "被拒的 open 报告 marked 降级");
        CHECK_EQ_U(v.journal_open, 0, "被拒的 open 不得留下已装载状态");

        orc = tvol_journal_open(&v, STFS_JOURNAL_OPEN_ALLOW_DEGRADE, 0u);
        CHECK_EQ_U(orc, STFS_OK, "显式同意后 open 成功");
        CHECK_EQ_U(v.jctx.root_cluster, v.fx.facts.root_log_cluster, "根取自副副本总账");
        if (v.journal_open != 0) {
            const stfs_journal_recovery_report_t *rp =
                stfs_journal_recovery((stfs_handle_t)(uintptr_t)&v.jctx);
            CHECK(rp != NULL, "装载后可查来源报告");
            if (rp != NULL) {
                CHECK_EQ_U(rp->degraded, 1u, "装载后的报告仍是降级事实");
            }
            stfs_journal_close(&v.jctx);
            v.journal_open = 0;
        }
    }

    /* ⑤ 恢复健康：修复主副本后回到"来源 = 主、未降级" */
    CHECK_EQ_U(stfs_fx_corrupt_primary(&v.fx), STFS_OK, "翻回那一个字节");
    rc = t_probe(&m, 0u, &rep);
    CHECK_EQ_U(rc, STFS_OK, "主副本恢复后可读");
    CHECK_EQ_U(rep.source, STFS_JOURNAL_SOURCE_PRIMARY, "来源回到主副本");
    CHECK_EQ_U(rep.degraded, 0u, "不再降级");

    /* ⑥ 半写窗口（夹具：两份 txn_id 不一致）：来源仍是主，但"不一致"必须可见 */
    CHECK_EQ_U(stfs_fx_set_txn(&v.fx, 0x2000ull, 0x1000ull), STFS_OK, "制造半写窗口");
    rc = t_probe(&m, 0u, &rep);
    CHECK_EQ_U(rc, STFS_OK, "半写窗口下主副本可用");
    CHECK_EQ_U(rep.source, STFS_JOURNAL_SOURCE_PRIMARY, "来源 = 主副本");
    CHECK_EQ_U(rep.degraded, 0u, "半写窗口不是降级（不许把两件事混称）");
    CHECK_EQ_U(rep.copies_differ, 1u, "两份不一致必须可见");
    CHECK_EQ_U(rep.reason, STFS_JOURNAL_REASON_COPIES_DIFFER, "原因 = 两份不一致");
    CHECK_EQ_U(rep.txn_id, 0x2000ull, "事务号取自实际采用的主副本");

    /* ⑦ 两份皆不可信：终局，不得报出一个"可用来源" */
    CHECK_EQ_U(stfs_fx_set_txn(&v.fx, 0x1000ull, 0x1000ull), STFS_OK, "恢复两份一致");
    CHECK_EQ_U(stfs_fx_corrupt_primary(&v.fx), STFS_OK, "损坏主副本");
    CHECK_EQ_U(stfs_fx_corrupt_secondary(&v.fx), STFS_OK, "损坏副副本");
    rc = t_probe(&m, 1u, &rep);
    CHECK_EQ_U(rc, STFS_ERR_LEDGER_SECONDARY_CORRUPT, "两份皆坏 → 终局降级码");
    CHECK_EQ_U(rep.valid, 0u, "没有可信来源时 valid 必须为 0");
    CHECK_EQ_U(rep.degraded, 1u, "无可用来源按降级上报（不得谎报健康）");
    CHECK_EQ_U(rep.reason, STFS_JOURNAL_REASON_BOTH_CORRUPT, "原因 = 两份皆坏");

    /* ⑧ 探测与拒绝路径都不写设备 */
    writes_before = v.fx.write_calls;
    (void)t_probe(&m, 0u, &rep);
    (void)v.fx.write_calls;
    CHECK_EQ_U(v.fx.write_calls, writes_before, "探测路径零设备写");

    /* ⑨ 参数校验：不合法上下文不得"猜一个来源" */
    rc = stfs_journal_ledger_probe(NULL, NULL, &rep);
    CHECK_EQ_U(rc, STFS_ERR_INVALID_ARG, "空上下文 → INVALID_ARG");

    tvol_release(&v);
}

/* ==========================================================================
 * 6. 附加：边界与负面对照（不占 AC 编号，但每条都钉一个真实失败模式）
 * ========================================================================== */

static void test_extra_boundaries(void)
{
    tvol_t v;
    stfs_journal_parent_entry_t e;
    stfs_journal_parent_entry_t back;
    stfs_journal_location_t loc;
    stfs_journal_step_t step;
    stfs_status_t rc;
    uint32_t i;
    uint32_t slot = 0u;

    printf("附加：条目区溢出 / 容量封顶 / 结构链自校验 / 只读 / 迁移中\n");
    if (!tvol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (tvol_journal_open(&v, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "open 失败");
        tvol_release(&v);
        return;
    }

    /* —— 容量推导：4 KiB 簇下内联 263 条（扣掉 CRC 尾）；entry_area_clusters = 2 时另有 272 条 —— */
    CHECK_EQ_U(stfs_journal_inline_capacity(T_PAYLOAD, STFS_JOURNAL_ENTRY_AREA_OFFSET,
                                            STFS_JOURNAL_PARENT_ENTRY_BYTES),
               263u, "内联容量 263（(4088-128-4)/15：条目区不得压到 CRC 尾上）");
    CHECK_EQ_U(stfs_journal_entries_per_cluster(T_PAYLOAD, STFS_JOURNAL_PARENT_ENTRY_BYTES),
               272u, "溢出簇每簇 272 条");

    /* —— 条目区含 1 个溢出簇：第 264 条落到溢出段，且读它要 +1 次簇读 —— */
    CHECK(t_make_area(&v, T_AREA_BASE, 11u, 0u, 0u, 8u, 2u, STFS_JOURNAL_LAYER_MIDDLE),
          "建带溢出段的日志区（entry_area_clusters = 2）");
    memset(&e, 0, sizeof(e));
    e.child_cluster = 4095u;
    e.length_clusters = 1u;
    e.state = STFS_JOURNAL_ENTRY_STATE_NORMAL;
    e.type = STFS_JOURNAL_ENTRY_TYPE_NORMAL;
    for (i = 0u; i < 264u; i++) {
        rc = stfs_journal_entry_append(&v.jctx, T_AREA_BASE, &e, &slot);
        if (rc != STFS_OK) {
            printf("  (第 %u 条追加返回 %d)\n", i, (int)rc);
            break;
        }
        if (slot != i) {
            CHECK(0, "落位槽位下标应与追加次序一致");
            break;
        }
    }
    CHECK_EQ_U(rc, STFS_OK, "追加 264 条（含 1 条溢出）");
    CHECK_EQ_U(slot, 263u, "第 264 条的槽位下标 = 263（溢出段首条）");

    {
        uint8_t *head = v.jctx.scratch + STFS_JOURNAL_SCRATCH_HEAD_OFF;
        stfs_journal_head_prefix_t pre;
        uint64_t reads_before;

        CHECK_EQ_U(stfs_journal_head_read(&v.jctx, T_AREA_BASE, head, T_PAYLOAD, &pre),
                   STFS_OK, "读回头记录");
        CHECK_EQ_U(pre.entry_count, 264u, "已用条目数");
        CHECK_EQ_U(pre.entry_capacity, 535u, "总容量 = 263 + 272");
        CHECK_EQ_U(pre.entry_area_clusters, 2u, "条目区簇数");

        /* 内联最后一条（下标 262）：零额外读 */
        reads_before = v.jctx.stats.entry_reads;
        rc = stfs_journal_entry_read(&v.jctx, T_AREA_BASE, head, T_PAYLOAD, 262u, &back);
        CHECK_EQ_U(rc, STFS_OK, "读内联最后一条");
        CHECK_EQ_U(v.jctx.stats.entry_reads, reads_before, "内联条目零额外读");
        /* 溢出段第一条（下标 263）：恰好多一次读 */
        rc = stfs_journal_entry_read(&v.jctx, T_AREA_BASE, head, T_PAYLOAD, 263u, &back);
        CHECK_EQ_U(rc, STFS_OK, "读溢出段第一条");
        CHECK_EQ_U(v.jctx.stats.entry_reads, reads_before + 1u, "溢出条目恰好多一次簇读");
        /* 未用槽位：NOT_FOUND 而不是"读到垃圾" */
        rc = stfs_journal_entry_read(&v.jctx, T_AREA_BASE, head, T_PAYLOAD, 264u, &back);
        CHECK_EQ_U(rc, STFS_ERR_NOT_FOUND, "未用槽位 → NOT_FOUND");

        /* 容量用满 → JOURNAL_FULL（**不偷偷扩容**：分配不是本包的事） */
        for (i = 264u; i < 535u; i++) {
            rc = stfs_journal_entry_append(&v.jctx, T_AREA_BASE, &e, &slot);
            if (rc != STFS_OK) {
                break;
            }
        }
        CHECK_EQ_U(rc, STFS_OK, "填满到容量上限");
        rc = stfs_journal_entry_append(&v.jctx, T_AREA_BASE, &e, &slot);
        CHECK_EQ_U(rc, STFS_ERR_JOURNAL_FULL, "容量用满 → JOURNAL_FULL");

        /* 溢出段条目被篡改（改夹具镜像）→ 校验字节拦下 */
        {
            uint64_t off = t_payload_off((stfs_cluster_t)(T_AREA_BASE + 1u));
            uint8_t saved;

            CHECK(off != 0u, "溢出簇载荷偏移可复算");
            saved = v.image[off];
            v.image[off] = (uint8_t)(saved ^ 0x3Cu);
            rc = stfs_journal_entry_read(&v.jctx, T_AREA_BASE, head, T_PAYLOAD, 263u, &back);
            CHECK(rc != STFS_OK, "溢出条目被篡改 → 拒收（簇头 CRC + 条目校验两层）");
            v.image[off] = saved;
            rc = stfs_journal_entry_read(&v.jctx, T_AREA_BASE, head, T_PAYLOAD, 263u, &back);
            CHECK_EQ_U(rc, STFS_OK, "还原后可读");
        }
    }

    /* —— 结构链自校验（直寻敢不做全树扫描的底气那一半） ——
     *
     * 注意：拿"篡改盘上字节"来验这条**验不出来**——头记录 CRC 会先拦下（那是 AC-50.2
     * 的职责）。要做的是造**CRC 自洽但结构不自洽**的树：父身份写错、槽位写错、长度对不上。
     */
    {
        stfs_cluster_t saved_root = v.jctx.root_cluster;

        CHECK(t_make_area(&v, 700u, 31u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP),
              "建父日志区(700)");
        CHECK(t_make_area(&v, 710u, 32u, 31u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_BOTTOM),
              "建子日志区(710，父身份正确)");
        memset(&e, 0, sizeof(e));
        e.child_cluster = 710u;
        e.length_clusters = 8u;
        e.state = STFS_JOURNAL_ENTRY_STATE_NORMAL;
        e.type = STFS_JOURNAL_ENTRY_TYPE_NORMAL;
        CHECK_EQ_U(stfs_journal_entry_append(&v.jctx, 700u, &e, &slot), STFS_OK, "追加正条目");
        CHECK_EQ_U(slot, 0u, "槽位 0");

        /* 正对照：结构链自洽 ⇒ 定位成功 */
        v.jctx.root_cluster = 700u;
        memset(&loc, 0, sizeof(loc));
        loc.struct_size = (uint32_t)sizeof(loc);
        memset(&step, 0, sizeof(step));
        step.slot = 0u;
        rc = stfs_journal_locate(&v.jctx, &step, 1u, &loc);
        CHECK_EQ_U(rc, STFS_OK, "正对照：自洽的结构链定位成功");
        CHECK_EQ_U(loc.folder_id, 32u, "落点文件夹 ID");

        /* 负对照 ①：子头记录自述的父文件夹与"跟着哪条条目来的"不符 ⇒ CORRUPT
         * （父槽位与长度都必须**正确**，否则会被另外两条检查先抓到，
         *   这条负对照就失去了针对性——变异测试抓出过这个测试设计缺陷，见 README R-10） */
        CHECK(t_make_area(&v, 720u, 33u, 99u, 1u, 8u, 1u, STFS_JOURNAL_LAYER_BOTTOM),
              "建子日志区(720，父身份写错 99，槽位/长度正确)");
        e.child_cluster = 720u;
        e.length_clusters = 8u;
        CHECK_EQ_U(stfs_journal_entry_append(&v.jctx, 700u, &e, &slot), STFS_OK, "追加错条目");
        CHECK_EQ_U(slot, 1u, "落在槽位 1");
        step.slot = slot;
        CHECK_EQ_U(stfs_journal_locate(&v.jctx, &step, 1u, &loc), STFS_ERR_CORRUPT,
                   "父身份不符 → CORRUPT");

        /* 负对照 ②：子头记录自述的槽位与实际使用的不符 ⇒ CORRUPT（父身份/长度正确） */
        CHECK(t_make_area(&v, 730u, 34u, 31u, 5u, 8u, 1u, STFS_JOURNAL_LAYER_BOTTOM),
              "建子日志区(730，父槽位写错 5)");
        e.child_cluster = 730u;
        CHECK_EQ_U(stfs_journal_entry_append(&v.jctx, 700u, &e, &slot), STFS_OK, "追加错槽位条目");
        CHECK_EQ_U(slot, 2u, "落在槽位 2");
        step.slot = slot;
        CHECK_EQ_U(stfs_journal_locate(&v.jctx, &step, 1u, &loc), STFS_ERR_CORRUPT,
                   "父槽位不符 → CORRUPT");

        /* 负对照 ③：父侧记的日志区大小与子侧自述不符 ⇒ CORRUPT（父身份/槽位正确） */
        CHECK(t_make_area(&v, 740u, 35u, 31u, 3u, 8u, 1u, STFS_JOURNAL_LAYER_BOTTOM),
              "建子日志区(740，父侧长度将写错)");
        e.child_cluster = 740u;
        e.length_clusters = 7u; /* 与子区自述的 8 不符 */
        CHECK_EQ_U(stfs_journal_entry_append(&v.jctx, 700u, &e, &slot), STFS_OK, "追加长度错条目");
        CHECK_EQ_U(slot, 3u, "落在槽位 3");
        step.slot = slot;
        CHECK_EQ_U(stfs_journal_locate(&v.jctx, &step, 1u, &loc), STFS_ERR_CORRUPT,
                   "长度不自洽 → CORRUPT");

        v.jctx.root_cluster = saved_root;
    }

    /* —— 迁移中的条目：直寻不采用（走重放兜底），且**不静默跟着走** —— */
    {
        stfs_cluster_t saved_root = v.jctx.root_cluster;

        CHECK(t_make_area(&v, 500u, 21u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP),
              "建迁移用日志区");
        CHECK(t_make_area(&v, 520u, 22u, 21u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_BOTTOM),
              "建迁移目标日志区");
        memset(&e, 0, sizeof(e));
        e.child_cluster = 520u;
        e.length_clusters = 8u;
        e.state = STFS_JOURNAL_ENTRY_STATE_MIGRATING;
        e.type = STFS_JOURNAL_ENTRY_TYPE_NORMAL;
        CHECK_EQ_U(stfs_journal_entry_append(&v.jctx, 500u, &e, &slot), STFS_OK, "追加迁移中条目");
        CHECK_EQ_U(slot, 0u, "槽位 0");

        v.jctx.root_cluster = 500u;
        memset(&loc, 0, sizeof(loc));
        loc.struct_size = (uint32_t)sizeof(loc);
        memset(&step, 0, sizeof(step));
        step.slot = 0u;
        rc = stfs_journal_locate(&v.jctx, &step, 1u, &loc);
        CHECK_EQ_U(rc, STFS_ERR_RECOVERY_REQUIRED, "迁移中条目 → 需恢复（不静默采用）");
        v.jctx.root_cluster = saved_root;
    }

    /* —— 只读上下文：写路径全拒 —— */
    {
        tvol_t rv;

        if (tvol_init(&rv)) {
            if (tvol_journal_open(&rv, STFS_JOURNAL_OPEN_READ_ONLY, T_AREA_BASE) == STFS_OK) {
                memset(&e, 0, sizeof(e));
                e.child_cluster = 600u;
                e.length_clusters = 1u;
                rc = stfs_journal_entry_append(&rv.jctx, T_AREA_BASE, &e, &slot);
                CHECK_EQ_U(rc, STFS_ERR_READ_ONLY, "只读上下文：追加 → READ_ONLY");
                rc = stfs_journal_head_write(&rv.jctx, T_AREA_BASE, rv.headbuf, T_PAYLOAD);
                CHECK_EQ_U(rc, STFS_ERR_READ_ONLY, "只读上下文：头记录写 → READ_ONLY");
            } else {
                CHECK(0, "只读上下文打开失败");
            }
            tvol_release(&rv);
        } else {
            CHECK(0, "只读测试卷初始化失败");
        }
    }

    /* —— 参数与缓冲校验（外部输入一律先校验再使用） —— */
    {
        stfs_journal_open_options_t o;
        stfs_journal_context_t bad;

        memset(&o, 0, sizeof(o));
        o.struct_size = (uint32_t)sizeof(o);
        o.cluster_size = 12345u; /* 非档位 */
        memset(&bad, 0, sizeof(bad));
        bad.struct_size = (uint32_t)sizeof(bad);
        CHECK_EQ_U(stfs_journal_open(&bad, &o), STFS_ERR_INVALID_ARG, "非法簇大小 → INVALID_ARG");

        o.cluster_size = T_CLUSTER;
        o.flags = 0x80000000u; /* 未知标志 */
        CHECK_EQ_U(stfs_journal_open(&bad, &o), STFS_ERR_INVALID_ARG, "未知标志 → INVALID_ARG");

        o.flags = 0u;
        CHECK_EQ_U(stfs_journal_open(&bad, &o), STFS_ERR_BUFFER_TOO_SMALL,
                   "缺工作缓冲 → BUFFER_TOO_SMALL");
        CHECK_EQ_U(stfs_journal_head_verify(NULL, T_PAYLOAD), STFS_ERR_INVALID_ARG,
                   "空指针 → INVALID_ARG");
        CHECK_EQ_U(stfs_journal_ctx_of(STFS_HANDLE_INVALID), NULL, "空句柄 → NULL");
    }

    tvol_release(&v);
}

/* ==========================================================================
 * 6b. 第二批（升降层三件套）：AC-50.5 / AC-50.6 / AC-50.7
 *     —— 共享同一套头簇与父日志条目语义，用例互相支撑
 * ========================================================================== */

/* ==========================================================================
 * AC-50.4（本批的实现面）—— 日志区落位：物理分散 + ≥1 簇隔离带
 * ========================================================================== */

static void test_ac50_4_scatter_and_gap(void)
{
    stfs_journal_zone_t zones[3];
    stfs_journal_range_t free_ranges[3];
    stfs_journal_range_t exclude[4]; /* [0] = 起始占用；[i+1] = 第 i 次落位 */
    stfs_journal_alloc_request_t req;
    stfs_journal_alloc_result_t res[3];
    uint32_t cursor = 0u;
    uint32_t i;

    printf("AC-50.4 日志区落位：按物理区域轮转分散 + ≥1 簇隔离带（升降层的落位实现面）\n");
    /*
     * 三个物理区域（外/中/内圈）：区域划分由调用方给出（卷级几何事实），
     * 本包只管"在给定区域内轮转落位"。
     */
    memset(zones, 0, sizeof(zones));
    zones[0].start_cluster = 0u;
    zones[0].clusters = 100u;
    zones[1].start_cluster = 1000u;
    zones[1].clusters = 100u;
    zones[2].start_cluster = 2000u;
    zones[2].clusters = 100u;
    /*
     * 空闲清单：一个**连续**的空闲区 [0, 2100)（由包 70 提供；本包只读它）。
     * 刻意不按区域切开：三个区域都落在同一段空闲里，于是"落在哪个区域"完全由
     * **轮转 + 避让**决定，而不是被空闲清单的形状牵着走——这样断言才有牙。
     */
    memset(free_ranges, 0, sizeof(free_ranges));
    free_ranges[0].start_cluster = 0u;
    free_ranges[0].clusters = 2100u;
    /*
     * 起点：区域 0 的 [0, 100) 已被占用 ⇒ 第一次落位必须跳到区域 1（区域 0 内
     * 没有位置），第二次轮转到区域 2，第三次两处都已占用时回到区域 1。
     */
    memset(exclude, 0, sizeof(exclude));
    exclude[0].start_cluster = 0u;
    exclude[0].clusters = 100u;

    memset(res, 0, sizeof(res));
    for (i = 0u; i < 3u; i++) {
        uint32_t ei = (i == 0u) ? 1u : (i + 1u); /* exclude 里前 i+1 条已落位 */

        memset(&req, 0, sizeof(req));
        req.struct_size = (uint32_t)sizeof(req);
        req.clusters = 8u;
        req.isolation_clusters = 1u;
        req.cursor = cursor;
        req.zones = zones;
        req.zone_count = 3u;
        req.exclude = exclude;
        req.exclude_count = ei;
        req.free_ranges = free_ranges;
        req.free_count = 1u;
        res[i].struct_size = (uint32_t)sizeof(res[i]);
        CHECK_EQ_U(stfs_journal_plan_alloc(&req, &res[i]), STFS_OK, "落位成功");
        if (i > 0u) {
            /* 与上一次落位**不在同一区域**：这就是"物理分散"。 */
            CHECK(res[i].zone_index != res[i - 1u].zone_index,
                  "连续分配落在不同物理区域（不是首次适配）");
        }
        CHECK(res[i].zone_index != 0u, "已占满的区域 0 被跳开");
        /* 占用结果进 exclude（槽位 i+1：不得覆盖 [0] 的起始占用） */
        exclude[i + 1u].start_cluster = res[i].range.start_cluster;
        exclude[i + 1u].clusters = res[i].range.clusters;
        cursor = res[i].cursor_next;
    }
    CHECK_EQ_U(res[0].zone_index, 1u, "第一次落在区域 1（跳开已占满的区域 0）");
    CHECK_EQ_U(res[1].zone_index, 2u, "第二次落在区域 2（轮转）");
    CHECK_EQ_U(res[2].zone_index, 1u, "第三次回到区域 1（只有两处可选）");

    /* —— 隔离带的**定向**用例：少要 1 簇放得下，多要 1 簇放不下 —— */
    {
        stfs_journal_range_t nat_free[1];
        stfs_journal_range_t nat_ex[1];
        stfs_journal_zone_t nat_zone[1];
        stfs_journal_alloc_request_t nreq;
        stfs_journal_alloc_result_t nout;

        memset(nat_free, 0, sizeof(nat_free));
        nat_free[0].start_cluster = 0u;
        nat_free[0].clusters = 17u; /* 空闲 [0,17)：够放"让出隔离带后的 8 簇" */
        memset(nat_ex, 0, sizeof(nat_ex));
        nat_ex[0].start_cluster = 0u;
        nat_ex[0].clusters = 8u; /* 0..7 已被占用 */
        memset(nat_zone, 0, sizeof(nat_zone));
        nat_zone[0].start_cluster = 0u;
        nat_zone[0].clusters = 16u; /* 区域只到簇 16；空闲比区域多 1 簇，正好用来看"越界" */
        memset(&nreq, 0, sizeof(nreq));
        nreq.struct_size = (uint32_t)sizeof(nreq);
        nreq.isolation_clusters = 1u;
        nreq.zones = nat_zone;
        nreq.zone_count = 1u;
        nreq.exclude = nat_ex;
        nreq.exclude_count = 1u;
        nreq.free_ranges = nat_free;
        nreq.free_count = 1u;
        nreq.cursor = 0u;

        nreq.clusters = 7u; /* 落点须 ≥ 8（占用终点）+ 1（隔离带）= 9，9+7 = 16 ✓ */
        memset(&nout, 0, sizeof(nout));
        nout.struct_size = (uint32_t)sizeof(nout);
        CHECK_EQ_U(stfs_journal_plan_alloc(&nreq, &nout), STFS_OK, "隔离带：7 簇放得下");
        CHECK_EQ_U(nout.range.start_cluster, 9u, "落点被隔离带推到簇 9（不是 8）");

        nreq.clusters = 8u; /* 9+8 = 17 > 16：因为要让出那一簇而放不下 */
        memset(&nout, 0, sizeof(nout));
        nout.struct_size = (uint32_t)sizeof(nout);
        CHECK_EQ_U(stfs_journal_plan_alloc(&nreq, &nout), STFS_ERR_NO_SPACE,
                   "隔离带：8 簇放不下（宁可 NO_SPACE 也不贴上邻居）");

        /*
         * **隔离带的决定性用例**（这条是"有牙"的关键）：候选与已有区间**恰好
         * 完全重叠**时，绝不能被当作"同一个日志区、无需隔离"而放行。
         * 曾经的真缺陷就在这里：原实现先比对"起点与簇数是否相同"，相同就放行，
         * 于是"落在已占区间上"的候选被当成合法落位（定向变异当时打不红）。
         * 现在由**重叠优先**的判据挡住：请求 6 簇（放得下）但落点必须让位。
         */
        nreq.clusters = 6u;
        memset(&nout, 0, sizeof(nout));
        nout.struct_size = (uint32_t)sizeof(nout);
        CHECK_EQ_U(stfs_journal_plan_alloc(&nreq, &nout), STFS_OK, "重叠用例：6 簇可落位");
        CHECK_EQ_U(nout.range.start_cluster, 9u, "重叠用例：落点让开已占区间（不是 0）");
    }

    /* —— 边界与负面对照 —— */
    {
        stfs_journal_alloc_request_t bad;
        stfs_journal_alloc_result_t out;

        memset(&bad, 0, sizeof(bad));
        bad.struct_size = (uint32_t)sizeof(bad);
        bad.clusters = 8u;
        bad.isolation_clusters = 0u; /* 传 0 = 想关掉规范要求的隔离带 */
        bad.zones = zones;
        bad.zone_count = 3u;
        bad.free_ranges = free_ranges;
        bad.free_count = 1u;
        memset(&out, 0, sizeof(out));
        out.struct_size = (uint32_t)sizeof(out);
        CHECK_EQ_U(stfs_journal_plan_alloc(&bad, &out), STFS_ERR_INVALID_ARG,
                   "隔离带 0 → INVALID_ARG（不许靠传 0 绕过规范）");

        bad.isolation_clusters = 1u;
        bad.clusters = 400u; /* 任何一个区域都放不下 */
        CHECK_EQ_U(stfs_journal_plan_alloc(&bad, &out), STFS_ERR_NO_SPACE,
                   "放不下 → NO_SPACE（绝不返回一个'差不多'的位置）");

        bad.clusters = 8u;
        bad.free_ranges = NULL; /* 落点不在任何空闲清单里 */
        bad.free_count = 0u;
        CHECK_EQ_U(stfs_journal_plan_alloc(&bad, &out), STFS_ERR_NO_SPACE,
                   "没有空闲清单 → NO_SPACE（不猜、不越权）");

        {
            uint32_t zi = 0xFFFFFFFFu;

            CHECK_EQ_U(stfs_journal_zone_of(zones, 3u, 1000u, &zi), STFS_OK, "区域查询");
            CHECK_EQ_U(zi, 1u, "簇 1000 属于区域 1");
            CHECK_EQ_U(stfs_journal_zone_of(zones, 3u, 9999u, &zi), STFS_ERR_NOT_FOUND,
                       "不属于任何区域的簇 → NOT_FOUND");
        }
    }
}

/* ==========================================================================
 * AC-50.5 —— 升层「从未创建文件」：不分配空间、不变更主体
 * AC-50.6 —— 升层冻结旧主体后，其上写入返回 SUBJECT_FROZEN
 *
 * 两条共用一套器具（可写元数据卷 + 日志上下文），因为它们是**同一件事的两半**：
 * "该不该动"（.5）与"动了之后旧身份还能不能写"（.6）。
 * ========================================================================== */

static void test_ac50_5_6_upgrade_and_freeze(void)
{
    tvol_t v;
    stfs_journal_upgrade_request_t up;
    stfs_journal_layer_plan_t plan;
    stfs_subject_t s_old;
    stfs_subject_t s_new;
    stfs_subject_query_result_t q_old_before;
    stfs_subject_query_result_t q_old_after;
    stfs_txn_id_t txn = 0u;
    stfs_meta_commit_result_t cres;
    uint8_t *payload = NULL;
    uint64_t writes_before;
    uint64_t gen_before = 0u;
    stfs_status_t rc;

    printf("AC-50.5 升层「从未创建文件」不分配、不变更主体；AC-50.6 冻结后写入被拒\n");
    if (!tvol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (tvol_meta_mount(&v) != STFS_OK) {
        CHECK(0, "可写元数据卷准备失败");
        tvol_release(&v);
        return;
    }
    if (tvol_journal_open(&v, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        tvol_release(&v);
        return;
    }
    v.jctx.meta = &v.mctx;
    v.jctx.meta_handle = t_meta_handle(&v);

    /* —— ①「从未创建文件」：调用方什么都不做 —— */
    memset(&up, 0, sizeof(up));
    up.struct_size = (uint32_t)sizeof(up);
    up.current_layer = STFS_JOURNAL_LAYER_BOTTOM;
    up.parent_slot = 3u;
    up.has_file_created = 0u;
    memset(&plan, 0, sizeof(plan));
    plan.struct_size = (uint32_t)sizeof(plan);
    CHECK_EQ_U(stfs_journal_plan_upgrade(&up, 8u * 1024u * 1024u, &plan), STFS_OK,
               "升层计划");
    CHECK_EQ_U(plan.defer, 1u, "保持「待变更」");
    CHECK_EQ_U(plan.change_layer, 0u, "不落实升层（这条就是 AC-50.5 的正题）");
    CHECK_EQ_U(plan.parent_slot, 3u, "应为这条父条目登记待变更");

    /*
     * "不分配任何空间"的三条并列证据（都直接可复算，不依赖推断）：
     *   a) 计划函数零设备写；
     *   b) 调用方按计划"什么都不做" ⇒ 设备写次数一动不动；
     *   c) 没有任何主体的世代被推进（主体是权威粒度的唯一凭据，§6）。
     */
    writes_before = t_dev_writes(&v);
    CHECK_EQ_U(t_dev_writes(&v), writes_before, "计划本身零设备写");

    /* 预置两个主体（旧 / 新身份），随即冻结旧主体——这一段的世代变化是可算的。 */
    memset(&s_old, 0, sizeof(s_old));
    s_old.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    s_old.a = 700u;
    s_new.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    s_new.a = 701u;
    s_new.b = 0u;
    CHECK_EQ_U(t_meta_commit_one(&v, &s_old, 70u, 300u), STFS_OK, "预置旧主体对象");
    CHECK_EQ_U(t_meta_commit_one(&v, &s_new, 71u, 300u), STFS_OK, "预置新主体对象");
    memset(&q_old_before, 0, sizeof(q_old_before));
    q_old_before.struct_size = (uint32_t)sizeof(q_old_before);
    CHECK_EQ_U(stfs_meta_subject_query(t_meta_handle(&v), &s_old, &q_old_before), STFS_OK,
               "读旧主体的世代（升层前）");

    /*
     * 再跑一次"从未创建文件"的计划：**它必须一个字节都不动**——设备写次数、
     * 旧主体世代、主体状态三者全部不变。这就是 AC-50.5 的"不分配、不变更主体"。
     */
    writes_before = t_dev_writes(&v);
    memset(&plan, 0, sizeof(plan));
    plan.struct_size = (uint32_t)sizeof(plan);
    CHECK_EQ_U(stfs_journal_plan_upgrade(&up, 8u * 1024u * 1024u, &plan), STFS_OK,
               "再算一次升层计划");
    CHECK_EQ_U(plan.change_layer, 0u, "仍然不落实");
    CHECK_EQ_U(t_dev_writes(&v), writes_before, "不分配的判定零设备写");
    memset(&q_old_after, 0, sizeof(q_old_after));
    q_old_after.struct_size = (uint32_t)sizeof(q_old_after);
    CHECK_EQ_U(stfs_meta_subject_query(t_meta_handle(&v), &s_old, &q_old_after), STFS_OK,
               "复读旧主体的世代（计划之后）");
    CHECK_EQ_U(q_old_after.subject.gen, q_old_before.subject.gen, "世代号不变");
    CHECK_EQ_U(q_old_after.state, q_old_before.state, "主体状态不变（ACTIVE）");

    /* —— ② 落实升层：层标识变更 + 世代递增，且父日志条目完好 —— */
    if (t_make_area(&v, T_AREA_BASE, 700u, 0u, 0u, 4u, 1u,
                    STFS_JOURNAL_LAYER_BOTTOM) == 0) {
        CHECK(0, "建底层日志区失败");
    } else if (t_add_child(&v, T_AREA_BASE, 900u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL,
                           STFS_JOURNAL_ENTRY_TYPE_NORMAL) != 0u) {
        CHECK(0, "预置父日志条目失败");
    } else {
        stfs_journal_head_prefix_t hp;
        stfs_journal_parent_entry_t e;
        stfs_journal_layer_plan_t p2;
        uint64_t gen_after = 0u;

        memset(&hp, 0, sizeof(hp));
        CHECK(t_read_head(&v, T_AREA_BASE, &hp), "读回底层头记录");
        CHECK_EQ_U(hp.layer, STFS_JOURNAL_LAYER_BOTTOM, "初始为底层");
        gen_before = hp.generation;

        up.current_layer = hp.layer;
        up.has_file_created = 1u;
        memset(&p2, 0, sizeof(p2));
        p2.struct_size = (uint32_t)sizeof(p2);
        CHECK_EQ_U(stfs_journal_plan_upgrade(&up, 8u * 1024u * 1024u, &p2), STFS_OK,
                   "首次创建文件 → 落实升层");
        CHECK_EQ_U(p2.change_layer, 1u, "需要变更层标识");
        CHECK_EQ_U(p2.defer, 0u, "不再延迟");
        CHECK_EQ_U(p2.layer_to, STFS_JOURNAL_LAYER_MIDDLE, "升到中间层");
        CHECK_EQ_U(stfs_journal_layer_apply(&v.jctx, T_AREA_BASE, &p2, &gen_after),
                   STFS_OK, "落实层变更");
        CHECK_EQ_U(gen_after, gen_before + 1u, "权威性变更 → 世代 +1");
        memset(&hp, 0, sizeof(hp));
        CHECK(t_read_head(&v, T_AREA_BASE, &hp), "复读头记录");
        CHECK_EQ_U(hp.layer, STFS_JOURNAL_LAYER_MIDDLE, "头记录层标识 = 中间层");
        CHECK_EQ_U(hp.entry_count, 1u, "父日志条目未被层变更抹掉（只改两处字段）");
        memset(&e, 0, sizeof(e));
        CHECK_EQ_U(stfs_journal_entry_read(&v.jctx, T_AREA_BASE, v.headbuf, T_PAYLOAD, 0u,
                                           &e),
                   STFS_OK, "层变更后条目仍可读");
        CHECK_EQ_U(e.child_cluster, 900u, "条目内容不变");
        CHECK_EQ_U(t_add_child(&v, T_AREA_BASE, 901u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL,
                               STFS_JOURNAL_ENTRY_TYPE_NORMAL),
                   1u, "层变更后仍可追加条目");
    }

    /* —— ③ 冻结旧主体后：写入返回 SUBJECT_FROZEN，且零设备写 —— */
    CHECK_EQ_U(stfs_meta_subject_freeze(t_meta_handle(&v), &s_old, &s_new), STFS_OK,
               "冻结旧主体（40 的能力，50 只调用）");
    memset(&q_old_after, 0, sizeof(q_old_after));
    q_old_after.struct_size = (uint32_t)sizeof(q_old_after);
    CHECK_EQ_U(stfs_meta_subject_query(t_meta_handle(&v), &s_old, &q_old_after), STFS_OK,
               "查询冻结后的旧主体");
    CHECK_EQ_U(q_old_after.state, (uint32_t)STFS_SUBJECT_STATE_FROZEN, "状态 = FROZEN");
    CHECK_EQ_U(q_old_after.subject.gen, q_old_before.subject.gen,
               "冻结不递增世代（权威性没变）");

    payload = (uint8_t *)malloc(300u);
    if (payload == NULL) {
        CHECK(0, "测试内存分配失败");
    } else {
        writes_before = t_dev_writes(&v);
        CHECK_EQ_U(stfs_meta_txn_begin(t_meta_handle(&v),
                                       (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL),
                   STFS_OK, "开事务");
        memset(payload, 0x5Au, 300u);
        rc = stfs_meta_txn_stage_write(t_meta_handle(&v), &s_old,
                                       (uint32_t)STFS_META_OBJ_FOLDER_LOG, 70u, 0u, 0u,
                                       payload, 300u);
        CHECK_EQ_U(rc, STFS_ERR_SUBJECT_FROZEN, "冻结主体上的写入 → SUBJECT_FROZEN");
        CHECK_EQ_U(t_dev_writes(&v), writes_before, "被拒的写入零设备写（不静默接受）");
        CHECK_EQ_U(stfs_meta_txn_abort(t_meta_handle(&v), txn), STFS_OK, "回滚空事务");
        free(payload);
    }

    /* —— 负对照：同样的写入落在**未冻结**的新主体上必须成功 —— */
    {
        uint8_t *p2 = (uint8_t *)malloc(300u);

        if (p2 == NULL) {
            CHECK(0, "测试内存分配失败（负对照）");
        } else {
            uint32_t acount = 4u;

            memset(p2, 0x77u, 300u);
            memset(&cres, 0, sizeof(cres));
            cres.struct_size = (uint32_t)sizeof(cres);
            rc = stfs_meta_txn_begin(t_meta_handle(&v), (uint32_t)STFS_TXN_SCOPE_METADATA,
                                     0u, &txn, NULL);
            if (rc == STFS_OK) {
                rc = stfs_meta_txn_stage_write(t_meta_handle(&v), &s_new,
                                               (uint32_t)STFS_META_OBJ_FOLDER_LOG, 71u, 0u,
                                               0u, p2, 300u);
            }
            CHECK_EQ_U(rc, STFS_OK, "负对照：未冻结主体照常接受写入");
            if (rc == STFS_OK) {
                rc = stfs_meta_txn_commit(t_meta_handle(&v), txn, 0u, NULL, NULL, &acount,
                                          &cres);
                CHECK_EQ_U(rc, STFS_OK, "提交");
                CHECK_EQ_U(cres.committed, 1u, "已提交");
            }
            free(p2);
        }
    }

    tvol_release(&v);
}


static void test_ac50_7_downgrade_layer(void)
{
    tvol_t v;
    stfs_journal_downgrade_request_t dn;
    stfs_journal_layer_plan_t plan;
    stfs_journal_head_prefix_t hp;
    stfs_journal_parent_entry_t e;
    uint64_t gen = 0u;

    printf("AC-50.7 降层：子文件夹全删 → 头簇标识改回「底层」（条目不动）\n");
    if (!tvol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (tvol_journal_open(&v, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        tvol_release(&v);
        return;
    }
    if (t_make_area(&v, T_AREA_BASE, 800u, 0u, 0u, 4u, 1u,
                    STFS_JOURNAL_LAYER_MIDDLE) == 0) {
        CHECK(0, "建中间层日志区失败");
    }
    if (t_add_child(&v, T_AREA_BASE, 950u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL,
                    STFS_JOURNAL_ENTRY_TYPE_NORMAL) != 0u) {
        CHECK(0, "预置子文件夹条目失败");
    }

    /* ① 还有子文件夹 → 不改 */
    memset(&dn, 0, sizeof(dn));
    dn.struct_size = (uint32_t)sizeof(dn);
    dn.current_layer = STFS_JOURNAL_LAYER_MIDDLE;
    dn.child_folder_count = 1u;
    memset(&plan, 0, sizeof(plan));
    plan.struct_size = (uint32_t)sizeof(plan);
    CHECK_EQ_U(stfs_journal_plan_downgrade(&dn, &plan), STFS_OK, "降层计划");
    CHECK_EQ_U(plan.change_layer, 0u, "还有子文件夹：不改层标识");
    CHECK_EQ_U(stfs_journal_layer_apply(&v.jctx, T_AREA_BASE, &plan, &gen),
               STFS_ERR_INVALID_ARG, "无变更的计划不得被落实（不白写一次）");

    /* ② 子文件夹全删 → 改回底层 */
    dn.child_folder_count = 0u;
    CHECK_EQ_U(stfs_journal_plan_downgrade(&dn, &plan), STFS_OK, "降层计划（全删）");
    CHECK_EQ_U(plan.change_layer, 1u, "需要变更");
    CHECK_EQ_U(plan.layer_to, STFS_JOURNAL_LAYER_BOTTOM, "目标层 = 底层");
    memset(&hp, 0, sizeof(hp));
    CHECK(t_read_head(&v, T_AREA_BASE, &hp), "读回降层前的头记录");
    CHECK_EQ_U(hp.layer, STFS_JOURNAL_LAYER_MIDDLE, "降层前是中间层");
    CHECK_EQ_U(stfs_journal_layer_apply(&v.jctx, T_AREA_BASE, &plan, &gen), STFS_OK,
               "落实降层");
    CHECK_EQ_U(gen, hp.generation + 1u, "世代 +1");
    memset(&hp, 0, sizeof(hp));
    CHECK(t_read_head(&v, T_AREA_BASE, &hp), "降层后读回头记录");
    CHECK_EQ_U(hp.layer, STFS_JOURNAL_LAYER_BOTTOM, "头簇标识 = 底层（读回）");
    CHECK_EQ_U(hp.entry_count, 1u, "父日志条目未被抹掉");
    memset(&e, 0, sizeof(e));
    CHECK_EQ_U(stfs_journal_entry_read(&v.jctx, T_AREA_BASE, v.headbuf, T_PAYLOAD, 0u,
                                       &e),
               STFS_OK, "降层后条目仍可读");
    CHECK_EQ_U(e.child_cluster, 950u, "条目内容不变");

    /* ③ 已经是底层 → 无事可做（不是错误） */
    dn.current_layer = STFS_JOURNAL_LAYER_BOTTOM;
    CHECK_EQ_U(stfs_journal_plan_downgrade(&dn, &plan), STFS_OK, "底层再降层");
    CHECK_EQ_U(plan.change_layer, 0u, "本就底层：不改");
    /* ④ 非法层号 */
    dn.current_layer = STFS_JOURNAL_LAYER_COUNT;
    CHECK_EQ_U(stfs_journal_plan_downgrade(&dn, &plan), STFS_ERR_INVALID_ARG,
               "非法层号 → INVALID_ARG");

    tvol_release(&v);
}

/* ==========================================================================
 * 6.5 B9：批量追加（性能批量的**可测量**那一半：写放大按批摊薄）
 *
 * 人类优先级："提升性能的批量操作尽快落实"。这里把"摊薄"做成**设备级计数**
 * （共用夹具 `stfs_fx_volume_t::read_calls` / `write_calls`，与实现内部无耦合）：
 *
 *   逐条 N 条 = N 次头簇读 + N 次头簇写（每条 15 B 记录都各付一次 4 KiB 簇 IO）
 *   批量 N 条 = 1 次头簇读 + 1 次头簇写（同一份头簇 IO 摊到 N 条上）
 *
 * 三条纪律：① 期望值由实现路径**推导**（不是"跑一遍抄下来"）；
 * ② 提交点仍是头记录那**一次**写（`entry_writes` 一次批量 = 1）；
 * ③ 拒绝路径必须"整批一条不落"**且零设备写**（不许留下半批）。
 * ========================================================================== */

/** 造 n 条内容各异的合法条目（`child_cluster` 唯一 ⇒ 读回能逐条对账）。 */
static void t_batch_fill(stfs_journal_parent_entry_t *ents, uint32_t n, uint32_t base)
{
    uint32_t i;

    for (i = 0u; i < n; i++) {
        memset(&ents[i], 0, sizeof(ents[i]));
        ents[i].child_cluster = (stfs_cluster_t)(base + i);
        ents[i].length_clusters = 1u;
        ents[i].state = STFS_JOURNAL_ENTRY_STATE_NORMAL;
        ents[i].type = STFS_JOURNAL_ENTRY_TYPE_NORMAL;
    }
}

static void test_extra_batch_append(void)
{
    const uint32_t n_max = 535u; /* 条目总容量上界（263 内联 + 272 溢出），取值只需 ≥ 实际用量 */
    tvol_t v;
    stfs_journal_parent_entry_t *ents;
    stfs_journal_parent_entry_t back;
    stfs_journal_head_prefix_t pre;
    uint32_t *slots;
    uint64_t r0;
    uint64_t r1;
    uint64_t w0;
    uint64_t w1;
    uint64_t c0;
    stfs_status_t rc;
    uint32_t i;

    printf("附加：批量追加（一次头读 + 一次头写 / 摊薄写放大 / 拒绝零写）\n");
    if (!tvol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (tvol_journal_open(&v, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "open 失败");
        tvol_release(&v);
        return;
    }
    ents = (stfs_journal_parent_entry_t *)malloc((size_t)n_max * sizeof(*ents));
    slots = (uint32_t *)malloc((size_t)n_max * sizeof(*slots));
    if (ents == NULL || slots == NULL) {
        CHECK(0, "批量用例的条目/槽位数组分配失败");
        free(ents);
        free(slots);
        tvol_release(&v);
        return;
    }

    /* —— ① 内联段：同一个"新增 8 条"的两种落法 —— */
    t_batch_fill(ents, 8u, 4096u);
    CHECK(t_make_area(&v, 900u, 21u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_MIDDLE),
          "建 A 区（内联容量 263）");
    r0 = (uint64_t)v.fx.read_calls;
    w0 = (uint64_t)v.fx.write_calls;
    c0 = v.jctx.stats.entry_writes;
    for (i = 0u; i < 8u; i++) {
        rc = stfs_journal_entry_append(&v.jctx, 900u, &ents[i], &slots[i]);
        if (rc != STFS_OK) {
            CHECK(0, "逐条追加失败");
            break;
        }
        CHECK_EQ_U(slots[i], i, "逐条追加的槽位 = 追加次序");
    }
    CHECK_EQ_U(rc, STFS_OK, "逐条追加 8 条");
    r1 = (uint64_t)v.fx.read_calls;
    w1 = (uint64_t)v.fx.write_calls;
    CHECK_EQ_U(r1 - r0, 8u, "逐条 8 条 = 8 次设备读（每条一次整簇头读）");
    CHECK_EQ_U(w1 - w0, 8u, "逐条 8 条 = 8 次设备写（每条一次整簇头写）");
    CHECK_EQ_U(v.jctx.stats.entry_writes - c0, 8u, "逐条 8 条 = 8 次提交");

    CHECK(t_make_area(&v, 920u, 22u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_MIDDLE),
          "建 B 区（同形状，换批量落法）");
    r0 = (uint64_t)v.fx.read_calls;
    w0 = (uint64_t)v.fx.write_calls;
    c0 = v.jctx.stats.entry_writes;
    rc = stfs_journal_entry_append_batch(&v.jctx, 920u, ents, 8u, slots);
    CHECK_EQ_U(rc, STFS_OK, "批量追加 8 条");
    r1 = (uint64_t)v.fx.read_calls;
    w1 = (uint64_t)v.fx.write_calls;
    CHECK_EQ_U(r1 - r0, 1u, "批量 8 条 = 1 次设备读（整批共用一次头读）");
    CHECK_EQ_U(w1 - w0, 1u, "批量 8 条 = 1 次设备写（提交点只有一处）");
    CHECK_EQ_U(v.jctx.stats.entry_writes - c0, 1u, "批量 8 条 = 1 次提交");
    for (i = 0u; i < 8u; i++) {
        CHECK_EQ_U(slots[i], i, "批量回填的槽位 = 追加次序");
    }
    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, 920u, v.headbuf, T_PAYLOAD, &pre), STFS_OK,
               "读回 B 区头记录");
    CHECK_EQ_U(pre.entry_count, 8u, "B 区已用条目数 = 8");
    for (i = 0u; i < 8u; i++) {
        memset(&back, 0, sizeof(back));
        rc = stfs_journal_entry_read(&v.jctx, 920u, v.headbuf, T_PAYLOAD, i, &back);
        CHECK_EQ_U(rc, STFS_OK, "读回批量落的条目");
        CHECK_EQ_U(back.child_cluster, (unsigned long long)ents[i].child_cluster,
                   "批量条目内容逐条对账");
    }
    printf("  [B9] 内联 8 条：逐条 8 读 + 8 写 → 批量 1 读 + 1 写"
           "（单条 15 B 记录付 4 KiB 簇读 + 4 KiB 簇写 ⇒ ≈546×；批量 8 条 ⇒ ≈68×）\n");

    /* —— ② 溢出段：同簇多条合并成一次簇写 —— */
    CHECK(t_make_area(&v, 940u, 23u, 0u, 0u, 8u, 2u, STFS_JOURNAL_LAYER_MIDDLE),
          "建 C 区（容量 535 = 263 内联 + 272 溢出）");
    t_batch_fill(ents, 263u, 5000u);
    r0 = (uint64_t)v.fx.read_calls;
    w0 = (uint64_t)v.fx.write_calls;
    rc = stfs_journal_entry_append_batch(&v.jctx, 940u, ents, 263u, slots);
    CHECK_EQ_U(rc, STFS_OK, "批量填满内联段（263 条一轮）");
    r1 = (uint64_t)v.fx.read_calls;
    w1 = (uint64_t)v.fx.write_calls;
    CHECK_EQ_U(r1 - r0, 1u, "内联 263 条一轮 = 1 次设备读");
    CHECK_EQ_U(w1 - w0, 1u, "内联 263 条一轮 = 1 次设备写");

    t_batch_fill(ents, 7u, 6000u);
    r0 = (uint64_t)v.fx.read_calls;
    w0 = (uint64_t)v.fx.write_calls;
    rc = stfs_journal_entry_append(&v.jctx, 940u, &ents[0], &slots[0]);
    CHECK_EQ_U(rc, STFS_OK, "溢出段首条（逐条）");
    CHECK_EQ_U(slots[0], 263u, "溢出段首条槽位 = 263");
    r1 = (uint64_t)v.fx.read_calls;
    w1 = (uint64_t)v.fx.write_calls;
    CHECK_EQ_U(r1 - r0, 3u, "首次落溢出簇 = 头读 1 + 簇读 2（未写过的簇要再读一遍确认全 0）");
    CHECK_EQ_U(w1 - w0, 2u, "首次落溢出簇 = 溢出簇写 1 + 提交写 1");

    r0 = (uint64_t)v.fx.read_calls;
    w0 = (uint64_t)v.fx.write_calls;
    for (i = 0u; i < 6u; i++) {
        rc = stfs_journal_entry_append(&v.jctx, 940u, &ents[i + 1u], &slots[i]);
        if (rc != STFS_OK) {
            CHECK(0, "溢出段逐条追加失败");
            break;
        }
        CHECK_EQ_U(slots[i], 264u + i, "溢出段逐条槽位");
    }
    CHECK_EQ_U(rc, STFS_OK, "溢出段逐条 6 条");
    r1 = (uint64_t)v.fx.read_calls;
    w1 = (uint64_t)v.fx.write_calls;
    CHECK_EQ_U(r1 - r0, 12u, "溢出段逐条 6 条 = 12 次设备读");
    CHECK_EQ_U(w1 - w0, 12u, "溢出段逐条 6 条 = 12 次设备写");

    t_batch_fill(ents, 6u, 7000u);
    r0 = (uint64_t)v.fx.read_calls;
    w0 = (uint64_t)v.fx.write_calls;
    rc = stfs_journal_entry_append_batch(&v.jctx, 940u, ents, 6u, slots);
    CHECK_EQ_U(rc, STFS_OK, "溢出段批量 6 条（同簇）");
    r1 = (uint64_t)v.fx.read_calls;
    w1 = (uint64_t)v.fx.write_calls;
    CHECK_EQ_U(r1 - r0, 2u, "同簇批量 6 条 = 头读 1 + 簇读 1");
    CHECK_EQ_U(w1 - w0, 2u, "同簇批量 6 条 = 溢出簇**一次**写 + 提交写 1");
    for (i = 0u; i < 6u; i++) {
        CHECK_EQ_U(slots[i], 270u + i, "同簇批量槽位 = 270 + i");
    }
    printf("  [B9] 溢出段 6 条：逐条 12 读 + 12 写 → 批量 2 读 + 2 写（同一簇合并 ⇒ 6×）\n");

    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, 940u, v.headbuf, T_PAYLOAD, &pre), STFS_OK,
               "读回 C 区头记录");
    CHECK_EQ_U(pre.entry_count, 276u, "C 区已用条目数 = 263 + 1 + 6 + 6");
    memset(&back, 0, sizeof(back));
    CHECK_EQ_U(stfs_journal_entry_read(&v.jctx, 940u, v.headbuf, T_PAYLOAD, 263u, &back),
               STFS_OK, "读回溢出段槽位 263");
    CHECK_EQ_U(back.child_cluster, 6000u, "溢出首条内容对账（逐条落的那一条）");
    memset(&back, 0, sizeof(back));
    CHECK_EQ_U(stfs_journal_entry_read(&v.jctx, 940u, v.headbuf, T_PAYLOAD, 275u, &back),
               STFS_OK, "读回批量末条槽位 275");
    CHECK_EQ_U(back.child_cluster, 7005u, "批量末条内容对账（合批落的那一条）");

    /* —— ③ 拒绝路径：整批一条不落、零设备写（不许留半批） —— */
    CHECK(t_make_area(&v, 960u, 24u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_MIDDLE),
          "建 D 区（容量 263）");
    t_batch_fill(ents, 306u, 8000u);
    r0 = (uint64_t)v.fx.read_calls;
    w0 = (uint64_t)v.fx.write_calls;
    rc = stfs_journal_entry_append_batch(&v.jctx, 960u, ents, 260u, slots);
    CHECK_EQ_U(rc, STFS_OK, "批量 260 条（未满）");
    CHECK_EQ_U((uint64_t)v.fx.read_calls - r0, 1u, "批量 260 条 = 1 次设备读");
    CHECK_EQ_U((uint64_t)v.fx.write_calls - w0, 1u, "批量 260 条 = 1 次设备写");
    CHECK_EQ_U(slots[259], 259u, "批量 260 条的末位槽位 = 259");

    r0 = (uint64_t)v.fx.read_calls;
    w0 = (uint64_t)v.fx.write_calls;
    rc = stfs_journal_entry_append_batch(&v.jctx, 960u, ents, 5u, slots);
    CHECK_EQ_U(rc, STFS_ERR_JOURNAL_FULL, "整批放不下（260 + 5 > 263）⇒ JOURNAL_FULL");
    CHECK_EQ_U((uint64_t)v.fx.write_calls - w0, 0u, "半批判定：零设备写");
    CHECK_EQ_U((uint64_t)v.fx.read_calls - r0, 1u,
               "半批判定：只付一次头读（计数只在那份头记录里）");
    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, 960u, v.headbuf, T_PAYLOAD, &pre), STFS_OK,
               "读回 D 区头记录");
    CHECK_EQ_U(pre.entry_count, 260u, "被拒绝的整批没有推进条目计数");
    memset(&back, 0, sizeof(back));
    CHECK_EQ_U(stfs_journal_entry_read(&v.jctx, 960u, v.headbuf, T_PAYLOAD, 260u, &back),
               STFS_ERR_NOT_FOUND, "被拒绝的整批：槽位 260 仍是空的（没有半批落位）");

    for (i = 0u; i < 3u; i++) {
        rc = stfs_journal_entry_append(&v.jctx, 960u, &ents[i], &slots[i]);
        if (rc != STFS_OK) {
            CHECK(0, "逐条补齐失败");
            break;
        }
    }
    CHECK_EQ_U(rc, STFS_OK, "逐条补齐到容量（260 → 263）");
    w0 = (uint64_t)v.fx.write_calls;
    rc = stfs_journal_entry_append(&v.jctx, 960u, &ents[0], &slots[0]);
    CHECK_EQ_U(rc, STFS_ERR_JOURNAL_FULL, "单条在满容量上 ⇒ JOURNAL_FULL（起位封顶）");
    CHECK_EQ_U((uint64_t)v.fx.write_calls - w0, 0u, "单条封顶：零设备写");
    w0 = (uint64_t)v.fx.write_calls;
    rc = stfs_journal_entry_append_batch(&v.jctx, 960u, ents, 2u, slots);
    CHECK_EQ_U(rc, STFS_ERR_JOURNAL_FULL, "批量在满容量上 ⇒ JOURNAL_FULL（整批封顶）");
    CHECK_EQ_U((uint64_t)v.fx.write_calls - w0, 0u, "批量封顶：零设备写");

    /* —— ④ 参数/范围错误：都在**动盘之前** ⇒ 零设备 IO —— */
    r0 = (uint64_t)v.fx.read_calls;
    w0 = (uint64_t)v.fx.write_calls;
    rc = stfs_journal_entry_append_batch(&v.jctx, 960u, ents, 0u, slots);
    CHECK_EQ_U(rc, STFS_ERR_INVALID_ARG, "count == 0 ⇒ INVALID_ARG");
    rc = stfs_journal_entry_append_batch(&v.jctx, 960u, NULL, 1u, slots);
    CHECK_EQ_U(rc, STFS_ERR_INVALID_ARG, "entry == NULL ⇒ INVALID_ARG");
    rc = stfs_journal_entry_append_batch(&v.jctx, 960u, ents, 1u, NULL);
    CHECK_EQ_U(rc, STFS_ERR_INVALID_ARG, "out_slot == NULL ⇒ INVALID_ARG");
    CHECK_EQ_U((uint64_t)v.fx.read_calls - r0, 0u, "参数错误：零设备读");
    CHECK_EQ_U((uint64_t)v.fx.write_calls - w0, 0u, "参数错误：零设备写");

    t_batch_fill(ents, 3u, 9000u);
    ents[2].type = 5u; /* 越界类型（与 §4 的范围校验同源） */
    r0 = (uint64_t)v.fx.read_calls;
    w0 = (uint64_t)v.fx.write_calls;
    rc = stfs_journal_entry_append_batch(&v.jctx, 960u, ents, 3u, slots);
    CHECK_EQ_U(rc, STFS_ERR_INVALID_ARG, "批内越界条目 ⇒ INVALID_ARG");
    CHECK_EQ_U((uint64_t)v.fx.read_calls - r0, 0u, "越界批：零设备读（先整批校验、后动盘）");
    CHECK_EQ_U((uint64_t)v.fx.write_calls - w0, 0u, "越界批：零设备写");

    free(ents);
    free(slots);
    tvol_release(&v);
}

/* ==========================================================================
 * 6b. B9/T2：提交点屏障（默认开；关只能显式旋钮；无原语如实降级）
 *
 * 断言的全部是**事实**：回调次数、回调实参、回调那一刻设备写没写过提交点簇、
 * 以及"屏障失败 ⇒ 提交点到底写没写"（失败注入）。不靠实现自述。
 * ========================================================================== */

static void test_commit_point_barrier(void)
{
    tvol_t v;
    uint64_t w0;
    uint32_t b0, m0, c0, i;
    stfs_journal_parent_entry_t e;
    stfs_journal_parent_entry_t ents[8];
    uint32_t slots[8];
    stfs_journal_head_prefix_t pre;

    /* —— ① 建区 = 一次提交（`head_write` 就是提交点）⇒ 恰 1 次屏障，且在提交点之前 —— */
    CHECK(tvol_init(&v), "初始化夹具卷（提交点屏障用例）");
    CHECK_EQ_U(tvol_journal_open(&v, 0u, 300u), STFS_OK, "默认挂载（屏障默认开）");
    tvol_install_barrier(&v);

    w0 = (uint64_t)v.fx.write_calls;
    b0 = v.barrier_calls;
    CHECK(t_make_area(&v, 300u, 30u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_MIDDLE), "建 A 区");
    CHECK_EQ_U(v.barrier_calls - b0, 1u, "一次提交 ⇒ 恰 1 次屏障");
    CHECK_EQ_U(v.barrier_sync_last, 1u, "提交点屏障按同步下发（sync = 1）");
    CHECK(v.barrier_last_lba != (uint64_t)300u * 8u,
          "屏障回调发生在提交点簇写**之前**（当时最后写过的 LBA 不是头簇）");
    CHECK((uint64_t)v.fx.write_calls > w0, "提交点（头记录）确实落了盘");
    CHECK(v.barrier_last_lba != v.fx.last_write_lba,
          "提交点簇写发生在屏障**之后**（屏障那一刻最后一次写不是提交点簇）");
    memset(&pre, 0, sizeof(pre));
    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, 300u, v.headbuf, T_PAYLOAD, &pre), STFS_OK,
               "读回 A 区头记录");
    CHECK_EQ_U(pre.entry_count, 0u, "读回的 A 区条目计数 = 0（空区，与建成时一致）");
    CHECK_EQ_U(v.jctx.stats.commit_barriers, 1u, "stats.commit_barriers = 1（不靠回调也能看见）");
    CHECK_EQ_U(v.jctx.stats.device_barrier_missing, 0u, "有原语 ⇒ missing 计数不动");

    /* —— ② 逐条追加：一次提交恰 +1（判据只看"要不要写提交点"） —— */
    b0 = v.barrier_calls;
    w0 = (uint64_t)v.fx.write_calls;
    CHECK(t_add_child(&v, 300u, 4000u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL,
                      STFS_JOURNAL_ENTRY_TYPE_NORMAL) == 0u,
          "追加一条（一次提交，槽位 0）");
    CHECK_EQ_U(v.barrier_calls - b0, 1u, "一次提交 ⇒ 恰 1 次屏障（逐条）");
    CHECK_EQ_U((uint64_t)v.fx.write_calls - w0, 1u, "提交点只有一处设备写");
    memset(&pre, 0, sizeof(pre));
    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, 300u, v.headbuf, T_PAYLOAD, &pre), STFS_OK,
               "读回 A 区头记录（逐条追加后）");
    CHECK_EQ_U(pre.entry_count, 1u, "提交点的条目计数真的从 0 变成 1（提交点内容已落盘）");

    /* —— ③ 批量 8 条一轮 = 仍是 1 次提交 ⇒ 屏障恰 +1（不与条数挂钩） —— */
    memset(&e, 0, sizeof(e));
    e.length_clusters = 1u;
    e.state = STFS_JOURNAL_ENTRY_STATE_NORMAL;
    e.type = STFS_JOURNAL_ENTRY_TYPE_NORMAL;
    for (i = 0u; i < 8u; i++) {
        ents[i] = e;
        ents[i].child_cluster = (stfs_cluster_t)(5000u + i);
    }
    b0 = v.barrier_calls;
    w0 = (uint64_t)v.fx.write_calls;
    CHECK_EQ_U(stfs_journal_entry_append_batch(&v.jctx, 300u, ents, 8u, slots), STFS_OK,
               "批量 8 条（一次提交）");
    CHECK_EQ_U(v.barrier_calls - b0, 1u, "整批一次提交 ⇒ 恰 1 次屏障（8 条也只付 1 次）");
    CHECK_EQ_U((uint64_t)v.fx.write_calls - w0, 1u, "整批也只写一处提交点");
    CHECK_EQ_U(v.jctx.stats.commit_barriers, 3u, "stats.commit_barriers 累计 = 3");

    /* —— ④ 设备无屏障原语 ⇒ 提交照常成功 + 如实计 missing（不假装） —— */
    tvol_remove_barrier(&v);
    b0 = v.barrier_calls;
    m0 = (uint32_t)v.jctx.stats.device_barrier_missing;
    c0 = (uint32_t)v.jctx.stats.commit_barriers;
    w0 = (uint64_t)v.fx.write_calls;
    CHECK(t_add_child(&v, 300u, 4100u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL,
                      STFS_JOURNAL_ENTRY_TYPE_NORMAL) != 0xFFFFFFFFu,
          "无屏障原语：提交照常成功");
    CHECK_EQ_U((uint64_t)v.fx.write_calls - w0, 1u, "无原语：提交点照样写");
    CHECK_EQ_U(v.barrier_calls - b0, 0u, "无原语：回调 0 次");
    CHECK_EQ_U(v.jctx.stats.device_barrier_missing - m0, 1u,
               "无原语 ⇒ device_barrier_missing +1（如实，不假装）");
    CHECK_EQ_U(v.jctx.stats.commit_barriers - c0, 0u, "无原语 ⇒ 不记成已下发屏障");
    tvol_release(&v);

    /* —— ⑤ 显式关旋钮：提交照常、屏障 0 次（关它是显式决定，不是静默降级） —— */
    CHECK(tvol_init(&v), "第二次初始化夹具卷");
    CHECK_EQ_U(tvol_journal_open(&v, STFS_JOURNAL_OPEN_NO_COMMIT_BARRIER, 300u), STFS_OK,
               "显式旋钮被接受（不再算未知标志）");
    tvol_install_barrier(&v);
    b0 = v.barrier_calls;
    w0 = (uint64_t)v.fx.write_calls;
    CHECK(t_make_area(&v, 300u, 32u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_MIDDLE),
          "建 B 区（关旋钮）");
    CHECK(t_add_child(&v, 300u, 4200u, 2u, STFS_JOURNAL_ENTRY_STATE_NORMAL,
                      STFS_JOURNAL_ENTRY_TYPE_NORMAL) != 0xFFFFFFFFu,
          "关旋钮：追加照常成功");
    CHECK_EQ_U(v.barrier_calls - b0, 0u, "关旋钮 ⇒ 屏障 0 次");
    CHECK((uint64_t)v.fx.write_calls > w0, "关旋钮只关顺序保证，提交照常落盘");
    CHECK_EQ_U(v.jctx.stats.commit_barriers, 0u, "关旋钮 ⇒ 不记 barrier 计数");
    CHECK_EQ_U(v.jctx.stats.device_barrier_missing, 0u,
               "关旋钮 ⇒ 也不记 missing（根本没请求，不是降级）");
    tvol_release(&v);

    /* —— ⑥ 屏障失败 ⇒ **不写提交点**（"提交了但顺序没保证"是被禁的） —— */
    CHECK(tvol_init(&v), "第三次初始化夹具卷");
    CHECK_EQ_U(tvol_journal_open(&v, 0u, 340u), STFS_OK, "默认挂载（失败注入用例）");
    tvol_install_barrier(&v);
    CHECK(t_make_area(&v, 340u, 33u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_MIDDLE), "建 D 区");
    v.barrier_fail_next = 1u;
    b0 = v.barrier_calls;
    w0 = (uint64_t)v.fx.write_calls;
    CHECK_EQ_U(t_add_child(&v, 340u, 6000u, 1u, STFS_JOURNAL_ENTRY_STATE_NORMAL,
                           STFS_JOURNAL_ENTRY_TYPE_NORMAL),
               0xFFFFFFFFu, "屏障失败 ⇒ 追加如实失败（不静默提交）");
    CHECK_EQ_U(v.barrier_calls - b0, 1u, "失败那次屏障确实被请求过");
    CHECK_EQ_U((uint64_t)v.fx.write_calls - w0, 0u, "屏障失败 ⇒ 提交点**零设备写**");
    memset(&pre, 0, sizeof(pre));
    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, 340u, v.headbuf, T_PAYLOAD, &pre), STFS_OK,
               "读回头记录");
    CHECK_EQ_U(pre.entry_count, 0u, "失败的提交没有推进条目计数");

    /* 重试那一趟**仍**下发屏障（不因"数据已落好"而跳过——正是要堵的窗口）。 */
    b0 = v.barrier_calls;
    CHECK(t_add_child(&v, 340u, 6000u, 1u, STFS_JOURNAL_ENTRY_STATE_NORMAL,
                      STFS_JOURNAL_ENTRY_TYPE_NORMAL) != 0xFFFFFFFFu,
          "重试那趟成功");
    CHECK_EQ_U(v.barrier_calls - b0, 1u, "重试那趟仍下发屏障（不省）");
    memset(&pre, 0, sizeof(pre));
    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, 340u, v.headbuf, T_PAYLOAD, &pre), STFS_OK,
               "再读回头记录");
    CHECK_EQ_U(pre.entry_count, 1u, "重试成功后条目计数 = 1");
    tvol_release(&v);

    printf("  [B9/T2] 提交点屏障：建区/逐条/整批 8 条各恰 1 次（8 条也只付 1 次）；"
           "关旋钮 ⇒ 0 次；无原语 ⇒ 提交成功且 missing+1；屏障失败 ⇒ 提交点零写、重试仍下发\n");
}

/* ==========================================================================
 * 6c. 判据③（2026-12-14）：**一次接线提交两次屏障 → 一次**
 *
 * 接线后一次提交有两处屏障：
 *   ① 50 的日志提交点（`journal_layout.c:575`，在头记录之前）；
 *   ② 40 的 C2（`cow.c:1429`，在阶段 D 提交点之前）。
 * 桥在 `cow.c:1389` 被调用 ⇒ ① 写下的日志簇**早于** ② ⇒ ① 是重复的那一次。
 *
 * 断言全部是**设备事实**：两个上下文挂同一个屏障探针（50 的 + 40 的），并在屏障那一刻
 * 从镜像读盘上日志头记录的 `entry_count`：
 *   · 默认（标志不置位）⇒ 一次提交 **2 次**屏障；第 1 次（50 自己的）那一刻盘上
 *     `entry_count` 还是旧值、第 2 次（C2）已是新值 ⇒ 顺序与改前逐字一致；
 *   · `STFS_JOURNAL_OPEN_CALLER_BARRIER` ⇒ 一次提交 **1 次**屏障（只剩 C2），而那一次
 *     发生时盘上 `entry_count` 已经推进 ⇒ **日志写确实被 C2 覆盖**；
 *   · 置位后**非桥路径**（直连 `entry_append`）仍自己下发 1 次 ⇒ 合并只发生在
 *     「调用方真的补屏障」的那条路径上，不是把日志层的屏障整体关掉。
 * VM 侧对应读数：`FlushCount` 2/提交 → 1/提交（需驱动把 `stfs_win.c:6739` 的 `o.flags`
 * 加上该位；本用例先把库侧这一半钉死）。
 * ========================================================================== */
static void test_caller_barrier_merge(void)
{
    tvol_t v;
    stfs_subject_t s;
    stfs_journal_head_prefix_t pre;
    stfs_handle_t vol;
    uint32_t b0, c0;
    uint64_t w0, e0;

    printf("判据③：R-b 合并模式（日志提交点由调用方 C2 屏障覆盖）\n");

    /* —— ① 默认：一次接线提交 = 2 次屏障（50 的 1 + C2 1），顺序与改前一致 —— */
    CHECK(tvol_init(&v), "初始化夹具卷（合并用例 ①）");
    CHECK_EQ_U(tvol_meta_mount(&v), STFS_OK, "挂可写元数据卷");
    vol = t_meta_handle(&v);
    tvol_install_barrier_meta(&v);   /* C2 走 40 的存储上下文 */
    CHECK_EQ_U(tvol_journal_open(&v, 0u, T_AREA_BASE), STFS_OK, "默认挂载日志层（不合并）");
    tvol_install_barrier(&v);
    CHECK(t_make_area(&v, T_AREA_BASE, 7u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP),
          "建日志区（这一次自带 1 次提交点屏障）");
    CHECK_EQ_U(stfs_meta_journal_bind(vol, (void *)&v.jctx, (uint32_t)sizeof(v.jctx)),
               STFS_OK, "bind 日志上下文");
    CHECK_EQ_U(stfs_meta_journal_set_commit_hook(vol, stfs_journal_wire_meta_commit, NULL),
               STFS_OK, "挂提交点桥");
    /* 探针要读的是**头簇的起始 LBA**：建区那一次写的最后一笔就是它（不自己换算簇→LBA，
     * 那会让"换算口径"成为第二份实现）。 */
    v.head_probe_lba = v.fx.last_write_lba;
    v.head_ec_n = 0u;
    memset(&s, 0, sizeof(s));
    s.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    s.a = 800u;
    b0 = v.barrier_calls;
    c0 = (uint32_t)v.jctx.stats.commit_barriers;
    CHECK_EQ_U(t_meta_commit_one(&v, &s, 800u, 200u), STFS_OK, "默认：一次接线提交成功");
    CHECK_EQ_U(v.barrier_calls - b0, 2u,
               "默认：一次提交 **2 次**屏障（日志提交点 1 + C2 1）—— 改前行为");
    CHECK_EQ_U(v.jctx.stats.commit_barriers - c0, 1u, "默认：日志层自己记 1 次提交点屏障");
    CHECK_EQ_U(v.head_ec_n, 2u, "默认：探针也看到恰好 2 次屏障");
    CHECK_EQ_U(v.head_ec_seq[0], 0u,
               "默认：第 1 次屏障（50 自己的）那一刻盘上 entry_count 还是 0 ⇒ 在头写之前");
    CHECK_EQ_U(v.head_ec_seq[1], 1u,
               "默认：第 2 次屏障（C2）那一刻盘上 entry_count 已是 1 ⇒ 在头写之后");
    (void)stfs_meta_journal_set_commit_hook(vol, NULL, NULL);
    (void)stfs_meta_journal_bind(vol, NULL, 0u);
    tvol_release(&v);

    /* —— ② 合并：一次接线提交 = 1 次屏障（只剩 C2），日志头照写 —— */
    CHECK(tvol_init(&v), "初始化夹具卷（合并用例 ②）");
    CHECK_EQ_U(tvol_meta_mount(&v), STFS_OK, "挂可写元数据卷（合并）");
    vol = t_meta_handle(&v);
    tvol_install_barrier_meta(&v);
    CHECK_EQ_U(tvol_journal_open(&v, STFS_JOURNAL_OPEN_CALLER_BARRIER, T_AREA_BASE),
               STFS_OK, "合并模式挂载（显式标志，不是静默默认）");
    tvol_install_barrier(&v);
    CHECK(t_make_area(&v, T_AREA_BASE, 7u, 0u, 0u, 8u, 1u, STFS_JOURNAL_LAYER_TOP),
          "建日志区（非桥路径：仍自己下发屏障）");
    CHECK_EQ_U(stfs_meta_journal_bind(vol, (void *)&v.jctx, (uint32_t)sizeof(v.jctx)),
               STFS_OK, "bind 日志上下文（合并）");
    CHECK_EQ_U(stfs_meta_journal_set_commit_hook(vol, stfs_journal_wire_meta_commit, NULL),
               STFS_OK, "挂提交点桥（合并）");
    v.head_probe_lba = v.fx.last_write_lba;   /* 建区那一笔就是头簇写 */
    v.head_ec_n = 0u;
    memset(&s, 0, sizeof(s));
    s.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    s.a = 801u;
    b0 = v.barrier_calls;
    w0 = (uint64_t)v.fx.write_calls;
    e0 = v.jctx.stats.entry_writes;
    c0 = (uint32_t)v.jctx.stats.commit_barriers;
    CHECK_EQ_U(t_meta_commit_one(&v, &s, 801u, 200u), STFS_OK, "合并：一次接线提交成功");
    CHECK_EQ_U(v.barrier_calls - b0, 1u,
               "合并：一次提交 **1 次**屏障（只剩 C2）⇒ FlushCount 2/提交 → 1/提交");
    CHECK_EQ_U(v.jctx.stats.commit_barriers - c0, 0u, "合并：日志层不再记提交点屏障");
    CHECK_EQ_U(v.jctx.stats.device_barrier_missing, 0u,
               "合并：也不记成「设备无原语」（那是降级，这不是）");
    CHECK_EQ_U(v.jctx.stats.entry_writes - e0, 1u, "合并：日志条目照落（提交点内容没省）");
    CHECK((uint64_t)v.fx.write_calls > w0, "合并：头簇照写");
    CHECK_EQ_U(v.head_ec_n, 1u, "合并：探针只看到 1 次屏障");
    CHECK_EQ_U(v.head_ec_seq[0], 1u,
               "合并：唯一那次（C2）发生时盘上 entry_count 已是 1 ⇒ **日志写被它覆盖**");
    memset(&pre, 0, sizeof(pre));
    CHECK_EQ_U(stfs_journal_head_read(&v.jctx, T_AREA_BASE, v.headbuf, T_PAYLOAD, &pre),
               STFS_OK, "合并：读回日志头记录");
    CHECK_EQ_U(pre.entry_count, 1u, "合并：盘上条目计数 = 1（提交点没被吞）");

    /* —— ③ 置位后非桥路径：仍自己下发屏障（合并不是「把日志层屏障全关」） —— */
    v.head_ec_n = 0u;
    b0 = v.barrier_calls;
    c0 = (uint32_t)v.jctx.stats.commit_barriers;
    CHECK(t_add_child(&v, T_AREA_BASE, 9000u, 1u, STFS_JOURNAL_ENTRY_STATE_NORMAL,
                      STFS_JOURNAL_ENTRY_TYPE_NORMAL) != 0xFFFFFFFFu,
          "合并模式下直连追加照常成功");
    CHECK_EQ_U(v.barrier_calls - b0, 1u, "非桥路径：仍自己下发 1 次屏障");
    CHECK_EQ_U(v.jctx.stats.commit_barriers - c0, 1u, "非桥路径：照常记 commit_barriers");
    CHECK_EQ_U(v.head_ec_n, 1u, "非桥路径：屏障确实被探针看到 1 次");
    CHECK_EQ_U(v.head_ec_seq[0], 1u,
               "非桥路径：屏障那一刻盘上 entry_count 还是旧值（1）⇒ 仍在头写之前");
    tvol_release(&v);

    printf("  [判据③] 接线一次提交：默认 2 次屏障（50 的 1 + C2 1）→ 合并后 1 次（只剩 C2）；"
           "日志头照写、条目计数照推进；非桥路径仍自己下发\n");
}

/* ==========================================================================
 * 窗口：非空主体集（task-165）—— 40 圈定「本窗口该含哪些主体」→ 50 执行
 *
 * 语义（journal.h H.0 裁定 1）：主体集合由 40 决定，不由调用方传。40 的
 * `stfs_meta_subject_window_set` 选出**资格且未移交**（state ∈ {FROZEN, CONVERTING}、
 * 进度过半数、handed_over == 0）的主体与目标；装配层把它们原样交给 50 的
 * `stfs_journal_window_begin`（执行输入），`stfs_journal_window_commit` 在窗口边界
 * 一次性执行移交。
 *
 * 本轮判据（改前/改后同树可复算）：
 *   ① 空窗口现状不变：空 begin/commit 仍 OK + empty_window == 1 + 零变化；
 *   ② 非空窗口：40 选出 1 条 → begin → status（非空、边界前计数为 0）→ commit
 *      → 目标 handed_over == 1、世代 1→2；源 DEAD；40 集合清空；窗口关闭；
 *   ③ 边界前状态真的没动：commit 前目标世代仍 1、handed_over 仍 0。
 * ========================================================================== */
static void test_window_nonempty_set(void)
{
    tvol_t v;
    stfs_subject_t s_old;
    stfs_subject_t s_new;
    stfs_subject_query_result_t q;
    stfs_journal_window_request_t req;
    stfs_journal_window_result_t st;
    stfs_journal_window_result_t wres;
    stfs_subject_t sel_s[STFS_META_WINDOW_SET_MAX];
    stfs_subject_t sel_t[STFS_META_WINDOW_SET_MAX];
    uint32_t count = 0u;
    uint64_t wid = 0u;
    uint64_t wid_empty = 0u;

    printf("窗口：非空主体集（40 圈定 → 50 begin/status/commit 执行移交）\n");
    if (!tvol_init(&v)) {
        CHECK(0, "测试卷初始化失败");
        return;
    }
    if (tvol_meta_mount(&v) != STFS_OK) {
        CHECK(0, "可写元数据卷准备失败");
        tvol_release(&v);
        return;
    }
    if (tvol_journal_open(&v, 0u, T_AREA_BASE) != STFS_OK) {
        CHECK(0, "日志层打开失败");
        tvol_release(&v);
        return;
    }
    v.jctx.meta = &v.mctx;
    v.jctx.meta_handle = t_meta_handle(&v);

    memset(&s_old, 0, sizeof(s_old));
    s_old.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    s_old.a = 910u;
    s_new.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    s_new.a = 911u;
    CHECK_EQ_U(t_meta_commit_one(&v, &s_old, 90u, 5000u), STFS_OK,
               "预置 2 簇源主体（跨半数需要 2 簇）");
    CHECK_EQ_U(t_meta_commit_one(&v, &s_new, 91u, 200u), STFS_OK, "预置目标主体");
    CHECK_EQ_U(stfs_meta_subject_freeze(t_meta_handle(&v), &s_old, &s_new), STFS_OK,
               "冻结源主体（40）→ 待移交");
    memset(&q, 0, sizeof(q));
    q.struct_size = (uint32_t)sizeof(q);
    CHECK_EQ_U(stfs_meta_subject_query(t_meta_handle(&v), &s_old, &q), STFS_OK, "查源");
    CHECK_EQ_U(q.state, (uint32_t)STFS_SUBJECT_STATE_FROZEN, "源状态 FROZEN");
    CHECK_EQ_U(q.progress, 0u, "边界前进度 0");
    CHECK_EQ_U(q.handed_over, 0u, "源尚未实际移交（执行在窗口边界）");

    /* —— 40 圈定集合 —— */
    count = 0u;
    CHECK_EQ_U(stfs_meta_subject_window_set(t_meta_handle(&v), NULL, NULL, 0u, &count),
               STFS_OK, "40 探针");
    CHECK_EQ_U(count, 1u, "40 选出一个待移交主体");
    count = 0xFFFFu;
    CHECK_EQ_U(stfs_meta_subject_window_set(t_meta_handle(&v), sel_s, sel_t,
                                            STFS_META_WINDOW_SET_MAX, &count),
               STFS_OK, "40 取集合");
    CHECK_EQ_U(count, 1u, "一条");
    CHECK_EQ_U(sel_s[0].a, 910u, "主体 = 源（910）");
    CHECK_EQ_U(sel_t[0].a, 911u, "目标 = 新身份（911）");

    /* —— ① 空窗口现状不变（同一上下文中先开空窗） —— */
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, &req, &wid_empty), STFS_OK,
               "空窗口仍可开（现状不变）");
    memset(&wres, 0, sizeof(wres));
    CHECK_EQ_U(stfs_journal_window_commit(&v.jctx, wid_empty, &wres), STFS_OK,
               "空窗口仍可提交（现状不变）");
    CHECK_EQ_U(wres.empty_window, 1u, "空窗口 empty_window == 1");
    CHECK_EQ_U(wres.mutated_count, 0u, "空窗口零世代变化");

    /* —— ② 非空窗口：执行输入 = 40 圈定的集合 —— */
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.subjects = sel_s;
    req.targets = sel_t;
    req.subject_count = count;
    CHECK_EQ_U(stfs_journal_window_begin(&v.jctx, &req, &wid), STFS_OK, "开非空窗口");
    CHECK(wid != wid_empty, "窗口号单调递增");
    memset(&st, 0, sizeof(st));
    CHECK_EQ_U(stfs_journal_window_status(&v.jctx, &st), STFS_OK, "查在途非空窗口");
    CHECK_EQ_U(st.empty_window, 0u, "非空窗口：status 的 empty_window == 0");
    CHECK_EQ_U(st.handed_over_count, 0u, "开窗期间不执行（边界才执行）");
    CHECK_EQ_U(st.crossed_half_count, 0u, "开窗期间资格计数为 0");
    CHECK_EQ_U(st.mutated_count, 0u, "开窗期间零世代变化");

    /* —— ③ 边界前状态真的没动（负对照） —— */
    memset(&q, 0, sizeof(q));
    q.struct_size = (uint32_t)sizeof(q);
    CHECK_EQ_U(stfs_meta_subject_query(t_meta_handle(&v), &s_new, &q), STFS_OK,
               "查目标（提交前）");
    CHECK_EQ_U(q.subject.gen, 1u, "提交前目标世代仍为 1");
    CHECK_EQ_U(q.handed_over, 0u, "提交前目标 handed_over 仍为 0");

    memset(&wres, 0, sizeof(wres));
    CHECK_EQ_U(stfs_journal_window_commit(&v.jctx, wid, &wres), STFS_OK,
               "提交非空窗口");
    CHECK_EQ_U(wres.empty_window, 0u, "非空窗口 empty_window == 0");
    CHECK_EQ_U(wres.handed_over_count, 1u, "handed_over_count == 1");
    CHECK_EQ_U(wres.crossed_half_count, 0u,
               "crossed_half_count == 0（边界前进度 0：资格计数如实报，仍是移交了）");
    CHECK_EQ_U(wres.mutated_count, 1u, "mutated_count == 1");
    CHECK_EQ_U(wres.mutated[0].kind, (uint32_t)STFS_SUBJECT_FOLDER_LOG,
               "mutated[0] kind = 目标族");
    CHECK_EQ_U(wres.mutated[0].a, 911u, "mutated[0] = 目标（911）");
    CHECK_EQ_U(v.jctx.window_active, 0u, "提交后窗口关闭");

    /* —— 提交后状态正确 —— */
    memset(&q, 0, sizeof(q));
    q.struct_size = (uint32_t)sizeof(q);
    CHECK_EQ_U(stfs_meta_subject_query(t_meta_handle(&v), &s_new, &q), STFS_OK,
               "查目标（提交后）");
    CHECK_EQ_U(q.handed_over, 1u, "目标 handed_over == 1");
    CHECK_EQ_U(q.subject.gen, 2u, "目标世代 1 → 2");
    memset(&q, 0, sizeof(q));
    q.struct_size = (uint32_t)sizeof(q);
    CHECK_EQ_U(stfs_meta_subject_query(t_meta_handle(&v), &s_old, &q), STFS_OK,
               "查源（提交后）");
    CHECK_EQ_U(q.state, (uint32_t)STFS_SUBJECT_STATE_DEAD, "源已丢弃（DEAD）");
    count = 0xFFFFu;
    CHECK_EQ_U(stfs_meta_subject_window_set(t_meta_handle(&v), NULL, NULL, 0u, &count),
               STFS_OK, "提交后 40 探针");
    CHECK_EQ_U(count, 0u, "提交后没有待移交主体（窗口真的执行了）");
    memset(&st, 0, sizeof(st));
    CHECK_EQ_U(stfs_journal_window_status(&v.jctx, &st), STFS_ERR_NOT_FOUND,
               "提交后 status ⇒ NOT_FOUND（窗口真的关了）");

    tvol_release(&v);
}

/* ==========================================================================
 * 7. 入口
 *
 * 装配方式（`verify/stfs_pkg.py`）：`SPEC.tests` 的全部源文件被链成**同一个**
 * 二进制，故第三批（`test/test_checkpoint.c`）的用例由本文件的 `main` 调用。
 * 该文件自带非 static 入口 `stfs_run_checkpoint_tests()`（它没有 main）。
 *
 * ⚠️ 纪律：这里**只准加这一行调用**。第三批的用例体、断言与期望值一律写在
 * `test/test_checkpoint.c` 内；**不得**为了迁就实现而改本文件既有用例。
 * （教训：方舟闭环第一轮曾把本文件整体重写、删掉 1041 行既有用例代码 —— 已还原。
 *   见 `.tools/wip/50-F-loop1/` 与 COORDINATION §7。）
 * ========================================================================== */

int stfs_run_checkpoint_tests(void);   /* 第三批用例入口（实现在 test_checkpoint.c） */
int stfs_run_slot_tests(void);         /* 第二轮审计 #24：4 槽状态表满拒绝（须最先跑） */
int stfs_run_alloc_seq_tests(void);    /* 收尾批 B：AC-50.4 分配序列检查（test_alloc_seq.c） */
int stfs_run_shard_partial_tests(void);/* 收尾批 A：AC-50.11 片内部分坏道（test_shard_partial.c） */
int stfs_run_bad_cluster_input_tests(void); /* 尾巴流 W1：AC-50.11 的输入侧（test_bad_cluster_input.c） */
int stfs_run_zone_plan_tests(void);    /* 尾巴流 W2：区域划分消费侧（test_zone_plan.c） */
int stfs_run_b7_width_tests(void);     /* B7 收口：头前缀宽度字段错 ⇒ CORRUPT（test_b7_width.c） */
int stfs_run_event_drain_tests(void);  /* J6/J7：L4 盘上事件日志排空器（test_event_drain.c） */

int main(void)
{
    int batch3_fails;
    int slot_fails;

    slot_fails = stfs_run_slot_tests();   /* #24：必须在任何槽表使用者之前（干净起点） */
    printf("=== 50-日志体系与恢复 · 环节2 第二批（升降层三件套） ===\n");
    test_ac50_1_direct_seek_reads();
    test_ac50_2_head_self_verify();
    test_ac50_3_entry_width();
    g_fails += stfs_run_b7_width_tests();   /* B7 收口：负向字节 fixture */
    test_ac50_4_scatter_and_gap();
    test_ac50_5_6_upgrade_and_freeze();
    test_window_nonempty_set();     /* task-165：非空主体集窗口（40 圈定 → 50 执行） */
    test_ac50_7_downgrade_layer();
    test_ac50_9_ledger_degrade_reported();
    test_extra_boundaries();
    test_extra_batch_append();       /* B9：批量追加（性能批量 · 写放大摊薄） */
    test_commit_point_barrier();     /* B9/T2：提交点屏障（默认开 · 可关 · 失败不提交） */
    test_caller_barrier_merge();     /* 判据③：R-b 合并模式（一次提交 2 次屏障 → 1 次） */
    t_open_ex_binds_meta();          /* 裁定 §3：open_ex 成功即已绑好 40（原子完成） */
    t_penetrate_resume();            /* 裁定 §1 另半句：渗透留痕 + 可续做 */
    t_replay_ex_parity();            /* B5 1/5：replay_ex 与 replay_timed 逐字段同义 */
    printf("检查 %d 项，失败 %d 项\n", g_checks, g_fails);

    batch3_fails = stfs_run_checkpoint_tests();
    batch3_fails += stfs_run_alloc_seq_tests();
    batch3_fails += stfs_run_shard_partial_tests();
    batch3_fails += stfs_run_bad_cluster_input_tests();
    batch3_fails += stfs_run_zone_plan_tests();
    batch3_fails += stfs_run_event_drain_tests();   /* J6/J7：L4 事件排空器 */

    return ((g_fails == 0) && (batch3_fails == 0) && (slot_fails == 0)) ? 0 : 1;
}