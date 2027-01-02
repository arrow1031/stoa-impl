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

extern const char *stfs_debug_site;
unsigned int stfs_debug_obj_i = 0u;
unsigned int stfs_debug_obj_kind = 0u;
unsigned int stfs_debug_obj_clusters = 0u;
unsigned long long stfs_debug_obj_newcluster = 0ull;

/*
 * ★ 长期能力（Lead 2026-11-13）：把 `-6`（CORRUPT）钉到具体返回点。**默认关闭**。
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
 * ★ 覆盖面补丁（Lead 2026-11-13）：`STFS_RET_CORRUPT()` 只替换 `return STFS_ERR_CORRUPT;`，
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

/* ★2026-12-15（判据③a · task-67 D，只增观测）：主体表镜像（根索引 + 脏分片）每次提交的
 *   实际写字节。对象 kind == STFS_META_OBJ_SUBJECT_TABLE 的写都归这一桶（阶段 C 逐对象取
 *   io_write_bytes 差分）。纯计数，不改语义；用来把「≈40 KB/提交（估算）」换成实测值。 */
unsigned long long g_stfs_dbg_wb_subj = 0ull;

/* ★2026-12-16（task-127，只增观测）：提交窗口落盘时合并段里出现的完整性缺口/快速重试。
 *   旧路径这两个标志由 stfs_st_io_result_t 当场带回、本层从不消费（只看返回码）；
 *   开窗后它们汇总到窗口关窗那一刻，用这两个计数如实留痕，而不是静默丢掉。 */
unsigned long long g_stfs_dbg_wcwin_gap = 0ull;
unsigned long long g_stfs_dbg_wcwin_quick = 0ull;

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
    /* task-10 P9 修复：低层对象直写绕过提交路径（失败注入/恢复直接改盘上对象），
     * 必须让预测缓存（目录块/path-target/stage）的标签失效，否则后续读仍命中旧内容。 */
    if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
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
/* ★2026-12-02（判据②，可关）：对象批量读开关。1=开（默认，一次读 n 簇）0=关（逐簇读，逐字旧行为）。 */
static int g_obj_batch_on = 1;

void stfs_meta_object_batch_set(int on)
{
    g_obj_batch_on = (on != 0) ? 1 : 0;
}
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
    /* ★2026-12-02（判据②：请求合并）：对象跨多簇时**一次批量读**，不再逐簇一读。
     *   实测一次 miss 查找 12,029 次设备读 / 6,022 次对象加载 ⇒ **平均每对象 2 簇** ⇒
     *   逐簇读就是一对象两次同步往返；批量读把它压成一次（跨数据区两段时两次）。
     *   实测收益：ls 342→180、stat 342→180（1.9×），**读字节完全不变**。
     *   自保护：缓冲不足以容纳"含簇头的原始 n 簇"时退回逐簇读；
     *   存储层没有批量入口（测试假体）时也退回逐簇读，不把它当错误。 */
    {
        const uint32_t cs_ = ctx->payload_bytes + (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;

        if (g_obj_batch_on != 0 &&
            (uint64_t)ctx->obj_scratch_bytes >= (uint64_t)clusters * (uint64_t)cs_) {
            stfs_st_io_result_t bio;

            memset(&bio, 0, sizeof(bio));
            bio.struct_size = (uint32_t)sizeof(bio);
#ifdef STFS_DBG_IO_BANDS
            { extern unsigned long long g_stfs_dbg_cow_rcl; g_stfs_dbg_cow_rcl += (unsigned long long)clusters; }
#endif
            rc = stfs_st_read_clusters(ctx->storage_handle, cluster, clusters,
                                       ctx->obj_scratch, ctx->obj_scratch_bytes,
                                       (uint32_t)STFS_VERIFY_CRC32C, &bio);
            if (rc == STFS_ERR_INVALID_HANDLE || rc == STFS_ERR_NOT_SUPPORTED) {
                goto obj_batch_unsupported;   /* 无批量入口 ⇒ 退回逐簇读 */
            }
            if (rc != STFS_OK) {
                if (rc == STFS_ERR_CORRUPT) { stfs_meta_ctx_i(ctx)->stats.head_crc_failures += 1u; }
                if (out_io != NULL) { *out_io = bio; }
                return rc;
            }
            /* 不要再自己压缩：30 层已就地压缩成 payload 紧密排布。 */
            stfs_meta_ctx_i(ctx)->stats.obj_batch_reads++;
            goto obj_batch_done;
        }
    }
obj_batch_unsupported:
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
                stfs_meta_ctx_i(ctx)->stats.head_crc_failures += 1u;
            }
            if (out_io != NULL) {
                *out_io = io; /* 带上 bad_cluster / bad_lba：失败位置不丢 */
            }
            return rc;
        }
    }
obj_batch_done:
    memcpy(&head, ctx->obj_scratch, sizeof(head));
    rc = stfs_meta_object_head_check(&head, expected_kind, ctx->payload_bytes);
    if (rc != STFS_OK) {
        stfs_meta_ctx_i(ctx)->stats.head_crc_failures += 1u;
        return rc;
    }
    if (head.cluster_count != clusters) {
        stfs_meta_ctx_i(ctx)->stats.head_crc_failures += 1u;
        STFS_RET_CORRUPT(); /* 指针与对象自述不符 */
    }
    if (out_head != NULL) {
        *out_head = head;
    }
    if (out_payload != NULL) {
        *out_payload = ctx->obj_scratch + sizeof(stfs_meta_object_head_t);
    }
    stfs_meta_ctx_i(ctx)->stats.objects_read += 1u;
    {
        uint32_t k_ = (head.kind < 16u) ? head.kind : 15u;
        stfs_meta_ctx_i(ctx)->stats.obj_loads_by_kind[k_] += 1u;
    }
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
    stfs_meta_ctx_i(ctx)->stats.clusters_freed += clusters;
    stfs_meta_file_map_cache_on_free(ctx, cluster, clusters);   /* R1：按释放范围清 map-shard 缓存 */
    /*
     * ★task-100（TRIM）：簇已真正归还（free_clusters 返回 OK）之后，告知设备这段可回收。
     * 挂点纪律（逐条可核）：
     *   · **只在这一处**（`stfs_meta_object_free` 的成功路径）—— `stfs_meta_object_release_deleted`
     *     的冷却面（`host.release_cooled` 那一支）**绝不发**（没冷透 = 还没归还，发 TRIM 是错的）；
     *   · 簇→LBA 换算归 30（`stfs_st_deallocate_clusters` → `stfs_st_cluster_lba`）；本层不碰 LBA；
     *   · **可选优化**：返回值一律忽略 —— 宿主没接/旧宿主/设备不支持/IOCTL 失败都不得影响写路径，
     *     「失败后永久关闭」与 diag 记账在驱动侧；
     *   · 顺序不变量（TRIM 与后续写同一 LBA 无顺序保证）：驱动把 (lba,sectors) 入 pending 队列，
     *     **任何写（WinWrite）命中 pending 范围时先作废该范围（不 trim 了）再发 I/O**
     *     （写前闸门 + DSM 同步等完成，无 in-flight）⇒ 写不会与该范围的未完成/未来 TRIM 竞争。
     *     变异判据：把这道写前闸门去掉 ⇒ verify/selftest_driver_trim.py 必须红。
     */
    if (ctx->storage_handle != STFS_HANDLE_INVALID) {
        (void)stfs_st_deallocate_clusters(ctx->storage_handle, cluster, clusters);
    }
    stfs_meta_space_sync_used(ctx);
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
 *
 * ★ A4（2026-12-14 审计）：**`out_released` = 实际放出（真交给分配器）的簇数**，三态都要如实填。
 *   改前只有"冷透且 reusable == 1"那一支填了它，另两支留 0 —— 调用方（`file.c`）于是
 *   **不看它**，改用"打算放的簇数"累加 ⇒ 没冷透时读数虚高（实测 5000 B 的文件报 4 簇、
 *   实际一簇没放）。修法两头都改：本函数补齐"直落"那一支的填值（它真调了 `free_clusters`
 *   且返回 OK ⇒ 簇真的回来了，报 0 是**反方向**的假读数），`file.c` 改成只加 `got`。
 *   · 冷透 reusable == 1 ⇒ clusters（真放；另记 clusters_freed）；
 *   · 没冷透 ⇒ **0**（簇留在延迟释放，另记 orphan_clusters —— 意图可见，不是"已回收"）；
 *   · 未接线直落 ⇒ clusters（另记 clusters_freed_uncooled）。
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
    /*
     * ★ task-197（2026-12-16，Lead 条件①）：**批开着时不许放簇**。
     *
     * 为什么（判据 157-J1，不是洁癖）：批内每笔的提交点还没落，盘上版本仍是「批开始前」
     *   的那个，它**仍然指着这些簇**。此刻放手 ⇒ 崩在批中间时，恢复出来的盘上版本会引用
     *   一批已经被分配器当空闲发出去（甚至已被别人写满）的簇 —— 静默数据损坏，且事后无法归因。
     * 正确顺序只有一个：`batch_end`（提交点落地）**之后**再放。调用方（dir.c 的回收循环）
     *   因此在批内只把「待放」记进自己的队列，flush 成功之后再回来放。
     *
     * 为什么守在这一处：这是簇归还的**唯一**入口（删除路径全部经它）。散在各调用点写
     *   `if (batch) ...` 必然漏一处，而漏掉的那一处正是静默损坏。
     *
     * 牙口（两档，都在编译期可选）：
     *   · 恒有：**零释放**（宁可泄漏，绝不提前放）+ 计数 +1（`meta_internal.h` 的读数面）；
     *   · 定义 `STFS_META_BATCH_RELEASE_TRAP` 时：直接 `__builtin_trap()`（调试/变异构建用）。
     */
    if (stfs_meta_batch_of(ctx) != NULL) {
        stfs_meta_batch_note_release_violation();
#ifdef STFS_META_BATCH_RELEASE_TRAP
        __builtin_trap();
        return 0u;   /* 不可达：给静态分析一个明确的汇合点 */
#endif
        return 0u;   /* 实际放出 = 0（out_released 已在上面清 0） */
    }
    if (ctx->host.release_cooled != NULL) {
        uint8_t reusable = 0u;

        rc = ctx->host.release_cooled(ctx->host.cookie, cluster, clusters, file_id,
                                      (uint32_t)STFS_META_RELEASE_KIND_DELETED_FILE,
                                      &ctx->cooling_gate, &reusable);
        if (rc != STFS_OK) {
            return rc;              /* 真故障：不放，错误码上浮（不谎报"已归还"） */
        }
        stfs_meta_space_sync_used(ctx);   /* H-41：宿主可能把簇记入 soft（仍算 used 面已扣） */
        /* R1 补全：删除归还面（含冷却/reusable）也必须清掉落在该区间的 map-shard 缓存项。 */
        stfs_meta_file_map_cache_on_free(ctx, cluster, clusters);
        if (reusable != 0u) {
            stfs_meta_ctx_i(ctx)->stats.clusters_freed += clusters;
            if (out_released != NULL) {
                *out_released = clusters;
            }
        } else {
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += clusters;   /* 没冷透：留在延迟释放（可查） */
        }
        return STFS_OK;
    }
    rc = stfs_meta_object_free(ctx, cluster, clusters);
    if (rc != STFS_OK) {
        return rc;
    }
    stfs_meta_ctx_i(ctx)->stats.clusters_freed_uncooled += clusters;
    /* ★ A4（2026-12-14）：直落也**真放了**（`free_clusters` 已返回 OK）⇒ 必须如实回填，
     *   否则"实际放出"的读数在未接 B10 的宿主（今天的 Windows 驱动就是这一态）上恒 0 ——
     *   那是反方向的假读数，与改前的虚高同样不可接受。旁路本身仍由
     *   `stats.clusters_freed_uncooled` 单独记账（可见，不是静默）。 */
    if (out_released != NULL) {
        *out_released = clusters;
    }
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
        stfs_meta_ctx_i(ctx)->release_op_depth += 1u;
    }
}

void stfs_meta_release_exit(stfs_meta_context_t *ctx)
{
    if (ctx != NULL) {
        if (stfs_meta_ctx_i(ctx)->release_op_depth > 0u) {
            stfs_meta_ctx_i(ctx)->release_op_depth -= 1u;
        } else {
            /* 归零还退 ⇒ 有窗口漏 enter 就 exit 了。void 函数不能上浮错误码，
             * 这里夹紧到 0（不让它下溢把闸门永久打开），痕迹由窗口的出口断言负责。 */
            stfs_meta_ctx_i(ctx)->release_op_depth = 0u;
            stfs_meta_ctx_i(ctx)->stats.release_exit_underflow += 1u;   /* 夹紧但留痕：窗口成对性错误必须可见 */
        }
    }
}

