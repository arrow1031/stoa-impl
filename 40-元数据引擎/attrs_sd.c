/*
 * attrs_sd.c — 包 40：安全描述符（SD）校验 / 默认+继承生成 / 创建后指派（F+ 路）
 * ============================================================================
 * 依据 docs/ATTR-UNION-DESIGN-2026-12-21.md §3 / lead 2026-12-21 15:05 F+：
 *   · 显式 SD：自述 self-relative SECURITY_DESCRIPTOR 原字节（校验结构后原样存 blob）；
 *   · 默认/继承 SD：owner = 调用者用户 SID → 父 SD owner → 默认 Administrators；
 *     group = 调用者主组 SID → 父 SD group → 省略；
 *     DACL：父有 DACL ⇒ 取可继承 ACE（文件看 OBJECT_INHERIT_ACE，目录看 CONTAINER_INHERIT_ACE），
 *       清 INHERIT_ONLY_ACE(0x8)；文件再清 OI/CI/NP；目录保留 OI/CI（遇 NO_PROPAGATE_INHERIT_ACE(0x4)
 *       则清 OI/CI/NP）；ACE 类型/掩码/SID 原样按序复制；无适用 ACE ⇒ 空 DACL；
 *     父无 SD 或父 SD 无 DACL（卷根无 SD 同）⇒ 模板 4 条 allow：owner Full / SYSTEM Full /
 *       BUILTIN\Administrators Full / BUILTIN\Users Read&Execute（目录 ACE 带 OI|CI，文件不带）。
 *   · SACL 不生成/不继承；不执行访问检查（存储 + 回读，语义执行留给宿主）。
 *   · 纯函数部分零分配、字节级小端；`stfs_meta_attr_sd_assign` 复用 40 的 blob 通道落盘。
 */
#include "meta_internal.h"

#define SD_HDR_BYTES      20u
#define SD_ACL_HDR_BYTES  8u
#define SD_ACE_HDR_BYTES  8u
#define SD_CTRL_SELF_REL  0x8000u
#define SD_CTRL_DACL_PRES 0x0004u
#define SD_ACE_ALLOWED    0x00u
#define SD_ACE_DENIED     0x01u
#define SD_ACE_AUDIT      0x02u
#define SD_ACE_ALARM      0x03u
#define SD_ACE_OI         0x01u
#define SD_ACE_CI         0x02u
#define SD_ACE_NP         0x04u
#define SD_ACE_IO         0x08u
#define SD_FILE_ALL       0x001F01FFu
#define SD_FILE_RX        0x001200A9u
#define SD_MAX_ACES       128u

static uint16_t sd_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t sd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void sd_put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void sd_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

/* SID：rev=1 / subauth_count<=15 / 6 字节 authority / u32 subauth×n ⇒ 8+4n 字节。 */
static stfs_status_t sd_sid_span(const uint8_t *p, uint32_t avail, uint32_t *out_span)
{
    uint32_t n;

    if (p == NULL || avail < 8u || p[0] != 1u) { return STFS_ERR_INVALID_ARG; }
    n = (uint32_t)p[1];
    if (n > 15u) { return STFS_ERR_INVALID_ARG; }
    if (8u + n * 4u > avail) { return STFS_ERR_INVALID_ARG; }
    *out_span = 8u + n * 4u;
    return STFS_OK;
}

static stfs_status_t sd_acl_validate(const uint8_t *p, uint32_t len)
{
    uint32_t acl_size, count, i, pos, end;

    if (len < SD_ACL_HDR_BYTES) { return STFS_ERR_INVALID_ARG; }
    acl_size = (uint32_t)sd_u16(p + 2u);
    count = (uint32_t)sd_u16(p + 4u);
    if (acl_size < SD_ACL_HDR_BYTES || (uint32_t)acl_size > len) { return STFS_ERR_INVALID_ARG; }
    if (count > SD_MAX_ACES) { return STFS_ERR_INVALID_ARG; }
    end = acl_size;
    pos = SD_ACL_HDR_BYTES;
    for (i = 0u; i < count; i++) {
        uint32_t asize, ss = 0u;
        uint8_t type;

        if (pos + 4u > end) { return STFS_ERR_INVALID_ARG; }
        type = p[pos];
        asize = (uint32_t)sd_u16(p + pos + 2u);
        if (asize < 4u || pos + asize > end) { return STFS_ERR_INVALID_ARG; }
        if (type <= SD_ACE_ALARM) {
            if (asize < SD_ACE_HDR_BYTES) { return STFS_ERR_INVALID_ARG; }
            if (sd_sid_span(p + pos + SD_ACE_HDR_BYTES, asize - SD_ACE_HDR_BYTES, &ss) != STFS_OK) {
                return STFS_ERR_INVALID_ARG;
            }
        }
        pos += asize;
    }
    if (pos > end) { return STFS_ERR_INVALID_ARG; }
    return STFS_OK;
}

