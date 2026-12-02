/*
 * cow.c — StFS 开发包 40（元数据引擎）：元数据对象与写时复制
 * ============================================================================
 *
 * 本文件管三件事：
 *   1. **元数据对象**（`stfs_meta_object_*`）：组装/落盘/读回/校验/回收。
 *      对象 = 连续簇区间上的 [头 72 B][载荷]；头由本包 CRC32C 覆盖，
 *      载荷由包 30 的每簇簇头 CRC32C 覆盖（分层，不重复也不留盲区）。
 *   2. **改动集提交**（`stfs_meta_edit_commit`）：全包唯一的元数据落盘路径。
 *   3. **分配闸门**（`stfs_meta_alloc_clusters`）：先过包 30 的紧急保留闸门
 *      （`INV-8`，检查在**分配之前**），再问宿主分配回调要一段连续簇。
 *
 * 为什么 CoW 是"写新簇 + 换指针"而不是"就地改"：
 *   提交前旧版本必须可读（开发包 40 关键设计点 3）。就地改会破坏这一点，
 *   且一旦写失败就同时毁掉新旧两个版本。于是新版本先落到**没有任何指针指向**
 *   的新簇上，最后一步才在总账里换指针——这个顺序本身就是原子性。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "meta_internal.h"

/*
 * ★ 长期能力（维护者 2026-11-13）：把 `-6`（CORRUPT）钉到具体返回点。**默认关闭**。
 * 用法：构建时加 `-DSTFS_META_TRACE_CORRUPT` ⇒ 每个 CORRUPT 返回点先打 `[CORRUPT] <file>:<行号>`，
 *   然后**照常返回**（不改语义）。宏包住 return：否则 `if (x) return ...;` 这种无花括号分支会变成
 *   两条语句 ⇒ return 无条件执行 ⇒ 语义被改。默认关：freestanding（驱动/T20）没有 stdio。
 */
#ifdef STFS_META_TRACE_CORRUPT
#include <stdio.h>
#define STFS_RET_CORRUPT()                                                     \
    do {                                                                       \
        (void)fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__);        \
        return STFS_ERR_CORRUPT;                                               \
    } while (0)
#else
#define STFS_RET_CORRUPT() return STFS_ERR_CORRUPT
#endif

/*
 * ★ 覆盖面补丁（维护者 2026-11-13）：`STFS_RET_CORRUPT()` 只替换 `return STFS_ERR_CORRUPT;`，
 *   **漏掉两类形态**：三元式（`cond ? rc : STFS_ERR_CORRUPT`）与强转式（`return (int32_t)STFS_ERR_CORRUPT;`）。
 *   这两个宏补上那两类，**不改控制流**（三元仍是三元、return 仍是 return）。
 *   `STFS_CORRUPT_CODE()` 是可嵌入表达式的**逗号式**：先打 trace，再取 CORRUPT 的值。
 */
#ifdef STFS_META_TRACE_CORRUPT
#define STFS_TRACE_CORRUPT()                                                   \
    (void)fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__)
#define STFS_CORRUPT_CODE()                                                    \
    (fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__), STFS_ERR_CORRUPT)
#else
#define STFS_TRACE_CORRUPT() ((void)0)
#define STFS_CORRUPT_CODE() STFS_ERR_CORRUPT
#endif

/* ==========================================================================
 * 1. 校验：对象头 / 表容器头
 * ========================================================================== */

