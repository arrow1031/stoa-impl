/*
 * api_write_probe.c — 「**公开 API 装配的卷 ⇒ 真的能写**」端到端取证探针（宿主工具，非交付面）
 * ============================================================================
 * 归属：`stoa-impl/tools/`（共享工程工具；**不是**任何开发包的交付面）。
 *
 * 补的是哪一个缺口（为什么必须独立取证，而不是看一遍代码就算数）：
 *   `fs-api-design/stfs.h` 的 `stfs_volume_open_options_t` 过去**没有**任何位置能收下宿主的
 *   簇分配回调 —— 于是"用公开 API 装配起来的卷"只能读、永远不能写：包 40 的
 *   `stfs_meta_alloc_clusters()` 见到 `ctx->host.alloc_clusters == NULL` 一律
 *   `STFS_ERR_NOT_SUPPORTED`（`cow.c:350`，注释原话"没有回调就不发明分配器"）。
 *   缺口由一次 MINOR 追加修好：`stfs_host_alloc_fns_t host_alloc`（ABI 1.6）+
 *   装配层的 `stfs_ea_host_alloc_install()`（把适配器装在调用方上下文的**尾部**，
 *   并把 `host.cookie` 换成为该适配器 —— 故调用方**不得**预置 `host.*` 的任何一格）。
 *
 * 本探针证明什么（**可证伪**，不是"看起来像"）：
 *   ① **正例**：走唯一公开入口 `stfs_query_interface(1,6,&api)` 拿表 → 用真镜像文件承载
 *      （`stfs_sp_user_open`；**绝不用不存在的设备名**，那条路已知会崩，见下"已知坑"）→
 *      `api->volume_open(opts{ctx_storage=调用方内存, ctx_size, host_alloc=全通道})`：
 *        · 必须 `STFS_OK`（只读预挂载 → 算水印 → 重建包 70 分配器 → 关卷 → 清只读标志 → 读写挂载）；
 *        · `mctx->host.alloc_clusters` 必须**从 NULL 变成适配器**（这是修复的"齿"：没有这一条，
 *          修复前的实现也会因为"只读挂载同样合法"而假绿）；
 *        · `api->dir_create(root, "probe_dir", …)` 必须 `STFS_OK`（**真写**）；
 *        · `api->dir_enum` 必须把 `probe_dir` **读回来**（可见 ⇒ 真的落到了元数据面）；
 *        · 包 70 的 `diag.reserved_total` 必须 > 0（宿主通道**真的被用过**，不是只装了没人叫）。
 *   ② **反例（负控）**：同一条路，但 `host_alloc = NULL`：挂载**允许**成功（"只读挂载合法"
 *      是 API 明文语义），但 `dir_create` **必须诚实失败**（`NOT_SUPPORTED` / `INVALID_ARG` /
 *      `READ_ONLY`），**绝不允许 `STFS_OK`** —— 写成 `STFS_OK` 即判红（那意味着"没有回调
 *      也能写"，修复无效或有旁路），且失败后 `probe_neg` **不得可见**（不留半成品对象）。
 *   ③ 退出码 = 失败检查数（0 = 全绿）；**不装 SEH / signal 处理器** —— 崩溃就让它崩，
 *      崩溃本身就是红灯，绝不能被静默吞掉换成"看起来通过"。
 *
 * 负控为什么放在正例**之后**、且必须把上下文**清零重绑**：
 *   · 顺序：正例的读写挂载带 `STFS_META_OPEN_INIT_TABLES`，会**建表**（要分配簇）。
 *     若负控先跑，空卷上建表必然 `NOT_SUPPORTED` ⇒ 连挂载都过不去，就测不到
 *     "挂载成功、写失败"这一半。故先正例把表建出来，负控再挂。
 *   · 清零：`stfs_ea_host_alloc_install(fns == NULL)` 是**早退**（"不给通道 ⇒ 只读挂载合法，
 *     且不改存储"）。不重新 `memset` 就会把上一轮的适配器留在 `mctx->host.*` 里 ⇒
 *     负控变成**假负控**。故每次挂载前都把上下文缓冲整块清零重绑（`pw_env_bind()`）。
 *
 * 已知坑（本探针如实规避，不改实现、不加开关）：
 *   · `opts->device` 只是**标签**：`grep` 全仓可证没有任何实现读它；真实承载句柄必须由宿主
 *     绑进 `mctx.storage.safe.device`（本探针 = 包 20 给的镜像设备句柄）。用不存在的设备名
 *     开卷已知会崩，故一律用**真镜像路径**。
 *   · `host_alloc` 通道（1.6 的公开结构）**只有** alloc / free / now_ns —— 没有
 *     `query_states` / `space_used`。包 40 对这两条通道的每一处用法都是 **NULL 容忍**
 *     （`cow.c:326/483`、`ledger.c:1358/1972`、`file.c:270`："问不到就不复用、不猜"），
 *     故只给三条也能写通；本探针把这一事实**打印出来**（不假装它是完整的五件套）。
 *   · 介质必须**逐块物化零**，不能只 `truncate`：NTFS 上 lazy 文件的 valid-data-length = 0，
 *     首次远偏移写要宿主补零，会超过包 20 的 `STFS_SAFEPATH_IO_TIMEOUT_MS = 100 ms`
 *     硬超时 ⇒ 半格式化卷（实测 4/4 复现；物化 2/2 一次成功）。
 *
 * 用法：api_write_probe                            # 默认镜像 F:\Workspace\vm\api_write_probe.img
 *       api_write_probe --image <path>             # 指定镜像（不存在则物化创建）
 *       api_write_probe --sectors N --cluster N    # 默认 262144 扇区（128 MiB）/ 簇 4096 B
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "stfs.h"             /* 公开 API（ABI 1.6）；唯一入口 stfs_query_interface */
#include "d0_format.h"        /* D0：卷结构产出（工具侧入口 d0_format_volume） */
#include "safepath.h"         /* 20：用户态设备打开 + safepath 表 */
#include "storage.h"          /* 30：几何默认推导 + 逐簇坏道判据 + 只读标志 */
#include "meta.h"             /* 40：挂载 / 句柄槽 / 暂存区尺寸 */
#include "stfs_block_alloc.h" /* 70：**有状态空闲空间分配器**（空闲权威） */
#include "stfs_fixture.h"     /* stfs_fx_guid_to_bytes()：GUID 显示序转换的唯一实现点 */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ==========================================================================
 * §0 常量与检查装置
 * ========================================================================== */

#define PW_SECTOR            512u
#define PW_BMP_SLOTS         8u
#define PW_SLOT_CAP          64u
#define PW_ALLOC_CTX_WORDS   64u   /* 包 70 不透明上下文（8 字节对齐；不足即如实失败） */
#define PW_ENUM_MAX          16u
#define PW_ENUM_PAGES        64u   /* 本探针自己的防死循环护栏（一页最多一个块） */
/* R1 删除回收取证：写入量取 64 KiB = 16 个 4 KiB 簇（够大到能让 used 的变化远超元数据噪声） */
#define PW_RECLAIM_BYTES     65536u

#define PW_ROOT_LOG_CLUSTER    2u
#define PW_CHECKPOINT_CLUSTER  1u
#define PW_CROSSFILE_START     4u
#define PW_CROSSFILE_CLUSTERS  8u

#define PW_DEFAULT_IMAGE   "F:\\Workspace\\vm\\api_write_probe.img"
#define PW_DEFAULT_SECTORS 262144u
#define PW_DEFAULT_CLUSTER 4096u

static int g_fail;
static int g_checks;

static void pcheck(int cond, const char *what, const char *detail)
{
    g_checks++;
    if (cond) {
        return;
    }
    g_fail++;
    printf("    FAIL %s%s%s\n", what,
           (detail != NULL && detail[0] != '\0') ? " —— " : "",
           (detail != NULL) ? detail : "");
}

/** 返回码可读名（未知码用静态缓冲，单线程立即打印 ⇒ 安全）。 */
static const char *prc(stfs_status_t rc)
{
    static char buf[32];

    switch (rc) {
    case STFS_OK:                 return "OK";
    case STFS_ERR_NOT_SUPPORTED:  return "NOT_SUPPORTED";
    case STFS_ERR_NOT_FOUND:      return "NOT_FOUND";
    case STFS_ERR_INVALID_ARG:    return "INVALID_ARG";
    case STFS_ERR_INVALID_HANDLE: return "INVALID_HANDLE";
    case STFS_ERR_NO_SPACE:       return "NO_SPACE";
    case STFS_ERR_ACCESS_DENIED:  return "ACCESS_DENIED";
    case STFS_ERR_READ_ONLY:      return "READ_ONLY";
    case STFS_ERR_CORRUPT:        return "CORRUPT";
    case STFS_ERR_NAME_CONFLICT:  return "NAME_CONFLICT";
    default: break;
    }
    (void)snprintf(buf, sizeof(buf), "rc(%d)", (int)rc);
    return buf;
}

/* ==========================================================================
 * §1 卷状态：承载 + 调用方上下文本内存 + 包 70 分配器
 * ========================================================================== */

typedef struct pw_alloc {
    uint64_t nclusters;       /* 簇总数（由包 30 的同一份默认几何推出） */
    uint64_t busy_fail;       /* 连续申请失败次数（可见留痕） */
    uint64_t wm;              /* 本次重建用的水印（诊断量） */
    uint64_t free_via_hold;   /* 经授权通道（hold → unhold）标回空闲的簇数 */
    uint64_t free_reject;     /* free 被拒次数（不静默） */
    uint8_t *scratch;         /* 包 70 状态位图 arena（本工具 malloc） */
    uint32_t scratch_bytes;   /* = STFS_BLK_ALLOC_SCRATCH_BYTES(nclusters) */
    uint32_t ready;           /* 1 = 已 init + 记账 + seal（可以发簇） */
    uint32_t bad_unavailable; /* 1 = 坏道判据查不到 ⇒ 已显式授权降级（可见） */
    uint32_t reserved0;
    uint64_t ctx_words[PW_ALLOC_CTX_WORDS];
} pw_alloc_t;

