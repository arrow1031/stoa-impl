/*
 * dirhead.c — 包 40（元数据引擎）· E2（§5.11 补记）目录对象载荷头
 * ============================================================================
 * 纯函数、零分配：把"目录对象载荷"做成**自描述且逐项可校验**的结构，
 * 避免调用方各自算偏移（本轮已两次踩到"越界/错位 ⇒ 全判 CORRUPT"的坑）。
 */

#include "meta_internal.h"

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

static void d_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu); p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu); p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t d_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/**
 * 目录簇载荷的**通用**初始化（初始簇与扩展块共用一处算术，避免两处各写一份）。
 *
 * `magic` 区分初始簇（`STFS_META_DIR_MAGIC`）与扩展块（`STFS_META_DIR_EXT_MAGIC`）；
 * `next_chunk` 写在第 28 字节（`stfs_meta_dir_head_t::reserved0`）。**初始簇且无后继时
 * `next_chunk = 0` ⇒ 与 v1 逐字节同构**（v1 的 `reserved0` 必须为 0），旧读者不受影响。
 */
static uint32_t d_chunk_init_v(uint8_t *payload, uint32_t payload_cap, uint32_t attrs_cap,
                               uint32_t magic, uint32_t next_chunk, uint32_t version)
{
    uint32_t entry_cap;
    uint32_t i;

    if (payload == NULL || payload_cap <= STFS_META_DIRHEAD_BYTES) {
        return 0u;
    }
    {
        uint32_t stride = stfs_meta_attr_stride_for_version(version);

        if (stride == 0u || (attrs_cap % stride) != 0u) {
            return 0u;                   /* 属性区必须是整槽（v1=152 / v2=256） */
        }
    }
    if (STFS_META_DIRHEAD_BYTES + attrs_cap >= payload_cap) {
        return 0u;
    }
    entry_cap = payload_cap - STFS_META_DIRHEAD_BYTES - attrs_cap;
    for (i = 0u; i < payload_cap; i++) {
        payload[i] = 0u;                 /* 全零 ⇒ 条目区空、属性区全空闲、编码可复现 */
    }
    d_put_u32(payload + 0u, magic);
    d_put_u32(payload + 4u, version);
    d_put_u32(payload + 8u, 0u);                              /* entry_bytes = 0 */
    d_put_u32(payload + 12u, entry_cap);
    d_put_u32(payload + 16u, STFS_META_DIRHEAD_BYTES + entry_cap);
    d_put_u32(payload + 20u, attrs_cap);
    d_put_u32(payload + 24u, 0u);                             /* flags */
    d_put_u32(payload + 28u, next_chunk);                     /* chain */
    return entry_cap;
}

uint32_t stfs_meta_dirhead_init(uint8_t *payload, uint32_t payload_cap, uint32_t attrs_cap)
{
    return d_chunk_init_v(payload, payload_cap, attrs_cap, STFS_META_DIR_MAGIC, 0u, STFS_META_DIR_VERSION);
}

uint32_t stfs_meta_dirhead_ext_init(uint8_t *payload, uint32_t payload_cap, uint32_t attrs_cap,
                                    uint32_t next_chunk)
{
    return d_chunk_init_v(payload, payload_cap, attrs_cap, STFS_META_DIR_EXT_MAGIC, next_chunk,
                          STFS_META_DIR_VERSION);
}

uint32_t stfs_meta_dirhead_init_v2(uint8_t *payload, uint32_t payload_cap, uint32_t attrs_cap)
{
    return d_chunk_init_v(payload, payload_cap, attrs_cap, STFS_META_DIR_MAGIC, 0u,
                          STFS_META_DIR_VERSION_V2);
}

uint32_t stfs_meta_dirhead_ext_init_v2(uint8_t *payload, uint32_t payload_cap, uint32_t attrs_cap,
                                        uint32_t next_chunk)
{
    return d_chunk_init_v(payload, payload_cap, attrs_cap, STFS_META_DIR_EXT_MAGIC, next_chunk,
                          STFS_META_DIR_VERSION_V2);
}

uint32_t stfs_meta_dirhead_next_chunk(const uint8_t *payload)
{
    if (payload == NULL) {
        return 0u;
    }
    return d_get_u32(payload + 28u);
}

void stfs_meta_dirhead_set_next_chunk(uint8_t *payload, uint32_t next_chunk)
{
    if (payload == NULL) {
        return;
    }
    d_put_u32(payload + 28u, next_chunk);
}