stfs_status_t stfs_meta_object_head_check(const stfs_meta_object_head_t *head,
                                          uint32_t expected_kind,
                                          uint32_t payload_bytes)
{
    uint32_t crc, max_payload;

    if (head->magic != STFS_META_OBJECT_MAGIC) {
        STFS_RET_CORRUPT();
    }
    if (head->struct_size != (uint32_t)sizeof(stfs_meta_object_head_t)) {
        STFS_RET_CORRUPT();
    }
    if (head->version != STFS_META_FORMAT_VERSION) {   /* v3：旧格式显式拒绝 */
        STFS_RET_CORRUPT(); /* 版本不符即不采信（格式升级路径） */
    }
    if (head->kind == 0u) {
        STFS_RET_CORRUPT();
    }
    if (expected_kind != 0u && head->kind != expected_kind) {
        STFS_RET_CORRUPT(); /* 错对象：拿 A 的指针读出了 B */
    }
    if (head->cluster_count == 0u || head->cluster_count > STFS_META_OBJECT_MAX_CLUSTERS) {
        STFS_RET_CORRUPT();
    }
    if (head->gen == 0u) {
        STFS_RET_CORRUPT(); /* 世代号 0 是非法值（10-公共约定 §6） */
    }
    if (payload_bytes <= STFS_META_OBJECT_HEAD_BYTES) {
        STFS_RET_CORRUPT();
    }
    max_payload = head->cluster_count * payload_bytes - STFS_META_OBJECT_HEAD_BYTES;
    if (head->payload_len > max_payload) {
        STFS_RET_CORRUPT(); /* 长度越界：不按"截断读取"糊过去 */
    }
    crc = stfs_sp_crc32c((const uint8_t *)head,
                         offsetof(stfs_meta_object_head_t, crc32c));
    if (crc != head->crc32c) {
        STFS_RET_CORRUPT();
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_table_head_check_magic(const stfs_meta_table_head_t *head,
                                               uint64_t expected_magic, uint32_t expected_kind,
                                               uint32_t entry_bytes,
                                               uint32_t expected_capacity,
                                               uint32_t payload_len)
{
    uint64_t used_need, full_need;

    if (entry_bytes == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (head->magic != expected_magic) {
        STFS_RET_CORRUPT();
    }
    if (head->struct_size != (uint32_t)sizeof(stfs_meta_table_head_t)) {
        STFS_RET_CORRUPT();
    }
    if (head->version != STFS_META_FORMAT_VERSION) {   /* v3：旧格式显式拒绝 */
        STFS_RET_CORRUPT();
    }
    if (head->kind != expected_kind) {
        STFS_RET_CORRUPT();
    }
    if (head->capacity != expected_capacity) {
        STFS_RET_CORRUPT(); /* 容量不符：布局不同，拒不按"能读多少算多少" */
    }
    if (head->count > head->capacity) {
        STFS_RET_CORRUPT();
    }
    if (head->reserved0 != 0u) {
        STFS_RET_CORRUPT();
    }
    /*
     * 载荷长度：**按已用前缀编码**（容量批次新增），不再要求"等于整表容量"。
     *
     * 下界 = 容器头 + `count` 条已用条目（少一条即截断 ⇒ CORRUPT）；
     * 上界 = 容器头 + `capacity` 条（旧编码写出的"整表"仍被接受 ⇒ 向后兼容）；
     * 且必须落在条目边界上（余数非零 ⇒ 长度被绕过 / 条目宽度不符 ⇒ CORRUPT）。
     * `capacity` 仍是行数权威：篡改它一律 CORRUPT，绝不"能读多少算多少"。
     */
    used_need = (uint64_t)sizeof(stfs_meta_table_head_t) +
                (uint64_t)head->count * (uint64_t)entry_bytes;
    full_need = (uint64_t)sizeof(stfs_meta_table_head_t) +
                (uint64_t)expected_capacity * (uint64_t)entry_bytes;
    if ((uint64_t)payload_len < used_need || (uint64_t)payload_len > full_need) {
        STFS_RET_CORRUPT();
    }
    if (((uint64_t)payload_len - (uint64_t)sizeof(stfs_meta_table_head_t)) %
            (uint64_t)entry_bytes != 0u) {
        STFS_RET_CORRUPT();
    }
    return STFS_OK;
}

/**
 * 旧入口 = 上面核的**委托**（B2 步骤 2 · 小步 ①）。
 *
 * 行为**逐字不变**：只是把写死的 `STFS_META_TABLE_MAGIC` 作为期望魔数传下去。
 * 为什么保留它而不是让调用方统统改传魔数：元数据表侧有 6 处调用点
 * （`ledger.c`/`subject.c`/`test_capacity.c`），它们没有"两种魔数"这回事；
 * 保留单一入口 ⇒ 那 6 处**一个字节都不动**（判据只增不减：校验本身就是同一个函数）。
 */
stfs_status_t stfs_meta_table_head_check(const stfs_meta_table_head_t *head,
                                         uint32_t expected_kind, uint32_t entry_bytes,
                                         uint32_t expected_capacity,
                                         uint32_t payload_len)
{
    return stfs_meta_table_head_check_magic(head, STFS_META_TABLE_MAGIC, expected_kind,
                                           entry_bytes, expected_capacity, payload_len);
}

/* ==========================================================================
 * 2. 对象：组装 / 落盘 / 读回 / 回收
 * ========================================================================== */

uint32_t stfs_meta_object_clusters_for(uint32_t payload_len, uint32_t payload_bytes)
{
    uint64_t total;

    if (payload_bytes <= STFS_META_OBJECT_HEAD_BYTES) {
        return 0u;
    }
    total = (uint64_t)payload_len + (uint64_t)STFS_META_OBJECT_HEAD_BYTES;
    return (uint32_t)((total + payload_bytes - 1u) / payload_bytes);
}

stfs_status_t stfs_meta_object_build(const stfs_meta_object_desc_t *desc,
                                     const uint8_t *payload, uint32_t payload_len,
                                     uint8_t *content, uint32_t content_bytes,
                                     uint32_t payload_bytes, uint32_t *out_clusters)
{
    stfs_meta_object_head_t head;
    uint32_t clusters;
    size_t total;

    if (desc == NULL || content == NULL || payload_bytes <= STFS_META_OBJECT_HEAD_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    if (payload_len != 0u && payload == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    clusters = stfs_meta_object_clusters_for(payload_len, payload_bytes);
    if (clusters == 0u || clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
        return STFS_ERR_BUFFER_TOO_SMALL; /* 对象放不进单对象簇数上限 */
    }
    total = (size_t)clusters * (size_t)payload_bytes;
    if ((size_t)content_bytes < total) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }

    /*
     * 整块清零再填充：尾部零填充不是"顺手"——包 30 的整簇写要求
     * buf_len ≥ payload_bytes，即末簇必须**整簇**给出；不填零就会把
     * 上一轮的垃圾写进盘上的未用区（不是错误，但是不可复现的字节）。
     *
     * **就地组装例外**（C-46 主体表分片链）：分片的载荷已经在
     * `content + 72` 处备好（`subject.c::subj_materialize_shard`），
     * 此时只清对象头区与尾部，跳过拷贝（否则 memcpy 会自己覆盖自己）。
     */
    memset(content, 0, STFS_META_OBJECT_HEAD_BYTES);
    if ((size_t)STFS_META_OBJECT_HEAD_BYTES + payload_len < total) {
        memset(content + STFS_META_OBJECT_HEAD_BYTES + payload_len, 0,
               total - STFS_META_OBJECT_HEAD_BYTES - payload_len);
    }

    memset(&head, 0, sizeof(head));
    head.magic = STFS_META_OBJECT_MAGIC;
    head.struct_size = (uint32_t)sizeof(head);
    head.version = STFS_META_FORMAT_VERSION;
    head.kind = desc->kind;
    head.flags = desc->flags;
    head.id = desc->id;
    head.gen = (desc->gen == 0u) ? 1u : desc->gen; /* 0 为非法世代号，兜底为 1 */
    head.epoch = desc->epoch;
    head.payload_len = payload_len;
    head.cluster_count = clusters;
    head.owner_a = desc->owner_a;
    head.owner_b = desc->owner_b;
    head.crc32c = stfs_sp_crc32c((const uint8_t *)&head,
                                 offsetof(stfs_meta_object_head_t, crc32c));

    memcpy(content, &head, sizeof(head));
    if (payload_len != 0u && payload != content + STFS_META_OBJECT_HEAD_BYTES) {
        memcpy(content + sizeof(head), payload, payload_len);
    }
    *out_clusters = clusters;
    return STFS_OK;
}

stfs_status_t stfs_meta_object_write_prepared(stfs_meta_context_t *ctx,
                                              stfs_cluster_t cluster, uint32_t clusters,
                                              const uint8_t *content)
{
    stfs_status_t rc;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC ||
        ctx->state != STFS_META_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (content == NULL || clusters == 0u || clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * B9（步骤⑥）：**同一个对象的 K 簇一次调用**（范围写），替代原来的逐簇循环。
     *
     * **诚实的收益口径**（不夸大）：设备 IO 条数**不变**，仍是每簇一次。原因是聚合的
     * 下界落在包 30 的公开面：整簇写（`len == payload_bytes`）走
     * `st_write_cluster_span` 的快路（memcpy + 封簇头 + 一次多扇区写，**不读**），
     * 而范围写内部同样按簇推进。省下的是**调用次数与往返**（K → 1，K 最大 128），
     * 不是设备写条数；要再往下压，需要包 30 提供"连续多簇一次设备写"的**公开**入口
     * （本层不替它发明，也不去碰它的包内共享面）。
     *
     * **为什么不用 `stfs_st_batch_run`**：它会为整批推进包 30 的 `commit_seq` 并累加
     * `batches_committed`——那是环/确认序号语义。而本层的提交点是**总账写入**
     * （`stfs_meta_edit_commit` 的 D 段，屏障只插在它之前）：在提交点之前替 30 推进
     * "已提交序号"等于谎报提交。范围写没有这类副作用，错误分类与逐簇写完全一致
     * （终局错误由包 30 分类：TIMEOUT / CORRUPT / INTEGRITY_UNCERTAIN…）。
     *
     * 载荷在 `content` 里本就是连续的（每簇 `payload_bytes`），对象起始簇也连续
     * （`stfs_meta_alloc_clusters` 给的是连续段）⇒ 偏移与长度一一对应。
     */
    if ((uint64_t)clusters * (uint64_t)ctx->payload_bytes > 0xFFFFFFFFu) {
        return STFS_ERR_INVALID_ARG; /* 加性防溢出闸门：宽度假设不成立就如实拒绝 */
    }
    {
        stfs_st_io_options_t wopts;
        stfs_st_io_result_t wio;

        memset(&wopts, 0, sizeof(wopts));
        wopts.struct_size = (uint32_t)sizeof(wopts);
        wopts.purpose = (uint32_t)STFS_ST_PURPOSE_NORMAL;
        wopts.offset = (uint64_t)cluster * (uint64_t)ctx->payload_bytes;
        wopts.length = (uint32_t)((uint64_t)clusters * (uint64_t)ctx->payload_bytes);
        wopts.buf = (uint8_t *)(uintptr_t)content; /* 包 30 的写面签名非 const；本层只读它 */
        wopts.buf_len = wopts.length;
        wopts.account_bytes = 0u; /* 原地覆盖已分配簇：不申领新空间（INV-8 闸门不适用） */
        memset(&wio, 0, sizeof(wio));
        wio.struct_size = (uint32_t)sizeof(wio);
        rc = stfs_st_write(ctx->storage_handle, &wopts, &wio);
        if (rc != STFS_OK) {
            return rc; /* 终局写错误已由包 30 分类（TIMEOUT/CORRUPT/UNCERTAIN…） */
        }
    }
    return STFS_OK;
}

/**
 * 读对象，并把"失败位置"一并上浮（U2 / 合练 J6-a 的 40 侧那半）。
 *
 * 为什么需要它：数据簇的簇头 CRC 由包 30 校验，失败时它会在 `stfs_st_io_result_t`
 * 里回报**具体簇号**（`bad_cluster`）与**具体 LBA**（`bad_lba`）。本层若不把这两个
 * 字段往上带，上层（50 的修复、B0 的只读诊断）就只能知道"读失败"，无法定位该写哪一块。
 * 因此这里把 30 的 io 结果原样交给调用方——**位置信息不丢**。
 */
stfs_status_t stfs_meta_object_load_reported(stfs_meta_context_t *ctx,
                                             stfs_cluster_t cluster, uint32_t clusters,
                                             uint32_t expected_kind,
                                             stfs_meta_object_head_t *out_head,
                                             const uint8_t **out_payload,
                                             stfs_st_io_result_t *out_io)
{
    uint32_t i;
    stfs_meta_object_head_t head;
    stfs_status_t rc;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC ||
        ctx->state != STFS_META_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (clusters == 0u || clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->obj_scratch == NULL ||
        (uint64_t)ctx->obj_scratch_bytes < (uint64_t)clusters * ctx->payload_bytes) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    for (i = 0; i < clusters; i++) {
        stfs_st_io_result_t io;
        uint8_t *dst = ctx->obj_scratch + (size_t)i * (size_t)ctx->payload_bytes;

        memset(&io, 0, sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        /* 校验档位由调用方（本层）选定：读元数据必须验簇头 CRC32C。 */
        rc = stfs_st_cluster_read(ctx->storage_handle, (stfs_cluster_t)(cluster + i),
                                  dst, ctx->payload_bytes,
                                  (uint32_t)STFS_VERIFY_CRC32C, &io);
        if (rc != STFS_OK) {
            if (rc == STFS_ERR_CORRUPT) {
                ctx->stats.head_crc_failures += 1u;
            }
            if (out_io != NULL) {
                *out_io = io; /* 带上 bad_cluster / bad_lba：失败位置不丢 */
            }
            return rc;
        }
    }
    memcpy(&head, ctx->obj_scratch, sizeof(head));
    rc = stfs_meta_object_head_check(&head, expected_kind, ctx->payload_bytes);
    if (rc != STFS_OK) {
        ctx->stats.head_crc_failures += 1u;
        return rc;
    }
    if (head.cluster_count != clusters) {
        ctx->stats.head_crc_failures += 1u;
        STFS_RET_CORRUPT(); /* 指针与对象自述不符 */
    }
    if (out_head != NULL) {
        *out_head = head;
    }
    if (out_payload != NULL) {
        *out_payload = ctx->obj_scratch + sizeof(stfs_meta_object_head_t);
    }
    ctx->stats.objects_read += 1u;
    return STFS_OK;
}

stfs_status_t stfs_meta_object_load(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                    uint32_t clusters, uint32_t expected_kind,
                                    stfs_meta_object_head_t *out_head,
                                    const uint8_t **out_payload)
{
    /* 不需要失败位置时的便捷入口（与上面同一实现，不复制路径）。 */
    return stfs_meta_object_load_reported(ctx, cluster, clusters, expected_kind,
                                          out_head, out_payload, NULL);
}

stfs_status_t stfs_meta_object_free(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                    uint32_t clusters)
{
    stfs_status_t rc;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (clusters == 0u || cluster == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->host.free_clusters == NULL) {
        return STFS_ERR_NOT_SUPPORTED; /* 没有回收回调：不作"假装回收" */
    }
    rc = ctx->host.free_clusters(ctx->host.cookie, cluster, clusters);
    if (rc != STFS_OK) {
        return rc;
    }
    ctx->stats.clusters_freed += clusters;
    return STFS_OK;
}

/*
 * ★ B10（脚印 + 冷却）的**归还面**入口：删除落成墓碑之后的簇归还。
 *
 * 改前（2026-11-11 库-40 审计）：回收站清扫（`dir.c` 的 recycle commit）直接调
 * `stfs_meta_object_free()` ⇒ 落 `cow.c` 的 `host.free_clusters`，**无脚印、无冷却**。
 * 那正是 `PROPOSAL-小文件合并-B2.md` §7 点名禁止的「绕过 B10 的旁路」，
 * 也是 `handoff-2026-11-11/B10-R-接入报告.md` §4-1 登记的未接点。
 *
 * 现在的行为（两态，都可核）：
 *   ① `host.release_cooled != NULL`（宿主接了 B10 通道）
 *      ⇒ 原样转交调用方给的闸门（本层**不发明**阈值、**不做**比较），
 *        成功即按 `out_reusable` 区分"已归到空闲 / 留在延迟释放"；
 *        失败（闸门入参非法 / 未持有 / 状态表不符…）⇒ **一个簇都不放**，错误码原样上浮。
 *   ② `host.release_cooled == NULL`（宿主没接）
 *      ⇒ 直落 `stfs_meta_object_free()`，并 **`stats.clusters_freed_uncooled += clusters`**。
 *        见 `meta.h` 该回调的契约说明：这里不回退成"拒绝归还"，因为删除是正确性路径，
 *        拒绝 = 空间永不回收；但旁路必须**可见**，故计数。
 */
stfs_status_t stfs_meta_object_release_deleted(stfs_meta_context_t *ctx,
                                               stfs_cluster_t cluster, uint32_t clusters,
                                               uint64_t file_id, uint32_t *out_released)
{
    stfs_status_t rc;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (cluster == 0u || clusters == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out_released != NULL) {
        *out_released = 0u;
    }
    if (ctx->host.release_cooled != NULL) {
        uint8_t reusable = 0u;

        rc = ctx->host.release_cooled(ctx->host.cookie, cluster, clusters, file_id,
                                      (uint32_t)STFS_META_RELEASE_KIND_DELETED_FILE,
                                      &ctx->cooling_gate, &reusable);
        if (rc != STFS_OK) {
            return rc;              /* 真故障：不放，错误码上浮（不谎报"已归还"） */
        }
        if (reusable != 0u) {
            ctx->stats.clusters_freed += clusters;
            if (out_released != NULL) {
                *out_released = clusters;
            }
        } else {
            ctx->stats.orphan_clusters += clusters;   /* 没冷透：留在延迟释放（可查） */
        }
        return STFS_OK;
    }
    rc = stfs_meta_object_free(ctx, cluster, clusters);
    if (rc != STFS_OK) {
        return rc;
    }
    ctx->stats.clusters_freed_uncooled += clusters;
    return STFS_OK;
}

/* ==========================================================================
 * 3. 分配：先过闸门，再问宿主
 * ========================================================================== */

/*
 * 释放类操作的窗口（惰性基础设施，2026-11-13）。
 *   enter/exit 成对、深度计数；exit 里断言归零（归不了零就是有窗口漏恢复）。
 *   当前**没有调用者** ⇒ depth 恒 0 ⇒ 下面的闸门三元退化为原行为（可用 30/40/70 + chain_e2e 回归证明逐字不变）。
 */
void stfs_meta_release_enter(stfs_meta_context_t *ctx)
{
    if (ctx != NULL) {
        ctx->release_op_depth += 1u;
    }
}

void stfs_meta_release_exit(stfs_meta_context_t *ctx)
{
    if (ctx != NULL) {
        if (ctx->release_op_depth > 0u) {
            ctx->release_op_depth -= 1u;
        } else {
            /* 归零还退 ⇒ 有窗口漏 enter 就 exit 了。void 函数不能上浮错误码，
             * 这里夹紧到 0（不让它下溢把闸门永久打开），痕迹由窗口的出口断言负责。 */
            ctx->release_op_depth = 0u;
            ctx->stats.release_exit_underflow += 1u;   /* 夹紧但留痕：窗口成对性错误必须可见 */
        }
    }
}

stfs_status_t stfs_meta_alloc_clusters(stfs_meta_context_t *ctx, uint32_t clusters,
                                       uint32_t purpose, stfs_cluster_t *out_cluster)
{
    stfs_status_t rc;
    uint64_t bytes;

    if (clusters == 0u || out_cluster == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->host.alloc_clusters == NULL) {
        return STFS_ERR_NOT_SUPPORTED; /* 分配归包 70；没有回调就不发明分配器 */
    }
    bytes = (uint64_t)clusters * ctx->ledger.cluster_size;
    /*
     * INV-8 闸门：检查必须在**分配之前**（开发包 30 常见坑 4）。
     * 借用紧急保留必须显式声明 purpose = EMERGENCY（只有"避免缺口不可见"类用途）。
     */
    /*
     * ★ 释放窗口内的小额分配允许借用紧急保留线（2026-11-13）：
     *   删除/截断本身要写一个事务对象，若它也被保留线挡住 ⇒ 卷接近满时**删不掉**，
     *   缺口越滚越大（死锁形态，实测 free=5.1% 时 rm 全部 NO_SPACE）。
     *   三条护栏：① 只在释放窗口内（depth>0）；② 只允许小额（<= BORROW_MAX，超了 fail-closed）；
     *   ③ 借用**可见**（两个计数）。普通写一律不借。
     */
    if (purpose == (uint32_t)STFS_ST_PURPOSE_NORMAL && ctx->release_op_depth > 0u &&
        clusters <= (uint32_t)STFS_META_RELEASE_BORROW_MAX) {
        purpose = (uint32_t)STFS_ST_PURPOSE_EMERGENCY;
        ctx->stats.emergency_allocs_for_release += 1u;
        ctx->stats.emergency_clusters_for_release += (uint64_t)clusters;
    }
    rc = stfs_st_space_check(ctx->storage_handle, bytes, purpose);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = ctx->host.alloc_clusters(ctx->host.cookie, clusters, purpose, out_cluster);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * ★ **R2：分配即登记「未写」**（依据 P1：位置自带定义——"已定义但空"是合法状态）。
     *   新分配的簇在真实介质上可能残留旧数据；过去包 30 的读-改-写前置检查会把这种簇判成
     *   CORRUPT（于是必须"先写一遍全 0"来骗过它 ✗ —— 那是拿内容去表达"已定义"，违反 P1/P2）。
     *   现在改为：由**分配器**把这段位置登记为"未写" ⇒ 包 30 读它得逻辑零、对它部分写无需先读盘 ✓。
     *   放在本闸门内 ⇒ **所有分配者**（文件/对象/目录/快照/主体/格式化）一次性覆盖 ✓（也符合 P3「局部规则生秩序」）。
     *   表满（包 30 返回 NO_SPACE，先做过相邻合并）⇒ **显式退化**为"先写零再写实"这一保守路径 ✓，
     *   退化次数由包 30 记账（`unwritten_fallback_zero`，可观测 ✓）；由工具打印 ⇒ 透明 ✓。
     */
    rc = stfs_st_mark_unwritten(ctx->storage_handle, (stfs_cluster_t)(*out_cluster), clusters);
    if (rc == STFS_ERR_NO_SPACE) {
        uint32_t z;

        for (z = 0u; z < clusters; z++) {
            stfs_st_io_result_t zio;

            memset(&zio, 0, sizeof(zio));
            zio.struct_size = (uint32_t)sizeof(zio);
            rc = stfs_st_cluster_init(ctx->storage_handle,
                                      (stfs_cluster_t)(*out_cluster + z),
                                      (uint32_t)STFS_ST_PURPOSE_NORMAL, &zio);
            if (rc != STFS_OK) {
                return rc;
            }
        }
        return STFS_OK;
    }
    return rc;
}

/* ==========================================================================
 * 3b. 回收日志：被取代的表像簇（让"上一版表像"腾出的洞能被复用）
 *
 * 问题（实测，252 MiB 卷 / 4 KiB 簇 / 连续 80 次 mkdir）：
 *   每次提交都把主体表镜像整张 CoW 成一个**新**对象（`subject_table_cluster`
 *   换指针）。旧像在**提交点之后**被 `stfs_meta_object_free` 归还宿主（阶段 E），
 *   这条纪律本身没错；错在**归还只发生在当次进程内**：宿主分配器（当前由
 *   `tools/stfs_use.c` 的**包 70 分配器适配**承担：发簇走 `stfs_blk_alloc_reserve`、回收走 release + hold/unhold 授权通道，**70 已接线**）下次挂载时按
 *   "水印以下一律视为已用"重建，于是上一次会话归还的洞**再也没人复用** ⇒
 *   新像永远落在水位顶 ⇒ 每次提交的空间增量随主体数线性上升 ⇒ 累计平方式。
 *
 * 做法（两步、都不动磁盘布局，旧读者照常读）：
 *   1) **记账**：新像的主体表容器头 `next_id`（本表不用该字段，快照/子卷表才用）
 *      写入"本次将被取代的那一版表像"的 (首簇, 簇数)。它在本提交的阶段 E 被归还
 *      （`CRC` 由包 30 的簇头覆盖；对象头/容器头校验都不看 `next_id`，故旧读者不受影响）。
 *   2) **授权（只在挂载期，且只在一次提交内有效）**：
 *      `ledger.c::led_mount_reclaim_gate` 在**读写挂载时、本会话任何分配之前**问一次
 *      宿主 `query_states`：全报"已用"⇒ 位图把这一段当占用 ⇒ 本会话的分配器
 *      **发不出它** ⇒ 授权本会话复用一次（保留记录）；否则（报空闲/问不到/有快照/
 *      越界/等于当前表像）立刻把记录清 0 ⇒ 本会话不复用。
 *      阶段 A2b 只在**带授权**时把新像**原地写进那一段**（不调用分配器、不计分配统计：
 *      位置本来就被位图记着占用）⇒ 水位不再被表像顶高。
 *      授权在**同一次提交内自消耗**：阶段 B 之后本文件把内存镜像的 `next_id` 清 0
 *      （落盘的新像里仍是纯记录，见下），故本会话的**后续**提交不会再复用。
 *
 * ★ 根因（实测·数据损坏级，必须写明）：判据不能只看"报没报已用"。
 *   曾有版本在**每次**提交时按 `next_id` + `query_states` 现场判定"可复用"，并把
 *   "挂载期 free 再 alloc 占回来"当作持有手段。两处都错，且都**覆盖过活对象**：
 *   ① 同一会话的第 2 次提交里，`next_id` 已经是第 1 次提交刚在阶段 E 释放的那一段
 *      （阶段 B 写入）；若那段在两次提交之间被**本会话自己的**分配拿走（实测
 *      `putpat /lim/b4096` 的 v2 位置映射块正好落到上一次表像刚腾出的簇 46），
 *      它当然报"已用" ⇒ 旧判据放行 ⇒ 新表像写进 46 ⇒ 覆盖活映射块 ⇒
 *      4096 B 逐字节读回 `CORRUPT`（`use_e2e` 59/1）。**"报已用"不足以证明死区**：
 *      本会话刚分配到的活对象同样报已用。
 *   ② 挂载期 `free_clusters` 再 `alloc_clusters` 想"占回来"：一旦 `got != cl`，
 *      被释放的那段既救不回来（宿主没有"标回已用"的接口）、又可能本来就是活数据 ⇒
 *      之后的文件块落进误放的簇（实测第 29 个 mkdir `rc=-6 CORRUPT`、`ls /` 为空）。
 *   修法即上面两步：**授权只在挂载期（本会话尚未分配任何簇）给出**，且**一次提交内
 *   自消耗**；挂载期**只读**（零释放、零分配）——"水印以下的簇一律已用"这一位图事实
 *   本身就是"拿不走"的保证，不需要再动分配器。
 *
 * 顺序纪律：那一段是在**上一次提交点之后**被释放的（本提交根本没碰它），
 * 比"提交后再释放"更保守；而本次写入发生在新像落盘之前、总账提交点之前，
 * 旧版本（当前表像）在提交前始终可读 ⇒ CoW 语义不变。
 * 崩溃语义：写进死区的新像在总账换指针之前无人引用 ⇒ 提交失败/掉电都只是"白写"。
 *
 * 尺寸分档：新像簇数取 2 的幂（1,2,4,…,128）。理由：洞 = 上一版的像，只有
 * **同一档**才装得下新像；不分档时每跨一次簇边界（每 ~31 条主体）洞就小 1 簇，
 * 新像被迫落回水位顶。分档把"跨档"次数从 ~129 降到 8（8 档：1,2,4,…,128），
 * 且浪费 ≤ 1 倍（≤ 129 簇）。
 *
 * **【B8 复算 2026-10-07】** 上面三处旧值是 **120 B 条目**时代的：每簇行数 4088 ÷ 120 ≈ 34
 * ⇒ 满表（4096 行）= ceil((72 + 48 + 4096×120) / 4088) = **121** 簇。条目放宽为 **128 B** 后
 * （B7 起）：每簇 **31** 行（((4088 − 72) − 48) ÷ 128 = 31），满表簇数 = **129**
 * （`test/test_capacity.c:412` 机器核验、`40-元数据引擎/README.md:173` 同值）。
 * ⇒ 旧值 ~34 / ~121 / ≤121 分别更新为 **~31 / ~129 / ≤129**；"降到 8"是档位数，未变。
 *
 * 有快照时不记也不用：快照冻结的是**当时那一版**表像，旧像可能被快照引用 ⇒
 * 宁可不回收，也不错回收（与本文件阶段 E 的既有判据同源）。
 *
 * 代价（如实）：每次提交最多 1 次 `host.query_states`（≤128 簇状态，栈上，
 * 零动态分配）；且只在**挂载授权过**的**首次**提交上发生 ⇒ 每会话 ≤ 1 次。
 * ========================================================================== */

/** 回收记录：一版被取代的表像占用的簇区间。 */
typedef struct cow_reclaim {
    stfs_cluster_t cluster;   /* 0 = 无记录（未回收） */
    uint32_t       clusters;
} cow_reclaim_t;

/*
 * B7 删除（§H.2 删除优先）：原 `cow_reclaim_pack()` / `cow_reclaim_unpack()` 把
 * （首簇, 簇数）压进**一个 u64**（`(首簇 << 32) | 簇数`）。地址宽度到 u64 之后
 * 需要 64 + 32 = 96 位，再压就会**静默丢掉首簇的高 32 位** ⇒ 两个辅助函数整体删除，
 * 记录改由 `stfs_meta_subject_root_t` 的 `head.next_id`（首簇）与 `reserved0`（簇数）
 * 两个字段直接承载。
 */

/**
 * 记录里的那一段**是否全被分配器当作已用**（0 = 否 / 1 = 是）。
 *
 * 语义（**只有挂载期问出来的结论才算授权**，见 §3b 的根因 ①）：全"已用"说明分配器
 * 把这段当保留区（跨会话重建位图时水印以下一律已用）⇒ 把新表像写进去不会与任何
 * 后来的分配撞车，也不必通知分配器（它本来就认为这段占着）。
 * 报空闲 ⇒ 绝不碰（本会话可能已经把它分给活对象）。
 *
 * 提交期再问一次只是**防御性复核**（授权已经由挂载期给过）：此刻"已用"单独不足以
 * 证明死区，所以它**只能用来否**、不能用来准。
 */
static uint32_t cow_reclaim_is_reserved(stfs_meta_context_t *ctx, const cow_reclaim_t *rc)
{
    uint8_t states[STFS_META_OBJECT_MAX_CLUSTERS];
    uint32_t i;

    if (ctx->host.query_states == NULL || rc->clusters == 0u ||
        rc->clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
        return 0u; /* 问不到状态就不复用：宁可多分配，也不覆盖别人的簇 */
    }
    if (ctx->host.query_states(ctx->host.cookie, (uint64_t)rc->cluster, rc->clusters,
                               states) != STFS_OK) {
        return 0u;
    }
    for (i = 0u; i < rc->clusters; i++) {
        if (states[i] != 2u) { /* 2 = USED（与包 70 `stfs_cluster_state_t` 同值） */
            return 0u;
        }
    }
    return 1u;
}

/**
 * 主体表像占用的簇数（**对象头自述 = 总账指针 = `o->clusters` 三者必须一致**：
 * `stfs_meta_object_load_reported` 逐字校验 `head.cluster_count == clusters`）。
 *
 * 两个用途：
 *   · 尺寸分档（阶段 B）：抬到 2 的幂（1,2,4,…,128）——让下一版新像落得进上一版
 *     腾出的同一档洞；`payload_len` 一字不动（读取侧与容量自测都按 `48 + count×120`，
 *     `stfs_meta_object_head_check` 只要求 `payload_len ≤ 容量`）；
 *   · 落进授权区间（阶段 A2b）：授权到的那一段**整段归新像**（可能比新像需要的多），
 *     自述簇数必须跟着到那一段的簇数，否则读取侧按总账簇数读、头却自述另一个数 ⇒ CORRUPT。
 * 尾簇必须整簇给出：包 30 的整簇写要求 `buf_len ≥ payload_bytes`。
 */
static stfs_status_t cow_table_image_resize(stfs_meta_context_t *ctx,
                                            stfs_meta_edit_object_t *o, uint32_t want)
{
    stfs_meta_object_head_t *head = (stfs_meta_object_head_t *)(void *)o->content;

    if (want < o->clusters || want > STFS_META_OBJECT_MAX_CLUSTERS ||
        (uint64_t)o->content_bytes < (uint64_t)want * (uint64_t)ctx->payload_bytes) {
        return STFS_ERR_BUFFER_TOO_SMALL; /* 放不进：如实报，不改半张表 */
    }
    if (want == o->clusters) {
        return STFS_OK;
    }
    memset(o->content + (size_t)o->clusters * (size_t)ctx->payload_bytes, 0,
           (size_t)(want - o->clusters) * (size_t)ctx->payload_bytes);
    head->cluster_count = want;
    head->crc32c = stfs_sp_crc32c((const uint8_t *)head,
                                  offsetof(stfs_meta_object_head_t, crc32c));
    o->clusters = want;
    return STFS_OK;
}

/** 阶段 B 的分档：把新像抬到 ≥ 自身簇数的最小 2 的幂。 */
static stfs_status_t cow_table_image_fixup(stfs_meta_context_t *ctx,
                                           stfs_meta_edit_object_t *o)
{
    uint32_t want = 1u;

    while (want < o->clusters && want < STFS_META_OBJECT_MAX_CLUSTERS) {
        want <<= 1;
    }
    return cow_table_image_resize(ctx, o, want);
}

/* ==========================================================================
 * 4. 改动集提交：全包唯一的元数据落盘路径
 * ========================================================================== */

/** 在主体表镜像里查主体（返回下标；不存在返回 SUBJECT_UNKNOWN）。 */
static stfs_status_t edit_find_subject(const stfs_meta_context_t *ctx,
                                       const stfs_subject_t *subject,
                                       uint32_t *out_index)
{
    uint32_t i;

    for (i = 0; i < ctx->subject_table.head.count; i++) {
        const stfs_meta_subject_entry_t *e = &ctx->subject_table.entries[i];

        if (e->subject.kind == subject->kind && e->subject.a == subject->a &&
            e->subject.b == subject->b) {
            *out_index = i;
            return STFS_OK;
        }
    }
    return STFS_ERR_SUBJECT_UNKNOWN;
}

/** 该主体是否已在本改动集里登记过受影响（一次提交 = 一次权威变更）。 */
static uint32_t edit_subject_listed(const stfs_meta_edit_t *edit,
                                    const stfs_subject_t *subject)
{
    uint32_t i;

    for (i = 0; i < edit->affected_count; i++) {
        if (edit->affected[i].kind == subject->kind &&
            edit->affected[i].a == subject->a && edit->affected[i].b == subject->b) {
            return 1u;
        }
    }
    return 0u;
}

/**
 * ★ R9：写「file_id → 目录项」反向指针的**唯一实现**（建文件 / 改名 / 移动都走这里）。
 *
 * 写**无条件**（本实现总是写 `format_minor = REVERSE_PTR`，所以这两个字段总是有效）；
 *   读侧才按 `format_minor` 判 —— 这样即使某次 format 没有先 parse 也不会漏写。
 * 找不到行 ⇒ 静默返回（调用方在建行的**同一提交**里调它，行必然在；找不到说明调用方错了，
 *   但这里不改错误语义：写侧失败不该把一次正常提交变成失败）。
 */
void stfs_meta_subject_reverse_ptr_set(stfs_meta_context_t *ctx, const stfs_subject_t *subject,
                                       uint32_t parent_folder_id, uint32_t attrs_slot)
{
    uint32_t index;

    if (ctx == NULL || subject == NULL) {
        return;
    }
    if (edit_find_subject(ctx, subject, &index) != STFS_OK) {
        return;
    }
    ctx->subject_table.entries[index].parent_folder_id = parent_folder_id;
    ctx->subject_table.entries[index].attrs_slot = attrs_slot;
}

/** 一条主体更新（来自改动集对象，或来自"整卷结构变更"的 VOLUME 位）。 */
typedef struct edit_subj_update {
    stfs_subject_t subject;
    uint32_t mode;              /* STFS_META_SUBJ_* */
    uint32_t clusters;          /* 0 = 只动世代，不换对象指针 */
    int32_t object_index;       /* -1 = 非对象来源（VOLUME） */
    uint32_t index;             /* 出参：主体表条目下标 */
    /* R9：反向指针的两个值（只在 `obj_kind == STFS_META_OBJ_FILE` 时被写进行）。
     * 为什么走这条路：`stage_write` 的 `owner_a/owner_b` 参数**本来就在签名里**，
     * 而全仓它们只被主体表的 root/shard 用掉 ⇒ 对 FILE 对象是空闲的。 */
    uint32_t obj_kind;
    uint32_t owner_a;
    uint32_t owner_b;
} edit_subj_update_t;

#define EDIT_MAX_SUBJ_UPDATES (STFS_META_STAGE_SLOTS + 1u)

/** 把改动集摊平成一串主体更新（对象 + 可选的 VOLUME 位）。 */
static uint32_t edit_collect_subjects(const stfs_meta_edit_t *edit,
                                      edit_subj_update_t *updates)
{
    uint32_t i, n = 0u;

    for (i = 0; i < edit->object_count && n < EDIT_MAX_SUBJ_UPDATES; i++) {
        const stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->subject_mode == STFS_META_SUBJ_NONE) {
            continue;
        }
        updates[n].subject = o->subject;
        updates[n].mode = o->subject_mode;
        updates[n].clusters = o->clusters;
        updates[n].object_index = (int32_t)i;
        updates[n].index = 0u;
        updates[n].obj_kind = o->desc.kind;
        updates[n].owner_a = o->desc.owner_a;
        updates[n].owner_b = o->desc.owner_b;
        n += 1u;
    }
    if (edit->bump_volume != 0u && n < EDIT_MAX_SUBJ_UPDATES) {
        memset(&updates[n], 0, sizeof(updates[n]));
        updates[n].subject.kind = (uint32_t)STFS_SUBJECT_VOLUME;
        updates[n].mode = STFS_META_SUBJ_NEW;
        updates[n].object_index = -1;
        n += 1u;
    }
    return n;
}

/**
 * 应用主体更新到主体表镜像（阶段 A）。
 *
 * 三条规则（AC-40.3 / AC-40.4 / AC-40.6 直接钉住它们）：
 *   1. 世代号只在**权威性变更**时递增，且 0 是非法值（首登记即 1）；
 *   2. 一次提交里同一主体只递增一次（去重）→ `affected` 因此"不多不少"；
 *   3. 只有本改动集显式点名的主体才进 `affected`——**绝不**顺手递增 VOLUME。
 *
 * 本阶段**只动世代与登记**，不换对象指针：新簇要到分配之后才知道（阶段 A3）。
 */
static stfs_status_t edit_apply_subjects(stfs_meta_context_t *ctx,
                                        stfs_meta_edit_t *edit,
                                        stfs_meta_commit_result_t *out)
{
    edit_subj_update_t updates[EDIT_MAX_SUBJ_UPDATES];
    uint32_t count, i, pending = 0u;

    count = edit_collect_subjects(edit, updates);

    /*
     * 预检一遍再动手：镜像的改动必须"全做或全不做"。否则一次容量不足就会把镜像
     * 改到一半——内存里的半新半旧比盘上的半写更难发现（盘上有 CRC32C，内存里没有）。
     */
    for (i = 0; i < count; i++) {
        const edit_subj_update_t *u = &updates[i];
        uint32_t index;
        stfs_status_t rc = edit_find_subject(ctx, &u->subject, &index);

        if (rc == STFS_ERR_SUBJECT_UNKNOWN) {
            pending += 1u;
            if (ctx->subject_table.head.count + pending >
                ctx->subject_table.rows_capacity) {
                /*
                 * C-46：上限不再是格式常量，而是**调用方给的行内存**（裁定 §1 ②）。
                 * 装不下就如实拒绝，绝不静默丢弃主体。
                 */
                return STFS_ERR_NO_SPACE;
            }
        } else if (rc != STFS_OK) {
            return rc;
        } else if (u->clusters != 0u &&
                   ctx->subject_table.entries[index].state ==
                       (uint32_t)STFS_SUBJECT_STATE_FROZEN) {
            /* 冻结主体不得接受新写入：明确失败，**不得静默接受**（AC-40.6）。 */
            return STFS_ERR_SUBJECT_FROZEN;
        }
    }

    for (i = 0; i < count; i++) {
        edit_subj_update_t *u = &updates[i];
        stfs_meta_subject_entry_t *e;
        uint32_t index, newly = 0u;
        stfs_status_t rc = edit_find_subject(ctx, &u->subject, &index);

        if (rc == STFS_ERR_SUBJECT_UNKNOWN) {
            index = ctx->subject_table.head.count;
            e = &ctx->subject_table.entries[index];
            memset(e, 0, sizeof(*e));
            e->subject.kind = u->subject.kind;
            e->subject.a = u->subject.a;
            e->subject.b = u->subject.b;
            e->state = (uint32_t)STFS_SUBJECT_STATE_ACTIVE;
            ctx->subject_table.head.count += 1u;
            newly = 1u;
        } else if (rc != STFS_OK) {
            return rc;
        }
        e = &ctx->subject_table.entries[index];
        if (u->obj_kind == (uint32_t)STFS_META_OBJ_FILE) {
            /* R9：**唯一**的行填充点（rename 走同一个实现，见 dir.c） */
            stfs_meta_subject_reverse_ptr_set(ctx, &e->subject, u->owner_a, u->owner_b);
        }

        if (edit->pending_handover != 0u &&
            e->subject.kind == edit->pending_handover_target.kind &&
            e->subject.a == edit->pending_handover_target.a &&
            e->subject.b == edit->pending_handover_target.b) {
            e->handed_over = 1u; /* 移交**完成**：权威方已切 */
        }
        if (edit_subject_listed(edit, &e->subject) == 0u) {
            if (newly != 0u || e->subject.gen == 0u) {
                e->subject.gen = 1u; /* 首次登记即是权威性变更：0 → 1 */
            } else {
                e->subject.gen += 1u;
            }
            if (edit->affected_count >= STFS_META_TXN_MAX_SUBJECTS) {
                return STFS_ERR_TXN_TOO_LARGE;
            }
            edit->affected[edit->affected_count] = e->subject;
            edit->affected_count += 1u;
            out->affected_count += 1u;
        }
        u->index = index;
        if (u->object_index >= 0) {
            stfs_meta_edit_object_t *o = &edit->objects[u->object_index];

            o->subject = e->subject;      /* 回填提交后的世代 */
            o->old_cluster = e->obj_cluster;
            o->old_clusters = e->obj_clusters;
            o->subject_index = (int32_t)index;
        }
    }
    return STFS_OK;
}

/** 阶段 A3：把镜像里的"主体 → 对象"指针换到新版本（总账尚未换，故仍不可见）。 */
static void edit_swap_subject_pointers(stfs_meta_context_t *ctx,
                                      const stfs_meta_edit_t *edit)
{
    uint32_t i;

    for (i = 0; i < edit->object_count; i++) {
        const stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->subject_index < 0) {
            continue;
        }
        if (o->clusters != 0u) {
            ctx->subject_table.entries[o->subject_index].obj_cluster = o->new_cluster;
            ctx->subject_table.entries[o->subject_index].obj_clusters = o->clusters;
        } else if (o->adopt_cluster != 0u) {
            /* 认领式：目标簇早已写好（主体转换逐簇写入），这里只换指针。 */
            ctx->subject_table.entries[o->subject_index].obj_cluster = o->adopt_cluster;
            ctx->subject_table.entries[o->subject_index].obj_clusters = o->adopt_clusters;
        }
    }
}

/**
 * 表的**落盘载荷长度**：容器头 + `count` 条已用条目（容量批次）。
 *
 * 为什么不是 `sizeof(表镜像)`：镜像按**容量**定长（主体表 4096 条 = `STFS_META_SUBJECT_MIRROR_OFFSET` +
 * 4096 × `STFS_META_SUBJECT_ENTRY_BYTES`(128) ≈ 512 KB），若每次都整表落盘，则"每登记一个主体"
 * 都要写这份全量、且在只擦不回收的宿主分配器上按 O(N²) 消耗卷空间。按 `count` 编码后，
 * 一次提交只写"头 + 已用条目"（第 N 个对象时 ≈ N × `STFS_META_SUBJECT_ENTRY_BYTES`），语义与格式不变——`capacity` 仍是行数权威、
 * 读取侧仍逐项校验长度（见 `stfs_meta_table_head_check`）。
 */
static uint32_t edit_table_payload_len(const stfs_meta_table_head_t *head,
                                      uint32_t entry_bytes)
{
    uint64_t n = (uint64_t)sizeof(*head) + (uint64_t)head->count * (uint64_t)entry_bytes;

    /*
     * ★「下一个天花板」登记（B7，2026-10-06）：本函数返回 `uint32_t`，
     *   `n = sizeof(表容器头)(48) + count × entry_bytes` 一旦超过 4 GiB − 1 就只能返回 0；
     *   调用点 `edit_build_mirror_objects()` 见 `payload_len == 0u` 即如实返回
     *   `STFS_ERR_CORRUPT`（`cow.c:879`~`:881`：不落半张表）。真正的表达上限是
     *   对象头的 `payload_len`（u32，`stfs_meta_layout.h:206`）；现实里更紧的是
     *   单对象簇数上限 `STFS_META_OBJECT_MAX_CLUSTERS`（128，`stfs_meta_layout.h:187`）
     *   × `payload_bytes`（4 KiB 簇 = 523 264 B，见 `stfs_meta_layout.h:185`~`:187`）。
     *   要抬升 ⇒ 同时加宽本函数返回类型与对象头 `payload_len`（属格式变更），本批不动。
     */
    if (n > (uint64_t)0xFFFFFFFFu) {
        return 0u; /* 不可达（capacity × entry_bytes 远小于 4 GiB），防御性兜底 */
    }
    return (uint32_t)n;
}

/** 阶段 B：组装"从镜像取内容"的对象（主体表 / 快照表 / 子卷表）。 */
static stfs_status_t edit_build_mirror_objects(stfs_meta_context_t *ctx,
                                              stfs_meta_edit_t *edit)
{
    uint32_t i;

    for (i = 0; i < edit->object_count; i++) {
        stfs_meta_edit_object_t *o = &edit->objects[i];
        const uint8_t *payload = NULL;
        uint32_t payload_len = 0u;
        stfs_status_t rc;

        switch (o->mirror) {
        case STFS_META_MIRROR_SUBJECT_ROOT: {
            /*
             * C-46：主体表的**根索引对象**——盘上权威由"根索引 + 分片"两层组成，
             * 提交点（总账的 `subject_table_cluster`）指向本对象。旧根由 reclaim 的
             * 死区记录归还（`head.next_id`），故本对象不设 `old_cluster`（不二次归还）。
             */
            stfs_meta_subject_root_t *rh;
            uint32_t s, k;
            uint32_t sc = stfs_meta_subject_shard_count_of(ctx,
                                                           ctx->subject_table.head.count);

            o->desc.kind = (uint32_t)STFS_META_OBJ_SUBJECT_TABLE;
            memset(o->content, 0, (size_t)o->clusters * (size_t)ctx->payload_bytes);
            rh = (stfs_meta_subject_root_t *)(void *)(o->content + STFS_META_OBJECT_HEAD_BYTES);
            rh->head.magic = STFS_META_TABLE_MAGIC;
            rh->head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
            rh->head.version = STFS_META_FORMAT_VERSION;
            rh->head.kind = (uint32_t)STFS_META_OBJ_SUBJECT_TABLE;
            rh->head.count = sc;
            rh->head.capacity =
                (o->clusters * ctx->payload_bytes -
                 (uint32_t)offsetof(stfs_meta_subject_root_t, shard)) /
                (uint32_t)sizeof(stfs_cluster_t);
            rh->head.epoch = ctx->subject_table.head.epoch;
            rh->total_rows = ctx->subject_table.head.count;
            /*
             * 回收日志（T8/reclaim §3b）：把"本次将被取代的根索引"记在新根的
             * `head.next_id`（首簇）与 `reserved0`（簇数）两处；下一次提交在分配新根
             * 之前归还宿主（跨会话唯一可复用路径）。
             * 有快照 ⇒ 旧像可能被冻结引用：不记（与阶段 E 同源）。
             *
             * B7：首簇是 64 位地址、簇数另需 32 位，**再也塞不进一个 u64**
             * （旧实现按 `(首簇 << 32) | 簇数` 打包，u64 地址下会静默丢高位）。
             */
            if (stfs_meta_has_snapshots(ctx) == 0u && ctx->subject_chain.cluster != 0u &&
                ctx->subject_chain.clusters != 0u) {
                rh->head.next_id = ctx->subject_chain.cluster;
                rh->reserved0 = ctx->subject_chain.clusters;
            } else {
                rh->head.next_id = 0u;
                rh->reserved0 = 0u;
            }
            for (s = 0u; s < sc; s++) {
                rh->shard[s] = ctx->subject_chain.slots[s].cluster;
            }
            for (k = 0u; k < edit->object_count; k++) {
                const stfs_meta_edit_object_t *so = &edit->objects[k];

                if (so->mirror == (uint32_t)STFS_META_MIRROR_SUBJECT_SHARD &&
                    so->desc.owner_b < sc) {
                    rh->shard[so->desc.owner_b] = so->new_cluster; /* 脏片：换到新簇 */
                }
            }
            payload = o->content + STFS_META_OBJECT_HEAD_BYTES;
            payload_len = (uint32_t)offsetof(stfs_meta_subject_root_t, shard) +
                          sc * (uint32_t)sizeof(stfs_cluster_t);
            break;
        }
        case STFS_META_MIRROR_SUBJECT_SHARD: {
            /* C-46：数据分片（1 簇）。载荷在 stage 阶段已就地物化。 */
            const stfs_meta_table_head_t *sh;

            o->desc.kind = (uint32_t)STFS_META_OBJ_SUBJECT_TABLE;
            payload = o->content + STFS_META_OBJECT_HEAD_BYTES;
            sh = (const stfs_meta_table_head_t *)(const void *)payload;
            payload_len = (uint32_t)sizeof(*sh) +
                          sh->count * STFS_META_SUBJECT_ENTRY_BYTES;
            break;
        }
        case STFS_META_MIRROR_SUBJECT:
            /*
             * v1 单对象整表（兼容路径）：本批不再产生；保留分支只为不静默改语义。
             * 走到这里说明有调用方仍按旧契约排了整表对象 ⇒ 如实拒绝。
             */
            return STFS_ERR_NOT_SUPPORTED;
        case STFS_META_MIRROR_SNAPSHOT:
            o->desc.kind = (uint32_t)STFS_META_OBJ_SNAPSHOT_TABLE;
            payload = (const uint8_t *)&ctx->snapshot_table;
            payload_len = edit_table_payload_len(&ctx->snapshot_table.head,
                                                 STFS_META_SNAPSHOT_ENTRY_BYTES);
            break;
        case STFS_META_MIRROR_SUBVOL:
            o->desc.kind = (uint32_t)STFS_META_OBJ_SUBVOL_TABLE;
            payload = (const uint8_t *)&ctx->subvol_table;
            payload_len = edit_table_payload_len(&ctx->subvol_table.head,
                                                 STFS_META_SUBVOL_ENTRY_BYTES);
            break;
        default:
            continue;
        }
        if (payload_len == 0u) {
            STFS_RET_CORRUPT(); /* 表计数越界：不落盘半张表 */
        }
        rc = stfs_meta_object_build(&o->desc, payload, payload_len, o->content,
                                    o->content_bytes, ctx->payload_bytes, &o->clusters);
        if (rc != STFS_OK) {
            return rc;
        }
        if (o->mirror == (uint32_t)STFS_META_MIRROR_SUBJECT_ROOT) {
            /* C-46：尺寸分档只对**根索引**（`ledger_field=SUBJECT`，提交点换的就是它）。
             * 数据分片是固定 1 簇，无需分档。 */
            rc = cow_table_image_fixup(ctx, o); /* 尺寸分档：让新像落得进上一版腾出的洞 */
            if (rc != STFS_OK) {
                return rc;
            }
        }
    }
    return STFS_OK;
}

/** 阶段 C 之后：把新对象簇号回填到总账字段增量。 */
static void edit_apply_ledger_fields(stfs_meta_edit_t *edit,
                                    const stfs_meta_edit_object_t *o)
{
    switch (o->ledger_field) {
    case STFS_META_LFIELD_SUBJECT:
        edit->ledger.subject_table_cluster = o->new_cluster;
        edit->ledger.subject_table_clusters = o->clusters;
        break;
    case STFS_META_LFIELD_SNAPSHOT:
        edit->ledger.snapshot_table_cluster = o->new_cluster;
        edit->ledger.snapshot_table_clusters = o->clusters;
        break;
    case STFS_META_LFIELD_SUBVOL:
        edit->ledger.subvol_table_cluster = o->new_cluster;
        edit->ledger.subvol_table_clusters = o->clusters;
        break;
    default:
        break;
    }
}

/**
 * 阶段 A2：为"簇数已知且尚未分配"的对象取新簇区间。
 *
 * **要调用两次**：用户对象在暂存时就已知簇数（内容已备好），而镜像来源的对象
 * （主体表/快照表/子卷表）的簇数要到阶段 B 组装之后才知道。分开调用的意义是
 * 让"分配"始终发生在"写入"之前、且只发生一次（重试复用已有的 new_cluster）。
 *
 * `reserved`：上一版主体表像腾出的洞（见 §3b）。它只在"本次提交开始时就已确认
 * 仍被分配器当作已用"的前提下非零 ⇒ 主体表像**直接写进那一段**：不调用分配器
 * （宿主本来就认为它占着）、也不计入分配统计（没有新的宿主分配）。
 */
static stfs_status_t edit_alloc_objects(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit,
                                        stfs_meta_commit_result_t *out,
                                        cow_reclaim_t *reserved)
{
    uint32_t i;

    for (i = 0; i < edit->object_count; i++) {
        stfs_meta_edit_object_t *o = &edit->objects[i];
        stfs_status_t rc;

        if (o->clusters == 0u || o->new_cluster != 0u) {
            continue; /* 只动世代，或已分配（重试路径） */
        }
        if (o->ledger_field == (uint32_t)STFS_META_LFIELD_SUBJECT &&
            reserved->cluster != 0u && reserved->clusters >= o->clusters) {
            /*
             * 复用**挂载期授权**的那一段：宿主的位图不动（它本来就把这段当已用）。
             * 自述簇数跟着补齐到"整段"：读取侧按总账簇数读、并逐字校验头自述
             * （见 `cow_table_image_resize` 注释），不补就是自相矛盾 ⇒ CORRUPT。
             */
            rc = cow_table_image_resize(ctx, o, reserved->clusters);
            if (rc != STFS_OK) {
                return rc;
            }
            o->new_cluster = reserved->cluster;
            reserved->cluster = 0u;
            reserved->clusters = 0u; /* 一次提交只复用一次 */
            continue;
        }
        rc = stfs_meta_alloc_clusters(ctx, o->clusters, (uint32_t)STFS_ST_PURPOSE_NORMAL,
                                      &o->new_cluster);
        if (rc != STFS_OK) {
            return rc;
        }
        ctx->stats.clusters_allocated += o->clusters;
        out->clusters_allocated += o->clusters;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_edit_commit(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit,
                                    stfs_meta_commit_result_t *out)
{
    stfs_meta_commit_result_t res;
    stfs_status_t rc;
    uint32_t i;
    cow_reclaim_t reserved;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC ||
        ctx->state != STFS_META_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (edit == NULL || edit->object_count > STFS_META_EDIT_MAX_OBJECTS) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * 回收日志（§3b）：只认**挂载期授权过**的记录。授权由
     * `ledger.c::led_mount_reclaim_gate` 在"本会话任何分配之前"给出：
     * 那时问出的"已用"才等价于"上一会话留下的死区 + 本会话谁也拿不走"。
     * 这里再复核一次 `query_states` 只是防御（只能否决，不能授权）。
     */
    reserved.cluster = 0u;
    reserved.clusters = 0u;
    if (ctx->tables_present != 0u && stfs_meta_has_snapshots(ctx) == 0u &&
        ctx->subject_table.head.next_id != 0u) {
        cow_reclaim_t rec;

        rec.cluster = ctx->subject_table.head.next_id;   /* B7：首簇 */
        rec.clusters = ctx->subject_table.reserved0;     /* B7：簇数 */
        if (rec.cluster != 0u && rec.clusters != 0u &&
            rec.clusters <= STFS_META_OBJECT_MAX_CLUSTERS &&
            !(rec.cluster == ctx->ledger.subject_table_cluster &&
              rec.clusters == ctx->ledger.subject_table_clusters) &&
            (ctx->storage.cluster_count == 0u ||
             (uint64_t)rec.cluster + (uint64_t)rec.clusters <=
                 (uint64_t)ctx->storage.cluster_count) &&
            cow_reclaim_is_reserved(ctx, &rec) != 0u) {
            reserved = rec;
        }
    }
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    res.txn_id = ctx->ledger.txn_id;

    /* --- A. 主体更新（登记 + 世代递增；含预检，全做或全不做） ---------- */
    if (edit->write_subject_table != 0u || edit->bump_volume != 0u) {
        rc = edit_apply_subjects(ctx, edit, &res);
        if (rc != STFS_OK) {
            return rc;
        }
    }

    /*
     * --- A1b. C-46：主体表分片链的对象（根索引 + 脏分片）------------------
     * 必须在"主体更新已应用到镜像"**之后**（脏片集合此时才确定）、在分配之前排进改动集。
     */
    if (edit->write_subject_table != 0u || edit->bump_volume != 0u) {
        rc = stfs_meta_subject_stage_chain(ctx, edit);
        if (rc != STFS_OK) {
            return rc;
        }
    }

    /* --- A2a. 用户对象的新簇（暂存时已知簇数） ------------------------- */
    rc = edit_alloc_objects(ctx, edit, &res, &reserved);
    if (rc != STFS_OK) {
        return rc;
    }

    /* --- A3. 镜像里换指针（对象内容要含新指针，故必须在组装之前） -------- */
    edit_swap_subject_pointers(ctx, edit);

    /*
     * --- A3b. C-46：换指针**之后**才物化脏分片载荷 -------------------------
     * 分片行里的 `obj_cluster` 刚在 A3 换新；此刻物化才能把正确指针固化进盘。
     * 提前物化（在 stage_chain 里）会把 0/旧首簇写进分片 ⇒ 重挂载读回 NOT_FOUND。
     * 见 t13-rootcause.md §二（方向 A 的治本落点）。
     */
    rc = stfs_meta_subject_rematerialize(ctx, edit);
    if (rc != STFS_OK) {
        return rc;
    }

    /* --- B. 组装镜像来源的对象 ---------------------------------------- */
    rc = edit_build_mirror_objects(ctx, edit);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * 授权在本提交内**自消耗**（§3b 的根因 ①）：阶段 B 已经把落盘内容组装好
     * （新像里的 `next_id`/`reserved0` 是"本次被取代的那一版"的纯记录），此刻把
     * **内存镜像**的 `next_id` 与 `reserved0` 清 0。于是本会话的后续提交看到的记录是 0
     * ⇒ 不会再复用。
     * 不清就会重演"第 2 次提交把第 1 次刚释放、又被本会话分配拿走的簇当死区覆盖"。
     */
    ctx->subject_table.head.next_id = 0u;
    ctx->subject_table.reserved0 = 0u;   /* B7：回收记录的另一半（簇数）一并清 0 */

    /* --- A2b. 镜像对象的新簇（簇数到 B 之后才知道） --------------------- */
    rc = edit_alloc_objects(ctx, edit, &res, &reserved);
    if (rc != STFS_OK) {
        return rc;
    }

    /* --- C. 写新对象（此刻无人引用，因而不可见） ----------------------- */
    for (i = 0; i < edit->object_count; i++) {
        stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->clusters == 0u || o->written != 0u) {
            continue; /* 只动世代，或重试时复用已写好的新版本 */
        }
        if (o->content == NULL) {
            return STFS_ERR_INVALID_ARG;
        }
        rc = stfs_meta_object_write_prepared(ctx, o->new_cluster, o->clusters, o->content);
        if (rc != STFS_OK) {
            return rc;
        }
        o->written = 1u;
        ctx->stats.objects_written += 1u;
        res.objects_written += 1u;
        edit_apply_ledger_fields(edit, o);
    }

    /*
     * --- C1b. R-b：提交点 → 日志桥（装配层注册；**未注册 ⇒ 逐字不变**）-------------
     * 位置：阶段 C 之后、C2 屏障之前 —— 桥写下的日志条目**被同一次屏障覆盖** ⇒
     * "日志先于提交点记录落盘"的顺序由既有屏障一并保证（不新增屏障、不新增写次数的判据）。
     * 桥返回非 OK ⇒ **不落提交点**（与"屏障失败不落提交点"同一条纪律）：宁可本次提交
     * 未发生，也不留下"提交点已落、日志却没记上"的窗口（那就是恢复空转的根源）。
     */
    if (edit->ledger_dirty != 0u && ctx->journal_ready != 0u && ctx->journal_hook != NULL) {
        stfs_meta_commit_fact_t fact;

        memset(&fact, 0, sizeof(fact));
        fact.struct_size      = (uint32_t)sizeof(fact);
        fact.objects_written  = res.objects_written;
        fact.txn_id           = ctx->ledger.txn_id;
        fact.commit_seq       = 0u;   /* 提交前未知 ⇒ 0（不猜；真值在阶段 D 的 res.commit_seq） */
        fact.retired_clusters = 0u;   /* 回收在阶段 E（提交点之后）⇒ 此刻如实为 0 */
        rc = ctx->journal_hook(ctx->journal, ctx->journal_hook_user, &fact, NULL);
        if (rc != STFS_OK) {
            if (out != NULL) {
                *out = res;
            }
            return rc;
        }
    }

    /*
     * --- C2. 提交点前的顺序屏障（B9）------------------------------------
     * 提交点记录（阶段 D）一旦落盘就**指向**阶段 C 刚写的对象。设备可以自由重排
     * 两次屏障之间的写 ⇒ 若提交点记录先到介质、对象还没到，崩在这里就会得到一个
     * "提交可见但内容是空洞/旧版"的元数据。故在提交点**之前**下发一次持久化屏障：
     * 先数据、后提交点。
     *
     * 一次屏障覆盖本次提交写下的**全部**对象（阶段 C 是循环，屏障在循环之外）
     * ⇒ 每次提交恰好一次，不随对象数增长。
     *
     * 为什么**不**按"本次有没有写新对象"判依赖：重试路径会复用上一趟已写好的对象
     * （`o->written != 0` ⇒ 阶段 C 跳过写），若上一趟的屏障**失败**了、这一趟又因为
     * "没写新对象"而跳过屏障，提交点就会在没有顺序保证的情况下落盘——正是要堵的窗口。
     * 判据因此只看"本次要不要写提交点记录"（`ledger_dirty`）：有提交点就有依赖。
     *
     * 默认开；只有 `STFS_META_OPEN_NO_COMMIT_BARRIER` 才关（显式开关，见 meta.h）。
     * 无屏障原语的设备：`stfs_st_flush` 如实回报 `device_barrier = 0`（脏位图分片
     * 仍会落盘），**不假装**屏障已下发。
     *
     * 屏障失败 ⇒ **不写提交点记录**：提交点根本没有落，事务保持未提交（状态机由 txn.c
     * 按错误分类处置），而不是"提交了但顺序没保证"。
     */
    if (edit->ledger_dirty != 0u &&
        (ctx->flags_effective & STFS_META_OPEN_NO_COMMIT_BARRIER) == 0u) {
        stfs_st_flush_result_t barr;

        barr.struct_size = (uint32_t)sizeof(barr);
        barr.shards_written = 0u;
        barr.device_barrier = 0u;
        barr.reserved0 = 0u;
        rc = stfs_st_flush(ctx->storage_handle, 1u, &barr);
        if (rc != STFS_OK) {
            if (out != NULL) {
                *out = res;
            }
            return rc;
        }
    }

    /* --- D. 总账：提交点 ---------------------------------------------- */
    if (edit->ledger_dirty != 0u) {
        stfs_meta_commit_result_t lres;

        memset(&lres, 0, sizeof(lres));
        lres.struct_size = (uint32_t)sizeof(lres);
        rc = stfs_meta_ledger_commit(ctx, &edit->ledger, &lres);
        res.txn_id = lres.txn_id;
        res.commit_seq = lres.commit_seq;
        res.committed = lres.committed;
        res.ledger_degraded = lres.ledger_degraded;
        res.secondary_behind = lres.secondary_behind;
        res.retryable = lres.retryable;
        if (rc != STFS_OK) {
            if (out != NULL) {
                *out = res;
            }
            return rc; /* 三类失败在此如实上抛（由 txn.c 决定事务状态） */
        }
    } else {
        res.committed = 1u;
        res.commit_seq = ctx->ledger.txn_id;
    }

    /* --- E. 旧版本簇：无快照则回收，有快照只登记孤儿 ------------------- */
    for (i = 0; i < edit->object_count; i++) {
        stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->old_clusters == 0u || o->old_cluster == 0u) {
            continue;
        }
        if (stfs_meta_has_snapshots(ctx) != 0u) {
            /* 快照可能引用旧版本：引用计数属包 70，本层**不猜**，只记孤儿。 */
            ctx->stats.orphan_clusters += o->old_clusters;
            res.orphan_clusters += o->old_clusters;
            continue;
        }
        rc = stfs_meta_object_free(ctx, o->old_cluster, o->old_clusters);
        if (rc == STFS_OK) {
            res.retired_clusters += o->old_clusters;
        } else if (rc != STFS_ERR_NOT_SUPPORTED) {
            /*
             * ★ C1（维护者 2026-11-12 裁定）：**提交点（阶段 D）已过，这里失败的是「归还」，
             *   不是「提交」** ⇒ 绝不上抛。上抛会让 txn.c 把已生效的提交记成 ABORTED
             *   （「确定未生效」）⇒ 调用方重试 ⇒ 同一改动被提交两次（数据损坏）。
             *
             * 也不静默：按**与「有快照只登记孤儿」同一口径**记账（都是「这批旧像簇暂时不能还，
             *   已记账」）。为什么不加新 stats 字段：`orphan_clusters` 的语义正好吻合，
             *   而为内部泄漏动公开的 `stfs_meta_stats_t` 要走 MINOR + 判据，代价远大于收益。
             */
            ctx->stats.orphan_clusters += o->old_clusters;
            res.orphan_clusters += o->old_clusters;
        }
    }
    /*
     * --- F. C-46：提交成功后才认新分片簇号（失败路径绝不改内存索引 ⇒ 不半新半旧）---
     */
    stfs_meta_subject_chain_commit(ctx, edit);
    if (out != NULL) {
        *out = res;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 5. 可见性引用：读路径只看**已提交**的"主体 → 对象"指针
 * ========================================================================== */

stfs_status_t stfs_meta_subject_visible_ref(const stfs_meta_context_t *ctx,
                                            const stfs_subject_t *subject,
                                            stfs_cluster_t *out_cluster,
                                            uint32_t *out_clusters,
                                            stfs_gen_t *out_gen)
{
    uint32_t index;
    stfs_status_t rc;

    if (subject == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_subject_index(ctx, subject, &index);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out_cluster != NULL) {
        *out_cluster = ctx->subject_table.entries[index].obj_cluster;
    }
    if (out_clusters != NULL) {
        *out_clusters = ctx->subject_table.entries[index].obj_clusters;
    }
    if (out_gen != NULL) {
        *out_gen = ctx->subject_table.entries[index].subject.gen;
    }
    return STFS_OK;
}