stfs_status_t stfs_meta_sd_validate(const uint8_t *sd, uint32_t sd_len)
{
    uint32_t off, span = 0u;
    uint16_t ctrl;

    if (sd == NULL || sd_len < SD_HDR_BYTES || sd_len > STFS_META_ATTR_BLOB_MAX_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    if (sd[0] != 1u) { return STFS_ERR_INVALID_ARG; }
    ctrl = sd_u16(sd + 2u);
    if ((ctrl & SD_CTRL_SELF_REL) == 0u) { return STFS_ERR_INVALID_ARG; }
    off = sd_u32(sd + 4u);
    if (off != 0u) {
        if (off >= sd_len || sd_sid_span(sd + off, sd_len - off, &span) != STFS_OK) {
            return STFS_ERR_INVALID_ARG;
        }
    }
    off = sd_u32(sd + 8u);
    if (off != 0u) {
        if (off >= sd_len || sd_sid_span(sd + off, sd_len - off, &span) != STFS_OK) {
            return STFS_ERR_INVALID_ARG;
        }
    }
    off = sd_u32(sd + 12u);
    if (off != 0u) {
        if (off >= sd_len || sd_acl_validate(sd + off, sd_len - off) != STFS_OK) {
            return STFS_ERR_INVALID_ARG;
        }
    }
    off = sd_u32(sd + 16u);
    if (off != 0u) {
        if (off >= sd_len || sd_acl_validate(sd + off, sd_len - off) != STFS_OK) {
            return STFS_ERR_INVALID_ARG;
        }
    }
    return STFS_OK;
}

static const uint8_t sd_sid_system[12] = { 1u, 1u, 0u,0u,0u,0u,0u,5u, 18u,0u,0u,0u };
static const uint8_t sd_sid_admins[16] = { 1u, 2u, 0u,0u,0u,0u,0u,5u, 32u,0u,0u,0u, 0x20u,0x02u,0u,0u };
static const uint8_t sd_sid_users[16]  = { 1u, 2u, 0u,0u,0u,0u,0u,5u, 32u,0u,0u,0u, 0x21u,0x02u,0u,0u };
/* BUILTIN\Administrators = S-1-5-32-544；BUILTIN\Users = S-1-5-32-545；SYSTEM = S-1-5-18。 */

static uint32_t sd_ace_out_flags(uint8_t flags, uint32_t is_dir)
{
    uint32_t nf = (uint32_t)flags & ~(uint32_t)SD_ACE_IO;

    if (is_dir != 0u) {
        if ((flags & (uint8_t)SD_ACE_NP) != 0u) {
            nf &= ~(uint32_t)(SD_ACE_OI | SD_ACE_CI | SD_ACE_NP);
        } else {
            nf &= ~(uint32_t)SD_ACE_NP;
        }
    } else {
        nf &= ~(uint32_t)(SD_ACE_OI | SD_ACE_CI | SD_ACE_NP);
    }
    return nf;
}

static int sd_ace_applies(uint8_t flags, uint32_t is_dir)
{
    if (is_dir != 0u) { return ((flags & (uint8_t)SD_ACE_CI) != 0u) ? 1 : 0; }
    return ((flags & (uint8_t)SD_ACE_OI) != 0u) ? 1 : 0;
}

/* 纯函数：生成子项 SD（公开契约见 meta.h）。*/
stfs_status_t stfs_meta_sd_default_build(const uint8_t *parent_sd, uint32_t parent_sd_len,
                                         const uint8_t *owner_sid, uint32_t owner_sid_len,
                                         const uint8_t *group_sid, uint32_t group_sid_len,
                                         uint32_t is_dir, uint8_t *out, uint32_t cap,
                                         uint32_t *out_len)
{
    uint32_t p_owner = 0u, p_owner_len = 0u, p_group = 0u, p_group_len = 0u, p_dacl = 0u;
    uint32_t s_owner_len = 0u, s_group_len = 0u, ospan = 0u;
    uint32_t aces = 0u, i, dacl_size, total, pos, acl_pos, aoff;
    const uint8_t *s_owner = NULL, *s_group = NULL;
    uint16_t p_ctrl = 0u;
    stfs_status_t rc;

    if (out_len != NULL) { *out_len = 0u; }
    if (out == NULL && cap != 0u) { return STFS_ERR_INVALID_ARG; }
    if (is_dir > 1u) { return STFS_ERR_INVALID_ARG; }
    if ((owner_sid == NULL) != (owner_sid_len == 0u)) { return STFS_ERR_INVALID_ARG; }
    if ((group_sid == NULL) != (group_sid_len == 0u)) { return STFS_ERR_INVALID_ARG; }
    /* 父 SD：坏结构是盘上数据坏（CORRUPT），不是调用参数错。 */
    if (parent_sd != NULL) {
        rc = stfs_meta_sd_validate(parent_sd, parent_sd_len);
        if (rc != STFS_OK) { return STFS_ERR_CORRUPT; }
        p_ctrl = sd_u16(parent_sd + 2u);
        p_owner = sd_u32(parent_sd + 4u);
        p_group = sd_u32(parent_sd + 8u);
        if (p_owner != 0u) { (void)sd_sid_span(parent_sd + p_owner, parent_sd_len - p_owner, &p_owner_len); }
        if (p_group != 0u) { (void)sd_sid_span(parent_sd + p_group, parent_sd_len - p_group, &p_group_len); }
        p_dacl = sd_u32(parent_sd + 16u);
        if ((p_ctrl & SD_CTRL_DACL_PRES) == 0u) { p_dacl = 0u; }
    }
    if (owner_sid != NULL) {
        rc = sd_sid_span(owner_sid, owner_sid_len, &s_owner_len);
        if (rc != STFS_OK || s_owner_len != owner_sid_len) { return STFS_ERR_INVALID_ARG; }
        s_owner = owner_sid;
    } else if (p_owner != 0u) {
        s_owner = parent_sd + p_owner; s_owner_len = p_owner_len;
    } else {
        s_owner = sd_sid_admins; s_owner_len = (uint32_t)sizeof(sd_sid_admins);
    }
    if (group_sid != NULL) {
        rc = sd_sid_span(group_sid, group_sid_len, &s_group_len);
        if (rc != STFS_OK || s_group_len != group_sid_len) { return STFS_ERR_INVALID_ARG; }
        s_group = group_sid;
    } else if (p_group != 0u) {
        s_group = parent_sd + p_group; s_group_len = p_group_len;
    }
    (void)ospan;
    /* 先计算 ACE 总字节：父有 DACL 则按继承规则筛选/改标志；否则模板 4 条。 */
    if (parent_sd != NULL && p_dacl != 0u) {
        uint32_t count = (uint32_t)sd_u16(parent_sd + p_dacl + 4u);
        uint32_t apos = p_dacl + SD_ACL_HDR_BYTES;

        for (i = 0u; i < count; i++) {
            uint8_t flags = parent_sd[apos + 1u];
            uint32_t asize = (uint32_t)sd_u16(parent_sd + apos + 2u);

            if (sd_ace_applies(flags, is_dir) != 0) {
                aces += asize;
                if (aces > STFS_META_ATTR_BLOB_MAX_BYTES) { return STFS_ERR_NO_SPACE; }
            }
            apos += asize;
        }
    } else {
        aces = 4u * (SD_ACE_HDR_BYTES + (uint32_t)sizeof(sd_sid_admins))
              + 2u * (SD_ACE_HDR_BYTES + (uint32_t)sizeof(sd_sid_system));
        /* 上面把 4 条都按 admins 宽度估了；下面重算准确值（全 u32 运算防溢出）。 */
        aces = (SD_ACE_HDR_BYTES + s_owner_len) + (SD_ACE_HDR_BYTES + (uint32_t)sizeof(sd_sid_system))
             + (SD_ACE_HDR_BYTES + (uint32_t)sizeof(sd_sid_admins))
             + (SD_ACE_HDR_BYTES + (uint32_t)sizeof(sd_sid_users));
    }
    dacl_size = SD_ACL_HDR_BYTES + aces;
    total = SD_HDR_BYTES + s_owner_len + s_group_len + dacl_size;
    if (total > STFS_META_ATTR_BLOB_MAX_BYTES) { return STFS_ERR_NO_SPACE; }
    if (out_len != NULL) { *out_len = total; }
    if (cap < total) { return STFS_ERR_BUFFER_TOO_SMALL; }
    for (i = 0u; i < total; i++) { out[i] = 0u; }
    out[0] = 1u;
    sd_put_u16(out + 2u, (uint16_t)(SD_CTRL_SELF_REL | SD_CTRL_DACL_PRES));
    pos = SD_HDR_BYTES;
    sd_put_u32(out + 4u, pos);
    for (i = 0u; i < s_owner_len; i++) { out[pos + i] = s_owner[i]; }
    pos += s_owner_len;
    if (s_group != NULL) {
        sd_put_u32(out + 8u, pos);
        for (i = 0u; i < s_group_len; i++) { out[pos + i] = s_group[i]; }
        pos += s_group_len;
    }
    sd_put_u32(out + 16u, pos);
    acl_pos = pos;
    out[acl_pos] = 2u;
    sd_put_u16(out + acl_pos + 2u, (uint16_t)dacl_size);
    pos = acl_pos + SD_ACL_HDR_BYTES;
    if (parent_sd != NULL && p_dacl != 0u) {
        uint32_t count = (uint32_t)sd_u16(parent_sd + p_dacl + 4u);
        uint32_t apos = p_dacl + SD_ACL_HDR_BYTES, n = 0u;

        for (i = 0u; i < count; i++) {
            uint8_t flags = parent_sd[apos + 1u];
            uint32_t asize = (uint32_t)sd_u16(parent_sd + apos + 2u);
            uint32_t k;

            if (sd_ace_applies(flags, is_dir) != 0) {
                for (k = 0u; k < asize; k++) { out[pos + k] = parent_sd[apos + k]; }
                out[pos + 1u] = (uint8_t)sd_ace_out_flags(flags, is_dir);
                pos += asize; n++;
            }
            apos += asize;
        }
        sd_put_u16(out + acl_pos + 4u, (uint16_t)n);
    } else {
        static const struct { const uint8_t *sid; uint32_t slen; uint32_t mask; } tmpl[4] = {
            { sd_sid_admins, 16u, SD_FILE_ALL },   /* owner 位下面的占位，写时按 s_owner 替换 */
            { sd_sid_system, 12u, SD_FILE_ALL },
            { sd_sid_admins, 16u, SD_FILE_ALL },
            { sd_sid_users, 16u, SD_FILE_RX }
        };
        uint16_t oi_ci = (is_dir != 0u) ? (uint16_t)(SD_ACE_OI | SD_ACE_CI) : 0u;

        for (i = 0u; i < 4u; i++) {
            const uint8_t *sid = (i == 0u) ? s_owner : tmpl[i].sid;
            uint32_t slen = (i == 0u) ? s_owner_len : tmpl[i].slen;
            uint32_t k;

            out[pos] = (uint8_t)SD_ACE_ALLOWED;
            out[pos + 1u] = (uint8_t)oi_ci;
            sd_put_u16(out + pos + 2u, (uint16_t)(SD_ACE_HDR_BYTES + slen));
            sd_put_u32(out + pos + 4u, tmpl[i].mask);
            for (k = 0u; k < slen; k++) { out[pos + SD_ACE_HDR_BYTES + k] = sid[k]; }
            pos += SD_ACE_HDR_BYTES + slen;
        }
        sd_put_u16(out + acl_pos + 4u, 4u);
    }
    /* 模板 DACL 的空 ACE 也合法（父 DACL 无适用 ACE）。*/
    (void)aoff;
    return STFS_OK;
}

/* 从 SD 引用块读 SD 字节（根目录路径；验证对象头 + 载荷 CRC32C）。 */
static stfs_status_t sd_ref_read(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                 uint32_t bytes, uint32_t crc, uint8_t *out, uint32_t cap,
                                 uint32_t *out_len)
{
    stfs_meta_object_head_t oh;
    const uint8_t *pl = NULL;
    uint32_t clusters;
    stfs_status_t rc;

    if (cluster == 0u || bytes == 0u || bytes > STFS_META_ATTR_BLOB_MAX_BYTES) {
        return STFS_ERR_NOT_FOUND;
    }
    clusters = stfs_meta_object_clusters_for(bytes, ctx->payload_bytes);
    if (clusters == 0u || clusters > STFS_META_OBJECT_MAX_CLUSTERS) { return STFS_ERR_CORRUPT; }
    memset(&oh, 0, sizeof(oh));
    rc = stfs_meta_object_load(ctx, cluster, clusters, (uint32_t)STFS_META_OBJ_ATTR_BLOB, &oh, &pl);
    if (rc != STFS_OK) { return rc; }
    if (oh.payload_len != bytes || stfs_sp_crc32c(pl, bytes) != crc) { return STFS_ERR_CORRUPT; }
    if (out_len != NULL) { *out_len = bytes; }
    if (cap < bytes) { return STFS_ERR_BUFFER_TOO_SMALL; }
    memcpy(out, pl, bytes);
    return STFS_OK;
}

stfs_status_t stfs_meta_attr_sd_assign(stfs_handle_t volume, stfs_handle_t handle,
                                       const uint8_t *explicit_sd, uint32_t explicit_len,
                                       const uint8_t *owner_sid, uint32_t owner_sid_len,
                                       const uint8_t *group_sid, uint32_t group_sid_len,
                                       uint32_t is_dir, stfs_handle_t parent)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    stfs_meta_handle_slot_t *pslot = NULL;
    stfs_meta_attr_v2_t rootv2;
    uint32_t wmark, plen = 0u, out_len = 0u;
    uint8_t *pbuf = NULL, *obuf = NULL;
    stfs_handle_t ph = parent;
    int temp_slot = 0;
    stfs_status_t rc;

    if (ctx == NULL || ctx->obj_scratch == NULL) { return STFS_ERR_INVALID_HANDLE; }
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL || (slot->kind != STFS_META_SLOT_FILE && slot->kind != STFS_META_SLOT_DIR)) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if ((is_dir != 0u) != ((slot->kind == STFS_META_SLOT_DIR) ? 1 : 0)) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((explicit_sd == NULL) != (explicit_len == 0u)) { return STFS_ERR_INVALID_ARG; }
    if ((owner_sid == NULL) != (owner_sid_len == 0u)) { return STFS_ERR_INVALID_ARG; }
    if ((group_sid == NULL) != (group_sid_len == 0u)) { return STFS_ERR_INVALID_ARG; }
    if (explicit_sd != NULL) {
        uint32_t eo, eg;

        if (explicit_len > STFS_META_ATTR_BLOB_MAX_BYTES) { return STFS_ERR_NO_SPACE; }
        if (stfs_meta_sd_validate(explicit_sd, explicit_len) != STFS_OK) { return STFS_ERR_INVALID_ARG; }
        /* 2026-12-21（f4w：Shell 对现有 SID QuerySecurity 后放弃，ACL owner/group 空）：
         * Shell 给的 explicit SD 可缺 owner/group（NTFS 由内核按创建者补）。用请求者
         * TokenUser / TokenPrimaryGroup SID 追加到 SD 末尾并改对应 offset（self-relative
         * 任意布局均合法）；不改已有分量、不重排，纯追加。 */
        eo = sd_u32(explicit_sd + 4u);
        eg = sd_u32(explicit_sd + 8u);
        if ((eo == 0u && owner_sid != NULL) || (eg == 0u && group_sid != NULL)) {
            uint32_t total = explicit_len, wmark, span = 0u;
            uint8_t *tmp;

            wmark = stfs_meta_ctx_i(ctx)->work_used;
            tmp = (uint8_t *)stfs_meta_work_acquire(ctx, STFS_META_ATTR_BLOB_MAX_BYTES);
            if (tmp == NULL) { return STFS_ERR_NO_SPACE; }
            memcpy(tmp, explicit_sd, explicit_len);
            if (eo == 0u && owner_sid != NULL) {
                if (sd_sid_span(owner_sid, owner_sid_len, &span) != STFS_OK ||
                    total + span > STFS_META_ATTR_BLOB_MAX_BYTES) {
                    stfs_meta_ctx_i(ctx)->work_used = wmark;
                    return STFS_ERR_INVALID_ARG;
                }
                memcpy(tmp + total, owner_sid, span);
                sd_put_u32(tmp + 4u, total);
                total += span;
            }
            if (eg == 0u && group_sid != NULL) {
                if (sd_sid_span(group_sid, group_sid_len, &span) != STFS_OK ||
                    total + span > STFS_META_ATTR_BLOB_MAX_BYTES) {
                    stfs_meta_ctx_i(ctx)->work_used = wmark;
                    return STFS_ERR_INVALID_ARG;
                }
                memcpy(tmp + total, group_sid, span);
                sd_put_u32(tmp + 8u, total);
                total += span;
            }
            rc = stfs_meta_attr_blob_set(volume, handle, STFS_META_ATTR_BLOB_SD,
                                         tmp, total, NULL, NULL);
            stfs_meta_ctx_i(ctx)->work_used = wmark;
            return rc;
        }
        return stfs_meta_attr_blob_set(volume, handle, STFS_META_ATTR_BLOB_SD,
                                       explicit_sd, explicit_len, NULL, NULL);
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) { return rc; }
    wmark = stfs_meta_ctx_i(ctx)->work_used;
    pbuf = (uint8_t *)stfs_meta_work_acquire(ctx, STFS_META_ATTR_BLOB_MAX_BYTES);
    if (pbuf == NULL) { return STFS_ERR_NO_SPACE; }
    obuf = (uint8_t *)stfs_meta_work_acquire(ctx, STFS_META_ATTR_BLOB_MAX_BYTES);
    if (obuf == NULL) { stfs_meta_ctx_i(ctx)->work_used = wmark; return STFS_ERR_NO_SPACE; }
    /* 父句柄：给了就用；否则从对象槽里的父主体推（根 = 卷句柄；非根临时槽）。 */
    if (ph == STFS_HANDLE_INVALID) {
        if (slot->parent.kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG &&
            slot->parent.a == 0u && slot->parent.b == 0u) {
            ph = volume;
        } else {
            pslot = (stfs_meta_handle_slot_t *)stfs_meta_slot_alloc(volume, STFS_META_SLOT_DIR,
                                                                     &slot->parent, 0u);
            if (pslot == NULL) { rc = STFS_ERR_NO_SPACE; goto out; }
            ph = (stfs_handle_t)(uintptr_t)pslot;
            temp_slot = 1;
        }
    }
    if (ph == volume) {
        memset(&rootv2, 0, sizeof(rootv2));
        rc = stfs_meta_root_attr_get_core(volume, &rootv2);
        if (rc == STFS_OK && rootv2.sd_cluster != 0u) {
            rc = sd_ref_read(ctx, (stfs_cluster_t)rootv2.sd_cluster, rootv2.sd_bytes,
                             rootv2.sd_crc32c, pbuf, STFS_META_ATTR_BLOB_MAX_BYTES, &plen);
        } else if (rc == STFS_OK) {
            rc = STFS_ERR_NOT_FOUND;
        }
    } else {
        rc = stfs_meta_attr_blob_get_core(volume, ph, STFS_META_ATTR_BLOB_SD, pbuf,
                                     STFS_META_ATTR_BLOB_MAX_BYTES, &plen);
    }
    if (temp_slot != 0) {
        stfs_meta_slot_free(pslot);
        pslot = NULL;
        temp_slot = 0;
    }
    if (rc == STFS_ERR_NOT_FOUND) { rc = STFS_OK; plen = 0u; }
    if (rc != STFS_OK) { goto out; }
    rc = stfs_meta_sd_default_build((plen != 0u) ? pbuf : NULL, plen,
                                    owner_sid, owner_sid_len, group_sid, group_sid_len,
                                    is_dir, obuf, STFS_META_ATTR_BLOB_MAX_BYTES, &out_len);
    if (rc == STFS_OK) {
        rc = stfs_meta_attr_blob_set(volume, handle, STFS_META_ATTR_BLOB_SD, obuf, out_len,
                                     NULL, NULL);
    }
out:
    if (pslot != NULL) { stfs_meta_slot_free(pslot); }
    stfs_meta_ctx_i(ctx)->work_used = wmark;
    return rc;
}