/**
 * 把一块标记为"已入链"：初始块（DIR1）一旦带上链指针就必须改用 DIR2 表态。
 *
 * 为什么必须表态：DIR1 的 `reserved0` 在 v1 里**必须为 0**，而旧读者（v1 的实现）根本不看
 * 这个字段 ⇒ 若初始块仍是 DIR1 却带着链指针，旧读者会**只看到第一块**、把后面的条目
 * 静默丢弃。改用 DIR2 后旧读者按"未知魔数"**明确拒收**（`STFS_ERR_CORRUPT`），
 * 而不是静默截断——这正是容量批次反复强调的那条纪律。
 */
void stfs_meta_dirhead_mark_chained(uint8_t *payload)
{
    if (payload == NULL) {
        return;
    }
    if (d_get_u32(payload + 0u) == STFS_META_DIR_MAGIC) {
        d_put_u32(payload + 0u, STFS_META_DIR_EXT_MAGIC);
    }
}

uint32_t stfs_meta_dirhead_needs_ext(const uint8_t *payload, uint32_t payload_cap,
                                     uint32_t name_len)
{
    stfs_meta_dir_head_t h;
    uint32_t slots = 0u;
    uint32_t need;

    /*
     * `name_len` 目前不参与判据：条目区的**字节**容量是硬约束，而名字长度只影响
     * "这一个条目放不放得下"——那个判断由 `dirview_insert` 给出（它会明确报 NO_SPACE，
     * 由调用方转成"扩容"）。保留形参是为了让调用点不必知道这条分工（接口稳定）。
     */
    /*
     * 契约（meta_internal.h:736）：**属性槽 + 条目区任一不够就扩一块**。
     * 历史缺陷（Lead 2026-11-19 归因）：本函数曾只看属性槽，条目区满了也不扩
     * ⇒ 目录越不过单块容量（≈100 个短名成员）⇒ dirview_insert 回 NO_SPACE
     * ⇒ 更长的链条（close/提交）再对半途状态收成 CORRUPT。
     *
     * 与写入同源：need 用 stfs_meta_dirent_bytes()，容量判据照抄 names.c:366
     * （v->used + need > v->cap）。**不许两处各写一份**。
     *
     * 保守方向：**宁可多扩、不许漏扩** —— 但只针对“合法记录放不下”；
     * “根本编不出来的记录”（名长非法）扩容救不了，必须回 0 让 dirview_insert 报 NAME_INVALID。
     * 注：stfs_meta_dirent_bytes(0) == 60（墓碑尺寸），0 只代表名长非法。
     * 注：dirview_insert 会复用等尺寸墓碑槽，本判据不做复用 ⇒ 少数情况会多扩一块空块（无害）。
     * 注：删除/墓碑路径不经过 ensure_room（全仓唯一调用点 dir.c:482，三个调用方全是“建条目”）
     *     ⇒ 本判据不会被删除操作触发。
     */
    if (stfs_meta_dirhead_validate(payload, payload_cap, &h) != STFS_OK) {
        return 0u;                       /* 不可信载荷：不在这里"顺手扩容" */
    }
    need = stfs_meta_dirent_bytes(name_len);
    if (need == 0u) {
        return 0u;                       /* 名长非法：扩容救不了 */
    }
    if (h.entry_bytes + need > h.entry_cap) {
        return 1u;                       /* 条目区放不下下一条 ⇒ 扩 */
    }
    slots = stfs_meta_attr_stride_for_version(h.version);
    if (slots != 0u &&
        stfs_meta_attrs_area_alloc_s(payload + h.attrs_off, h.attrs_cap, slots, &slots) == STFS_OK) {
        return 0u;                       /* 还有空闲属性槽 */
    }
    /* 属性槽满 ⇒ 必须扩容（§5.12：属性记录与条目同在目录载荷里）。 */
    return 1u;
}