/* 旧入口（语义一字不改）：无主体 = 主体 0。留薄壳而不是改 ~10 个调用点，
 * 是为了让"默认路径逐项相同"这条判据只在一个地方成立（改签名会把它拆成十处复盘）。 */
stfs_status_t stfs_meta_alloc_clusters(stfs_meta_context_t *ctx, uint32_t clusters,
                                       uint32_t purpose, stfs_cluster_t *out_cluster)
{
    return stfs_meta_alloc_clusters_for(ctx, 0u, clusters, purpose, out_cluster);
}
/* ── 放置偏好（place_hint 在 40 侧的唯一落点，2026-12-16） ──────────────────
 * 三件事只在这里做一次（不许复制第二份）：
 *   ① 按主体查偏好（空表 ⇒ 一次都不查，分配路径与今天逐项相同）；
 *   ② 查到就**先**走 `alloc_clusters_near`（宿主 → 70 的近邻选段）；
 *   ③ 采纳/未采纳的分类计数（`stfs_meta_place_diag()` 是唯一出口）。
 * 宿主没有近放置通道（NULL）或明说 `NOT_SUPPORTED` ⇒ **不采纳但照样分配** ——
 * 「建议没满足」与「分配失败」是两件事（这是本面唯一的硬口径）。
 */
static const stfs_meta_place_entry_t *meta_place_lookup(const stfs_meta_context_t *ctx,
                                                        uint64_t subject_id)
{
    uint32_t i;

    for (i = 0u; i < STFS_META_PLACE_SLOTS; i++) {
        const stfs_meta_place_entry_t *e = &ctx->place.entries[i];

        if (e->set != 0u && e->subject_id == subject_id) {
            return e;
        }
    }
    return NULL;
}

static uint64_t meta_place_distance(stfs_cluster_t a, stfs_cluster_t b)
{
    return (a >= b) ? ((uint64_t)(a - b)) : ((uint64_t)(b - a));
}

/** 走宿主通道发簇：有偏好就先问近放置通道，未采纳/无通道则退回旧通道。 */
static stfs_status_t meta_alloc_via_host(stfs_meta_context_t *ctx, uint64_t subject_id,
                                         uint32_t clusters, uint32_t purpose,
                                         stfs_cluster_t *out_cluster)
{
    const stfs_meta_place_entry_t *pe = meta_place_lookup(ctx, subject_id);

    if (pe != NULL) {
        if (ctx->host.alloc_clusters_near != NULL) {
            uint8_t adopted = 0u;
            stfs_cluster_t c = 0u;
            stfs_status_t prc = ctx->host.alloc_clusters_near(ctx->host.cookie, clusters,
                                                             purpose, pe->near_cluster,
                                                             pe->max_distance, &c, &adopted);
            if (prc == STFS_OK) {
                *out_cluster = c;
                if (adopted != 0u) {
                    ctx->place.adopted += 1u;
                    ctx->place.dist_sum += meta_place_distance(c, pe->near_cluster);
                } else {
                    ctx->place.rejected += 1u;   /* 宿主说没落在附近：不装成功 */
                }
                return STFS_OK;
            }
            if (prc != STFS_ERR_NOT_SUPPORTED) {
                return prc;                  /* 真失败原样上浮，不吞 */
            }
            ctx->place.rejected += 1u;       /* 通道说我不支持近放置 ⇒ 未采纳 */
        } else {
            ctx->place.rejected += 1u;       /* 通道缺席 ⇒ 未采纳（不是失败） */
        }
    }
    return ctx->host.alloc_clusters(ctx->host.cookie, clusters, purpose, out_cluster);
}

stfs_status_t stfs_meta_place_pref_set(stfs_handle_t volume,
                                       const stfs_meta_place_entry_t *pref)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t i;
    uint32_t free_slot = STFS_META_PLACE_SLOTS;

    if (ctx == NULL || pref == NULL || pref->set != 1u || pref->reserved0 != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->host.alloc_clusters_near == NULL) {
        return STFS_ERR_NOT_SUPPORTED;   /* 登记了也不会被采纳 ⇒ 不假装登记成功 */
    }
    for (i = 0u; i < STFS_META_PLACE_SLOTS; i++) {
        stfs_meta_place_entry_t *e = &ctx->place.entries[i];

        if (e->set != 0u && e->subject_id == pref->subject_id) {
            e->near_cluster = pref->near_cluster;
            e->max_distance = pref->max_distance;
            return STFS_OK;              /* 同主体 ⇒ 覆盖（最新意图胜出） */
        }
        if (e->set == 0u && free_slot == STFS_META_PLACE_SLOTS) {
            free_slot = i;
        }
    }
    if (free_slot == STFS_META_PLACE_SLOTS) {
        return STFS_ERR_NO_SPACE;        /* 表满 ⇒ 如实拒（不覆盖别人的偏好） */
    }
    ctx->place.entries[free_slot] = *pref;
    ctx->place.used += 1u;
    return STFS_OK;
}

stfs_status_t stfs_meta_place_pref_clear(stfs_handle_t volume, uint64_t subject_id)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t i;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < STFS_META_PLACE_SLOTS; i++) {
        stfs_meta_place_entry_t *e = &ctx->place.entries[i];

        if (e->set != 0u && e->subject_id == subject_id) {
            memset(e, 0, sizeof(*e));
            ctx->place.used -= 1u;
            return STFS_OK;
        }
    }
    return STFS_ERR_NOT_FOUND;
}

stfs_status_t stfs_meta_place_diag(stfs_handle_t volume,
                                   uint64_t *out_adopted,
                                   uint64_t *out_rejected,
                                   uint64_t *out_dist_sum,
                                   uint32_t *out_entries,
                                   uint32_t *out_has_channel)
{
    const stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out_adopted != NULL) {
        *out_adopted = ctx->place.adopted;
    }
    if (out_rejected != NULL) {
        *out_rejected = ctx->place.rejected;
    }
    if (out_dist_sum != NULL) {
        *out_dist_sum = ctx->place.dist_sum;
    }
    if (out_entries != NULL) {
        *out_entries = ctx->place.used;
    }
    if (out_has_channel != NULL) {
        *out_has_channel = (ctx->host.alloc_clusters_near != NULL) ? 1u : 0u;
    }
    return STFS_OK;
}

/** b1350 diag：40/30 空间闸门 NORMAL 拒绝累计（全卷累计；只读诊断，不参与分配决策）。 */
static uint64_t g_meta_space_gate_nosp = 0u;

uint64_t stfs_meta_space_gate_nosp(void)
{
    return g_meta_space_gate_nosp;
}

/** 分配的唯一闸门（主体是偏好表的查表键；0 = 卷级 / 无主体）。 */
stfs_status_t stfs_meta_alloc_clusters_for(stfs_meta_context_t *ctx, uint64_t subject_id,
                                          uint32_t clusters, uint32_t purpose,
                                          stfs_cluster_t *out_cluster)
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
    if (purpose == (uint32_t)STFS_ST_PURPOSE_NORMAL && stfs_meta_ctx_i(ctx)->release_op_depth > 0u &&
        clusters <= (uint32_t)STFS_META_RELEASE_BORROW_MAX) {
        purpose = (uint32_t)STFS_ST_PURPOSE_EMERGENCY;
        stfs_meta_ctx_i(ctx)->stats.emergency_allocs_for_release += 1u;
        stfs_meta_ctx_i(ctx)->stats.emergency_clusters_for_release += (uint64_t)clusters;
    }
    rc = stfs_st_space_check(ctx->storage_handle, bytes, purpose);
    if (rc != STFS_OK) {
        /* b1350 diag：NORMAL 前置闸门拒绝计入（释放窗口内已升 EMERGENCY 的不计）。 */
        if (rc == STFS_ERR_NO_SPACE && purpose == (uint32_t)STFS_ST_PURPOSE_NORMAL) {
            g_meta_space_gate_nosp += 1u;
        }
        return rc;
    }
    rc = meta_alloc_via_host(ctx, subject_id, clusters, purpose, out_cluster);
    if (rc != STFS_OK) {
        return rc;
    }
    stfs_meta_space_sync_used(ctx);       /* H-41：分配成功后刷新 30 的 used_bytes 快照 */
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
/* task-8 Phase2b：改走主体表哈希索引（与 stfs_meta_subject_index 同一实现/同一口径：
 * 不滤 DEAD、重复键取最小 row；索引不可用时内部自动退回线性扫，行为与旧循环逐字一致）。 */
