/*
 * quota.c — 包 40（元数据引擎）：**配额**（API v1.9.0 的 `quota_get` / `quota_set`）
 * ============================================================================
 * 契约面：`fs-api-design/stfs.h` 的 `stfs_quota_t`（80 B）、能力位 `STFS_CAP_QUOTA`;
 *        操作码 `STFS_OP_QUOTA_GET/SET`（0x060C/0x060D）、错误码 `STFS_ERR_QUOTA_EXCEEDED`(-71)。
 *
 * ## 语义（逐字段，全部有契约出处；没出处的写在「缺口」里，不自己发明）
 *   · `subject` —— **按责任主体计量**（§21.1 原文："本 FS 的天然粒度（责任主体 subject，
 *     不是 uid）"）。本 FS 的主体词汇表（stfs.h:555-572）里**没有**用户/组/目录子树，
 *     能计量的只有两种：
 *        `STFS_SUBJECT_VOLUME`（a=b=0）      ⇒ 卷级总量
 *        `STFS_SUBJECT_FILE`  （a=FileId）  ⇒ 单个文件
 *     其余 kind（FOLDER_LOG / EXTENT / ...）不是"用户可持有的空间"⇒ `INVALID_ARG`。
 *   · `used_bytes` / `used_inodes` —— **派生值**（见下「用量从哪来」）。
 *   · `limit_bytes` / `limit_inodes` —— `0 = 无限制`（契约 §21.2 原文）。
 *   · `flags` bit0 —— **硬限制**：超出即拒（契约 stfs.h:1698 + §21.2 ⇒ `STFS_ERR_QUOTA_EXCEEDED`）。
 *     bit0 = 0（缺省）= **只记账不拦** —— 与 NTFS 配额的缺省口径一致（默认只记账 + 事件日志）。
 *     未知位一律拒（`INVALID_ARG`：不静默解释调用方的位）。
 *
 * ## 用量从哪来（为什么不累加）
 *   `obj_clusters`（主体表条目，`stfs_meta_layout.h:414`）**本来就是"该主体当前对象簇数"**，
 *   由 CoW 提交路径（`cow.c:1019/1023`）与释放路径（`dir.c` / `subject.c` 的清零）唯一维护。
 *   再在写路径上累加一份 = **第二套实现**，两处一旦漂移就没有单一判据（本项目明令禁止）。
 *   故用量**按需派生**：
 *        FILE   : used_bytes = obj_clusters × cluster_size，used_inodes = 1
 *        VOLUME : Σ（FILE / FOLDER_LOG 且 obj_clusters > 0）的 obj_clusters × cluster_size，
 *                 used_inodes = 这些主体的条数
 *   口径 = `du` 式**计费空间**（含该文件自己的对象：文件头/映射/数据块；不含卷级共享元数据、
 *   总账、日志）。代价：一次 quota 查询是一次**内存**镜像扫描 O(主体数)，**零 I/O**、零挂载成本。
 *
 * ## 持久性（明确：**不落盘**）
 *   上限表内嵌在卷上下文（定长 `STFS_META_QUOTA_SLOTS`，与 `events[]` / 锁表同形），
 *   挂载即空表，卸载即消失。**不动盘上格式**（要持久化得先在契约里给配额对象/卷属性的位置，
 *   那是格式变更，按纪律先报）。挂载期**不需要重建**：用量不是缓存，是每次现场派生。
 *
 * ## 缺口（契约没写、本实现不发明；均已报 Lead）
 *   ① "按用户/组"不可表达：主体词汇表没有该 kind（Windows FSCTL_QUERY_QUOTA 是 per-SID）。
 *   ② 硬限制的**拒绝码**两处不一致：stfs.h:1698 说 `NO_SPACE`，API-设计文档 §21.2 说
 *      `QUOTA_EXCEEDED`。本实现取**更具体**的 -71（`NO_SPACE` 已表示"磁盘满"，混用会让
 *      调用方把"被配额挡"当成"该清理空间"）。
 *   ③ `quota_set` 传入的 `used_*` 语义未定义：本实现**忽略**（用量是只读派生值，不可被写）。
 *   ④ 上限要不要跨挂载持久、要不要事件日志（NTFS 会写事件）、软限制越界是否可观察 —— 全未写。
 *   ⑤ 快照/子卷共享对象时按**对象簇数**计费（同一对象被两个视图引用仍只记一份），
 *      与"逻辑大小"口径不同；契约未定，已登记。
 *   ⑥ **小文件被装进 pack 时，它的数据簇记在 pack 所有者名下**（`file_pack_*` 的成员档只说
 *      位置，`obj_clusters` 仍是该成员自己的对象数）⇒ 文件级 `used_bytes` 会停在"文件头 1 簇"，
 *      不随数据增长；**卷级**（Σ 各主体）仍然是准确的"这卷被占了多少"。这是计费粒度的真实
 *      缺口：per-file 配额对包内成员会失效（永远到不了上限）。契约没写计费粒度 ⇒ 已登记，
 *      不自己发明"按 size_bytes 折算"的口径。
 *
 * ## 判定在执行点（动作式）
 *   硬限制的判定只有一个实现（本文件的 `stfs_meta_quota_gate_write` / `_gate_create`），
 *   调用点也就是"空间/对象真的增长"的那两处执行点：
 *     · `file.c` 的写入口（`stfs_meta_file_write_impl`，新尺寸算出来、分配之前）；
 *     · `file.c` 的建文件路径（父目录条目 + 文件对象提交之前）。
 *   无配额表时是**一次判空**（`ctx->quota_count == 0`）⇒ 未设配额的卷逐字旧行为。
 */