stfs_status_t stfs_meta_dirhead_validate(const uint8_t *payload, uint32_t payload_cap,
                                        stfs_meta_dir_head_t *out)
{
    stfs_meta_dir_head_t h;
    uint32_t end;

    if (payload == NULL || out == NULL || payload_cap < STFS_META_DIRHEAD_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    h.magic = d_get_u32(payload + 0u);
    h.version = d_get_u32(payload + 4u);
    h.entry_bytes = d_get_u32(payload + 8u);
    h.entry_cap = d_get_u32(payload + 12u);
    h.attrs_off = d_get_u32(payload + 16u);
    h.attrs_cap = d_get_u32(payload + 20u);
    h.flags = d_get_u32(payload + 24u);
    h.reserved0 = d_get_u32(payload + 28u);
    /*
     * 两种魔数都接受（§5.11 B 的"链式扩展块"）：
     *   DIR1 = 初始簇（v1 起就有；reserved0 必须是 0，那是 v1 的既有契约）；
     *   DIR2 = 扩展块（本批追加；reserved0 = 链指针，非 0 是合法值）。
     * 旧读者只认 DIR1 ⇒ 遇到扩展块会**明确报 CORRUPT**，不会把链接簇误当空目录读。
     */
    if (h.magic == STFS_META_DIR_MAGIC) {
        if (h.reserved0 != 0u) {
            STFS_RET_CORRUPT();     /* v1 初始簇的 reserved0 必须为 0（既有契约） */
        }
    } else if (h.magic != STFS_META_DIR_EXT_MAGIC) {
        STFS_RET_CORRUPT();
    }
    {
        uint32_t stride = stfs_meta_attr_stride_for_version(h.version);

        if (stride == 0u) {
            STFS_RET_CORRUPT();      /* 未知目录版本（含旧读者拒 v2） */
        }
        if ((h.attrs_cap % stride) != 0u) {
            STFS_RET_CORRUPT();
        }
    }
    if (h.entry_bytes > h.entry_cap) {
        STFS_RET_CORRUPT();         /* 已用不得超过容量（本轮踩过：越界即错位） */
    }
    end = STFS_META_DIRHEAD_BYTES + h.entry_cap;
    if (end > payload_cap) {
        STFS_RET_CORRUPT();
    }
    if (h.attrs_off != end) {
        STFS_RET_CORRUPT();         /* 属性区必须紧跟条目区（布局固定，便于校验） */
    }
    if (h.attrs_off + h.attrs_cap > payload_cap) {
        STFS_RET_CORRUPT();
    }
    *out = h;
    return STFS_OK;
}

uint8_t *stfs_meta_dirhead_entries(uint8_t *payload)
{
    return (payload == NULL) ? NULL : (payload + STFS_META_DIRHEAD_BYTES);
}

uint8_t *stfs_meta_dirhead_attrs(uint8_t *payload)
{
    stfs_meta_dir_head_t h;
    if (payload == NULL || stfs_meta_dirhead_validate(payload, 0xFFFFFFFFu, &h) != STFS_OK) {
        return NULL;
    }
    return payload + h.attrs_off;
}

void stfs_meta_dirhead_set_entry_bytes(uint8_t *payload, uint32_t entry_bytes)
{
    if (payload == NULL) {
        return;
    }
    d_put_u32(payload + 8u, entry_bytes);
}


/* 2026-12-21（属性并集 v2）：把一块 v1 目录载荷重编码为 v2（槽步长 256 B）。
 *   保持 payload 长度、条目字节原样迁移、已占 v1 属性槽迁到同下标 v2 槽（默认补词）。
 *   槽数：取 max(4, 最高已占槽+1)，但须满足 entry_cap=len-32-256*nslots >= old_entry_bytes；
 *   空间不够如实 NO_SPACE（不截条目、不丢属性）。
 *   dst==src 支持原地升级（先解码旧槽到 4 条小缓冲，再重排；旧 v1 目录固定 ≤4 槽）。
 *   src 已是 v2 ⇒ 原样拷到 dst（幂等）。 */
uint32_t stfs_meta_dirhead_flags(const uint8_t *payload)
{
    if (payload == NULL) { return 0u; }
    return d_get_u32(payload + 24u);
}

void stfs_meta_dirhead_set_flags(uint8_t *payload, uint32_t flags)
{
    if (payload == NULL) { return; }
    d_put_u32(payload + 24u, flags);
}

/* ★2026-12-21（oldtix4）：改布局容量（仅改头里三个字段；条目/属性字节由调用方已移好）。 */
void stfs_meta_dirhead_relayout(uint8_t *payload, uint32_t entry_cap, uint32_t attrs_cap)
{
    if (payload == NULL) { return; }
    d_put_u32(payload + 12u, entry_cap);
    d_put_u32(payload + 16u, (uint32_t)STFS_META_DIRHEAD_BYTES + entry_cap);
    d_put_u32(payload + 20u, attrs_cap);
}

stfs_status_t stfs_meta_dirhead_upgrade_v2(const uint8_t *src, uint32_t src_len,
                                          uint8_t *dst, uint32_t dst_len,
                                          stfs_meta_dir_head_t *out)
{
    stfs_meta_dir_head_t h, nh;
    stfs_meta_attr_v2_t olds[4];
    uint32_t old_slots, i, max_used = 0u, used_n, max_fit, nslots, attrs_cap, entry_cap;
    uint32_t occ_mask = 0u;
    int have_used = 0;
    stfs_status_t rc;

    if (src == NULL || dst == NULL) { return STFS_ERR_INVALID_ARG; }
    if (src_len > STFS_META_DIR_CAP_BYTES || dst_len < src_len) { return STFS_ERR_INVALID_ARG; }
    rc = stfs_meta_dirhead_validate(src, src_len, &h);
    if (rc != STFS_OK) { return rc; }
    if (h.version == STFS_META_DIR_VERSION_V2) {
        if (dst != src) { for (i = 0u; i < src_len; i++) { dst[i] = src[i]; } }
        if (out != NULL) { *out = h; }
        return STFS_OK;
    }
    if (h.version != 1u) { return STFS_ERR_CORRUPT; }
    old_slots = h.attrs_cap / STFS_META_ATTR_REC_BYTES;
    if (old_slots > 4u) { return STFS_ERR_NOT_SUPPORTED; }
    for (i = 0u; i < old_slots; i++) {
        stfs_file_attrs_t v1;

        memset(&v1, 0, sizeof(v1));
        rc = stfs_meta_attrs_area_get(src + h.attrs_off, h.attrs_cap, i, &v1);
        if (rc == STFS_ERR_NOT_FOUND) { continue; }
        if (rc != STFS_OK) { return rc; }
        rc = stfs_meta_attr_v2_from_v1(&v1, &olds[i]);
        if (rc != STFS_OK) { return rc; }
        occ_mask |= (1u << i);
        max_used = i;
        have_used = 1;
    }
    used_n = have_used ? (max_used + 1u) : 0u;
    if (src_len < STFS_META_DIRHEAD_BYTES + h.entry_bytes) { return STFS_ERR_CORRUPT; }
    max_fit = (src_len - STFS_META_DIRHEAD_BYTES - h.entry_bytes) / STFS_META_ATTR_REC_V2_BYTES;
    if (max_fit < used_n || max_fit == 0u) { return STFS_ERR_NO_SPACE; }
    nslots = (used_n > 4u) ? used_n : 4u;
    if (nslots > max_fit) { nslots = max_fit; }
    if (nslots < used_n) { return STFS_ERR_NO_SPACE; }
    attrs_cap = nslots * STFS_META_ATTR_REC_V2_BYTES;
    entry_cap = src_len - STFS_META_DIRHEAD_BYTES - attrs_cap;
    if (entry_cap < h.entry_bytes) { return STFS_ERR_NO_SPACE; }
    if (dst != src) {
        for (i = 0u; i < src_len; i++) { dst[i] = 0u; }
        for (i = 0u; i < h.entry_bytes; i++) { dst[STFS_META_DIRHEAD_BYTES + i] = src[STFS_META_DIRHEAD_BYTES + i]; }
    } else {
        for (i = STFS_META_DIRHEAD_BYTES + h.entry_bytes; i < src_len; i++) { dst[i] = 0u; }
    }
    d_put_u32(dst + 0u, h.magic);
    d_put_u32(dst + 4u, STFS_META_DIR_VERSION_V2);
    d_put_u32(dst + 8u, h.entry_bytes);
    d_put_u32(dst + 12u, entry_cap);
    d_put_u32(dst + 16u, STFS_META_DIRHEAD_BYTES + entry_cap);
    d_put_u32(dst + 20u, attrs_cap);
    d_put_u32(dst + 24u, h.flags);
    d_put_u32(dst + 28u, h.reserved0);
    for (i = 0u; i < 4u; i++) {
        if ((occ_mask & (1u << i)) == 0u) { continue; }
        rc = stfs_meta_attrs_area_put_v2(dst + STFS_META_DIRHEAD_BYTES + entry_cap,
                                         attrs_cap, STFS_META_ATTR_REC_V2_BYTES, i, &olds[i]);
        if (rc != STFS_OK) { return rc; }
    }
    rc = stfs_meta_dirhead_validate(dst, src_len, &nh);
    if (rc != STFS_OK) { return rc; }
    if (out != NULL) { *out = nh; }
    return STFS_OK;
}