static stfs_status_t edit_find_subject(const stfs_meta_context_t *ctx,
                                       const stfs_subject_t *subject,
                                       uint32_t *out_index)
{
    if (subject != NULL &&
        subject->kind == (uint32_t)STFS_SUBJECT_BAD_SECTOR_SHARD) {
        /* 退化口径：stfs_meta_subject_index 对 BAD_SECTOR_SHARD 恒返回 UNKNOWN（世代交 30），
         * 但旧 edit_find_subject 不特判、会在行里找到它；为保持提交路径逐字一致，这里走原线性。 */
        uint32_t i;

        for (i = 0; i < stfs_meta_ctx_i(ctx)->subject_table.head.count; i++) {
            const stfs_meta_subject_entry_t *e = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

            if (e->subject.kind == subject->kind && e->subject.a == subject->a &&
                e->subject.b == subject->b) {
                *out_index = i;
                return STFS_OK;
            }
        }
        return STFS_ERR_SUBJECT_UNKNOWN;
    }
    return stfs_meta_subject_index(ctx, subject, out_index);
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
    stfs_meta_ctx_i(ctx)->subject_table.entries[index].parent_folder_id = parent_folder_id;
    stfs_meta_ctx_i(ctx)->subject_table.entries[index].attrs_slot = attrs_slot;
    stfs_meta_subject_dirty_note(ctx, index);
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
/* 主体表行诊断（全局，供驱动 diag 接键：RowsN/RowsCapN/RowsDeadN/RowFullN）。
 *
 * ★ 口径（task-21 H-03，2026-12-31）：这 4 个是**进程级「最近一次主体表变更」快照**，
 *   不是按卷独立发布（多卷同时挂载时，谁最近提交/edit_apply_subjects，全局就反映谁；
 *   单卷驱动/单卷工具读数即当前卷真值）。驱动 stfs_win.c 直接 extern 读它们，若要按卷
 *   发布需 05 增加按卷查询接口并改驱动 diag 取数；本批保持 ABI 不变，仅在此写明口径。
 *   RowFullN 是累计计数（只增），其余三个是最后一次快照。
 *   更新时机：只在 edit_apply_subjects 阶段（apply 时快照）。正常提交成功后即最终值；
 *   但提交失败/提交组回滚走 tables_load 从盘上重载镜像时，内存行回到旧值而全局三个快照
 *   仍停在 apply 时值，**可能滞后到下一次主体表编辑/提交才刷新**（回滚路径未逐处重写这组
 *   diag 全局；需要精确即时值请以 volume_state/按卷查询或下次编辑后的读数为准）。
 */
unsigned long long stfs_meta_dbg_subject_rows = 0ull;
unsigned long long stfs_meta_dbg_subject_rows_cap = 0ull;
unsigned long long stfs_meta_dbg_subject_rows_dead = 0ull;
unsigned long long stfs_meta_dbg_subject_row_full = 0ull;

/* 行槽是否可被新主体复用：DEAD 且没有未完成的回收/移交义务，也不是本改动集里的主体。
 * 复审 P1：dir_chain_mark_dead_stash 把扩展块对象暂存到 dst_cluster/dst_clusters 后置 DEAD
 * （dir_release_stashed_exts 先清 dst 提交成功后才归还簇）。带 dst 的 DEAD 行是「还有释放
 * 义务未完成」的回收记录，绝不能 memset 复用（会丢簇释放/refcount 边）。同理保守要求
 * obj 指针也已清空。 */
static uint32_t edit_dead_row_reusable(const stfs_meta_subject_entry_t *row,
                                       const edit_subj_update_t *updates, uint32_t count)
{
    uint32_t k;

    if (row->state != (uint32_t)STFS_SUBJECT_STATE_DEAD) { return 0u; }
    if (row->dst_cluster != 0u || row->dst_clusters != 0u ||
        row->obj_cluster != 0u || row->obj_clusters != 0u) {
        return 0u;
    }
    for (k = 0u; k < count; k++) {
        if (updates[k].subject.kind == row->subject.kind &&
            updates[k].subject.a == row->subject.a &&
            updates[k].subject.b == row->subject.b) {
            return 0u;   /* 本笔还要更新它（现有语义按行就地改），不能被别的 subject 覆盖 */
        }
    }
    return 1u;
}

static uint32_t edit_count_dead_rows(stfs_meta_context_t *ctx)
{
    stfs_meta_subject_dead_sync(ctx);
    return stfs_meta_ctx_i(ctx)->dead_rows;
}

static stfs_status_t edit_apply_subjects(stfs_meta_context_t *ctx,
                                        stfs_meta_edit_t *edit,
                                        stfs_meta_commit_result_t *out)
{
    edit_subj_update_t updates[EDIT_MAX_SUBJ_UPDATES];
    uint32_t dead_pool[EDIT_MAX_SUBJ_UPDATES];
    uint32_t count, i, pending = 0u, dead_avail = 0u, dead_used = 0u;

    count = edit_collect_subjects(edit, updates);

    /* 预检一遍再动手：镜像的改动必须"全做或全不做"。否则一次容量不足就会把镜像
     * 改到一半——内存里的半新半旧比盘上的半写更难发现（盘上有 CRC32C，内存里没有）。
     * 2026-12-31（行容量 P0）：DEAD 行优先复用（见下 apply）。原实现只追加、从不回收
     * DEAD 行 ⇒ 卷生命周期累计 create 超过 rows_capacity（默认 stage 槽 ~3931 行）后
     * 即使空间充足/文件全删/重启也永远 NO_SPACE（驱动映成 DISK_FULL）。 */
    /* 第一遍：O(1)（哈希索引）查每个更新是否已有行、数出 pending，并做冻结检查。 */
    for (i = 0; i < count; i++) {
        const edit_subj_update_t *u = &updates[i];
        uint32_t index;
        stfs_status_t rc = edit_find_subject(ctx, &u->subject, &index);

        if (rc == STFS_ERR_SUBJECT_UNKNOWN) {
            pending += 1u;
        } else if (rc != STFS_OK) {
            return rc;
        } else if (u->clusters != 0u &&
                   stfs_meta_ctx_i(ctx)->subject_table.entries[index].state ==
                       (uint32_t)STFS_SUBJECT_STATE_FROZEN) {
            /* 冻结主体不得接受新写入：明确失败，**不得静默接受**（AC-40.6）。 */
            return STFS_ERR_SUBJECT_FROZEN;
        }
    }
    /* 第二遍：从 DEAD 行池收集至多 pending 个可复用行（task-8 Phase2c）。
     * 旧实现在这里每笔提交扫全表找 DEAD（create 热路径 O(N) 的主因之一）；现在先
     * `dead_sync` 保证池可用（仅重载/回滚后重建一次），之后只遍历 DEAD 行表。
     * 池溢出（行数 > SLOTS）时补一次全表扫描，保证不丢可复用槽。 */
    stfs_meta_subject_dead_sync(ctx);
    for (i = 0u; i < stfs_meta_ctx_i(ctx)->dead_list_n && dead_avail < pending; i++) {
        uint32_t di = stfs_meta_ctx_i(ctx)->dead_list[i];
        const stfs_meta_subject_entry_t *dr = &stfs_meta_ctx_i(ctx)->subject_table.entries[di];

        if (dr->state != (uint32_t)STFS_SUBJECT_STATE_DEAD) { continue; }
        if (edit_dead_row_reusable(dr, updates, count) != 0u) {
            dead_pool[dead_avail] = di;
            dead_avail += 1u;
        }
    }
    if (dead_avail < pending && stfs_meta_ctx_i(ctx)->dead_overflow != 0u) {
        for (i = 0u; i < stfs_meta_ctx_i(ctx)->subject_table.head.count &&
                     dead_avail < pending; i++) {
            const stfs_meta_subject_entry_t *dr = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];
            uint32_t used_already = 0u, q;

            if (dr->state != (uint32_t)STFS_SUBJECT_STATE_DEAD) { continue; }
            for (q = 0u; q < dead_avail; q++) { if (dead_pool[q] == i) { used_already = 1u; break; } }
            if (used_already == 0u && edit_dead_row_reusable(dr, updates, count) != 0u) {
                dead_pool[dead_avail] = i;
                dead_avail += 1u;
            }
        }
    }
    if (stfs_meta_ctx_i(ctx)->subject_table.head.count + pending >
        stfs_meta_ctx_i(ctx)->subject_table.rows_capacity + dead_avail) {
        /*
         * C-46：上限不再是格式常量，而是**调用方给的行内存**（裁定 §1 ②）。
         * 装不下就如实拒绝，绝不静默丢弃主体。
         */
        stfs_meta_dbg_subject_row_full += 1ull;
        stfs_meta_dbg_subject_rows = stfs_meta_ctx_i(ctx)->subject_table.head.count;
        stfs_meta_dbg_subject_rows_cap = stfs_meta_ctx_i(ctx)->subject_table.rows_capacity;
        stfs_meta_dbg_subject_rows_dead = edit_count_dead_rows(ctx);
        return STFS_ERR_NO_SPACE;
    }

    for (i = 0; i < count; i++) {
        edit_subj_update_t *u = &updates[i];
        stfs_meta_subject_entry_t *e;
        uint32_t index, newly = 0u;
        stfs_status_t rc = edit_find_subject(ctx, &u->subject, &index);

        if (rc == STFS_ERR_SUBJECT_UNKNOWN) {
            uint32_t dead_idx = 0xFFFFFFFFu;

            /* 优先复用 DEAD 行槽（原地重置：行下标不变 ⇒ 分片号不变，分片 CRC 变化
             * 自动把该分片标脏并物化落盘；不增加 head.count）。
             * 候选由预检阶段的一次扫描收进 dead_pool，这里 O(1) 取用（绝不重扫全表）。 */
            if (dead_used < dead_avail) {
                dead_idx = dead_pool[dead_used];
                dead_used += 1u;
            }
            if (dead_idx != 0xFFFFFFFFu) {
                stfs_subject_t old_subj;
                index = dead_idx;
                e = &stfs_meta_ctx_i(ctx)->subject_table.entries[index];
                old_subj = e->subject;
                stfs_meta_subject_dead_retire(ctx, index);   /* Phase2c：DEAD 池同步移除 */
                /* 复用 DEAD 行 = 旧键被替换：先摘旧键，再装新键（否则索引会指向错行）。 */
                stfs_meta_subject_index_note_remove(ctx, &old_subj, index);
                memset(e, 0, sizeof(*e));
                e->subject.kind = u->subject.kind;
                e->subject.a = u->subject.a;
                e->subject.b = u->subject.b;
                e->state = (uint32_t)STFS_SUBJECT_STATE_ACTIVE;
                newly = 1u;
            } else {
                index = stfs_meta_ctx_i(ctx)->subject_table.head.count;
                e = &stfs_meta_ctx_i(ctx)->subject_table.entries[index];
                memset(e, 0, sizeof(*e));
                e->subject.kind = u->subject.kind;
                e->subject.a = u->subject.a;
                e->subject.b = u->subject.b;
                e->state = (uint32_t)STFS_SUBJECT_STATE_ACTIVE;
                stfs_meta_ctx_i(ctx)->subject_table.head.count += 1u;
                newly = 1u;
            }
            /* 新键必须在 reverse_ptr_set / 后续 edit_find_subject 之前进索引。 */
            if (newly != 0u) {
                stfs_meta_subject_index_note_add(ctx, &e->subject, index);
            }
        } else if (rc != STFS_OK) {
            return rc;
        }
        e = &stfs_meta_ctx_i(ctx)->subject_table.entries[index];
        /* R9 反向指针只在**新建行**（含复用 DEAD 行）时从 stage_write 的 owner_a/owner_b
         * 写入；改名/移动由 dir.c 显式调用 stfs_meta_subject_reverse_ptr_set 维护。
         * H-42（2026-12-31）：旧实现对**所有** FILE 对象更新都无条件写 —— file_write /
         * close-pack / 截断等 update 路径的 stage_write 传 owner_a=owner_b=0（占位），
         * 于是把非根目录文件的 parent_folder_id/attrs_slot 覆盖成 0/0；之后按主体删除
         * 的 R9 快路径 NOT_FOUND，退回 dir_remove_subject_scan 从根逐目录走整条链
         * （40 微基准 4KiB N=200 删除 SCAN_ONE 5500 次、读 ~516 sectors/删）。
         * 新行才登记：create 在根目录 slot0 时 0/0 仍正确；已有行保持原指针。 */
        if (newly != 0u) {
            if (u->obj_kind == (uint32_t)STFS_META_OBJ_FILE) {
                stfs_meta_subject_reverse_ptr_set(ctx, &e->subject, u->owner_a, u->owner_b);
            } else if (u->obj_kind == (uint32_t)STFS_META_OBJ_FOLDER_LOG &&
                       (u->owner_b & 0x80000000u) != 0u) {
                /* 目录主体（dir_create）：与 FILE 同一 R9 反向指针，供重启后重新打开的
                 * 目录句柄按主体行找回 parent_folder_id/attrs_slot（v2 属性 get/set）。
                 * chunk 对象也走 FOLDER_LOG 且 owner 常为 0 ⇒ 用 owner_b 最高位做显式标记。 */
                stfs_meta_subject_reverse_ptr_set(ctx, &e->subject, u->owner_a,
                                                  u->owner_b & 0x7fffffffu);
            }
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
        stfs_meta_subject_dirty_note(ctx, index);   /* Phase2c：本行有改动 ⇒ 标脏其分片 */
        u->index = index;
        if (u->object_index >= 0) {
            stfs_meta_edit_object_t *o = &edit->objects[u->object_index];

            o->subject = e->subject;      /* 回填提交后的世代 */
            o->old_cluster = e->obj_cluster;
            o->old_clusters = e->obj_clusters;
            o->subject_index = (int32_t)index;
        }
    }
    stfs_meta_dbg_subject_rows = stfs_meta_ctx_i(ctx)->subject_table.head.count;
    stfs_meta_dbg_subject_rows_cap = stfs_meta_ctx_i(ctx)->subject_table.rows_capacity;
    stfs_meta_dbg_subject_rows_dead = stfs_meta_ctx_i(ctx)->dead_rows;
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
            stfs_meta_ctx_i(ctx)->subject_table.entries[o->subject_index].obj_cluster = o->new_cluster;
            stfs_meta_ctx_i(ctx)->subject_table.entries[o->subject_index].obj_clusters = o->clusters;
            stfs_meta_subject_dirty_note(ctx, (uint32_t)o->subject_index);
        } else if (o->adopt_cluster != 0u) {
            /* 认领式：目标簇早已写好（主体转换逐簇写入），这里只换指针。 */
            stfs_meta_ctx_i(ctx)->subject_table.entries[o->subject_index].obj_cluster = o->adopt_cluster;
            stfs_meta_ctx_i(ctx)->subject_table.entries[o->subject_index].obj_clusters = o->adopt_clusters;
            stfs_meta_subject_dirty_note(ctx, (uint32_t)o->subject_index);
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
                                                           stfs_meta_ctx_i(ctx)->subject_table.head.count);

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
            rh->head.epoch = stfs_meta_ctx_i(ctx)->subject_table.head.epoch;
            rh->total_rows = stfs_meta_ctx_i(ctx)->subject_table.head.count;
            /*
             * 回收日志（T8/reclaim §3b）：把"本次将被取代的根索引"记在新根的
             * `head.next_id`（首簇）与 `reserved0`（簇数）两处；下一次提交在分配新根
             * 之前归还宿主（跨会话唯一可复用路径）。
             * 有快照 ⇒ 旧像可能被冻结引用：不记（与阶段 E 同源）。
             *
             * B7：首簇是 64 位地址、簇数另需 32 位，**再也塞不进一个 u64**
             * （旧实现按 `(首簇 << 32) | 簇数` 打包，u64 地址下会静默丢高位）。
             */
            /* ★task-190：可写子卷视图**不写**回收记录 —— 旧视图根是共享对象，
             * 把它的地址记成"下一笔可复用的死区"等于授权覆盖别人还在用的簇。
             * 那一版根的生命周期改由引用计数管（A1d 已把它记成 old_cluster）。 */
            if (stfs_meta_ctx_i(ctx)->subvol_writeback == 0u &&
                stfs_meta_has_snapshots(ctx) == 0u && stfs_meta_ctx_i(ctx)->subject_chain.cluster != 0u &&
                stfs_meta_ctx_i(ctx)->subject_chain.clusters != 0u) {
                rh->head.next_id = stfs_meta_ctx_i(ctx)->subject_chain.cluster;
                rh->reserved0 = stfs_meta_ctx_i(ctx)->subject_chain.clusters;
            } else {
                rh->head.next_id = 0u;
                rh->reserved0 = 0u;
            }
            for (s = 0u; s < sc; s++) {
                rh->shard[s] = stfs_meta_ctx_i(ctx)->subject_chain.slots[s].cluster;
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
            payload = (const uint8_t *)&stfs_meta_ctx_i(ctx)->snapshot_table;
            payload_len = edit_table_payload_len(&stfs_meta_ctx_i(ctx)->snapshot_table.head,
                                                 STFS_META_SNAPSHOT_ENTRY_BYTES);
            break;
        case STFS_META_MIRROR_REFCOUNT_ROOT:
        case STFS_META_MIRROR_REFCOUNT_SHARD:
            /*
             * F1.1b：引用计数表的根索引 / 分片（1 簇对象）。
             * 这里只物化**占位**（载荷长度由 refcount_est_rows 决定，与终态一致）——真实的
             * 计数要等 A2b 分配完、B3 的 fill 才写进去（那时才知道每个新对象的簇号）。
             */
            rc = stfs_meta_refcount_build_mirror(ctx, o, edit);
            if (rc != STFS_OK) {
                return rc;
            }
            continue;
        case STFS_META_MIRROR_SUBVOL:
            o->desc.kind = (uint32_t)STFS_META_OBJ_SUBVOL_TABLE;
            payload = (const uint8_t *)&stfs_meta_ctx_i(ctx)->subvol_table;
            payload_len = edit_table_payload_len(&stfs_meta_ctx_i(ctx)->subvol_table.head,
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
    case STFS_META_LFIELD_REFCOUNT:
        edit->ledger.refcount_table_cluster = o->new_cluster;
        edit->ledger.refcount_table_clusters = o->clusters;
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
        stfs_meta_ctx_i(ctx)->stats.clusters_allocated += o->clusters;
        out->clusters_allocated += o->clusters;
    }
    return STFS_OK;
}

/*
 * F1.1b：B3 之后任何失败都必须把计数改动**逐位回滚**（不释放任何簇）。
 * 为什么集中一个入口：提交的失败返回点多，漏一处就会留下"计数已 retain、对象没落盘"的偏差；
 * 一旦某条路径把 release 落了盘而提交没成，方向就从"泄漏"变成"提前释放"（危险）。
 */
static stfs_status_t cow_commit_fail_refc(stfs_meta_context_t *ctx, stfs_status_t rc)
{
    (void)stfs_meta_refcount_commit_abort(ctx);
    stfs_meta_ctx_i(ctx)->cache_epoch += 1u;   /* 提交失败：缓存一律不信任 */
    if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
    stfs_meta_ctx_i(ctx)->map_epoch += 1u;
    return rc;
}

/*
 * ==========================================================================
 * task-190（件190）：可写子卷视图的**根回写** —— 两个半截
 * ==========================================================================
 * 要解决的问题（改前的形状）：视图挂载把 `ctx->ledger.subject_table_cluster` 换成子卷的
 * 根，于是提交点里那一位也指向子卷 —— 一次子卷写就把**整卷**命名空间换成克隆的。
 * 所以"回写"必须落在**子卷表条目**上，而总账那一位永远保持主卷根。
 *
 * 为什么拆成两半（fill 只改载荷、apply 才改镜像）：
 *   · 载荷（子卷表对象）必须在阶段 C 写盘**之前**就带上新根；此时提交点还没写。
 *   · 若这时就把内存镜像里的条目改掉，提交一旦失败，镜像就与盘上不一致 ——
 *     下一次提交会把一个**没落盘**的根写进去（静默损坏）。
 *   ⇒ fill 用"临时改 → 重物化 → 改回"，永久改镜像只在提交点写完（D3）之后做。
 */
static stfs_status_t cow_subvol_wb_fill(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit,
                                        stfs_cluster_t root, uint32_t clusters)
{
    stfs_meta_subvol_entry_t *sv;
    stfs_cluster_t saved_root;
    uint32_t saved_clusters;
    uint32_t found = 0u;
    uint32_t i;
    stfs_status_t rc = STFS_OK;
    int32_t slot = stfs_meta_subvol_find(ctx, ctx->view_subvol);

    if (slot < 0) {
        return STFS_ERR_NOT_FOUND;      /* 挂着的子卷 vanished：不猜，如实拒绝 */
    }
    if (root == 0u || clusters == 0u) {
        return STFS_ERR_INVALID_ARG;    /* 新根必须成形：不写"指向 0"的条目 */
    }
    sv = &stfs_meta_ctx_i(ctx)->subvol_table.entries[(uint32_t)slot];
    saved_root = sv->root_cluster;
    saved_clusters = sv->root_clusters;
    sv->root_cluster = root;
    sv->root_clusters = clusters;
    for (i = 0u; i < edit->object_count; i++) {
        stfs_meta_edit_object_t *o = &edit->objects[i];
        const uint8_t *payload;
        uint32_t payload_len;
        uint32_t had_clusters;

        if (o->mirror != (uint32_t)STFS_META_MIRROR_SUBVOL) {
            continue;
        }
        found = 1u;
        o->desc.kind = (uint32_t)STFS_META_OBJ_SUBVOL_TABLE;
        payload = (const uint8_t *)&stfs_meta_ctx_i(ctx)->subvol_table;
        payload_len = edit_table_payload_len(&stfs_meta_ctx_i(ctx)->subvol_table.head,
                                             STFS_META_SUBVOL_ENTRY_BYTES);
        if (payload_len == 0u) {
            rc = STFS_ERR_CORRUPT;      /* 表计数越界：不落半张表 */
            break;
        }
        had_clusters = o->clusters;
        rc = stfs_meta_object_build(&o->desc, payload, payload_len, o->content,
                                    o->content_bytes, ctx->payload_bytes, &o->clusters);
        if (rc == STFS_OK && o->clusters != had_clusters) {
            /* 载荷长度只由 count 决定（count 没变）⇒ 簇数必须不变，否则 A2b 分配的
             * 那一段装不下这份载荷 —— 不把矛盾带到盘上。 */
            rc = STFS_ERR_CORRUPT;
        }
        break;
    }
    /* 临时改动的回退：永久改动留给 D3（提交点之后）。 */
    sv->root_cluster = saved_root;
    sv->root_clusters = saved_clusters;
    if (rc == STFS_OK && found == 0u) {
        return STFS_ERR_CORRUPT;        /* 调用方没排子卷表对象：回写就不成立 */
    }
    return rc;
}

/** D3：提交点已过 ⇒ 子卷表条目在内存镜像里也换到新根（读面跟着走）。 */
static void cow_subvol_wb_apply(stfs_meta_context_t *ctx, stfs_cluster_t root,
                                uint32_t clusters)
{
    int32_t slot = stfs_meta_subvol_find(ctx, ctx->view_subvol);

    if (slot < 0 || root == 0u || clusters == 0u) {
        return;   /* 提交已成功，这里只同步镜像：找不到条目就不动（不回退盘上事实） */
    }
    stfs_meta_ctx_i(ctx)->subvol_table.entries[(uint32_t)slot].root_cluster = root;
    stfs_meta_ctx_i(ctx)->subvol_table.entries[(uint32_t)slot].root_clusters = clusters;
}

/*
 * ==========================================================================
 * task-157（2026-12-16）：批内的一笔提交 —— 只做"对象本身 + 内存镜像"这一段
 * ==========================================================================
 * 由 `stfs_meta_edit_commit()` 在批开着且这笔可推迟时转进来（判据见 batch.c 的
 * `stfs_meta_batch_can_defer`）。共享的那一半 —— 主体表（根索引 + 脏分片）、
 * 提交点（总账）、提交点前的顺序屏障、旧簇回收 —— 全部留给 `stfs_meta_batch_end()`。
 *
 * 为什么阶段 A/A3 必须**当场**做（不能也推迟）：
 *   阶段 A 递增世代、阶段 A3 换镜像里的"主体 → 对象"指针。批内的下一笔要读到
 *   上一笔的成果（多成员写同一个 FILE 主体时，第 2 个成员要基于第 1 个成员的新
 *   指针继续），否则会互相覆盖。而这两步只改**内存镜像**，不动盘 ⇒ 对外仍不可见。
 *
 * 失败语义（与整批一致：全有或全无）：
 *   本笔任何一步失败 ⇒ 归还本笔新分配的簇、批整体作废（归还批内全部簇 + 镜像重载
 *   到盘上状态）。**不能只回滚本笔** —— 镜像一旦重载，批里前几笔的指针就没了，
 *   再让 batch_end 去回收它们的 old_cluster 就会释放**仍在用的**簇。
 */
stfs_status_t stfs_meta_batch_defer_commit(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit,
                                           stfs_meta_commit_result_t *out)
{
    stfs_meta_batch_t *b = stfs_meta_batch_of(ctx);
    stfs_meta_commit_result_t res;
    cow_reclaim_t reserved;
    stfs_status_t rc;
    uint32_t i, k, dup = 0u;

    if (b == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (b->objects + edit->object_count > STFS_META_BATCH_MAX_OBJECTS) {
        return STFS_ERR_TXN_TOO_LARGE;   /* 批容量不够：如实拒绝（批状态不变，不静默丢对象） */
    }
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    res.txn_id = ctx->ledger.txn_id;     /* 提交点尚未推进 ⇒ 如实就是旧值 */

    /* --- A. 主体镜像（世代 + 反向指针 + 旧簇采集）：批内立即生效 ------------- */
    if (edit->write_subject_table != 0u || edit->bump_volume != 0u) {
        rc = edit_apply_subjects(ctx, edit, &res);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    /* --- A2a. 用户对象的新簇（`reserved` 只服务主体表像的回收洞，这里用不上） --- */
    reserved.cluster = 0u;
    reserved.clusters = 0u;
    rc = edit_alloc_objects(ctx, edit, &res, &reserved);
    if (rc != STFS_OK) {
        goto defer_fail;
    }
    /* --- A3. 镜像里换指针（只改内存；盘上的提交点仍指旧版本 ⇒ 对外不可见） --- */
    edit_swap_subject_pointers(ctx, edit);
    /* --- C. 写新对象（此刻无人引用），屏障与提交点留到批结束 ---------------- */
    for (i = 0u; i < edit->object_count; i++) {
        stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->clusters == 0u || o->written != 0u) {
            continue;   /* 只动世代，或重试复用已写好的新版本 */
        }
        if (o->content == NULL) {
            rc = STFS_ERR_INVALID_ARG;
            goto defer_fail;
        }
        rc = stfs_meta_object_write_prepared(ctx, o->new_cluster, o->clusters, o->content);
        if (rc != STFS_OK) {
            goto defer_fail;
        }
        o->written = 1u;
        stfs_meta_ctx_i(ctx)->stats.objects_written += 1u;
        res.objects_written += 1u;
    }

    /* --- 记进批（旧簇一并带走：回收发生在批结束之后，绝不提前归还） ---------- */
    for (i = 0u; i < edit->object_count; i++) {
        const stfs_meta_edit_object_t *o = &edit->objects[i];
        stfs_meta_batch_obj_t *e;

        if (o->clusters == 0u) {
            continue;   /* 没有新簇 ⇒ 没有要落的对象（世代变更已进镜像） */
        }
        for (k = 0u; k < b->objects; k++) {
            if (b->obj[k].subject.kind == o->subject.kind &&
                b->obj[k].subject.a == o->subject.a &&
                b->obj[k].subject.b == o->subject.b) {
                /* 同一主体在本批里被改写过：上一版成为中间版本（它的簇仍会被回收） */
                dup += 1u;
                break;
            }
        }
        e = &b->obj[b->objects];
        memset(e, 0, sizeof(*e));
        e->desc = o->desc;
        e->new_cluster = o->new_cluster;
        e->clusters = o->clusters;
        e->old_cluster = o->old_cluster;
        e->old_clusters = o->old_clusters;
        e->subject = o->subject;
        e->written = 1u;
        b->objects += 1u;
    }
    b->commits += 1u;
    b->superseded += dup;

    if (out != NULL) {
        *out = res;
        /*
         * 批内这一笔**没有提交点**：`committed = 0`（尚未成为可见版本）、
         * `commit_seq = 0`（未知就不猜）。返回码仍是 OK —— 这是"已并入批次"，
         * 不是失败；可见性发生在 `stfs_meta_batch_end()`。
         */
        out->committed = 0u;
        out->commit_seq = 0u;
    }
    return STFS_OK;

defer_fail:
    /* 本笔新分配的簇：归还（批里前几笔的簇属于批，下面连同批一起归还） */
    for (i = 0u; i < edit->object_count; i++) {
        stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->new_cluster != 0u && o->clusters != 0u) {
            (void)stfs_meta_object_free(ctx, o->new_cluster, o->clusters);
        }
        o->new_cluster = 0u;
        o->written = 0u;   /* 暂存槽靠 `txn_absorb_edit` 回填：清零才不会被"重用"已归还的簇 */
    }
    stfs_meta_batch_abort_all(ctx);   /* 全有或全无：批整体作废（含镜像重载） */
    return rc;
}

/* ==========================================================================
 * task-210：**提交点组提交**（commit group）—— D/E 延后 + 组屏障
 * ==========================================================================
 * 设计单：docs/COMMIT-GROUP-DESIGN-2026-12-16.md。口径：
 *   · 一个写请求仍写自己的数据（C）+ 日志桥（C1b）；**组屏障**把「每请求一次」变成「一组一次」；
 *   · 组内一笔的 D（总账提交点）与 E（旧簇回收）延后到**组关闭**；
 *   · 组关闭（cow_cg_close）= 一次组屏障 → D(1)…D(k)（每笔 ext→v1 成对写）→ E(1)…E(k)。
 *
 * 为什么 D 与 E 一起延后（危险点 A）：旧簇是「盘上旧提交点仍指向的内容」，若旧账未换就归还，
 * 组内后续事务会把它重新分配并覆盖 ⇒ 崩机后旧提交点指着被写过的簇 = 静默损坏。
 * 为什么 E 在**全部 D 之后**（而非 D(1)→E(1)→D(2) 交错）：只有这样，组关闭中任一 D 失败时
 * 旧版本对象仍完整，能把总账写回组前视图 ⇒ **整组回滚**（判据「成组原子性」）。崩机语义不变：
 * 落在 D(j) 之后 ⇒ 盘上是 1..j 的**一致前缀**（设计单 §4 已裁：不承诺 R3，不成组原子）。
 *
 * 谁依赖提交点个数 / 同步落盘（动手前先写清）：
 *   ① stats.ledger_commits —— 每次主副本 v1 写出 +1（组内仍是每请求一个提交点，本刀不改）。
 *   ② 设备屏障次数（驱动 FlushReq / 测试 g_bar_calls）—— 从每提交 1 次降为每组 1 次（本刀的收益）。
 *   ③ txn.c 的「提交事实」判据（cres.committed / ctx->ledger.txn_id 推进）：延后路径在入队时
 *      当场推进 ctx->ledger.txn_id；组回滚把它**退回**组前值 ⇒ txn.c 的判据从 != 改成 >（单调推进）。
 *   ④ 50 日志桥：C1b 仍在组屏障之前写（「日志先于提交点」由组屏障保证）；未落提交点的组
 *      崩机后不可见（R2），恢复按总账 txn_id 判定 ⇒ 不存在半组可见（设计单 §4）。
 *   ⑤ 显式收口点（漏一个 = 尾组永远不落盘）：volume_flush / volume_close / 快照 / 子卷 /
 *      batch_begin/end / txn_commit(sync) / 驱动 FLUSH_BUFFERS / CLEANUP / CLOSE / 卸载 / 检查点
 *      （清单与接线逐条见 docs/COMMIT-GROUP-LANDING-2026-12-16.md）。
 *
 * 默认关：STFS_COMMIT_GROUP_N=1 ⇒ cg_on=0 ⇒ 下面全部分支不进，行为与引入前逐字相同。
 * ========================================================================== */
#define COW_CG_NS_PER_MS ((int64_t)1000000)

/* 这一笔改动能不能进组（形状判据；必须在任何副作用之前判完）。 */
static uint32_t cow_cg_eligible(const stfs_meta_context_t *ctx, const stfs_meta_edit_t *edit)
{
    const stfs_meta_ctx_internal_t *ci = stfs_meta_ctx_i(ctx);

    if (ci->cg_on == 0u || ci->cg_suspend != 0u) {
        return 0u;
    }
    if (ci->cg_count >= (uint32_t)STFS_META_COMMIT_GROUP_MAX) {
        return 0u;
    }
    if (edit->ledger_dirty == 0u) {
        return 0u;               /* 没有提交点 ⇒ 没有可延后的 D */
    }
    if (edit->bump_volume != 0u || edit->pending_handover != 0u) {
        return 0u;               /* 整卷结构变更 / 移交：必须当场落盘 */
    }
    if (stfs_meta_refcount_enabled(ctx) != 0u) {
        return 0u;               /* 计数表的 undo 必须与提交点同一次落地（与批同一条纪律） */
    }
    if (ci->subvol_writeback != 0u || ctx->view_subvol != 0u || ctx->view_snapshot != 0u) {
        return 0u;               /* 视图挂载：提交点字段/回写规则不同，不进组 */
    }
    if (stfs_meta_batch_of((stfs_meta_context_t *)(uintptr_t)ctx) != NULL) {
        return 0u;               /* 批内提交走 batch 的推迟路径 */
    }
    if (ctx->tables_present == 0u || edit->object_count > (uint32_t)STFS_META_CG_OBJ_MAX) {
        return 0u;
    }
    return 1u;
}

/* 时间边界（懒判）：距组首 ≥ cg_ms ⇒ 1。无钟 / ms=0 ⇒ 0（只靠计数与显式收口）。 */
static uint32_t cow_cg_expired(stfs_meta_context_t *ctx)
{
    stfs_meta_ctx_internal_t *ci = stfs_meta_ctx_i(ctx);
    int64_t now;

    if (ci->cg_count == 0u || ci->cg_ms == 0u || ci->cg_first_ns == 0) {
        return 0u;
    }
    now = stfs_meta_now_ns(ctx);
    if (now <= ci->cg_first_ns) {
        return 0u;
    }
    return ((uint64_t)(now - ci->cg_first_ns) >=
            (uint64_t)ci->cg_ms * (uint64_t)COW_CG_NS_PER_MS)
               ? 1u
               : 0u;
}

/* 阶段 E（组版）：只走「引用计数关」这一支（进组资格已排除 refcount）。失败只记账、绝不上抛。 */
static void cow_cg_retire_item(stfs_meta_context_t *ctx,
                               const stfs_meta_commit_group_item_t *it)
{
    uint32_t k;

    for (k = 0u; k < it->object_count; k++) {
        const stfs_meta_cg_obj_t *o = &it->obj[k];
        stfs_status_t rc;

        if (o->old_cluster == 0u || o->old_clusters == 0u) {
            continue;
        }
        if (stfs_meta_has_snapshots(ctx) != 0u) {
            /* 快照可能引用旧版本：不猜，只记孤儿（与同步阶段 E 同一口径）。 */
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += o->old_clusters;
            continue;
        }
        rc = stfs_meta_object_free(ctx, o->old_cluster, o->old_clusters);
        if (rc != STFS_OK && rc != STFS_ERR_NOT_SUPPORTED) {
            /* 提交点已过：归还失败绝不上抛（上抛 = txn.c 记 ABORTED ⇒ 双提交），只记孤儿。 */
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += o->old_clusters;
        }
    }
}

/** 归还一组新分配的簇（组回滚：对象已写盘但从未成为可见版本）。 */
static void cow_cg_free_new(stfs_meta_context_t *ctx,
                            const stfs_meta_commit_group_item_t *it)
{
    uint32_t k;

    for (k = 0u; k < it->object_count; k++) {
        const stfs_meta_cg_obj_t *o = &it->obj[k];

        if (o->new_cluster != 0u && o->new_clusters != 0u) {
            (void)stfs_meta_object_free(ctx, o->new_cluster, o->new_clusters);
        }
    }
}

/*
 * 组回滚（**整组**）：把主副本总账写回组前视图 → 恢复内存账本/镜像 → 归还组内全部新簇。
 * applied = 已成功写出的提交点数（用于把 stats.ledger_commits 退回）。
 * revert 本身失败 ⇒ 盘上是否已回滚不可判：按 txn.c 的 UNCERTAIN 口径处置（不猜、不释放簇）。
 */
static stfs_status_t cow_cg_rollback(stfs_meta_context_t *ctx, stfs_status_t cause, uint32_t applied,
                                     uint32_t leave_last)
{
    stfs_meta_ctx_internal_t *ci = stfs_meta_ctx_i(ctx);
    uint32_t i, free_n, rb_slot = 0u;
    stfs_status_t rrc;

    ci->cache_epoch += 1u;   /* 回滚（无论 revert 成否）：旧 txn/gen 组合不再被信任 */
    if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
    ci->map_epoch += 1u;     /* R1：map-shard 缓存整表失效 */
    rrc = stfs_meta_ledger_commit_revert(ctx, &ci->cg_base_ledger, &rb_slot);
    if (rrc != STFS_OK) {
        stfs_deferred_event_t ev;

        ci->txn.state = (uint32_t)STFS_META_TXN_UNCERTAIN;
        ci->stats.txn_uncertain += 1u;
        (void)memset(&ev, 0, sizeof(ev));
        ev.struct_size = (uint32_t)sizeof(ev);
        ev.kind = (uint32_t)STFS_EVENT_APPEND_UNCERTAIN_PENDING;
        (void)stfs_meta_event_push((stfs_handle_t)(uintptr_t)ctx, &ev, NULL);
        ci->cg_rollbacks += 1u;
        ci->cg_count = 0u;
        ci->cg_rel_n = 0u;      /* H-27：同上，revert 失败也绝不释放旧簇 */
        ci->cg_closing = 0u;
        ci->cg_first_ns = 0;
        return cause;
    }
    /* 盘上已是组前状态 ⇒ 内存跟上（账本/镜像/槽位），再归还新簇。 */
    ctx->ledger = ci->cg_base_ledger;
    ci->ext_slot = rb_slot;            /* 回滚写出的 base 扩展就落在 rb_slot */
    ci->mounted_at_seq = ci->cg_base_mounted_seq;
    if (ci->stats.ledger_commits >= (uint64_t)applied) {
        ci->stats.ledger_commits -= (uint64_t)applied;
    }
    /* leave_last=1（由 cow_cg_defer_commit 的调用方 txn.c 拥有最后一笔的簇）：最后一笔由
     * txn.c 的 edit_release_mirror_new / abort 归还 ⇒ 这里不重复归还（防双释放）。 */
    free_n = (leave_last != 0u && ci->cg_count > 0u) ? (ci->cg_count - 1u) : ci->cg_count;
    for (i = 0u; i < free_n; i++) {
        cow_cg_free_new(ctx, &ci->cg_items[i]);
    }
    /* H-27：回滚时归还组内新分配的文件数据/映射/blob 簇（undo 任务）；旧版本释放任务（无 bit31）
     * 一律丢弃（旧版本仍是盘上 base 的一部分，绝不释放）。cg_closing 期间执行器不再入队。 */
    ci->cg_closing = 1u;
    for (i = 0u; i < ci->cg_rel_n; i++) {
        if ((ci->cg_rel[i].kind & STFS_META_CG_REL_UNDO_FLAG) != 0u) {
            stfs_meta_cg_release_exec(ctx, &ci->cg_rel[i]);
        }
    }
    ci->cg_closing = 0u;
    ci->cg_count = 0u;
    ci->cg_rel_n = 0u;          /* H-27：回滚/丢弃组内待退休任务，旧簇一个都不释放（盘上 base 仍引用它们） */
    ci->cg_closing = 0u;
    ci->cg_first_ns = 0;
    ci->cg_rollbacks += 1u;
    if (stfs_meta_tables_load(ctx) != STFS_OK) {
        ci->subject_table.head.count = 0u;   /* 与 batch_discard 同口径：绝不半新半旧 */
    }
    stfs_meta_subject_index_invalidate(ctx);   /* 组回滚重载/清空主体镜像 ⇒ 主体哈希索引作废 */
    /* task-7 目录名内存索引在组内 rm/rename/link 时已增量改动；整组回滚后盘上/镜像回到组前
     * 状态 ⇒ 旧索引条目（已按 note_remove 删掉的名字）会误报 NOT_FOUND，必须整表作废重建。 */
    stfs_meta_dir_index_flush(ctx);
    return cause;
}

/* 组关闭：屏障 → D(1..k) → (可选 commit_flush 屏障) → E(1..k)。失败 = 整组回滚。 */
static stfs_status_t cow_cg_close(stfs_meta_context_t *ctx, uint32_t leave_last)
{
    stfs_meta_ctx_internal_t *ci = stfs_meta_ctx_i(ctx);
    stfs_status_t rc;
    uint32_t i, applied = 0u;

    if (ci->cg_count == 0u) {
        return STFS_OK;
    }
    /* 1. 组屏障：一次，覆盖组内全部数据写（C）与日志桥（C1b）。 */
    if ((ctx->flags_effective & STFS_META_OPEN_NO_COMMIT_BARRIER) == 0u) {
        stfs_st_flush_result_t barr;

        barr.struct_size = (uint32_t)sizeof(barr);
        barr.shards_written = 0u;
        barr.device_barrier = 0u;
        barr.reserved0 = 0u;
        rc = stfs_st_flush(ctx->storage_handle, 1u, &barr);
        if (rc != STFS_OK) {
            return cow_cg_rollback(ctx, rc, 0u, leave_last);
        }
    }
    /* 2. D(1..k)：逐笔 ext→v1 成对写（危险点 B：扩展扇区与 v1 同笔延后、同序写出）。 */
    for (i = 0u; i < ci->cg_count; i++) {
        uint32_t behind = 0u;

        rc = stfs_meta_ledger_commit_apply_one(ctx, &ci->cg_items[i].view,
                                               ci->cg_items[i].slot, &behind);
        if (rc != STFS_OK) {
            return cow_cg_rollback(ctx, rc, applied, leave_last);
        }
        applied += 1u;
        if (behind != 0u) {
            ci->cg_secondary_fail_n += 1u;   /* 副副本落后：可见降级（不改提交结论） */
        }
    }
    /* 3. 可选：提交点后置屏障（commit_flush，默认 0）——组内一次；失败不改提交结论。 */
    if (ctx->commit_flush != 0u) {
        stfs_st_flush_result_t barr;
        stfs_status_t frc;

        (void)memset(&barr, 0, sizeof(barr));
        barr.struct_size = (uint32_t)sizeof(barr);
        frc = stfs_st_flush(ctx->storage_handle, 1u, &barr);
        ci->stats.commit_flush_n += 1u;
        if (frc != STFS_OK) {
            ci->stats.commit_flush_fail_n += 1u;
            ci->stats.commit_flush_last_error = (uint64_t)(int64_t)frc;
            ctx->durable_unproven = 1u;
        } else if (barr.device_barrier == 0u) {
            ci->stats.commit_flush_no_barrier_n += 1u;
            ctx->durable_unproven = 1u;
        }
    }
    /* 4. E(1..k)：全部提交点已落盘之后才归还旧簇（危险点 A）。
     * H-27：file/dir/attr 手工释放的旧数据/旧映射/旧对象/blob 也在这里统一执行（在元数据旧像
     * E 之前：删除对象任务还要按旧主体/旧映射遍历；旧映射与旧数据此刻仍在盘上未释放）。
     * E 在 D 之后执行 ⇒ 失败不能回滚已提交的 D（沿用既有口径：只把未放掉的簇记 orphan_clusters，
     * 不上抛、不双提交）；cg_closing=1 保证执行器内部不再把释放重新入队。 */
    ci->cg_closing = 1u;
    for (i = 0u; i < ci->cg_rel_n; i++) {
        if ((ci->cg_rel[i].kind & STFS_META_CG_REL_UNDO_FLAG) == 0u) {
            stfs_meta_cg_release_exec(ctx, &ci->cg_rel[i]);
        }
    }
    ci->cg_rel_n = 0u;
    ci->cg_closing = 0u;
    for (i = 0u; i < ci->cg_count; i++) {
        cow_cg_retire_item(ctx, &ci->cg_items[i]);
    }
    ci->cg_seq += 1u;
    ci->cg_closes += 1u;
    ci->cg_count = 0u;
    ci->cg_first_ns = 0;
    return STFS_OK;
}

/* 一笔记入组：D 视图/槽位当场算好并推进内存账本，F 立即做，E 留到组关闭。 */
static stfs_status_t cow_cg_defer_commit(stfs_meta_context_t *ctx, const stfs_meta_edit_t *edit,
                                         stfs_meta_commit_result_t *res,
                                         stfs_meta_commit_result_t *out)
{
    stfs_meta_ctx_internal_t *ci = stfs_meta_ctx_i(ctx);
    stfs_meta_commit_group_item_t *it;
    stfs_meta_ledger_view_t view;
    stfs_meta_commit_result_t lres;
    uint32_t slot = 0u, k;
    stfs_status_t rc;

    if (ci->cg_count == 0u) {
        ci->cg_base_ledger = ctx->ledger;
        ci->cg_base_ext_slot = ci->ext_slot;
        ci->cg_base_mounted_seq = ci->mounted_at_seq;
        ci->cg_first_ns = stfs_meta_now_ns(ctx);
        ci->cg_rel_n = 0u;
        ci->cg_closing = 0u;
    }
    (void)memset(&lres, 0, sizeof(lres));
    lres.struct_size = (uint32_t)sizeof(lres);
    rc = stfs_meta_ledger_commit_defer(ctx, &edit->ledger, &view, &slot, &lres);
    if (rc != STFS_OK) {
        /* A3 已在内存主体表换上本笔的新指针/世代，而盘上提交点未变：本笔失败时
         * 让内存镜像回到盘上版本，不能留半新状态。组里已有待落项 ⇒ 整组回滚
         * （尚未写任何 D）；否则只需重载镜像（与 txn.c 失败路径同口径）。 */
        if (ci->cg_count != 0u) {
            return cow_cg_rollback(ctx, rc, 0u, 0u);
        }
        if (stfs_meta_tables_load(ctx) != STFS_OK) {
            ci->subject_table.head.count = 0u;
        }
        stfs_meta_subject_index_invalidate(ctx);   /* 镜像重载/清空主体镜像 ⇒ 主体哈希索引作废 */
        stfs_meta_dir_index_flush(ctx);   /* 镜像重载 ⇒ 目录名内存索引作废 */
        ci->cache_epoch += 1u;   /* 重载镜像后旧缓存键不再可信 */
        if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
        ci->map_epoch += 1u;     /* R1：map-shard 键同口径失效 */
        return rc;
    }
    ci->cache_epoch += 1u;   /* 入队即推进内存 txn_id ⇒ 旧缓存键立即失效 */
    if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
    it = &ci->cg_items[ci->cg_count];
    (void)memset(it, 0, sizeof(*it));
    it->view = view;
    it->slot = slot;
    it->object_count = edit->object_count;
    for (k = 0u; k < edit->object_count && k < (uint32_t)STFS_META_CG_OBJ_MAX; k++) {
        const stfs_meta_edit_object_t *o = &edit->objects[k];

        it->obj[k].new_cluster = o->new_cluster;
        it->obj[k].new_clusters = o->clusters;
        it->obj[k].old_cluster = o->old_cluster;
        it->obj[k].old_clusters = o->old_clusters;
        it->obj[k].mirror = o->mirror;
    }
    ci->cg_count += 1u;
    /* 阶段 F：内存索引当场换（设计 §1：它不改盘，可见性要即时）。 */
    stfs_meta_subject_chain_commit(ctx, edit);
    res->txn_id = lres.txn_id;
    res->commit_seq = lres.commit_seq;
    res->committed = 1u;
    res->ledger_degraded = 0u;
    res->secondary_behind = 0u;
    res->retryable = 0u;
    if (out != NULL) {
        *out = *res;
    }
    if (ci->cg_count >= ci->cg_n) {
        rc = cow_cg_close(ctx, (edit->reserved0 != 0u) ? 1u : 0u);
        if (rc != STFS_OK) {
            /* 组已整体回滚：这笔**未提交**（txn.c 据此按确定未生效处置）。 */
            res->committed = 0u;
            res->commit_seq = 0u;
            res->txn_id = ctx->ledger.txn_id;
            if (out != NULL) {
                *out = *res;
            }
            return rc;
        }
    }
    return STFS_OK;
}

/* --- 包内入口（声明在 meta_internal.h；驱动按 extern 直调，同 stfs_st_write_window_set 手法）--- */
stfs_status_t stfs_meta_commit_group_config(stfs_handle_t volume, uint32_t n, uint32_t ms)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_ctx_internal_t *ci;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    ci = stfs_meta_ctx_i(ctx);
    if (ci->cg_count != 0u) {
        return STFS_ERR_BUSY;   /* 半开组换组宽没有定义 */
    }
    if (n < 1u) {
        n = 1u;
    }
    if (n > (uint32_t)STFS_META_COMMIT_GROUP_MAX) {
        n = (uint32_t)STFS_META_COMMIT_GROUP_MAX;
    }
    ci->cg_n = n;
    ci->cg_ms = ms;
    ci->cg_on = (n > 1u) ? 1u : 0u;
    return STFS_OK;
}