#include "meta_internal.h"

/* `flags` 里已定义的位：只有 bit0（硬限制）。其余位**不静默解释**。 */
#define STFS_META_QUOTA_FLAG_HARD 1u

/* 主体表里"可计量的 inode"：文件与目录（目录也占一个对象）。 */
static uint32_t quota_is_inode_kind(uint32_t kind)
{
    return (kind == (uint32_t)STFS_SUBJECT_FILE ||
            kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG) ? 1u : 0u;
}

static uint64_t quota_cluster_bytes(const stfs_meta_context_t *ctx)
{
    /* 权威来源是总账视图（挂载时从盘上读出）；退化时按"簇载荷 + 8 B 簇头"还原，
     * 绝不返回 0（0 会让所有除法判据失效 ⇒ 静默放行）。 */
    if (ctx->ledger.cluster_size != 0u) {
        return (uint64_t)ctx->ledger.cluster_size;
    }
    return (uint64_t)ctx->payload_bytes + 8u;
}

/* 单个数据块的容量（簇载荷 − 块头）。用于把"新增字节"折算成"新增簇上界"。 */
static uint64_t quota_block_cap(const stfs_meta_context_t *ctx)
{
    if (ctx->payload_bytes <= STFS_META_FILE_BLOCKHEAD_BYTES) {
        return 1u;                                  /* 退化保护：不除零 */
    }
    return (uint64_t)ctx->payload_bytes - (uint64_t)STFS_META_FILE_BLOCKHEAD_BYTES;
}

/*
 * 可计量主体的**形状**判据：
 *   VOLUME ⇒ a/b 必须为 0（带地址的"卷主体"是畸形，不猜它想指谁）；
 *   FILE   ⇒ a（FileId）必须非 0（0 是 STFS_HANDLE_INVALID 同族的"没有对象"哨兵）。
 * 其余 kind ⇒ 客观不可计量（本 FS 的主体词汇里没有"用户/组/目录子树"）⇒ `INVALID_ARG`。
 */
