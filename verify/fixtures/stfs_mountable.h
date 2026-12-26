/*
 * stfs_mountable.h — 共享夹具：**可挂载卷**（建卷 → 挂载 → 建目录/文件 → 删除）
 * ============================================================================
 * 归属：实现仓 `verify/fixtures/`（共享工程设施，不属任何实现包的交付面）。
 *
 * 为什么需要它（2026-11-13，Lead 裁定 (a)）：
 *   `stfs_fixture.c` 只到"**最小可读**镜像"（总账 + 引导表 + 内核文件，**没有元数据表**），
 *   而"已挂载且有可渗透子树"是**多个判据的共同前提**（渗透调度 pending/batch、
 *   reclaim/compact/defrag 的决策面、05 的目录/文件面端到端……），于是每个包都在
 *   各自的测试里重造一遍挂载器 —— 这是漂移之源。
 *
 * **怎么造一个可挂载卷（最小步骤，也是本文件的实现顺序）**：
 *   1. 零镜像（`calloc`，默认 128 MiB / 512 B 扇区）+ 包 20 设备（`stfs_fx_init` 复用）；
 *   2. 填 40 的挂载上下文：`storage.safe`（device / cluster_size / timeout / max_depth）、
 *      `storage`（cluster_scratch / cache_memory）、`stage_memory`、`obj_scratch`、`host`；
 *   3. **分配器边界必须在挂载之前就位**（挂载期建表就会申请簇）：用包 30 的
 *      `stfs_st_geometry_default()` 算出簇数上界；
 *   4. `stfs_meta_ledger_format()` 写总账（root_log_cluster / checkpoint / crossfile 三个地址是
 *      **格式约定**，不由夹具发明）；
 *   5. `stfs_meta_volume_open(..., flags = STFS_META_OPEN_INIT_TABLES)` ⇒ 表不存在时**自动建表**
 *      （`ledger.c:2245-2261`：`tables_present == 0 && !read_only && INIT_TABLES` ⇒
 *      `stfs_meta_tables_create()`，并置 `status.tables_created = 1`）。
 *      ⚠️ 不设这个标志且卷上没有表 ⇒ 挂载**失败**（不是"静默只读"）。
 *   6. 之后就能用 40 的公开面建目录/文件；删除后 `stfs_meta_tree_pending() > 0` 即"可渗透态"。
 *
 * 纪律：
 *   · **只用公开面**（30 的几何推导 + 40 的 format/open/close）。夹具**不碰**任何
 *     `*_internal.h`，也**不要求**生产代码为测试开口子（无 `for_test` 开关）；
 *   · 设备复用 `stfs_fx_volume_t`（20 的指针即句柄），便于与其它夹具共用注入旋钮；
 *   · 上下文内存由调用方给（`ctx_storage`/`ctx_size`），与 40 的"调用方提供内存"约定一致；
 *   · 全部返回 `stfs_status_t`：失败**原样上浮**，不吞成"看起来挂上了"。
 */
#ifndef STFS_MOUNTABLE_H
#define STFS_MOUNTABLE_H

#include "stfs_fixture.h"   /* 20 的设备 + 镜像（指针即句柄） */
#include "stfs.h"
#include "meta.h"           /* 40 的公开挂载面（夹具的消费者，不是实现） */

#ifdef __cplusplus
extern "C" {
#endif

#define STFS_MNT_DEFAULT_SECTORS 262144u   /* 128 MiB，与 stfs_fixture 同量级 */
#define STFS_MNT_DEFAULT_CLUSTER 4096u

/** 可挂载卷（一次分配，之后 `stfs_mnt_open`/`stfs_mnt_close` 可反复重挂）。 */
typedef struct stfs_mnt {
    stfs_fx_volume_t fx;          /**< 镜像 + 包 20 设备（dev.cookie = &fx） */
    uint8_t         *image;       /**< 零镜像 */
    uint64_t         sectors;
    uint32_t         cluster_size;

    uint8_t         *stage;
    uint32_t         stage_bytes;
    uint8_t         *obj_scratch;
    uint32_t         obj_scratch_bytes;
    uint8_t         *st_scratch;
    uint32_t         st_scratch_bytes;
    uint8_t         *cache;
    uint32_t         cache_slots;

    void            *ctx_storage; /**< 调用方给：≥ sizeof(stfs_meta_context_t) */
    uint32_t         ctx_size;
    stfs_handle_t    volume;      /**< 挂载成功后的卷句柄（= 挂载上下文地址） */
    int              open;

    /* 极简顺序分配器（夹具用；"归还"记入 free_calls 以便判据观测） */
    uint64_t         alloc_next;
    uint64_t         alloc_limit;
    uint32_t         free_calls;
} stfs_mnt_t;

/** 1) 建镜像 + 设备 + 缓冲（不清零调用方内存以外的东西；不挂载）。 */
stfs_status_t stfs_mnt_init(stfs_mnt_t *m, uint64_t sectors, uint32_t cluster_size,
                            void *ctx_storage, uint32_t ctx_size);

/** 2) 格式化（写总账）。可在 init 之后单独调用，便于"半格式化"的负对照。 */
stfs_status_t stfs_mnt_format(stfs_mnt_t *m, const char *label,
                              stfs_cluster_t root_log_cluster,
                              stfs_cluster_t checkpoint_cluster);

/** 3) 挂载。`meta_flags` 传 0 = 不建表（卷上没有表 ⇒ 挂载会失败，这是负对照的入口）；
 *  传 `STFS_META_OPEN_INIT_TABLES` = 空卷建表（夹具默认）。 */
stfs_status_t stfs_mnt_mount(stfs_mnt_t *m, uint32_t meta_flags);

/** 4) 卸载（可再挂）。 */
void stfs_mnt_unmount(stfs_mnt_t *m);

/** 5) 释放全部内存（含镜像）。 */
void stfs_mnt_release(stfs_mnt_t *m);

/** 挂载上下文（40 的 `stfs_meta_context_t`；句柄槽等需要它的公开面要用）。 */
stfs_meta_context_t *stfs_mnt_ctx(stfs_mnt_t *m);

/** 从**尾部**保留 `count` 个簇给夹具自己用（例如给自己造一块日志区），返回首簇；
 *  不够 ⇒ 0。保留簇不会被 40 的分配器再发出去（边界是夹具给的，这是它的正当权利）。 */
uint64_t stfs_mnt_reserve_tail(stfs_mnt_t *m, uint64_t count);

/** 卷句柄（未挂载 ⇒ STFS_HANDLE_INVALID）。 */
stfs_handle_t stfs_mnt_volume(const stfs_mnt_t *m);

/** 夹具的簇状态通道：`first < alloc_next` ⇒ USED，其余 FREE（顺序分配器的诚实近似）。
 *  用途：给"归还落地了吗"这类判定提供输入（测试侧本来就要判断自己造的状态）。 */
stfs_status_t stfs_mnt_query_states(void *cookie, uint64_t first_cluster, uint32_t count,
                                    uint8_t *out_states);

#ifdef __cplusplus
}
#endif

#endif /* STFS_MOUNTABLE_H */