/* ★W1B Step B：40 读入口的 retire guard。组里有待落提交点时，先按序收掉整组
 * （cow_cg_close → 提交点真正落盘/失败整组回滚），再服务读；close 失败原样上浮。
 * 这样读从不观察「只在内存镜像里、盘上尚无提交点」的组内状态。
 * 无有效 ctx 时返回 OK（交给调用方原有的句柄错误分类）。 */
stfs_status_t stfs_meta_read_retire_ctx(stfs_meta_context_t *ctx)
{
    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC ||
        ctx->state != STFS_META_STATE_OPEN) {
        return STFS_OK;
    }
    if (stfs_meta_ctx_i(ctx)->cg_count == 0u) {
        return STFS_OK;
    }
    return stfs_meta_commit_group_close_ctx(ctx);
}

uint32_t stfs_meta_commit_group_pending(const stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    return (ctx != NULL) ? stfs_meta_ctx_i(ctx)->cg_count : 0u;
}

stfs_status_t stfs_meta_commit_group_close_ctx(stfs_meta_context_t *ctx)
{
    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC ||
        ctx->state != STFS_META_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return cow_cg_close(ctx, 0u);
}

stfs_status_t stfs_meta_commit_group_close(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_meta_commit_group_close_ctx(ctx);
}

void stfs_meta_commit_group_suspend(stfs_meta_context_t *ctx, uint32_t on)
{
    if (ctx != NULL) {
        stfs_meta_ctx_i(ctx)->cg_suspend = (on != 0u) ? 1u : 0u;
    }
}