typedef struct pw_env {
    /* —— 承载（真镜像文件）—— */
    const char        *image_path;
    stfs_sp_user_ctx_t uctx;
    stfs_sp_device_t   dev;
    stfs_handle_t      devh;
    uint64_t           declared_sectors;   /* --sectors（0 = 用镜像探测容量） */
    uint64_t           volume_sectors;
    uint32_t           cluster_size;

    /* —— 挂载上下文：**调用方内存**（API v1.3+ 约定）——适配器落在尾部 —— */
    uint8_t             *raw;
    uint32_t             raw_bytes;
    stfs_meta_context_t *mctx;

    /* —— 包 40 的暂存 / 槽内存（工具持有，挂载前装上）—— */
    uint8_t                  *st_scratch;
    uint8_t                  *bmp_words;
    uint8_t                  *stage;
    uint8_t                  *obj_scratch;
    stfs_meta_handle_slot_t  *slots;

    /* —— 包 70 分配器 + 当前卷句柄 —— */
    pw_alloc_t   alloc;
    stfs_handle_t volume;
} pw_env_t;

#define PW_ALLOC_CTX(v) ((stfs_blk_alloc_ctx_t *)(void *)(v)->alloc.ctx_words)

/* ---------------------------------------------------------------- 宿主回调
 * 40 的宿主契约 → 包 70 的公开面（与 `tools/stfs_use.c` 同口径；此处不复写第二套权威）。
 * 唯一区别：本探针的存在理由就是**经公开 API 的通道**把这些回调送进 40，
 * 故这里只提供 API 1.6 公开结构里有的三条（alloc / free / now_ns）。 */

/** 坏道判据（30 的逐簇入口）：查不到 ⇒ 如实"查不到"（**不得**当"好"）。 */
static uint8_t pw_bad_query(void *cookie, uint64_t cluster, uint8_t *out_bad)
{
    pw_env_t *v = (pw_env_t *)cookie;
    uint32_t bad = 0u;
    stfs_status_t rc;

    if (v == NULL || out_bad == NULL || v->mctx == NULL) {
        return 0u;
    }
    /* B8：簇号域已是库级 u64 ⇒ 不再自设 u32 闸门；越界/位图不可用一律由 30 层
     * 返回非 OK ⇒ 下面按"查不到"处理（绝不当"好"）。 */
    rc = stfs_st_cluster_is_bad(v->mctx->storage_handle, (stfs_cluster_t)cluster, &bad);
    if (rc != STFS_OK) {
        return 0u;
    }
    *out_bad = (bad != 0u) ? 1u : 0u;
    return 1u;
}