static stfs_status_t quota_subject_check(const stfs_subject_t *subject)
{
    if (subject == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (subject->kind == (uint32_t)STFS_SUBJECT_VOLUME) {
        return (subject->a == 0u && subject->b == 0u) ? STFS_OK : STFS_ERR_INVALID_ARG;
    }
    if (subject->kind == (uint32_t)STFS_SUBJECT_FILE) {
        return (subject->a != 0u) ? STFS_OK : STFS_ERR_INVALID_ARG;
    }
    return STFS_ERR_INVALID_ARG;
}

/* 上限表定位：按 (kind, a, b) —— **不含 gen**。上限属于对象本身，不随世代号走。 */
static stfs_meta_quota_entry_t *quota_find(stfs_meta_context_t *ctx,
                                           const stfs_subject_t *s)
{
    uint32_t i;

    for (i = 0u; i < STFS_META_QUOTA_SLOTS; i++) {
        stfs_meta_quota_entry_t *e = &stfs_meta_ctx_i(ctx)->quota[i];

        if (e->in_use != 0u && e->subject.kind == s->kind &&
            e->subject.a == s->a && e->subject.b == s->b) {
            return e;
        }
    }
    return NULL;
}

/* 主体表镜像里的一次现场统计（**用量的唯一来源**）。
 * 返回 NOT_FOUND 只在"指名的主体不存在 / 已没有对象"时（不是错误，是如实回答）。 */
static stfs_status_t quota_usage(stfs_meta_context_t *ctx, const stfs_subject_t *s,
                                 uint64_t *out_bytes, uint64_t *out_inodes,
                                 stfs_subject_t *out_subject)
{
    uint64_t cbytes = quota_cluster_bytes(ctx);

    if (s->kind == (uint32_t)STFS_SUBJECT_VOLUME) {
        uint64_t bytes = 0u;
        uint64_t inodes = 0u;
        uint32_t i;

        for (i = 0u; i < stfs_meta_ctx_i(ctx)->subject_table.head.count; i++) {
            const stfs_meta_subject_entry_t *e = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

            if (quota_is_inode_kind(e->subject.kind) != 0u && e->obj_clusters != 0u) {
                bytes += (uint64_t)e->obj_clusters * cbytes;
                inodes += 1u;
            }
        }
        *out_bytes = bytes;
        *out_inodes = inodes;
        *out_subject = *s;
        return STFS_OK;
    }
    /* FILE：主体必须真的还在（有对象）。删掉的文件 ⇒ NOT_FOUND（不给出"幽灵配额"）。 */
    {
        uint32_t i;
        const stfs_meta_subject_entry_t *e = NULL;

        for (i = 0u; i < stfs_meta_ctx_i(ctx)->subject_table.head.count; i++) {
            const stfs_meta_subject_entry_t *c = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

            if (c->subject.kind == s->kind && c->subject.a == s->a &&
                c->subject.b == s->b) {
                e = c;
                break;
            }
        }
        if (e == NULL || e->obj_clusters == 0u) {
            return STFS_ERR_NOT_FOUND;
        }
        *out_bytes = (uint64_t)e->obj_clusters * cbytes;
        *out_inodes = 1u;
        *out_subject = e->subject;
        return STFS_OK;
    }
}

stfs_status_t stfs_meta_quota_get(stfs_handle_t volume, const stfs_subject_t *subject,
                                  stfs_quota_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_subject_t subj;
    uint64_t bytes = 0u;
    uint64_t inodes = 0u;
    stfs_status_t rc;
    stfs_meta_quota_entry_t *e;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = quota_subject_check(subject);
    if (rc != STFS_OK) {
        return rc;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    memset(&subj, 0, sizeof(subj));
    rc = quota_usage(ctx, subject, &bytes, &inodes, &subj);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size  = (uint32_t)sizeof(*out);
    out->subject      = subj;
    out->used_bytes   = bytes;
    out->used_inodes  = inodes;
    /* 没有上限表项 = 缺省"无限制"（limit_* = 0）——这不是 NOT_FOUND：
     * "没设配额"是一个**有意义且常见**的状态，查询要能如实回答它。 */
    e = quota_find(ctx, subject);
    if (e != NULL) {
        out->flags        = e->flags;
        out->limit_bytes  = e->limit_bytes;
        out->limit_inodes = e->limit_inodes;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_quota_set(stfs_handle_t volume, const stfs_quota_t *quota)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_quota_entry_t *e;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (quota == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (quota->struct_size < (uint32_t)sizeof(*quota)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;      /* 本版字段全读：尺寸不足拒；更长（新头）照收 */
    }
    if ((quota->flags & ~(uint32_t)STFS_META_QUOTA_FLAG_HARD) != 0u) {
        return STFS_ERR_INVALID_ARG;              /* 未知位不静默解释 */
    }
    rc = quota_subject_check(&quota->subject);
    if (rc != STFS_OK) {
        return rc;
    }
    /* FILE 主体必须存在：给一个不存在的对象立上限是"凭空记账"，拒并如实说 NOT_FOUND。 */
    if (quota->subject.kind == (uint32_t)STFS_SUBJECT_FILE) {
        uint64_t b = 0u;
        uint64_t n = 0u;
        stfs_subject_t s;

        memset(&s, 0, sizeof(s));
        rc = quota_usage(ctx, &quota->subject, &b, &n, &s);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    e = quota_find(ctx, &quota->subject);
    if (e == NULL) {
        uint32_t i;

        for (i = 0u; i < STFS_META_QUOTA_SLOTS; i++) {
            if (stfs_meta_ctx_i(ctx)->quota[i].in_use == 0u) {
                e = &stfs_meta_ctx_i(ctx)->quota[i];
                break;
            }
        }
        if (e == NULL) {
            /* 容量边界如实拒绝：契约**没有**"配额表满"的专用码（缺口登记在头注释）。
             * 判成 NO_SPACE 会让调用方以为是盘满 ⇒ 这里取 BUFFER_TOO_SMALL 也不是它的语义；
             * 既有惯例（lock.c:223 同形）就是 NO_SPACE + 注释登记 ⇒ 照抄，不发明新码。 */
            return STFS_ERR_NO_SPACE;
        }
        memset(e, 0, sizeof(*e));
        e->in_use = 1u;
        stfs_meta_ctx_i(ctx)->quota_count += 1u;
    }
    e->subject = quota->subject;
    e->subject.gen = 0u;                          /* 上限跟着对象，不跟世代 */
    e->flags        = quota->flags & (uint32_t)STFS_META_QUOTA_FLAG_HARD;
    e->limit_bytes  = quota->limit_bytes;
    e->limit_inodes = quota->limit_inodes;
    return STFS_OK;
}

/* ==========================================================================
 * 硬限制的判定（唯一实现；调用点 = 真的增长的那两处执行点）
 * ==========================================================================
 * 返回值：
 *   STFS_OK               —— 允许（含"没有硬限制"的全部情形）；
 *   STFS_ERR_QUOTA_EXCEEDED —— 🟦 客观不允许：**已置位 bit0 的**上限挡下了这次增长。
 * 为什么先把"新增字节"折算成"新增簇上界"：计费单位是簇（obj_clusters），而调用点只知道
 *   字节。按块容量**向上取整** ⇒ 投影是上界 ⇒ 只会"早拒 ≤1 簇"，绝不会放过超限。
 */
static stfs_status_t quota_gate_clusters(stfs_meta_context_t *ctx,
                                        const stfs_subject_t *file_subject,
                                        uint64_t add_clusters)
{
    uint64_t cbytes = quota_cluster_bytes(ctx);
    stfs_meta_quota_entry_t *e;

    if (cbytes == 0u || add_clusters == 0u) {
        return STFS_OK;
    }
    /* ① 文件级硬限制 */
    e = quota_find(ctx, file_subject);
    if (e != NULL && (e->flags & (uint32_t)STFS_META_QUOTA_FLAG_HARD) != 0u &&
        e->limit_bytes != 0u) {
        uint64_t cur = 0u;
        uint64_t b = 0u;
        uint64_t n = 0u;
        stfs_subject_t s;

        memset(&s, 0, sizeof(s));
        if (quota_usage(ctx, file_subject, &b, &n, &s) == STFS_OK) {
            cur = (cbytes != 0u) ? (b / cbytes) : 0u;
        }
        if (cur + add_clusters > (e->limit_bytes / cbytes)) {
            return STFS_ERR_QUOTA_EXCEEDED;
        }
    }
    /* ② 卷级硬限制 */
    {
        stfs_subject_t vol;

        memset(&vol, 0, sizeof(vol));
        vol.kind = (uint32_t)STFS_SUBJECT_VOLUME;
        e = quota_find(ctx, &vol);
        if (e != NULL && (e->flags & (uint32_t)STFS_META_QUOTA_FLAG_HARD) != 0u &&
            e->limit_bytes != 0u) {
            uint64_t b = 0u;
            uint64_t n = 0u;
            stfs_subject_t s;
            uint64_t cur;

            memset(&s, 0, sizeof(s));
            (void)quota_usage(ctx, &vol, &b, &n, &s);
            cur = (cbytes != 0u) ? (b / cbytes) : 0u;
            if (cur + add_clusters > (e->limit_bytes / cbytes)) {
                return STFS_ERR_QUOTA_EXCEEDED;
            }
        }
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_quota_gate_write(stfs_handle_t volume,
                                        const stfs_subject_t *file_subject,
                                        uint64_t add_bytes)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint64_t cap;
    uint64_t add_clusters;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (stfs_meta_ctx_i(ctx)->quota_count == 0u) {
        return STFS_OK;                           /* 未设配额：零开销，逐字旧行为 */
    }
    if (file_subject == NULL || add_bytes == 0u) {
        return (file_subject == NULL) ? STFS_ERR_INVALID_ARG : STFS_OK;
    }
    cap = quota_block_cap(ctx);
    add_clusters = (add_bytes + cap - 1u) / cap;
    return quota_gate_clusters(ctx, file_subject, add_clusters);
}

stfs_status_t stfs_meta_quota_gate_create(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_subject_t vol;
    stfs_meta_quota_entry_t *e;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (stfs_meta_ctx_i(ctx)->quota_count == 0u) {
        return STFS_OK;
    }
    memset(&vol, 0, sizeof(vol));
    vol.kind = (uint32_t)STFS_SUBJECT_VOLUME;
    e = quota_find(ctx, &vol);
    if (e == NULL || (e->flags & (uint32_t)STFS_META_QUOTA_FLAG_HARD) == 0u ||
        e->limit_inodes == 0u) {
        return STFS_OK;
    }
    {
        uint64_t b = 0u;
        uint64_t n = 0u;
        stfs_subject_t s;

        memset(&s, 0, sizeof(s));
        (void)quota_usage(ctx, &vol, &b, &n, &s);
        if (n + 1u > e->limit_inodes) {
            return STFS_ERR_QUOTA_EXCEEDED;
        }
    }
    return STFS_OK;
}