/* H-27：pending 组存在即需延迟旧簇退休；cg_closing 期间（组关闭执行 E）不再入队。 */
uint32_t stfs_meta_cg_pending(const stfs_meta_context_t *ctx)
{
    const stfs_meta_ctx_internal_t *ci;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) { return 0u; }
    ci = stfs_meta_ctx_i(ctx);
    return (ci->cg_count != 0u && ci->cg_closing == 0u) ? 1u : 0u;
}

stfs_status_t stfs_meta_cg_force_sync_begin(stfs_meta_context_t *ctx, uint32_t *saved_suspend)
{
    stfs_meta_ctx_internal_t *ci;

    if (ctx == NULL || saved_suspend == NULL) { return STFS_ERR_INVALID_ARG; }
    ci = stfs_meta_ctx_i(ctx);
    *saved_suspend = ci->cg_suspend;
    ci->cg_suspend = 1u;
    if (ci->cg_count != 0u) {
        return cow_cg_close(ctx, 0u);
    }
    return STFS_OK;
}

void stfs_meta_cg_force_sync_end(stfs_meta_context_t *ctx, uint32_t saved_suspend)
{
    if (ctx != NULL) {
        stfs_meta_ctx_i(ctx)->cg_suspend = saved_suspend;
    }
}

/* H-27/H-33：提交前容量预检（唯一实现；file.c/dir.c 共用）。预计任务数 est_tasks 会超出
 * 有界退休/撤销表时，在提交前先关闭已有 pending 组并 cg_suspend=1，让本次提交走同步 D/E、
 * 不入队任务；结束由 stfs_meta_cg_precommit_end 恢复 suspend。容量足够时零开销。 */