/** 分配：**只经包 70**（未就绪 ⇒ 如实 NOT_SUPPORTED，绝不按位图猜一段出来）。 */
static stfs_status_t pw_alloc_clusters(void *cookie, uint32_t count, uint32_t purpose,
                                       stfs_cluster_t *out_cluster)
{
    pw_env_t *v = (pw_env_t *)cookie;
    uint64_t at = 0u;
    stfs_blk_status_t st;

    if (v == NULL || out_cluster == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (v->alloc.ready == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (purpose != (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL &&
        purpose != (uint32_t)STFS_BLK_ALLOC_PURPOSE_EMERGENCY) {
        return STFS_ERR_INVALID_ARG;     /* 用途只认 0/1（与 30 层同值），不猜 */
    }
    st = stfs_blk_alloc_reserve(PW_ALLOC_CTX(v), (uint64_t)count, purpose, &at);
    if (st == STFS_BLK_ERR_NO_FREE) {
        v->alloc.busy_fail += 1u;
        return STFS_ERR_NO_SPACE;
    }
    if (st != STFS_BLK_OK) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_cluster = (stfs_cluster_t)at;
    return STFS_OK;
}

/** 回收：`release` 只认本会话发出过的区间；重建登记的区间走授权通道 hold → unhold。 */
static stfs_status_t pw_free_clusters(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    pw_env_t *v = (pw_env_t *)cookie;
    uint32_t i;

    if (v == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (v->alloc.ready == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    for (i = 0u; i < count; i++) {
        uint64_t c = (uint64_t)cluster + (uint64_t)i;
        stfs_blk_status_t st = stfs_blk_alloc_release(PW_ALLOC_CTX(v), c, 1u);

        if (st == STFS_BLK_ERR_NOT_HELD) {
            if (stfs_blk_alloc_hold(PW_ALLOC_CTX(v), c, 1u,
                                    (uint32_t)STFS_BLK_ALLOC_PURPOSE_RECLAIM) != STFS_BLK_OK) {
                v->alloc.free_reject += 1u;
                return STFS_ERR_INVALID_ARG;
            }
            if (stfs_blk_alloc_unhold(PW_ALLOC_CTX(v), c, 1u) != STFS_BLK_OK) {
                v->alloc.free_reject += 1u;
                return STFS_ERR_INVALID_ARG;
            }
            v->alloc.free_via_hold += 1u;
        } else if (st != STFS_BLK_OK) {
            v->alloc.free_reject += 1u;
            return STFS_ERR_INVALID_ARG;
        }
    }
    return STFS_OK;
}

static int64_t pw_now_ns(void *cookie)
{
    static int64_t last = 0;
    int64_t t;

    (void)cookie;
    t = (int64_t)time(NULL) * INT64_C(1000000000);
    if (t <= last) {
        t = last + INT64_C(1000000);
    }
    last = t;
    return t;
}

/** 填 **API 1.6 的公开通道结构**（只有三条回调 + cookie；不塞不存在的字段）。 */
static void pw_fns_init(stfs_host_alloc_fns_t *f, pw_env_t *v)
{
    memset(f, 0, sizeof(*f));
    f->struct_size = (uint32_t)sizeof(*f);
    f->reserved0 = 0u;
    f->cookie = v;
    f->alloc_clusters = pw_alloc_clusters;
    f->free_clusters = pw_free_clusters;
    f->now_ns = pw_now_ns;
}

/* ==========================================================================
 * §2 介质：**逐块物化零**（不 truncate）+ 打开真镜像设备
 * ========================================================================== */

static int pw_medium(const char *path, uint64_t sectors)
{
    uint64_t want = sectors * (uint64_t)PW_SECTOR;
    uint64_t left;
    uint8_t *zero;
    FILE *f;
    long have = -1;
    size_t chunk = (size_t)(8u << 20);

    f = fopen(path, "rb");
    if (f != NULL) {
        if (fseek(f, 0L, SEEK_END) == 0) {
            have = ftell(f);
        }
        (void)fclose(f);
    }
    /* [2026-12-20] 不再「复用已物化镜像」：旧镜像可能是旧格式（如 STFS_META_FORMAT_VERSION 3 时写的
     *   租约块 version=3），而本探针下一步走的是 d0_format_volume（**不带 ZERO_METADATA**，不清元数据区）
     *   ⇒ 旧租约块（version=3）留在盘上 ⇒ volume_open 的 led_lease_read 校验 version != 4 ⇒ CORRUPT。
     *   实测：删掉旧镜像后同一份二进制「通过 58 项，失败 0」。本探针就是要在干净盘上跑 ⇒ 每次物化写零。 */
    (void)have;
    zero = (uint8_t *)calloc(1u, chunk);
    if (zero == NULL) {
        return 0;
    }
    f = fopen(path, "wb");
    if (f == NULL) {
        free(zero);
        return 0;
    }
    left = want;
    while (left > 0u) {
        size_t n = (left > (uint64_t)chunk) ? chunk : (size_t)left;

        if (fwrite(zero, 1u, n, f) != n) {
            (void)fclose(f);
            free(zero);
            return 0;
        }
        left -= (uint64_t)n;
    }
    (void)fclose(f);
    free(zero);
    printf("medium: 物化镜像 %s（%llu 字节，宿主逐块写零；**不 truncate**）\n",
           path, (unsigned long long)want);
    return 1;
}

/* ==========================================================================
 * §3 上下文装配（**每次挂载前都清零重绑**）与包 70 分配器重建
 * ========================================================================== */

static int pw_env_bind(pw_env_t *v)
{
    stfs_st_geometry_t geo;
    uint64_t clusters = 0u;
    uint32_t i;
    stfs_status_t rc;

    /* ① 整块清零：负控的可信度就建立在这一句上（不留给上一轮的适配器）。 */
    memset(v->raw, 0, (size_t)v->raw_bytes);
    v->mctx = (stfs_meta_context_t *)(void *)v->raw;
    if (((uintptr_t)(void *)v->mctx % stfs_meta_context_align()) != 0u) {
        printf("    ctx 对齐不足（stfs_meta_context_align=%u）\n",
               (unsigned)stfs_meta_context_align());
        return 0;
    }
    v->mctx->struct_size = stfs_meta_context_size();
    v->mctx->safepath = (stfs_safepath_v1_t){0};
    rc = stfs_sp_get_safepath_v1(&v->mctx->safepath);
    if (rc != STFS_OK) {
        printf("    safepath 表取不到：%s\n", prc(rc));
        return 0;
    }

    /* ② 30 上下文：承载句柄 = **真镜像的设备描述符地址**（`opts->device` 只是标签）。 */
    v->mctx->storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->mctx->storage.safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    v->mctx->storage.safe.device = v->devh;
    v->mctx->storage.safe.cluster_size = v->cluster_size;
    v->mctx->storage.safe.io_timeout_ms = (uint32_t)STFS_SAFEPATH_IO_TIMEOUT_MS;
    v->mctx->storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    v->mctx->storage.cluster_scratch = v->st_scratch;
    v->mctx->storage.cluster_scratch_bytes = v->cluster_size;
    v->mctx->storage.cache_memory = v->bmp_words;
    v->mctx->storage.cache_slots = PW_BMP_SLOTS;
    v->mctx->storage.cache_bytes = (uint32_t)((uint64_t)PW_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->mctx->storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->mctx->storage.geometry.cluster_size = v->cluster_size;
    v->mctx->storage.geometry.segment_count = 0u;      /* 交给包 30 的唯一推导 */
    v->mctx->storage.partition_sectors = v->volume_sectors;

    /* ③ 40 的暂存区与句柄槽（工具持有内存，挂载前装上）。 */
    memset(v->slots, 0, sizeof(stfs_meta_handle_slot_t) * PW_SLOT_CAP);
    stfs_meta_slots_attach(v->mctx, v->slots, PW_SLOT_CAP);
    v->mctx->stage_memory = v->stage;
    v->mctx->stage_bytes = (uint32_t)STFS_META_STAGE_BYTES(v->cluster_size - 8u);
    v->mctx->obj_scratch = v->obj_scratch;
    v->mctx->obj_scratch_bytes = (uint32_t)STFS_META_OBJ_SCRATCH_BYTES(v->cluster_size - 8u);
    v->mctx->flags = STFS_META_OPEN_INIT_TABLES;

    /*
     * ④ `host.*` **一律不预置**：正例由装配层安装器填（它的 cookie 是自己造的适配器，
     *    预置反而会被换成错的 cookie）；负例保持全 NULL —— 那正是负控要测的东西。
     *    这一句在这里是**断言上下文干净**，不是"忘了装"。
     */

    /* ⑤ 分配器边界：用包 30 的**同一份**默认几何推导（工具不自算几何）。 */
    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    rc = stfs_st_geometry_default(v->volume_sectors, v->cluster_size, &geo);
    if (rc != STFS_OK) {
        printf("    几何推导失败：%s（分区过小或簇大小非法）\n", prc(rc));
        return 0;
    }
    for (i = 0u; i < geo.segment_count; i++) {
        clusters += geo.segments[i].sectors / (v->cluster_size / PW_SECTOR);
    }
    v->alloc.nclusters = clusters;
    return (clusters > 0u) ? 1 : 0;
}

static uint32_t pw_subject_rows(const pw_env_t *v)
{
    const stfs_meta_subject_table_t *t = stfs_meta_subject_table_of(v->volume);

    return (t != NULL) ? t->head.count : 0u;
}

static uint32_t pw_subject_rows_cap(const pw_env_t *v)
{
    const stfs_meta_subject_table_t *t = stfs_meta_subject_table_of(v->volume);

    return (t != NULL) ? t->rows_capacity : 0u;
}

/**
 * 水印：保留区 + 元数据表根 + 主体表逐行 obj/dst + 主体分片（与 `stfs_use.c` 同源公式）。
 * 本探针另用 `pw_alloc_rebuild()` 里的**前置断言**把"空卷"这件事钉死 ⇒ `[0, wm)` 记账完备。
 */
static uint64_t pw_watermark(pw_env_t *v, char *why, size_t why_n)
{
    const stfs_meta_context_t *c = v->mctx;
    const stfs_meta_subject_table_t *stt = stfs_meta_subject_table_of(v->volume);
    const stfs_meta_subject_chain_t *sct = stfs_meta_subject_chain_of(v->volume);
    uint64_t wm = 1u;
    uint64_t cand;
    uint32_t i;

    cand = (uint64_t)c->ledger.checkpoint_cluster + 1u;
    if (cand > wm) { wm = cand; }
    cand = (uint64_t)c->ledger.root_log_cluster + 1u;
    if (cand > wm) { wm = cand; }
    cand = (uint64_t)c->ledger.crossfile_start_cluster + (uint64_t)c->ledger.crossfile_clusters;
    if (cand > wm) { wm = cand; }
    cand = (uint64_t)c->ledger.subject_table_cluster + (uint64_t)c->ledger.subject_table_clusters;
    if (cand > wm) { wm = cand; }
    cand = (uint64_t)c->ledger.snapshot_table_cluster + (uint64_t)c->ledger.snapshot_table_clusters;
    if (cand > wm) { wm = cand; }
    cand = (uint64_t)c->ledger.subvol_table_cluster + (uint64_t)c->ledger.subvol_table_clusters;
    if (cand > wm) { wm = cand; }
    for (i = 0u; stt != NULL && i < stt->head.count; i++) {
        const stfs_meta_subject_entry_t *e = &stt->entries[i];

        if (e->obj_clusters != 0u) {
            cand = (uint64_t)e->obj_cluster + (uint64_t)e->obj_clusters;
            if (cand > wm) { wm = cand; }
        }
        if (e->dst_clusters != 0u) {
            cand = (uint64_t)e->dst_cluster + (uint64_t)e->dst_clusters;
            if (cand > wm) { wm = cand; }
        }
    }
    for (i = 0u; sct != NULL && i < sct->shard_count; i++) {
        uint32_t sc = sct->slots[i].cluster;

        if (sc != 0u) {
            cand = (uint64_t)sc + 1u;
            if (cand > wm) { wm = cand; }
        }
    }
    if (wm > v->alloc.nclusters) {
        wm = v->alloc.nclusters;
    }
    if (why != NULL && why_n > 0u) {
        (void)snprintf(why, why_n,
                       "reserved[chk=%u rootlog=%u xf=%u+%u] tables[sub=%u+%u snap=%u+%u sv=%u+%u] "
                       "rows=%u shards=%u present=%u",
                       (unsigned)c->ledger.checkpoint_cluster,
                       (unsigned)c->ledger.root_log_cluster,
                       (unsigned)c->ledger.crossfile_start_cluster,
                       (unsigned)c->ledger.crossfile_clusters,
                       (unsigned)c->ledger.subject_table_cluster,
                       (unsigned)c->ledger.subject_table_clusters,
                       (unsigned)c->ledger.snapshot_table_cluster,
                       (unsigned)c->ledger.snapshot_table_clusters,
                       (unsigned)c->ledger.subvol_table_cluster,
                       (unsigned)c->ledger.subvol_table_clusters,
                       (unsigned)((stt != NULL) ? stt->head.count : 0u),
                       (unsigned)((sct != NULL) ? sct->shard_count : 0u),
                       (unsigned)c->tables_present);
    }
    return wm;
}

/**
 * 重建包 70 分配器（**只在只读挂载窗口内**：`seal` 的坏道先验否决要问 30 的逐簇判据，
 * 而那个句柄由 40 的卷打开持有）。
 * 返回 0 = 就绪（`v->alloc.ready = 1`）。
 */
static int pw_alloc_rebuild(pw_env_t *v, uint64_t wm)
{
    stfs_blk_alloc_options_t o;
    stfs_blk_alloc_diag_t dg;
    stfs_blk_status_t st;
    uint64_t need_ctx;
    uint64_t wm_clamped;
    uint64_t c;
    uint64_t known = 0u;
    uint64_t unknown = 0u;
    uint32_t flags = 0u;

    need_ctx = stfs_blk_alloc_ctx_bytes(NULL);
    if (need_ctx > (uint64_t)sizeof(v->alloc.ctx_words)) {
        printf("    包 70 上下文需要 %llu B，本工具只给了 %llu B（不硬塞）\n",
               (unsigned long long)need_ctx,
               (unsigned long long)sizeof(v->alloc.ctx_words));
        return 1;
    }
    v->alloc.scratch_bytes = (uint32_t)STFS_BLK_ALLOC_SCRATCH_BYTES(v->alloc.nclusters);
    free(v->alloc.scratch);
    v->alloc.scratch = (uint8_t *)malloc((size_t)v->alloc.scratch_bytes + 1u);
    if (v->alloc.scratch == NULL) {
        printf("    宿主内存不足：包 70 状态表（%u B）\n", (unsigned)v->alloc.scratch_bytes);
        return 1;
    }
    /* 判据可用性：只读窗口里 30 的位图分片缓存只有 8 个槽，整卷扫描可能"查不到"。
     * 查不到 ⇒ 显式授权降级（可见、留痕），绝不把"查不到"当"好"。 */
    for (c = 0u; c < v->alloc.nclusters; c++) {
        uint8_t b = 0u;

        if (pw_bad_query(v, c, &b) != 0u) {
            known++;
        } else {
            unknown++;
        }
    }
    if (unknown != 0u) {
        flags |= (uint32_t)STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD;
        v->alloc.bad_unavailable = 1u;
    } else {
        v->alloc.bad_unavailable = 0u;
    }
    printf("bad-check: 判据可用 %llu 簇 / 查不到 %llu 簇（整卷 [0, %llu)）⇒ %s\n",
           (unsigned long long)known, (unsigned long long)unknown,
           (unsigned long long)v->alloc.nclusters,
           (unknown != 0u) ? "显式授权降级 ALLOW_UNKNOWN_BAD（可见、留痕）"
                           : "seal 走 R2 先验否决（判据完整）");

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.total_clusters = v->alloc.nclusters;
    o.first_cluster = 0u;
    o.cluster_size = v->cluster_size;
    o.scratch = v->alloc.scratch;
    o.scratch_bytes = v->alloc.scratch_bytes;
    o.flags = flags;
    o.rebuild_epoch = (uint64_t)v->mctx->ledger.txn_id;
    o.is_bad_cluster = pw_bad_query;
    o.bad_cookie = v;

    st = stfs_blk_alloc_init(PW_ALLOC_CTX(v), &o);
    if (st != STFS_BLK_OK) {
        printf("    包 70 分配器 init 失败：%d\n", (int)st);
        return 1;
    }
    wm_clamped = (wm < v->alloc.nclusters) ? wm : v->alloc.nclusters;
    v->alloc.wm = wm_clamped;
    /* 保留区 [0, wm)：布局钉死的低位连续带（簇 0 哨兵 + 检查点 + 根日志 + 跨文件区 +
     * 元数据表根；后者在空卷上为"无"）。前置断言在调用方（tables_present==0 && 0 行）。 */
    st = stfs_blk_alloc_note_extent(PW_ALLOC_CTX(v), 0u, wm_clamped);
    if (st != STFS_BLK_OK) {
        printf("    包 70 记账失败：%d（[0, %llu)）——不猜，拒绝读写挂载\n",
               (int)st, (unsigned long long)wm_clamped);
        return 1;
    }
    st = stfs_blk_alloc_seal(PW_ALLOC_CTX(v));
    if (st != STFS_BLK_OK) {
        printf("    包 70 seal 失败：%d（R2/R6 自查未过）——分配器不可用，拒绝写入\n", (int)st);
        return 1;
    }
    memset(&dg, 0, sizeof(dg));
    dg.struct_size = (uint32_t)sizeof(dg);
    if (stfs_blk_alloc_diag(PW_ALLOC_CTX(v), &dg) == STFS_BLK_OK) {
        printf("alloc(70): epoch=%llu total=%llu used=%llu free=%llu bad=%llu degraded=%u\n",
               (unsigned long long)dg.rebuild_epoch, (unsigned long long)dg.total_clusters,
               (unsigned long long)dg.used_clusters, (unsigned long long)dg.free_clusters,
               (unsigned long long)dg.bad_marked_clusters, (unsigned)dg.degraded_no_bad);
    }
    v->alloc.ready = 1u;
    return 0;
}

/* ==========================================================================
 * §4 公开 API 面：开卷 / 建目录 / 枚举读回
 * ========================================================================== */

/** 经**唯一公开入口**开卷；`fns == NULL` ⇒ 只读挂载（负控就在这里）。 */
/* **B1/B2 实验用**：驱动的 meta_mem 三块（尺寸取驱动实测值）。
 *   PW_META_MEM=1 ⇒ 给 meta_mem；PW_IOBATCH=<n> ⇒ io_batch_bytes（0 = 不启用批）。
 *   为何用静态：缓冲必须活过整个挂载期（volume_open 不拷贝它们）。 */
static uint8_t *pw_mm_stage;
static uint8_t *pw_mm_obj;
static stfs_volume_meta_mem_t pw_mm;

static stfs_status_t pw_mm_prepare(void)
{
    if (pw_mm_stage == NULL) {
        pw_mm_stage = (uint8_t *)malloc((size_t)0x29EC00u);   /* 2,747,392 = align8(640*4088)+131072 */
    }
    if (pw_mm_obj == NULL) {
        pw_mm_obj = (uint8_t *)malloc((size_t)0x7FC00u);      /* 523,264 = 128*4088 */
    }
    if (pw_mm_stage == NULL || pw_mm_obj == NULL) {
        return STFS_ERR_NOT_READY;
    }
    memset(&pw_mm, 0, sizeof(pw_mm));
    pw_mm.struct_size = (uint32_t)sizeof(pw_mm);
    pw_mm.stage = pw_mm_stage;
    pw_mm.stage_bytes = 0x29EC00u;
    pw_mm.obj_scratch = pw_mm_obj;
    pw_mm.obj_scratch_bytes = 0x7FC00u;
    pw_mm.io_scratch = NULL;
    pw_mm.io_scratch_bytes = 0u;
    pw_mm.io_batch_bytes = 0u;
    return STFS_OK;
}

static stfs_status_t pw_api_open(pw_env_t *v, const stfs_api_v1_t *api, uint32_t flags,
                                 const stfs_host_alloc_fns_t *fns, const char *label,
                                 stfs_volume_info_t *info)
{
    stfs_volume_open_options_t opts;

    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.device = label;        /* 只是标签：没有任何实现读它（承载句柄在 ctx->storage.safe.device） */
    opts.flags = (uint64_t)flags;
    opts.features = 0u;
    opts.cluster_size = 0u;
    opts.ctx_storage = (void *)v->raw;
    opts.ctx_size = v->raw_bytes;
    opts.host_alloc = fns;
    if (getenv("PW_META_MEM") != NULL) {
        const char *ib = getenv("PW_IOBATCH");

        if (pw_mm_prepare() == STFS_OK) {
            pw_mm.io_batch_bytes = (ib != NULL) ? (uint32_t)strtoul(ib, NULL, 0) : 0u;
            opts.meta_mem = &pw_mm;
            printf("    meta_mem: given  stage=0x%X obj=0x%X io_batch=%u\n",
                   (unsigned)pw_mm.stage_bytes, (unsigned)pw_mm.obj_scratch_bytes,
                   (unsigned)pw_mm.io_batch_bytes);
        } else {
            printf("    meta_mem: alloc failed\n");
        }
    }
    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    return api->volume_open(&opts, &v->volume, info);
}

/** 枚举一层目录，找 `want`；顺带回报看到的条目总数与页数（名字是借用指针 ⇒ 立刻比完）。 */
static int pw_enum_find(const stfs_api_v1_t *api, stfs_handle_t root, const char *want,
                        uint32_t *out_total, uint32_t *out_pages)
{
    stfs_dir_entry_t ents[PW_ENUM_MAX];
    stfs_dir_enum_result_t res;
    stfs_dir_enum_options_t o;
    stfs_cursor_t cur;
    uint32_t page;
    uint32_t i;
    uint32_t total = 0u;
    uint32_t pages = 0u;
    size_t want_len = strlen(want);
    int found = 0;
    stfs_status_t rc;

    memset(&cur, 0, sizeof(cur));
    for (page = 0u; page < PW_ENUM_PAGES; page++) {
        memset(ents, 0, sizeof(ents));
        for (i = 0u; i < PW_ENUM_MAX; i++) {
            ents[i].struct_size = (uint32_t)sizeof(ents[i]);
        }
        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        res.entries = ents;
        memset(&o, 0, sizeof(o));
        o.struct_size = (uint32_t)sizeof(o);
        o.handle = root;
        o.filter = 0u;
        o.max_entries = PW_ENUM_MAX;
        o.want_subjects = 0u;
        o.cursor = (page == 0u) ? NULL : &cur;
        rc = api->dir_enum(&o, &res);
        if (rc == STFS_ERR_NOT_FOUND) {
            break;                     /* 带游标续读到头：如实停（不是错误） */
        }
        if (rc != STFS_OK) {
            printf("    enum: rc=%s（页 %u）\n", prc(rc), (unsigned)page);
            break;
        }
        pages++;
        for (i = 0u; i < res.entry_count; i++) {
            /* 名字指向**本块载荷**：下一次同卷调用即失效 ⇒ 当场比较完。 */
            if (res.entries[i].name != NULL &&
                (size_t)res.entries[i].name_len == want_len &&
                memcmp(res.entries[i].name, want, want_len) == 0) {
                found = 1;
            }
            total++;
        }
        cur = res.cursor;
        if (res.entry_count == 0u || res.cursor.more == 0u) {
            break;
        }
    }
    if (out_total != NULL) { *out_total = total; }
    if (out_pages != NULL) { *out_pages = pages; }
    return found;
}

/* ==========================================================================
 * §5 两种情形
 * ========================================================================== */

#define PW_MOUNT_RO   (STFS_MOUNT_READ_ONLY | STFS_MOUNT_ALLOW_DOWNGRADE_SECONDARY)

/* 走 `alloc_walk` 全卷，统计「归属于某 file_id 的条目数」「总条目数」「总簇数」。
 * 这是 40 的**对象图枚举面**经公开 API 的唯一出口 ⇒ 判据不碰任何包内部结构。
 * 返回 0 = 走完；1 = 失败（原码打到 *out_rc）。 */
static int pw_walk_owner_file(const stfs_api_v1_t *api, pw_env_t *v, stfs_file_id_t want,
                              uint64_t *out_owner_entries, uint64_t *out_total_entries,
                              uint64_t *out_clusters, stfs_status_t *out_rc)
{
    enum { PW_WALK_CAP = 256 };
    stfs_alloc_entry_t *ents;
    stfs_alloc_walk_result_t wr;
    stfs_alloc_walk_options_t wo;
    uint64_t cursor = 0u;
    uint32_t pages = 0u;
    int failed = 0;

    ents = (stfs_alloc_entry_t *)malloc(sizeof(stfs_alloc_entry_t) * (size_t)PW_WALK_CAP);
    if (ents == NULL) {
        *out_rc = STFS_ERR_NO_SPACE;
        return 1;
    }
    *out_owner_entries = 0u;
    *out_total_entries = 0u;
    *out_clusters = 0u;
    for (;;) {
        uint32_t i;

        memset(ents, 0, sizeof(stfs_alloc_entry_t) * (size_t)PW_WALK_CAP);
        memset(&wr, 0, sizeof(wr));
        memset(&wo, 0, sizeof(wo));
        wr.struct_size = (uint32_t)sizeof(wr);
        wo.struct_size = (uint32_t)sizeof(wo);
        wo.entry_size  = (uint32_t)sizeof(stfs_alloc_entry_t);
        wo.cursor      = cursor;
        wo.max_entries = (uint32_t)PW_WALK_CAP;
        wo.entries     = ents;
        *out_rc = api->alloc_walk(v->volume, &wo, &wr);
        if (*out_rc != STFS_OK) {
            failed = 1;
            break;
        }
        for (i = 0u; i < wr.entry_count; i++) {
            (*out_total_entries)++;
            *out_clusters += ents[i].cluster_count;
            if (want != 0u && ents[i].owner_file == want) {
                (*out_owner_entries)++;
            }
        }
        pages++;
        if (wr.next_cursor == 0u) {
            break;
        }
        /* 防死循环：游标不前进或页数爆掉 ⇒ 判为实现缺陷，如实红（不静默截断） */
        if (wr.next_cursor == cursor || pages > PW_ENUM_PAGES) {
            *out_rc = STFS_ERR_CORRUPT;
            failed = 1;
            break;
        }
        cursor = wr.next_cursor;
    }
    free(ents);
    return failed;
}

/* 用给定页大小把 alloc_walk 走完，把条目按顺序抄进 out（容量 cap）。
 * 返回 0 = 走完；1 = 失败（原码打到 *out_rc）。*out_pages 报走了几页。 */
static int pw_walk_collect(const stfs_api_v1_t *api, pw_env_t *v, uint32_t page_size,
                           stfs_alloc_entry_t *out, uint32_t cap, uint32_t *out_n,
                           uint32_t *out_pages, stfs_status_t *out_rc)
{
    stfs_alloc_entry_t *ents;
    stfs_alloc_walk_result_t wr;
    stfs_alloc_walk_options_t wo;
    uint64_t cursor = 0u;
    uint32_t pages = 0u;
    int failed = 0;

    ents = (stfs_alloc_entry_t *)malloc(sizeof(stfs_alloc_entry_t) * (size_t)page_size);
    if (ents == NULL) {
        *out_rc = STFS_ERR_NO_SPACE;
        return 1;
    }
    *out_n = 0u;
    *out_pages = 0u;
    for (;;) {
        uint32_t i;

        memset(ents, 0, sizeof(stfs_alloc_entry_t) * (size_t)page_size);
        memset(&wr, 0, sizeof(wr));
        memset(&wo, 0, sizeof(wo));
        wr.struct_size = (uint32_t)sizeof(wr);
        wo.struct_size = (uint32_t)sizeof(wo);
        wo.entry_size  = (uint32_t)sizeof(stfs_alloc_entry_t);
        wo.cursor      = cursor;
        wo.max_entries = page_size;
        wo.entries     = ents;
        *out_rc = api->alloc_walk(v->volume, &wo, &wr);
        if (*out_rc != STFS_OK) {
            failed = 1;
            break;
        }
        for (i = 0u; i < wr.entry_count; i++) {
            if (*out_n >= cap) {          /* 抄不下就是判据写错了，如实红 */
                *out_rc = STFS_ERR_BUFFER_TOO_SMALL;
                failed = 1;
                break;
            }
            out[*out_n] = ents[i];
            (*out_n)++;
        }
        if (failed != 0) {
            break;
        }
        pages++;
        if (wr.next_cursor == 0u) {
            break;
        }
        if (wr.next_cursor == cursor || pages > PW_ENUM_PAGES) {
            *out_rc = STFS_ERR_CORRUPT;
            failed = 1;
            break;
        }
        cursor = wr.next_cursor;
    }
    *out_pages = pages;
    free(ents);
    return failed;
}

/* ★ 分页等价性（05 适配器的分页是「回调自持」的，这里给它一副牙）：
 * 判据：max_entries = 1 连续续扫拼起来的**序列** == 一次走完的序列（逐条逐字段）。
 * 为什么必须有这条：40 的 max_extents 粒度是**项**、API 的 max_entries 粒度是**条目**，
 * 一个主体行可带多段数据 ⇒ 若适配器照抄 max_extents，页满会从一项中间截断，
 * 而续扫令牌是项粒度的 ⇒ **被截掉的段永久漏报**（漏报的簇会被当空闲发出去）。
 * 这条用例是唯一能证明「没漏」的判据；只测「能走完」是测不出来的。 */
static int pw_case_walk_paging(pw_env_t *v, const stfs_api_v1_t *api)
{
    enum { PW_WALK_ALL = 256 };
    stfs_alloc_entry_t *full;
    stfs_alloc_entry_t *paged;
    uint32_t nf = 0u, np = 0u, pgf = 0u, pgp = 0u;
    stfs_status_t rc = STFS_OK;
    uint32_t i;
    int f0 = g_fail;

    printf("[ RUN  ] ③ alloc_walk 分页等价性：max_entries=1 连续续扫 == 一次走完\n");
    full = (stfs_alloc_entry_t *)malloc(sizeof(stfs_alloc_entry_t) * (size_t)PW_WALK_ALL);
    paged = (stfs_alloc_entry_t *)malloc(sizeof(stfs_alloc_entry_t) * (size_t)PW_WALK_ALL);
    if (full == NULL || paged == NULL) {
        free(full);
        free(paged);
        pcheck(0, "分页用例前置：宿主内存", "malloc 失败");
        return 1;
    }
    if (pw_walk_collect(api, v, PW_WALK_ALL, full, PW_WALK_ALL, &nf, &pgf, &rc) != 0) {
        pcheck(0, "分页用例前置：一次走完 alloc_walk == OK", prc(rc));
        free(full);
        free(paged);
        return 1;
    }
    pcheck(nf > 1u, "分页用例前置：条目数 > 1（否则分页根本没被考验）", NULL);
    if (pw_walk_collect(api, v, 1u, paged, PW_WALK_ALL, &np, &pgp, &rc) != 0) {
        pcheck(0, "分页用例：max_entries=1 连续续扫 == OK", prc(rc));
        free(full);
        free(paged);
        return 1;
    }
    printf("    paging: 一次走完 %u 条 / %u 页；逐条续扫 %u 条 / %u 页\n",
           (unsigned)nf, (unsigned)pgf, (unsigned)np, (unsigned)pgp);
    pcheck(pgp > pgf, "**分页齿①**：max_entries=1 真的分了更多页（分页路径被走过）", NULL);
    pcheck(np == nf, "**分页齿②（充分性）**：逐条续扫的条目数 == 一次走完的条目数",
           "少一条就是**永久漏报**（漏报的簇会被当空闲发出去）");
    if (np == nf) {
        for (i = 0u; i < nf; i++) {
            if (paged[i].first_cluster != full[i].first_cluster ||
                paged[i].cluster_count != full[i].cluster_count ||
                paged[i].kind != full[i].kind ||
                paged[i].owner_file != full[i].owner_file ||
                paged[i].owner_folder != full[i].owner_folder ||
                paged[i].owner_generation != full[i].owner_generation) {
                break;
            }
        }
        pcheck(i == nf, "**分页齿③（充分性）**：序列**逐条逐字段**完全相同（顺序 + 归属）",
               "顺序或字段不一致 ⇒ 续扫点算错了（重复或漏发）");
    }
    free(full);
    free(paged);
    printf("[ %s ] ③ alloc_walk 分页等价性\n", (g_fail == f0) ? " OK " : "FAIL");
    return (g_fail == f0) ? 0 : 1;
}

static int pw_case_positive(pw_env_t *v, const stfs_api_v1_t *api)
{
    stfs_host_alloc_fns_t fns;
    stfs_volume_info_t info;
    stfs_status_t rc;
    uint64_t wm;
    char why[256];
    uint32_t seen = 0u;
    uint32_t pages = 0u;
    int f0 = g_fail;

    printf("[ RUN  ] ① 正例：公开 API + host_alloc 全通道 ⇒ 建目录并读回\n");
    pw_fns_init(&fns, v);
    v->alloc.ready = 0u;
    v->alloc.busy_fail = 0u;
    v->alloc.free_reject = 0u;
    if (pw_env_bind(v) == 0) {
        pcheck(0, "上下文装配（清零重绑 + 包 30 几何）", "装配失败");
        return 1;
    }
    pcheck(v->mctx->host.alloc_clusters == NULL,
           "装配后 mctx->host.alloc_clusters == NULL（缺口的实证起点：调用方无位置可给通道）", NULL);
    pcheck(v->mctx->host.cookie == NULL,
           "装配后 mctx->host.cookie == NULL（调用方**不预置** host.*）", NULL);

    /* —— 只读预挂载：同一公开入口，只为算水印并重建包 70 分配器（30 句柄此窗口活着）—— */
    rc = pw_api_open(v, api, PW_MOUNT_RO, &fns, "api_write_probe(ro)", &info);
    pcheck(rc == STFS_OK, "只读预挂载 volume_open == OK", prc(rc));
    if (rc != STFS_OK) {
        return 1;   /* 不继续：后面全是级联假红 */
    }
    pcheck(v->mctx->host.alloc_clusters != NULL,
           "**齿①**：装配层把 host.alloc_clusters 从 NULL 换成了适配器", NULL);
    pcheck(v->mctx->host.cookie != NULL && (void *)v->mctx->host.cookie != (void *)v,
           "**齿②**：host.cookie 是装配层自造的适配器（不是调用方 cookie）", NULL);
    printf("    abi:   表自述 %u.%u  mctx.host=%s（API 1.6 只有 alloc/free/now_ns 三条）\n",
           (unsigned)api->abi_major, (unsigned)api->abi_minor,
           (v->mctx->host.alloc_clusters != NULL) ? "已装" : "NULL");

    memset(why, 0, sizeof(why));
    wm = pw_watermark(v, why, sizeof(why));
    printf("watermark: next=%llu  (%s)\n", (unsigned long long)wm, why);
    /* 前置断言：正例是**格式化后第一次挂载** ⇒ 表尚未建、主体表 0 行 ⇒ [0, wm) 记账完备。 */
    pcheck(v->mctx->tables_present == 0u,
           "空卷前置：只读预挂载后 tables_present == 0（表由读写挂载首建）", NULL);
    pcheck(pw_subject_rows(v) == 0u,
           "空卷前置：主体表 0 行（故 [0, wm) 保留区记账完备，不漏任何在用对象）", NULL);
    if (v->mctx->tables_present != 0u || pw_subject_rows(v) != 0u) {
        (void)api->volume_close(v->volume);
        return 1;
    }
    if (pw_alloc_rebuild(v, wm) != 0) {
        pcheck(0, "包 70 分配器重建（init → note [0,wm) → seal）", "重建失败");
        (void)api->volume_close(v->volume);
        return 1;
    }
    rc = api->volume_close(v->volume);
    pcheck(rc == STFS_OK, "只读预挂载关卷 == OK", prc(rc));
    /*
     * 必须清掉只读标志：40 的 open 在只读挂载时把 STFS_ST_OPEN_READ_ONLY 写进
     * storage.flags，而 close **不回收**它 ⇒ 不清的话第二次挂载被判只读、INIT_TABLES 不生效、
     * 所有写入被拒（实测 mkdir = -61）。
     */
    v->mctx->storage.flags &= ~(uint32_t)STFS_ST_OPEN_READ_ONLY;

    /* —— 读写挂载（同一公开入口、同一块调用方内存；flags=0 ⇒ 可写）—— */
    /* **与驱动同一入口**（驱动 stfs_win.c :6543 走公开 opts.flags）：
     *   只直接置 40 的 mctx->flags 在 1.25 上**不生效**（实测：tables_present=0）。
     *   对照组：环境变量 PW_NO_INIT=1 时不置位。 */
    {
        uint64_t rwflags = 0ull;

        if (getenv("PW_NO_INIT") == NULL) {
            rwflags = (uint64_t)STFS_MOUNT_INIT_TABLES;
        }
        printf("    init:  RW 挂载 opts.flags=0x%llx（INIT_TABLES=%s）；tables_present(挂载前)=%u\n",
               (unsigned long long)rwflags,
               (rwflags != 0ull) ? "开" : "关",
               (unsigned)v->mctx->tables_present);
        rc = pw_api_open(v, api, (uint32_t)rwflags, &fns, "api_write_probe(rw)", &info);
    }
    pcheck(rc == STFS_OK, "读写挂载 volume_open == OK（v1.6：有了 host_alloc 才可能走到这一步）",
           prc(rc));
    if (rc != STFS_OK) {
        return 1;
    }
    pcheck(v->mctx->host.alloc_clusters != NULL, "读写挂载后适配器仍在（装配层每次开卷都装）", NULL);
    printf("    mount: abi=%u.%u  tables_present=%u  rows_capacity=%u  cluster=%u  sectors=%llu\n",
           (unsigned)info.abi_major, (unsigned)info.abi_minor,
           (unsigned)v->mctx->tables_present,
           (unsigned)pw_subject_rows_cap(v),
           (unsigned)v->cluster_size, (unsigned long long)v->volume_sectors);
    {
        stfs_blk_alloc_diag_t d0;

        memset(&d0, 0, sizeof(d0));
        d0.struct_size = (uint32_t)sizeof(d0);
        (void)stfs_blk_alloc_diag(PW_ALLOC_CTX(v), &d0);
        printf("    alloc: 建表后 reserved_total=%llu used=%llu\n",
               (unsigned long long)d0.reserved_total, (unsigned long long)d0.used_clusters);
    }

    /* —— 真写：公开 API 的 dir_create（父 = 卷句柄本身 = 根目录）—— */
    {
        stfs_handle_t dh = STFS_HANDLE_INVALID;
        stfs_file_attrs_t at;
        int found;

        memset(&at, 0, sizeof(at));
        rc = api->dir_create(v->volume, "probe_dir", 0u, 0u, &dh, &at);
        pcheck(rc == STFS_OK, "**正例**：dir_create(root, probe_dir) == OK（真写）", prc(rc));
        pcheck(dh != STFS_HANDLE_INVALID, "dir_create 返回有效目录句柄", NULL);
        found = pw_enum_find(api, v->volume, "probe_dir", &seen, &pages);
        pcheck(found, "**正例**：dir_enum 读回 probe_dir（可见 ⇒ 真的进了元数据面）",
               (rc == STFS_OK) ? "枚举里找不到刚建的目录" : "前一步就没有写成功");
        printf("    readback: found=%d  条目=%u  枚举页=%u\n", found, (unsigned)seen,
               (unsigned)pages);
        rc = api->volume_flush(v->volume, 1u);
        pcheck(rc == STFS_OK, "volume_flush(sync=1) == OK", prc(rc));

        /* —— R1（删除回收）端到端取证：建文件 → 真写 64 KiB → 删除 → 证明簇真的被归还 ——
         * 裁定 R1 是一期门槛。静态判据（ruling_gates.py）只能证「release 被调用过」这个
         * **必要条件**；这里补**充分性**：同一挂载窗口内三段 diag 快照，
         *   ① 删除后 released_total 必须**增加** —— 走的是释放通道，
         *      不是「只把主体行删掉、簇还挂在已用里」（那正是回收最典型的泄漏形态）；
         *   ② 删除后 used_clusters 必须**下降至少写入簇数** —— 不是「删了但没还」。
         * 任一条不成立 ⇒ 删除泄漏。失败时**不许**放宽阈值，只许查实现。 */
        {
            stfs_file_open_options_t fop;
            stfs_handle_t fh = STFS_HANDLE_INVALID;
            stfs_file_attrs_t fat;
            stfs_blk_alloc_diag_t dg0, dg1, dg2;
            static uint8_t payload[PW_RECLAIM_BYTES];
            stfs_buffer_segment_t seg;
            stfs_write_options_t wo;
            stfs_write_result_t wrs;
            uint32_t created = 0u;
            uint64_t want_clusters = (uint64_t)PW_RECLAIM_BYTES / v->cluster_size;
            uint64_t own1 = 0u, own2 = 0u, tot1 = 0u, tot2 = 0u, clu1 = 0u, clu2 = 0u;
            stfs_status_t mrc = STFS_OK;
            uint64_t released_clusters = 0u;
            stfs_status_t wrc = STFS_OK;

            memset(&fop, 0, sizeof(fop));
            memset(&fat, 0, sizeof(fat));
            memset(&wo, 0, sizeof(wo));
            memset(&wrs, 0, sizeof(wrs));
            memset(&seg, 0, sizeof(seg));
            memset(payload, 0x5a, sizeof(payload));
            memset(&dg0, 0, sizeof(dg0));
            memset(&dg1, 0, sizeof(dg1));
            memset(&dg2, 0, sizeof(dg2));
            dg0.struct_size = (uint32_t)sizeof(dg0);
            (void)stfs_blk_alloc_diag(PW_ALLOC_CTX(v), &dg0);

            fop.struct_size = (uint32_t)sizeof(fop);
            fop.dir         = dh;                      /* 父 = 刚建的 probe_dir */
            fop.component   = "probe_file";
            fop.access      = (uint64_t)(STFS_ACCESS_READ | STFS_ACCESS_WRITE |
                                         STFS_ACCESS_DELETE);
            fop.share       = (uint64_t)STFS_SHARE_ALL;
            fop.flags       = (uint64_t)STFS_FILE_FLAG_CREATE;
            fat.struct_size = (uint32_t)sizeof(fat);
            rc = api->file_open(v->volume, &fop, &fh, &fat, &created);
            pcheck(rc == STFS_OK, "**R1 前置**：file_open(CREATE) == OK", prc(rc));
            pcheck(created == 1u,
                   "**R1 前置**：out_created == 1（真的是新建，不是撞到旧文件）", NULL);
            if (rc == STFS_OK) {
                seg.offset = 0u;
                seg.length = (uint64_t)sizeof(payload);
                wo.struct_size   = (uint32_t)sizeof(wo);
                wo.handle        = fh;
                wo.offset        = 0u;
                wo.base          = payload;
                wo.segment_count = 1u;                 /* 多段未定义语义 ⇒ 只用单段 */
                wo.mode          = (uint32_t)STFS_WRITE_DEFAULT;
                wo.segments      = &seg;
                wrs.struct_size  = (uint32_t)sizeof(wrs);
                rc = api->file_write(&wo, &wrs);
                pcheck(rc == STFS_OK, "**R1 前置**：file_write(64 KiB) == OK", prc(rc));
                pcheck(wrs.bytes_written == (uint64_t)sizeof(payload),
                       "**R1 前置**：bytes_written == 65536（写满了，不是部分写）", NULL);
                rc = api->volume_flush(v->volume, 1u);
                pcheck(rc == STFS_OK, "**R1 前置**：写完 flush == OK", prc(rc));
                dg1.struct_size = (uint32_t)sizeof(dg1);
                (void)stfs_blk_alloc_diag(PW_ALLOC_CTX(v), &dg1);
                printf("    reclaim: 写前 used=%llu released=%llu ⇒ 写后 used=%llu "
                       "released=%llu（写入 %llu 簇）\n",
                       (unsigned long long)dg0.used_clusters,
                       (unsigned long long)dg0.released_total,
                       (unsigned long long)dg1.used_clusters,
                       (unsigned long long)dg1.released_total,
                       (unsigned long long)want_clusters);
                pcheck(dg1.used_clusters >= dg0.used_clusters + want_clusters,
                       "**R1 齿①**：写入真的占了簇（used 增加 ≥ 16）", NULL);

                /* —— R1 的**归属**半边：删除前 alloc_walk 必须看到该文件的条目，删除后必须一条不剩。
                 * 这是契约级判据（40 的对象图枚举面经公开 API 的唯一出口），不碰任何包内部结构。
                 * ★ 这里**故意不**用 70 的 used/released 计数器判死 —— 见删后打印的说明。 */
                if (pw_walk_owner_file(api, v, fat.file_id, &own1, &tot1, &clu1, &wrc) != 0) {
                    pcheck(0, "**R1 前置**：alloc_walk（删除前）== OK", prc(wrc));
                } else {
                    printf("    walk: 删除前 条目=%llu（本文件 %llu 条；全卷 %llu 簇）\n",
                           (unsigned long long)tot1, (unsigned long long)own1,
                           (unsigned long long)clu1);
                    pcheck(own1 > 0u,
                           "**R1 齿②**：删除前 alloc_walk 能看到该文件的条目（归属存在）",
                           "删除前就看不到 ⇒ 后面「看不到」不能证明删除起了作用");
                }

                rc = api->file_close(fh);
                pcheck(rc == STFS_OK, "**R1 前置**：file_close == OK", prc(rc));
                fh = STFS_HANDLE_INVALID;
                rc = api->dir_remove(dh, "probe_file", 0u, 0u, NULL, NULL);
                pcheck(rc == STFS_OK, "**R1 正例**：dir_remove(probe_file) == OK", prc(rc));
                rc = api->volume_flush(v->volume, 1u);
                pcheck(rc == STFS_OK, "**R1 前置**：删除后 flush == OK", prc(rc));
                memset(&dg2, 0, sizeof(dg2));
                dg2.struct_size = (uint32_t)sizeof(dg2);
                (void)stfs_blk_alloc_diag(PW_ALLOC_CTX(v), &dg2);
                printf("    reclaim: 删后 used=%llu released=%llu held=%llu\n",
                       (unsigned long long)dg2.used_clusters,
                       (unsigned long long)dg2.released_total,
                       (unsigned long long)dg2.held_clusters);

                /* —— 回收是**另一步**，不是 dir_remove 的一部分 ——
                 * 现场实测（40-元数据引擎/dir.c）：dir_remove 只把 dirent 标成
                 * STFS_META_DIRENT_FLAG_RECYCLE（打墓碑），主体行与簇**原样还在**
                 * （所以上面那次 alloc_walk 仍看得到 3 条 —— 那是**对的**，不是泄漏）。
                 * 真正的回收链在回收站清扫里：主体行置 DEAD → obj_cluster/clusters 清零
                 * → stfs_meta_object_release_deleted() 走脚印/冷却通道还簇。
                 * R1（删除回收）要证的正是这条**完整生产链**，所以必须显式扫一次。 */
                {
                    stfs_recycle_result_t rres;

                    /* ★2026-12-14（WP3）：**经公开 ABI 表**调用，不直连包根符号。
                     * 为什么这条重要：驱动侧要调的就是**这根指针**（`api->recycle_sweep`，
                     * v1.27.0 进表）。在探针里直连 `stfs_meta_recycle_sweep` 只能证明「40 能回收」，
                     * 证明不了「驱动将要调的那条路能回收」—— 两者差一层装配，而这一层正是
                     * 本项目反复出事的地方（「接上了，但接在旁路上」）。 */
                    pcheck(api->recycle_sweep != NULL,
                           "**R1 齿④**：表成员 recycle_sweep 非空（v1.27.0 装配完整）",
                           "NULL ⇒ 驱动侧会静默跳过清扫 ⇒ 删了永不退空间");
                    /* —— 齿⑥先跑：`force=0` 在**未过宽限**时一簇都不许放。
                     * 这是「自动触发必须传 0」那条纪律的牙 —— 传 0 时它必须什么都不做，
                     * 否则驱动 D39 tick 每 5 min 就会把 30 天宽限偷走。
                     * ⚠️ 顺序是有意的：必须**在** force=1 清空之前跑，否则回收站已空，
                     * 「没放簇」变成同义反复（那正是「看起来对」的假绿）。 */
                    {
                        stfs_recycle_result_t r0;
                        stfs_status_t rc0;

                        memset(&r0, 0, sizeof(r0));
                        r0.struct_size = (uint32_t)sizeof(r0);
                        rc0 = (api->recycle_sweep != NULL)
                                  ? api->recycle_sweep(v->volume, 0u /* force=0 */, &r0)
                                  : STFS_ERR_NOT_SUPPORTED;
                        pcheck(rc0 == STFS_OK, "**R1 齿⑥**：recycle_sweep(force=0) == OK", prc(rc0));
                        printf("    recycle(force=0, 未过宽限): considered=%u purged=%u expired=%u clusters_released=%llu\n",
                               (unsigned)r0.considered, (unsigned)r0.purged,
                               (unsigned)r0.expired,
                               (unsigned long long)r0.clusters_released);
                        pcheck(r0.considered >= 1u,
                               "**R1 齿⑥**：force=0 真的**看到了**那条待回收项（considered >= 1）",
                               "considered == 0 ⇒ 遍历没找到条目，下面「没放簇」是同义反复");
                        pcheck(r0.purged == 0u && r0.clusters_released == 0ull,
                               "**R1 齿⑥**：force=0 在未过宽限时**一条不回收、一簇不放**（宽限语义没被偷）",
                               "放了 ⇒ 驱动 5 min 一次的自动清扫会绕过 30 天宽限");
                    }
                    /* —— 齿④：`force=1` = 用户显式「清空回收站」，必须真回收 + 真放簇。 */
                    memset(&rres, 0, sizeof(rres));
                    rres.struct_size = (uint32_t)sizeof(rres);
                    mrc = (api->recycle_sweep != NULL)
                              ? api->recycle_sweep(v->volume, 1u /* force */, &rres)
                              : STFS_ERR_NOT_SUPPORTED;
                    pcheck(mrc == STFS_OK, "**R1 齿④**：recycle_sweep(force=1) == OK", prc(mrc));
                    printf("    recycle(force=1, 经表): considered=%u purged=%u expired=%u clusters_released=%llu\n",
                           (unsigned)rres.considered, (unsigned)rres.purged,
                           (unsigned)rres.expired,
                           (unsigned long long)rres.clusters_released);
                    released_clusters = rres.clusters_released +
                        ((dg2.released_total > dg1.released_total)
                             ? (dg2.released_total - dg1.released_total) : 0ull);
                    pcheck(rres.purged >= 1u,
                           "**R1 齿④**：回收站真的清掉了 1 条（purged >= 1）",
                           "purged == 0 ⇒ 删除的东西永远留在回收站，回收链没跑");
                    pcheck(rres.clusters_released > 0ull || dg2.released_total > dg1.released_total,
                           "**R1 齿④**：删除/清空真的**放出簇**（B1 软宽限：dir_remove 时软释放，sweep 清条目）",
                           "0 ⇒ 条目落了 TOMB 但簇没交还 ⇒ 删了不退空间");
                }
                if (pw_walk_owner_file(api, v, fat.file_id, &own2, &tot2, &clu2, &wrc) != 0) {
                    pcheck(0, "**R1 前置**：alloc_walk（删除后）== OK", prc(wrc));
                } else {
                    printf("    walk: 删除后 条目=%llu（本文件 %llu 条；全卷 %llu 簇）\n",
                           (unsigned long long)tot2, (unsigned long long)own2,
                           (unsigned long long)clu2);
                    /* ★ alloc-truth 不变量（R1 的**充分性**就在这里）：
                     * 枚举里"消失"的簇数**不许超过**真正归还的簇数 ——
                     * 消失但不归还 = 40 少报，而少报的簇会被分配器当空闲发出去（不可恢复覆盖）。
                     * 这条不依赖 DELAYED 语义：DELAYED 只是"还没冷透"，它仍属于已用；
                     * 若实现把 DELAYED 簇也从枚举里摘掉，那同样是少报，必须在这里红。 */
                    printf("    walk: 全卷簇数 %llu → %llu（减少 %llu）；回收真归还 %llu 簇\n",
                           (unsigned long long)clu1, (unsigned long long)clu2,
                           (unsigned long long)((clu1 > clu2) ? (clu1 - clu2) : 0u),
                           (unsigned long long)released_clusters);
                    pcheck(((clu1 > clu2) ? (clu1 - clu2) : 0u) <= released_clusters,
                           "**R1 齿⑤（充分性）**：alloc_walk 少报的簇数 <= 真正归还的簇数"
                           "（不许「从枚举里消失、但没还给分配器」）",
                           "枚举里消失的簇比归还的多 ⇒ 少报的簇会被当空闲发出去");
                    pcheck(own2 == 0u,
                           "**R1 齿③（充分性）**：删除后 alloc_walk 一条该文件的条目都不剩（归属真的解除了）",
                           "删除后仍能看到该文件的条目 ⇒ 对象图没解除归属");
                }
                /* B1 软宽限（2026-12-21）后：dir_remove 当场把文件对象簇软释放（dg1→dg2 的
                 * released_total 增量），回收站条目 sweep 只清 TOMB（clusters_released=0 是对的）。
                 * 齿④ 因此同时接受两种合法释放记录；齿⑤ 的「真归还」= sweep 计数 + 删除期增量。 */
            }
        }
    }
    {
        stfs_blk_alloc_diag_t dd;

        memset(&dd, 0, sizeof(dd));
        dd.struct_size = (uint32_t)sizeof(dd);
        (void)stfs_blk_alloc_diag(PW_ALLOC_CTX(v), &dd);
        printf("    alloc: 写+删之后 reserved_total=%llu released=%llu used=%llu held=%llu "
               "no_space=%llu\n",
               (unsigned long long)dd.reserved_total, (unsigned long long)dd.released_total,
               (unsigned long long)dd.used_clusters, (unsigned long long)dd.held_clusters,
               (unsigned long long)dd.reserve_fail_no_space);
        pcheck(dd.reserved_total > 0u,
               "**齿③**：宿主通道**真被用过**（包 70 的 reserve 发过簇，不是只装了没人叫）", NULL);
    }
    /* ③ 分页等价性：必须在**卷仍然有效**时跑（② 是 host_alloc=NULL 的负控，卷已关） */
    (void)pw_case_walk_paging(v, api);
    rc = api->volume_close(v->volume);
    pcheck(rc == STFS_OK, "读写挂载关卷 == OK", prc(rc));
    printf("[ %s ] ① 正例\n", (g_fail == f0) ? " OK " : "FAIL");
    return (g_fail == f0) ? 0 : 1;
}

static int pw_case_negative(pw_env_t *v, const stfs_api_v1_t *api)
{
    stfs_volume_info_t info;
    stfs_status_t rc;
    int f0 = g_fail;
    int reached_write = 0;

    printf("[ RUN  ] ② 反例（负控）：同一条路，host_alloc = NULL ⇒ 写必须**诚实失败**\n");
    v->alloc.ready = 0u;              /* **不重建**分配器：负控要的就是"没有通道" */
    if (pw_env_bind(v) == 0) {
        pcheck(0, "上下文装配（清零重绑）", "装配失败");
        return 1;
    }
    pcheck(v->mctx->host.alloc_clusters == NULL,
           "清零重绑后 host.alloc_clusters == NULL（负控前提；不清零就会拿到上一轮的适配器）", NULL);
    /* 读写挂载（flags=0）+ 无通道：挂载**允许**成功（"NULL ⇒ 只读挂载"是明文语义）。 */
    rc = pw_api_open(v, api, 0u, NULL, "api_write_probe(neg)", &info);
    printf("    neg: volume_open(host_alloc=NULL) rc=%s（挂载成功与否都如实记录）\n", prc(rc));
    if (rc == STFS_OK) {
        stfs_handle_t dh = STFS_HANDLE_INVALID;
        stfs_file_attrs_t at;
        stfs_status_t wrc;
        uint32_t seen = 0u;
        uint32_t pages = 0u;

        reached_write = 1;
        pcheck(v->mctx->host.alloc_clusters == NULL,
               "负控：挂载后 host.alloc_clusters 仍为 NULL（装配层未静默降级/未伪造通道）", NULL);
        memset(&at, 0, sizeof(at));
        wrc = api->dir_create(v->volume, "probe_neg", 0u, 0u, &dh, &at);
        printf("    neg: dir_create rc=%s（返回码原样打出，不解读成成功）\n", prc(wrc));
        pcheck(wrc != STFS_OK,
               "**负控红线**：没有分配回调时 dir_create **不得**返回 OK（写成 OK = 判红）", prc(wrc));
        pcheck(wrc == STFS_ERR_NOT_SUPPORTED || wrc == STFS_ERR_INVALID_ARG ||
               wrc == STFS_ERR_READ_ONLY,
               "负控：失败码是 NOT_SUPPORTED / INVALID_ARG / READ_ONLY（诚实拒绝，非崩溃/非猜成功）",
               prc(wrc));
        pcheck(dh == STFS_HANDLE_INVALID, "负控：失败调用不返回伪句柄", NULL);
        {
            int neg_seen = pw_enum_find(api, v->volume, "probe_neg", &seen, &pages);

            pcheck(neg_seen == 0,
                   "负控：失败的 probe_neg **不可见**（不留半成品对象）",
                   (seen != 0u) ? "枚举里有条目（见上条目数）" : NULL);
            printf("    neg: 失败后枚举 条目=%u 页=%u found=%d\n", (unsigned)seen,
                   (unsigned)pages, neg_seen);
        }
        rc = api->volume_close(v->volume);
        pcheck(rc == STFS_OK, "负控关卷 == OK", prc(rc));
    } else {
        pcheck(rc == STFS_ERR_NOT_SUPPORTED || rc == STFS_ERR_INVALID_ARG,
               "负控：无通道时开卷**如实拒绝**（也是诚实行为，但测不到写入这一半）", prc(rc));
    }
    if (reached_write == 0) {
        printf("    neg: 未走到写路径（挂载即被如实拒绝）——按原始返回码记录，不粉饰\n");
    }
    printf("[ %s ] ② 反例（负控）\n", (g_fail == f0) ? " OK " : "FAIL");
    return (g_fail == f0) ? 0 : 1;
}

/* ==========================================================================
 * §6 main
 * ========================================================================== */

int main(int argc, char **argv)
{
    pw_env_t v;
    const stfs_api_v1_t *api = NULL;
    stfs_status_t rc;
    const char *image = PW_DEFAULT_IMAGE;
    uint64_t sectors = (uint64_t)PW_DEFAULT_SECTORS;
    uint32_t cluster = PW_DEFAULT_CLUSTER;
    int bad = 0;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) {
            image = argv[++i];
        } else if (strcmp(argv[i], "--sectors") == 0 && i + 1 < argc) {
            sectors = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--cluster") == 0 && i + 1 < argc) {
            cluster = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            return 2;
        }
    }
    if (sectors == 0u || cluster == 0u) {
        fprintf(stderr, "--sectors / --cluster 必须 > 0\n");
        return 2;
    }

    printf("api_write_probe —— 「公开 API 装配卷 ⇒ 真的能写」端到端取证\n");
    printf("image=%s  sectors=%llu  cluster=%u\n", image, (unsigned long long)sectors,
           (unsigned)cluster);

    memset(&v, 0, sizeof(v));
    v.image_path = image;
    v.cluster_size = cluster;
    v.declared_sectors = sectors;

    /* ① 介质：物化 + 打开（真镜像路径；**不用**不存在的设备名）。 */
    pcheck(pw_medium(image, sectors) != 0, "镜像物化（逐块写零，非 truncate）", image);
    memset(&v.uctx, 0, sizeof(v.uctx));
    memset(&v.dev, 0, sizeof(v.dev));
    rc = stfs_sp_user_open(image, &v.uctx, &v.dev, &v.devh);
    pcheck(rc == STFS_OK, "stfs_sp_user_open 打开真镜像设备", prc(rc));
    if (rc != STFS_OK) {
        printf("==== 探针无法继续（介质打不开）：失败 %d 项，共 %d 项检查 ====\n", g_fail, g_checks);
        return g_fail;
    }
    v.volume_sectors = (v.declared_sectors != 0u &&
                        v.declared_sectors < v.uctx.capacity_sectors)
                           ? v.declared_sectors
                           : v.uctx.capacity_sectors;
    printf("medium: capacity=%llu 扇区（%llu MiB）  卷视图=%llu 扇区\n",
           (unsigned long long)v.uctx.capacity_sectors,
           (unsigned long long)(v.uctx.capacity_sectors * PW_SECTOR / (1024u * 1024u)),
           (unsigned long long)v.volume_sectors);

    /* ② 40 的暂存 / 槽 + 调用方上下文缓冲（适配器装在尾部 ⇒ 多留 64 B 余量）。 */
    v.st_scratch = (uint8_t *)malloc(cluster);
    v.bmp_words = (uint8_t *)malloc((size_t)PW_BMP_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v.stage = (uint8_t *)malloc((size_t)STFS_META_STAGE_BYTES(cluster - 8u));
    v.obj_scratch = (uint8_t *)malloc((size_t)STFS_META_OBJ_SCRATCH_BYTES(cluster - 8u));
    v.slots = (stfs_meta_handle_slot_t *)malloc(sizeof(stfs_meta_handle_slot_t) * PW_SLOT_CAP);
    v.raw_bytes = (uint32_t)(stfs_meta_context_size() + 64u);
    v.raw = (uint8_t *)calloc(1u, (size_t)v.raw_bytes);
    pcheck(v.st_scratch != NULL && v.bmp_words != NULL && v.stage != NULL &&
           v.obj_scratch != NULL && v.slots != NULL && v.raw != NULL,
           "宿主内存（30 暂存 / 位图槽 / 40 暂存 / 对象暂存 / 句柄槽 / 调用方上下文）", NULL);
    if (v.st_scratch == NULL || v.bmp_words == NULL || v.stage == NULL ||
        v.obj_scratch == NULL || v.slots == NULL || v.raw == NULL) {
        printf("==== 探针无法继续（宿主内存不足）====\n");
        return g_fail;
    }

    /* ③ 格式化：D0 的工具侧入口 + **独立**上下文；宿主回调如实不装（格式化不需要发簇）。 */
    {
        stfs_meta_context_t fctx;
        d0_format_request_t req;
        d0_format_result_t res;
        uint8_t *fscratch = (uint8_t *)malloc(cluster);
        uint8_t *fbmp = (uint8_t *)malloc((size_t)PW_BMP_SLOTS *
                                          STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);

        pcheck(fscratch != NULL && fbmp != NULL, "格式化用的 30 暂存 / 位图槽内存", NULL);
        if (fscratch == NULL || fbmp == NULL) {
            printf("==== 探针无法继续（格式化内存不足）====\n");
            return g_fail;
        }
        memset(&fctx, 0, sizeof(fctx));
        fctx.struct_size = (uint32_t)sizeof(fctx);
        fctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
        fctx.storage.safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
        fctx.storage.safe.device = v.devh;
        fctx.storage.safe.cluster_size = cluster;
        fctx.storage.safe.io_timeout_ms = (uint32_t)STFS_SAFEPATH_IO_TIMEOUT_MS;
        fctx.storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
        fctx.storage.cluster_scratch = fscratch;
        fctx.storage.cluster_scratch_bytes = cluster;
        fctx.storage.cache_memory = fbmp;
        fctx.storage.cache_slots = PW_BMP_SLOTS;
    fctx.storage.cache_bytes = (uint32_t)((uint64_t)PW_BMP_SLOTS * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
        fctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
        fctx.storage.geometry.cluster_size = cluster;
        fctx.storage.partition_sectors = v.volume_sectors;
        fctx.host.struct_size = (uint32_t)sizeof(stfs_meta_host_fns_t);
        fctx.host.cookie = NULL;   /* 格式化不装分配通道：如实不猜（见 D0 d0_volume_format） */

        memset(&req, 0, sizeof(req));
        req.struct_size = (uint32_t)sizeof(req);
        req.cluster_size = cluster;
        req.root_log_cluster = PW_ROOT_LOG_CLUSTER;
        req.checkpoint_cluster = PW_CHECKPOINT_CLUSTER;
        req.crossfile_start_cluster = PW_CROSSFILE_START;
        req.crossfile_clusters = PW_CROSSFILE_CLUSTERS;
        req.journal_total_bytes = UINT64_C(65536);
        req.vol_attrs = STFS_VOLATTR_HAS_SECONDARY_LEDGER;
        for (i = 0; i < 16; i++) {
            req.uuid[i] = (uint8_t)(0x30u + (unsigned)i);
        }
        stfs_fx_guid_to_bytes(req.fs_type_guid, STFS_GPT_TYPE_GUID);
        (void)strncpy(req.label, "APIWRITE", sizeof(req.label) - 1u);
        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        rc = d0_format_volume(&fctx, &req, v.volume_sectors, &res);
        pcheck(rc == STFS_OK, "格式化 d0_format_volume == OK", prc(rc));
        pcheck(res.format_rc == 0, "包 40 的格式化返回码 == 0", NULL);
        printf("format: rc=%s 40rc=%d volume_sectors=%llu\n", prc(rc), (int)res.format_rc,
               (unsigned long long)res.volume_sectors);
        free(fscratch);
        free(fbmp);
        if (rc != STFS_OK) {
            printf("==== 探针无法继续（格式化失败）====\n");
            (void)stfs_sp_user_close(v.devh);
            return g_fail;
        }
    }

    /* ④ 公开接口表：唯一入口 `stfs_query_interface`。 */
    rc = stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &api);
    pcheck(rc == STFS_OK, "stfs_query_interface(1,6) == OK", prc(rc));
    pcheck(api != NULL, "接口表非 NULL", NULL);
    if (api != NULL) {
        pcheck(api->struct_size >= (uint32_t)sizeof(stfs_api_v1_t),
               "接口表自述尺寸 >= sizeof(stfs_api_v1_t)", NULL);
        pcheck((uint32_t)api->abi_minor == (uint32_t)STFS_ABI_MINOR && api->abi_major == STFS_ABI_MAJOR,
               "接口表自述 ABI == 1.6（host_alloc 所在的那一版）", NULL);
        pcheck(offsetof(stfs_volume_open_options_t, host_alloc) > 0u,
               "选项结构里确有 host_alloc 这一格（缺口的反面）", NULL);
        pcheck(sizeof(stfs_host_alloc_fns_t) > 0u && offsetof(stfs_host_alloc_fns_t, now_ns) > 0u,
               "公开通道结构有 alloc/free/now_ns（且**没有** query_states/space_used）", NULL);
        printf("api:   struct_size=%u abi=%u.%u host_alloc@%u host_fns=%u B\n",
               (unsigned)api->struct_size, (unsigned)api->abi_major, (unsigned)api->abi_minor,
               (unsigned)offsetof(stfs_volume_open_options_t, host_alloc),
               (unsigned)sizeof(stfs_host_alloc_fns_t));
        bad |= pw_case_positive(&v, api);
        bad |= pw_case_negative(&v, api);
    } else {
        bad = 1;
    }

    /* ⑤ 收尾。 */
    free(v.alloc.scratch);
    free(v.raw);
    free(v.slots);
    free(v.st_scratch);
    free(v.bmp_words);
    free(v.stage);
    free(v.obj_scratch);
    (void)stfs_sp_user_close(v.devh);

    if (bad != 0 || g_fail != 0) {
        printf("==== API 写取证：失败 %d 项，共 %d 项检查 ====\n", g_fail, g_checks);
        return g_fail;
    }
    printf("==== API 写取证：通过 %d 项，失败 0 项 ====\n", g_checks);
    return 0;
}