stfs_status_t stfs_meta_cg_precommit(stfs_meta_context_t *ctx, uint32_t est_tasks,
                                     uint32_t *saved_suspend, uint32_t *forced)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_status_t rc;

    *saved_suspend = 0u;
    *forced = 0u;
    if (ctx == NULL) { return STFS_OK; }
    ci = stfs_meta_ctx_i(ctx);
    if (est_tasks <= STFS_META_CG_REL_MAX &&
        (ci->cg_count == 0u || ci->cg_rel_n <= STFS_META_CG_REL_MAX - est_tasks)) {
        return STFS_OK;
    }
    rc = stfs_meta_cg_force_sync_begin(ctx, saved_suspend);
    if (rc != STFS_OK) {
        stfs_meta_cg_force_sync_end(ctx, *saved_suspend);
        return rc;
    }
    *forced = 1u;
    return STFS_OK;
}

void stfs_meta_cg_precommit_end(stfs_meta_context_t *ctx, uint32_t saved_suspend, uint32_t forced)
{
    if (forced != 0u) {
        stfs_meta_cg_force_sync_end(ctx, saved_suspend);
    }
}

stfs_status_t stfs_meta_cg_rel_push(stfs_meta_context_t *ctx, uint32_t kind,
                                    uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    stfs_meta_ctx_internal_t *ci;
    stfs_meta_cg_rel_t *r;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) { return STFS_ERR_INVALID_HANDLE; }
    ci = stfs_meta_ctx_i(ctx);
    if (ci->cg_count == 0u || ci->cg_closing != 0u) { return STFS_ERR_NOT_SUPPORTED; }
    if (ci->cg_rel_n >= STFS_META_CG_REL_MAX) {
        ci->cg_rel_overflow += 1u;
        return STFS_ERR_NO_SPACE;   /* 有界表满：调用方必须按「宁可泄漏、绝不提前释放」处理 */
    }
    r = &ci->cg_rel[ci->cg_rel_n];
    (void)memset(r, 0, sizeof(*r));
    r->kind = kind;
    r->a = a; r->b = b; r->c = c; r->d = d;
    ci->cg_rel_n += 1u;
    return STFS_OK;
}

stfs_status_t stfs_meta_edit_commit(stfs_meta_context_t *ctx, stfs_meta_edit_t *edit,
                                    stfs_meta_commit_result_t *out)
{
    stfs_meta_commit_result_t res;
    stfs_status_t rc;
    uint32_t i;
    uint32_t window_open = 0u;   /* ★task-127：本次提交是否真的开了 30 的写窗口 */
    cow_reclaim_t reserved;
    /* task-190：可写子卷视图的视图根（提交成功后要落到内存镜像；默认 0 = 不走这条路）。 */
    stfs_cluster_t wb_view_root = 0u;
    uint32_t wb_view_clusters = 0u;
    uint32_t wb_active = 0u;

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
    stfs_debug_site = "edit-enter";
    /*
     * ★task-190：可写子卷视图的**硬前置** —— 引用计数必须开着。
     *
     * 为什么在提交期判（而不是挂载期）：子卷视图换掉的那一版根是**共享**对象，释放它
     * 只能靠"减一条边、归 0 才真回收"；没有记账时的替代路径是"回收记录复用"，而那些簇
     * 仍被主卷/快照/其它克隆引用着 ⇒ 复用即覆盖活数据。宁可**如实拒绝这一次写**，
     * 也不写出一份"看起来成功"的损坏。
     *
     * 为什么不能在挂载期拒：引用计数的启用入口按架构是**挂载之后**的
     * `stfs_meta_refcount_attach()`（它要读盘上的计数表 / 用对象图重建）⇒ 挂载期判它
     * 等于要求调用方去走一条不存在的顺序。
     * 拒绝发生在**任何对象分配/写盘之前**（下面才进阶段 A）⇒ 失败零副作用。
     */
    if (ctx->view_subvol != 0u && stfs_meta_ctx_i(ctx)->subvol_writeback != 0u &&
        stfs_meta_refcount_enabled(ctx) == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    /*
     * task-157：批开着 ⇒ 要么这笔"可推迟"（进批），要么如实拒绝。
     *
     * 为什么拒绝而不是"立即提交"：批的承诺是"要么全可见、要么全不可见"。结构变更
     * （VOLUME 世代）、移交、表类对象提交若插在批中间落地，就会把批的前半段提前变成
     * 可见版本 —— 那正是批要消灭的东西。拒绝时**批状态一字未改**（成员资格必须在任何
     * 副作用之前判完），调用方先 `stfs_meta_batch_end()` 再来。
     */
    if (stfs_meta_batch_of(ctx) != NULL) {
        if (stfs_meta_batch_can_defer(ctx, edit) != 0u) {
            return stfs_meta_batch_defer_commit(ctx, edit, out);
        }
        return STFS_ERR_BUSY;
    }
    /*
     * ★task-210：组提交的**时间边界（懒判）**与**不可进组的提交**：
     *   · 距组首 ≥ cg_ms（时间到）或这一笔形状上不能进组（结构变更 / 移交 / 计数开 / 视图…）
     *   ⇒ 先把旧组按序收掉再继续。失败（组已整体回滚）⇒ 本次提交**尚未开始** ⇒ 零副作用返回。
     * 默认关（cg_on=0）时 cg_count 恒 0 ⇒ 这段一个分支都不进。
     */
    if (stfs_meta_ctx_i(ctx)->cg_count != 0u &&
        (cow_cg_expired(ctx) != 0u || cow_cg_eligible(ctx, edit) == 0u)) {
        rc = cow_cg_close(ctx, 0u);
        if (rc != STFS_OK) {
            return rc;
        }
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
        stfs_meta_ctx_i(ctx)->subject_table.head.next_id != 0u) {
        cow_reclaim_t rec;

        rec.cluster = stfs_meta_ctx_i(ctx)->subject_table.head.next_id;   /* B7：首簇 */
        rec.clusters = stfs_meta_ctx_i(ctx)->subject_table.reserved0;     /* B7：簇数 */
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
    /*
     * --- A1d. task-190：可写子卷视图 ⇒ 排一个**子卷表**对象（根要写回条目）--------
     *
     * 只有在"闸门开 + 本次提交换了主体表根"时才排。闸门关着（默认）或挂的是活动层 /
     * 快照视图时，这段一个对象都不加 ⇒ 对象数、提交点数、屏障数与引入前逐字相同
     * （判据：`build.py` 全绿 + 提交统计不变）。
     *
     * 顺带把"旧视图根"记成**旧版本对象**（`old_cluster`）：它与普通根不同 —— 普通根靠
     * 新根里的回收记录（`head.next_id`）在下一笔提交归还，而共享根**不许**走那条路
     * （那些簇还被主卷/快照/克隆引用）⇒ 走引用计数在阶段 E 释放这一条边，归 0 才真回收。
     */
    if (ctx->view_subvol != 0u && stfs_meta_ctx_i(ctx)->subvol_writeback != 0u &&
        edit->write_subject_table != 0u) {
        rc = stfs_meta_subvol_table_stage(ctx, edit);
        if (rc != STFS_OK) {
            return rc;
        }
        for (i = 0u; i < edit->object_count; i++) {
            stfs_meta_edit_object_t *ro = &edit->objects[i];

            if (ro->mirror != (uint32_t)STFS_META_MIRROR_SUBJECT_ROOT) {
                continue;
            }
            if (ro->old_cluster == 0u) {
                ro->old_cluster = stfs_meta_ctx_i(ctx)->subject_chain.cluster;
                ro->old_clusters = (ro->old_cluster != 0u)
                                       ? stfs_meta_ctx_i(ctx)->subject_chain.clusters
                                       : 0u;
            }
            break;
        }
        wb_active = 1u;
    }
    /*
     * --- A1c. F1.1b：引用计数表的对象（开关关 ⇒ 一个都不排，与引入前逐字相同）----
     * 放在主体表分片之后：条目估算要用到此刻已排进改动集的对象数。
     */
    rc = stfs_meta_refcount_stage(ctx, edit, NULL);
    if (rc != STFS_OK) {
        return rc;
    }

    /* --- A2a. 用户对象的新簇（暂存时已知簇数） ------------------------- */
    stfs_debug_site = "edit-A2a";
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
    stfs_debug_site = "edit-B";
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
    stfs_meta_ctx_i(ctx)->subject_table.head.next_id = 0u;
    stfs_meta_ctx_i(ctx)->subject_table.reserved0 = 0u;   /* B7：回收记录的另一半（簇数）一并清 0 */

    /* --- A2b. 镜像对象的新簇（簇数到 B 之后才知道） --------------------- */
    stfs_debug_site = "edit-A2b";
    rc = edit_alloc_objects(ctx, edit, &res, &reserved);
    if (rc != STFS_OK) {
        return cow_commit_fail_refc(ctx, rc);
    }
    /*
     * --- A2c. task-190：把**新视图根**填进子卷表条目并重物化载荷 -------------
     * 位置必须在 A2b 之后：新根对象的簇号那时才确定（簇数要等阶段 B 组装完）。
     * 位置必须在阶段 C 之前：写下的子卷表对象必须已经带着新根。
     */
    if (wb_active != 0u) {
        stfs_cluster_t vroot = 0u;
        uint32_t vclusters = 0u;

        for (i = 0u; i < edit->object_count; i++) {
            const stfs_meta_edit_object_t *ro = &edit->objects[i];

            if (ro->mirror == (uint32_t)STFS_META_MIRROR_SUBJECT_ROOT) {
                vroot = ro->new_cluster;
                vclusters = ro->clusters;
                break;
            }
        }
        if (vroot == 0u || vclusters == 0u) {
            return cow_commit_fail_refc(ctx, STFS_ERR_CORRUPT);   /* 根没成形 ⇒ 不回写半张表 */
        }
        rc = cow_subvol_wb_fill(ctx, edit, vroot, vclusters);
        if (rc != STFS_OK) {
            return cow_commit_fail_refc(ctx, rc);
        }
        wb_view_root = vroot;
        wb_view_clusters = vclusters;
    }
    /*
     * --- B3. F1.1b：retain 本次提交写下的每个新对象，并把计数表序列化 ----------
     * 位置在 A2b **之后**：此刻所有新簇号都已确定（用户对象 + 镜像对象）。
     */
    rc = stfs_meta_refcount_fill(ctx, edit);
    if (rc != STFS_OK) {
        return cow_commit_fail_refc(ctx, rc);
    }

    /* --- C. 写新对象（此刻无人引用，因而不可见） ----------------------- */
    /*
     * ★task-127（判据② 第二半）：**提交窗口写合并**。
     *
     * 墙在哪（实测，2026-12-16）：1 MiB putpat 的 28 次设备写里 20 次是固定的小写 ——
     * 阶段 C 的**每个对象各发一次、每次 1 簇**，与数据量无关（4 KiB 文件同样 19 次）。
     * 这些对象在分配器上是**连续簇**，却逐簇各下一次设备写。
     *
     * 做法：把阶段 C 的整簇对象写先攒进包 30 的"提交窗口"（`stfs_st_write_window_*`），
     * 由 30 按 LBA 升序把相邻簇拼**一次**设备写。默认关：开关关 / 簇工作区只有 1 簇时
     * `begin` 什么都不做、`active()` 回报 0 ⇒ 本层读数与今天逐字相同。
     *
     * 位置纪律（C1）：开窗在阶段 C 之前，**关窗在 C1b（日志桥）之前** ⇒ 对象先落盘，
     * 日志与提交点才落在它们之后 —— 与今天同一条顺序（只把"对象之间"的重排权交给窗口，
     * 而对象之间本来就没有读依赖）。关窗失败 ⇒ 与对象写当场失败同一分类：
     * 本次提交作废、不落日志、不落提交点。
     */
    /* b227（WCWIN-FIX A）：阶段 C 单出口 —— 任何早退/失败都先 end（若开过窗）再
     * cow_commit_fail_refc；不要把关窗塞进 fail_refc（它会在未开窗/已关窗后误伤外层）。 */
    {
        stfs_status_t c_rc = STFS_OK;
        uint32_t wgap = 0u;
        uint32_t wquick = 0u;

        if (stfs_st_write_window_begin(ctx->storage_handle) == STFS_OK) {
            window_open = (uint32_t)stfs_st_write_window_active(ctx->storage_handle);
        }
        stfs_debug_site = "edit-C";
        {
            uint32_t bi = 0u;

            while (bi < edit->object_count) {
                stfs_meta_edit_object_t *o = &edit->objects[bi];
                uint32_t batch_n = 0u, k;
                uint32_t total_cl = 0u;
                stfs_cluster_t first_cl;
                uint64_t subj_wb0;

                if (o->clusters == 0u || o->written != 0u) {
                    bi += 1u;
                    continue; /* 只动世代，或重试时复用已写好的新版本 */
                }
                if (o->content == NULL) {
                    c_rc = STFS_ERR_INVALID_ARG;
                    break;
                }
                stfs_debug_site = "edit-C-obj";
                stfs_debug_obj_i = bi;
                stfs_debug_obj_kind = o->desc.kind;
                stfs_debug_obj_clusters = o->clusters;
                stfs_debug_obj_newcluster = (unsigned long long)o->new_cluster;
                subj_wb0 = ctx->storage.io_write_bytes;
                /* W2：相邻对象（new_cluster 连续、整对象）合并成一次设备写。
                 * 上限 8 簇，分两段工作区（源展平 + 封簇 staging，各 ≤64KiB）；
                 * 拿不到工作区或只有 1 个对象 ⇒ 逐对象旧路径。 */
                first_cl = o->new_cluster;
                for (k = bi; k < edit->object_count && batch_n < 8u; k++) {
                    stfs_meta_edit_object_t *ok = &edit->objects[k];
                    if (ok->clusters == 0u || ok->written != 0u || ok->content == NULL) {
                        break;
                    }
                    if (batch_n != 0u &&
                        (stfs_cluster_t)(first_cl + total_cl) != ok->new_cluster) {
                        break;
                    }
                    if (total_cl + ok->clusters > 8u) {
                        break;
                    }
                    total_cl += ok->clusters;
                    batch_n += 1u;
                }
                if (batch_n > 1u && window_open == 0u) {
                    uint32_t src_len = total_cl * ctx->payload_bytes;
                    uint32_t cs = (uint32_t)ctx->ledger.cluster_size;
                    uint32_t stg_len = total_cl * cs;
                    uint32_t wmark = stfs_meta_ctx_i(ctx)->work_used;
                    uint8_t *wbuf = (cs != 0u && stg_len > src_len)
                                        ? (uint8_t *)stfs_meta_work_acquire(ctx, src_len + stg_len)
                                        : NULL;

                    if (wbuf != NULL) {
                        uint8_t *src = wbuf;
                        uint8_t *stg = wbuf + src_len;
                        stfs_st_io_result_t bio;
                        stfs_status_t brc;
                        uint32_t off_cl = 0u;

                        for (k = 0u; k < batch_n; k++) {
                            stfs_meta_edit_object_t *ok = &edit->objects[bi + k];

                            memcpy(src + (size_t)off_cl * (size_t)ctx->payload_bytes,
                                   ok->content,
                                   (size_t)ok->clusters * (size_t)ctx->payload_bytes);
                            off_cl += ok->clusters;
                        }
                        memset(&bio, 0, sizeof(bio));
                        bio.struct_size = (uint32_t)sizeof(bio);
                        brc = stfs_st_write_clusters_headed(ctx->storage_handle, first_cl,
                                                            total_cl, src, 0u, src,
                                                            ctx->payload_bytes, stg, stg_len,
                                                            (uint32_t)STFS_ST_PURPOSE_NORMAL, &bio);
                        stfs_meta_ctx_i(ctx)->work_used = wmark;
                        if (brc != STFS_OK) {
                            c_rc = brc;
                            break;
                        }
                        for (k = 0u; k < batch_n; k++) {
                            stfs_meta_edit_object_t *ok = &edit->objects[bi + k];

                            if (ok->desc.kind == (uint32_t)STFS_META_OBJ_SUBJECT_TABLE) {
                                /* 与 io_write_bytes 同口径：设备字节 = 簇数 × 簇大小（含簇头）。 */
                                g_stfs_dbg_wb_subj += (unsigned long long)ok->clusters *
                                                      (unsigned long long)ctx->ledger.cluster_size;
                            }
                            ok->written = 1u;
                            stfs_meta_ctx_i(ctx)->stats.objects_written += 1u;
                            res.objects_written += 1u;
                            edit_apply_ledger_fields(edit, ok);
                        }
                        bi += batch_n;
                        continue;
                    }
                }
                c_rc = stfs_meta_object_write_prepared(ctx, o->new_cluster, o->clusters, o->content);
                if (c_rc != STFS_OK) {
                    break;
                }
                if (o->desc.kind == (uint32_t)STFS_META_OBJ_SUBJECT_TABLE) {
                    if (window_open != 0u) {
                        g_stfs_dbg_wb_subj += (unsigned long long)o->clusters *
                                              (unsigned long long)ctx->ledger.cluster_size;
                    } else {
                        g_stfs_dbg_wb_subj += (unsigned long long)(ctx->storage.io_write_bytes - subj_wb0);
                    }
                }
                o->written = 1u;
                stfs_meta_ctx_i(ctx)->stats.objects_written += 1u;
                res.objects_written += 1u;
                edit_apply_ledger_fields(edit, o);
                bi += 1u;
            }
        }

        stfs_debug_site = "edit-Cdone";
        /* INV-W1：开过窗就恰好一次 end；对象失败/入参失败都走这里。 */
        if (window_open != 0u) {
            stfs_status_t wrc;
            stfs_debug_site = "edit-C-win";
            window_open = 0u;
            wrc = stfs_st_write_window_end(ctx->storage_handle, &wgap, &wquick);
            if (c_rc == STFS_OK) { c_rc = wrc; }
        }
        if (wgap != 0u) { g_stfs_dbg_wcwin_gap += 1ull; }
        if (wquick != 0u) { g_stfs_dbg_wcwin_quick += 1ull; }
        if (c_rc != STFS_OK) {
            return cow_commit_fail_refc(ctx, c_rc);
        }
    }

    /*
     * --- C1b. R-b：提交点 → 日志桥（装配层注册；**未注册 ⇒ 逐字不变**）-------------
     * 位置：阶段 C 之后、C2 屏障之前 —— 桥写下的日志条目**被同一次屏障覆盖** ⇒
     * "日志先于提交点记录落盘"的顺序由既有屏障一并保证（不新增屏障、不新增写次数的判据）。
     * 桥返回非 OK ⇒ **不落提交点**（与"屏障失败不落提交点"同一条纪律）：宁可本次提交
     * 未发生，也不留下"提交点已落、日志却没记上"的窗口（那就是恢复空转的根源）。
     */
    stfs_debug_site = "edit-C1b";
    if (edit->ledger_dirty != 0u && ctx->journal_ready != 0u && stfs_meta_ctx_i(ctx)->journal_hook != NULL) {
        stfs_meta_commit_fact_t fact;

        memset(&fact, 0, sizeof(fact));
        fact.struct_size      = (uint32_t)sizeof(fact);
        fact.objects_written  = res.objects_written;
        fact.txn_id           = ctx->ledger.txn_id;
        fact.commit_seq       = 0u;   /* 提交前未知 ⇒ 0（不猜；真值在阶段 D 的 res.commit_seq） */
        fact.retired_clusters = 0u;   /* 回收在阶段 E（提交点之后）⇒ 此刻如实为 0 */
        rc = stfs_meta_ctx_i(ctx)->journal_hook(ctx->journal, stfs_meta_ctx_i(ctx)->journal_hook_user, &fact, NULL);
        if (rc != STFS_OK) {
            if (out != NULL) {
                *out = res;
            }
            return cow_commit_fail_refc(ctx, rc);
        }
    }

    /*
     * ★task-210：可进组 ⇒ **C2 屏障、D（总账提交点）、E（旧簇回收）一起延后到组关闭**
     * （见 cow_cg_defer_commit / cow_cg_close；数据（C）与日志桥（C1b）已经落盘）。
     * 默认关时 cow_cg_eligible 恒 0 ⇒ 不走这条路，与引入前逐字相同。
     */
    if (cow_cg_eligible(ctx, edit) != 0u) {
        return cow_cg_defer_commit(ctx, edit, &res, out);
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
    stfs_debug_site = "edit-C2";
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
            return cow_commit_fail_refc(ctx, rc);
        }
    }

    /*
     * --- D. 总账：提交点 ----------------------------------------------
     * ★task-190：可写子卷视图这一档，提交点里的 `subject_table_cluster` 必须是**主卷**根。
     * 阶段 C 的 `edit_apply_ledger_fields` 已经把 `edit->ledger` 换成了**新的视图根**
     * （那是本挂载的读面，不是卷的提交点）⇒ 写提交点前替换成主卷根、写完立刻换回。
     * 判据（变异可自证）：去掉这里的替换 ⇒ 一次子卷写之后主卷读回子卷的内容（串卷）。
     */
    if (edit->ledger_dirty != 0u) {
        stfs_meta_commit_result_t lres;
        stfs_cluster_t saved_subj_root = edit->ledger.subject_table_cluster;
        uint32_t saved_subj_clusters = edit->ledger.subject_table_clusters;

        memset(&lres, 0, sizeof(lres));
        lres.struct_size = (uint32_t)sizeof(lres);
        if (wb_active != 0u) {
            edit->ledger.subject_table_cluster = stfs_meta_ctx_i(ctx)->vol_root_cluster;
            edit->ledger.subject_table_clusters = stfs_meta_ctx_i(ctx)->vol_root_clusters;
        }
        stfs_debug_site = "edit-D";
        rc = stfs_meta_ledger_commit(ctx, &edit->ledger, &lres);
        if (wb_active != 0u) {
            /* 还原调用方的 edit（它可能被复用），并让**本挂载的读面**回到视图根：
             * `stfs_meta_ledger_commit` 成功时会把 `ctx->ledger` 整体换成刚写的那一版
             * （里面是主卷根）。不换回来，本挂载后续的读会读到主卷（静默串卷）。 */
            edit->ledger.subject_table_cluster = saved_subj_root;
            edit->ledger.subject_table_clusters = saved_subj_clusters;
            if (rc == STFS_OK) {
                ctx->ledger.subject_table_cluster = saved_subj_root;
                ctx->ledger.subject_table_clusters = saved_subj_clusters;
            }
        }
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
            /* 三类失败如实上抛（由 txn.c 决定事务状态）；计数改动一并回滚。 */
            return cow_commit_fail_refc(ctx, rc);
        }
    } else {
        res.committed = 1u;
        res.commit_seq = ctx->ledger.txn_id;
    }

    /*
     * --- D2. F1.1b：提交点已过 ⇒ 计数改动成为新状态（undo 事务结束、采纳新分片簇号）---
     * 放在阶段 E 之前：E 的回收判据要用**新的**引用计数。
     */
    (void)stfs_meta_refcount_commit_end(ctx, edit);
    /*
     * --- D3. task-190：提交点已过 ⇒ 子卷表条目在**内存镜像**里也换到新根 ---------
     * 为什么只能在这里改：A2c 的 fill 是"临时改载荷、立即改回"，镜像里的条目在提交
     * 成功之前必须保持盘上的旧值（否则一次失败的提交会把没落盘的根留在镜像里）。
     */
    if (wb_active != 0u) {
        cow_subvol_wb_apply(ctx, wb_view_root, wb_view_clusters);
    }

    /* --- E. 旧版本簇：无快照则回收，有快照只登记孤儿 ------------------- */
    stfs_debug_site = "edit-E";
    for (i = 0; i < edit->object_count; i++) {
        stfs_meta_edit_object_t *o = &edit->objects[i];

        if (o->old_clusters == 0u || o->old_cluster == 0u) {
            continue;
        }
        /*
         * F1.1b：引用计数表自己的旧像**不受快照约束**（快照记的是主体表根，从不引用计数表），
         * 走自举口径（表自己的 extent 不进表）⇒ 直落回收、不记孤儿。
         */
        if (o->mirror == (uint32_t)STFS_META_MIRROR_REFCOUNT_ROOT ||
            o->mirror == (uint32_t)STFS_META_MIRROR_REFCOUNT_SHARD) {
            rc = stfs_meta_object_free(ctx, o->old_cluster, o->old_clusters);
            if (rc == STFS_OK) {
                res.retired_clusters += o->old_clusters;
            } else if (rc != STFS_ERR_NOT_SUPPORTED) {
                stfs_meta_ctx_i(ctx)->stats.orphan_clusters += o->old_clusters;
                res.orphan_clusters += o->old_clusters;
            }
            continue;
        }
        /*
         * F1.1b：开关打开时，"能不能还"由**引用计数**回答，不再由 has_snapshots 这个全卷冻结门
         * 一刀切。旧像的边在这里释放：refs 归 0 才真回收；仍有人引用（快照/克隆/活动根）⇒ 只减计数，
         * 且**不记孤儿**——它不是孤儿，是仍在被引用的旧版本（记孤儿会把"还活着"记成"泄漏"）。
         */
        if (stfs_meta_refcount_enabled(ctx) != 0u) {
            uint32_t refs = 1u;

            rc = stfs_meta_refcount_release_edge(ctx, o->old_cluster, o->old_clusters, &refs);
            if (rc != STFS_OK) {
                /* 记账不一致（双释放/从未 retain）：按旧口径记账，绝不释放簇。 */
                stfs_meta_ctx_i(ctx)->stats.orphan_clusters += o->old_clusters;
                res.orphan_clusters += o->old_clusters;
                continue;
            }
#if defined(STFS_META_MUTANT_REFC_RELEASE_FREES)
            refs = 0u;   /* 变异：递减短路成直接释放 ⇒ 判据 ③ 必须变红 */
#endif
            if (refs != 0u) {
                continue;
            }
            rc = stfs_meta_object_free(ctx, o->old_cluster, o->old_clusters);
            if (rc == STFS_OK) {
                (void)stfs_meta_refc_reap(&stfs_meta_ctx_i(ctx)->refcount, o->old_cluster,
                                          o->old_clusters);
                res.retired_clusters += o->old_clusters;
            } else if (rc != STFS_ERR_NOT_SUPPORTED) {
                stfs_meta_ctx_i(ctx)->stats.orphan_clusters += o->old_clusters;
                res.orphan_clusters += o->old_clusters;
            }
            continue;
        }
        if (stfs_meta_has_snapshots(ctx) != 0u) {
            /* 快照可能引用旧版本：引用计数属包 70，本层**不猜**，只记孤儿。 */
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += o->old_clusters;
            res.orphan_clusters += o->old_clusters;
            continue;
        }
        rc = stfs_meta_object_free(ctx, o->old_cluster, o->old_clusters);
        if (rc == STFS_OK) {
            res.retired_clusters += o->old_clusters;
        } else if (rc != STFS_ERR_NOT_SUPPORTED) {
            /*
             * ★ C1（Lead 2026-11-12 裁定）：**提交点（阶段 D）已过，这里失败的是「归还」，
             *   不是「提交」** ⇒ 绝不上抛。上抛会让 txn.c 把已生效的提交记成 ABORTED
             *   （「确定未生效」）⇒ 调用方重试 ⇒ 同一改动被提交两次（数据损坏）。
             *
             * 也不静默：按**与「有快照只登记孤儿」同一口径**记账（都是「这批旧像簇暂时不能还，
             *   已记账」）。为什么不加新 stats 字段：`orphan_clusters` 的语义正好吻合，
             *   而为内部泄漏动公开的 `stfs_meta_stats_t` 要走 MINOR + 判据，代价远大于收益。
             */
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += o->old_clusters;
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
        *out_cluster = stfs_meta_ctx_i(ctx)->subject_table.entries[index].obj_cluster;
    }
    if (out_clusters != NULL) {
        *out_clusters = stfs_meta_ctx_i(ctx)->subject_table.entries[index].obj_clusters;
    }
    if (out_gen != NULL) {
        *out_gen = stfs_meta_ctx_i(ctx)->subject_table.entries[index].subject.gen;
    }
    return STFS_OK;
}
