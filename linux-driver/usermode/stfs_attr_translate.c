/* SPDX-License-Identifier: GPL-2.0 */
/*
 * StFS Linux 薄层 —— 属性/ACL/xattr 转译核心（用户态可编译部分；不含内核头）
 * 口径与限制见 stfs_attr_translate.h 文件头（对应 docs/ATTR-UNION-DESIGN-2026-12-21.md §3）。
 */
#include "stfs_attr_translate.h"

#include <string.h>

static uint32_t tl_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint16_t tl_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void tl_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void tl_put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static uint32_t tl_align4(uint32_t v)
{
    return (v + 3u) & ~3u;
}

static uint32_t tl_strlen_max(const char *s, uint32_t max)
{
    uint32_t n = 0u;

    if (s == NULL) { return 0u; }
    while (n <= max && s[n] != '\0') { n++; }
    return n;
}

/* ---- xattr blob 链 --------------------------------------------------------------- */
stfs_status_t stfs_xattr_blob_validate(const uint8_t *blob, uint32_t blob_len)
{
    uint32_t off, count, i;

    if (blob_len == 0u) { return STFS_OK; }
    if (blob == NULL) { return STFS_ERR_INVALID_ARG; }
    if (blob_len < STFS_XATTR_HDR_BYTES || blob_len > STFS_ATTR_BLOB_MAX_BYTES) {
        return STFS_ERR_CORRUPT;
    }
    if (tl_u32(blob) != STFS_XATTR_BLOB_MAGIC) { return STFS_ERR_CORRUPT; }
    count = tl_u32(blob + 4u);
    off = STFS_XATTR_HDR_BYTES;
    for (i = 0u; i < count; i++) {
        uint32_t nlen, vlen, raw, pad, j;

        if (off + 8u > blob_len) { return STFS_ERR_CORRUPT; }
        nlen = tl_u32(blob + off);
        vlen = tl_u32(blob + off + 4u);
        if (nlen == 0u || nlen > STFS_XATTR_NAME_MAX) { return STFS_ERR_CORRUPT; }
        raw = 8u + nlen + vlen;
        if (raw < 8u || raw > blob_len - off) { return STFS_ERR_CORRUPT; }
        for (j = 0u; j < nlen; j++) {
            if (blob[off + 8u + j] == 0u) { return STFS_ERR_CORRUPT; }
        }
        pad = tl_align4(raw) - raw;
        if (off + raw + pad > blob_len) { return STFS_ERR_CORRUPT; }
        for (j = 0u; j < pad; j++) {
            if (blob[off + raw + j] != 0u) { return STFS_ERR_CORRUPT; }
        }
        off += raw + pad;
    }
    if (off != blob_len) { return STFS_ERR_CORRUPT; }
    return STFS_OK;
}

static stfs_status_t tl_xattr_find(const uint8_t *blob, uint32_t blob_len, const char *name,
                                   uint32_t nlen, uint32_t *out_off, uint32_t *out_voff,
                                   uint32_t *out_vlen, uint32_t *out_span)
{
    uint32_t off = STFS_XATTR_HDR_BYTES, count, i;

    if (blob_len == 0u) { return STFS_ERR_NOT_FOUND; }
    count = tl_u32(blob + 4u);
    for (i = 0u; i < count; i++) {
        uint32_t en = tl_u32(blob + off), ev = tl_u32(blob + off + 4u);
        uint32_t raw = 8u + en + ev, span = tl_align4(raw);

        if (en == nlen && memcmp(blob + off + 8u, name, nlen) == 0) {
            if (out_off != NULL) { *out_off = off; }
            if (out_voff != NULL) { *out_voff = off + 8u + en; }
            if (out_vlen != NULL) { *out_vlen = ev; }
            if (out_span != NULL) { *out_span = span; }
            return STFS_OK;
        }
        off += span;
    }
    return STFS_ERR_NOT_FOUND;
}

stfs_status_t stfs_xattr_get(const uint8_t *blob, uint32_t blob_len, const char *name,
                             uint8_t *out, uint32_t cap, uint32_t *out_len)
{
    stfs_status_t rc;
    uint32_t nlen, voff = 0u, vlen = 0u;

    if (out_len != NULL) { *out_len = 0u; }
    if (name == NULL) { return STFS_ERR_INVALID_ARG; }
    nlen = tl_strlen_max(name, STFS_XATTR_NAME_MAX);
    if (nlen == 0u || nlen > STFS_XATTR_NAME_MAX) { return STFS_ERR_INVALID_ARG; }
    if (out == NULL && cap != 0u) { return STFS_ERR_INVALID_ARG; }
    rc = stfs_xattr_blob_validate(blob, blob_len);
    if (rc != STFS_OK) { return rc; }
    rc = tl_xattr_find(blob, blob_len, name, nlen, NULL, &voff, &vlen, NULL);
    if (rc != STFS_OK) { return rc; }
    if (out_len != NULL) { *out_len = vlen; }
    if (vlen != 0u && (out == NULL || cap < vlen)) { return STFS_ERR_BUFFER_TOO_SMALL; }
    if (vlen != 0u) { memcpy(out, blob + voff, vlen); }
    return STFS_OK;
}

stfs_status_t stfs_xattr_set(uint8_t *blob, uint32_t cap, uint32_t *blob_len_io,
                             const char *name, const uint8_t *val, uint32_t val_len)
{
    stfs_status_t rc;
    uint32_t nlen, len, eoff = 0u, espan = 0u, nspan, raw, count;
    uint32_t newlen, i;

    if (blob == NULL || blob_len_io == NULL || name == NULL) { return STFS_ERR_INVALID_ARG; }
    if (val == NULL && val_len != 0u) { return STFS_ERR_INVALID_ARG; }
    nlen = tl_strlen_max(name, STFS_XATTR_NAME_MAX);
    if (nlen == 0u || nlen > STFS_XATTR_NAME_MAX) { return STFS_ERR_INVALID_ARG; }
    for (i = 0u; i < nlen; i++) {
        if ((uint8_t)name[i] == 0u) { return STFS_ERR_INVALID_ARG; }
    }
    len = *blob_len_io;
    if (len > cap || len > STFS_ATTR_BLOB_MAX_BYTES) { return STFS_ERR_INVALID_ARG; }
    rc = stfs_xattr_blob_validate(blob, len);
    if (rc != STFS_OK) { return rc; }
    raw = 8u + nlen + val_len;
    if (raw < 8u) { return STFS_ERR_INVALID_ARG; }
    nspan = tl_align4(raw);
    rc = tl_xattr_find(blob, len, name, nlen, &eoff, NULL, NULL, &espan);
    if (rc == STFS_OK) {
        if (len - espan + nspan > cap || len - espan + nspan > STFS_ATTR_BLOB_MAX_BYTES)
            { return STFS_ERR_BUFFER_TOO_SMALL; }
        newlen = len - espan + nspan;
        if (nspan < espan) {
            memmove(blob + eoff + nspan, blob + eoff + espan, len - eoff - espan);
        } else if (nspan > espan) {
            memmove(blob + eoff + nspan, blob + eoff + espan, len - eoff - espan);
        }
        tl_put_u32(blob + eoff, nlen);
        tl_put_u32(blob + eoff + 4u, val_len);
        memcpy(blob + eoff + 8u, name, nlen);
        if (val_len != 0u) { memcpy(blob + eoff + 8u + nlen, val, val_len); }
        for (i = 0u; i < nspan - raw; i++) { blob[eoff + raw + i] = 0u; }
        *blob_len_io = newlen;
        return STFS_OK;
    }
    if (rc != STFS_ERR_NOT_FOUND) { return rc; }
    count = (len == 0u) ? 0u : tl_u32(blob + 4u);
    newlen = ((len == 0u) ? STFS_XATTR_HDR_BYTES : len) + nspan;
    if (newlen > cap || newlen > STFS_ATTR_BLOB_MAX_BYTES) { return STFS_ERR_BUFFER_TOO_SMALL; }
    if (len == 0u) { tl_put_u32(blob, STFS_XATTR_BLOB_MAGIC); tl_put_u32(blob + 4u, 0u); }
    eoff = (len == 0u) ? STFS_XATTR_HDR_BYTES : len;
    tl_put_u32(blob + eoff, nlen);
    tl_put_u32(blob + eoff + 4u, val_len);
    memcpy(blob + eoff + 8u, name, nlen);
    if (val_len != 0u) { memcpy(blob + eoff + 8u + nlen, val, val_len); }
    for (i = 0u; i < nspan - raw; i++) { blob[eoff + raw + i] = 0u; }
    tl_put_u32(blob + 4u, count + 1u);
    *blob_len_io = newlen;
    return STFS_OK;
}

stfs_status_t stfs_xattr_del(uint8_t *blob, uint32_t *blob_len_io, const char *name)
{
    stfs_status_t rc;
    uint32_t nlen, len, eoff = 0u, espan = 0u, count;

    if (blob == NULL || blob_len_io == NULL || name == NULL) { return STFS_ERR_INVALID_ARG; }
    nlen = tl_strlen_max(name, STFS_XATTR_NAME_MAX);
    if (nlen == 0u || nlen > STFS_XATTR_NAME_MAX) { return STFS_ERR_INVALID_ARG; }
    len = *blob_len_io;
    rc = stfs_xattr_blob_validate(blob, len);
    if (rc != STFS_OK) { return rc; }
    rc = tl_xattr_find(blob, len, name, nlen, &eoff, NULL, NULL, &espan);
    if (rc != STFS_OK) { return rc; }
    if (eoff + espan < len) { memmove(blob + eoff, blob + eoff + espan, len - eoff - espan); }
    count = tl_u32(blob + 4u);
    count -= 1u;
    if (count == 0u) { *blob_len_io = 0u; return STFS_OK; }
    tl_put_u32(blob + 4u, count);
    *blob_len_io = len - espan;
    return STFS_OK;
}

/* ---- user.stfs.* ↔ special_bits -------------------------------------------------- */
typedef struct {
    const char *name;
    uint32_t    bit;
} tl_stfsx_map_t;

static const tl_stfsx_map_t tl_stfsx_map[6] = {
    { STFS_STFSX_HIDDEN,      (uint32_t)0x0002u },
    { STFS_STFSX_SYSTEM,      (uint32_t)0x0004u },
    { STFS_STFSX_ARCHIVE,     (uint32_t)0x0020u },
    { STFS_STFSX_TEMPORARY,   (uint32_t)0x0100u },
    { STFS_STFSX_OFFLINE,     (uint32_t)0x1000u },
    { STFS_STFSX_NOT_INDEXED, (uint32_t)0x2000u }
};

stfs_status_t stfs_stfsx_sync_from_special(uint32_t special_bits, uint8_t *blob, uint32_t cap,
                                           uint32_t *blob_len_io)
{
    uint32_t i;

    if (blob == NULL || blob_len_io == NULL) { return STFS_ERR_INVALID_ARG; }
    if ((special_bits & ~STFS_ATTR_SPECIAL_MASK) != 0u) { return STFS_ERR_INVALID_ARG; }
    for (i = 0u; i < 6u; i++) {
        const uint8_t one[1] = { (uint8_t)'1' };
        const uint8_t zero[1] = { (uint8_t)'0' };
        stfs_status_t rc = stfs_xattr_set(blob, cap, blob_len_io, tl_stfsx_map[i].name,
                                          ((special_bits & tl_stfsx_map[i].bit) != 0u) ? one : zero, 1u);
        if (rc != STFS_OK) { return rc; }
    }
    return STFS_OK;
}

stfs_status_t stfs_stfsx_apply_to_special(const uint8_t *blob, uint32_t blob_len, uint32_t *special_io)
{
    stfs_status_t rc;
    uint32_t i, v = 0u;

    if (special_io == NULL) { return STFS_ERR_INVALID_ARG; }
    if ((*special_io & ~STFS_ATTR_SPECIAL_MASK) != 0u) { return STFS_ERR_INVALID_ARG; }
    rc = stfs_xattr_blob_validate(blob, blob_len);
    if (rc != STFS_OK) { return rc; }
    v = *special_io;
    for (i = 0u; i < 6u; i++) {
        uint8_t val[8];
        uint32_t vlen = 0u;

        rc = stfs_xattr_get(blob, blob_len, tl_stfsx_map[i].name, val, (uint32_t)sizeof(val), &vlen);
        if (rc == STFS_ERR_NOT_FOUND) { continue; }
        if (rc == STFS_ERR_BUFFER_TOO_SMALL) { return STFS_ERR_INVALID_ARG; } /* 值过长 ⇒ 非法值 */
        if (rc != STFS_OK) { return rc; }
        if (vlen != 1u || (val[0] != (uint8_t)'0' && val[0] != (uint8_t)'1')) {
            return STFS_ERR_INVALID_ARG;
        }
        if (val[0] == (uint8_t)'1') { v |= tl_stfsx_map[i].bit; }
        else { v &= ~tl_stfsx_map[i].bit; }
    }
    *special_io = v;
    return STFS_OK;
}

/* ---- POSIX ACL xattr ↔ mode ------------------------------------------------------ */
stfs_status_t stfs_posix_acl_to_mode(const uint8_t *acl, uint32_t acl_len, uint32_t *mode_io)
{
    uint32_t count, i, off, uo = 0u, go = 0u, oth = 0u, mask = 0u;
    int have_uo = 0, have_go = 0, have_oth = 0, have_mask = 0;

    if (acl == NULL || mode_io == NULL) { return STFS_ERR_INVALID_ARG; }
    if (acl_len < 4u || ((acl_len - 4u) % 8u) != 0u) { return STFS_ERR_INVALID_ARG; }
    if (tl_u32(acl) != STFS_POSIX_ACL_XATTR_VERSION) { return STFS_ERR_INVALID_ARG; }
    count = (acl_len - 4u) / 8u;
    if (count < 3u) { return STFS_ERR_INVALID_ARG; }
    off = 4u;
    for (i = 0u; i < count; i++) {
        uint16_t tag = tl_u16(acl + off);
        uint16_t perm = tl_u16(acl + off + 2u);

        if ((perm & ~(uint16_t)7u) != 0u) { return STFS_ERR_INVALID_ARG; }
        switch (tag) {
        case STFS_ACL_USER_OBJ: uo = perm; have_uo = 1; break;
        case STFS_ACL_GROUP_OBJ: go = perm; have_go = 1; break;
        case STFS_ACL_OTHER: oth = perm; have_oth = 1; break;
        case STFS_ACL_MASK: mask = perm; have_mask = 1; break;
        case STFS_ACL_USER:
        case STFS_ACL_GROUP: break;
        default: return STFS_ERR_INVALID_ARG;
        }
        off += 8u;
    }
    if (!have_uo || !have_go || !have_oth) { return STFS_ERR_INVALID_ARG; }
    *mode_io = (*mode_io & ~(uint32_t)0777u) | (uo << 6) | ((have_mask ? mask : go) << 3) | oth;
    return STFS_OK;
}

stfs_status_t stfs_mode_to_posix_acl(uint32_t mode, uint8_t *acl, uint32_t cap, uint32_t *out_len)
{
    if (out_len != NULL) { *out_len = 28u; }
    if (acl == NULL) { return STFS_ERR_INVALID_ARG; }
    if (cap < 28u) { return STFS_ERR_BUFFER_TOO_SMALL; }
    tl_put_u32(acl, STFS_POSIX_ACL_XATTR_VERSION);
    tl_put_u16(acl + 4u, (uint16_t)STFS_ACL_USER_OBJ);
    tl_put_u16(acl + 6u, (uint16_t)((mode >> 6) & 7u));
    tl_put_u32(acl + 8u, STFS_ACL_UNDEFINED_ID);
    tl_put_u16(acl + 12u, (uint16_t)STFS_ACL_GROUP_OBJ);
    tl_put_u16(acl + 14u, (uint16_t)((mode >> 3) & 7u));
    tl_put_u32(acl + 16u, STFS_ACL_UNDEFINED_ID);
    tl_put_u16(acl + 20u, (uint16_t)STFS_ACL_OTHER);
    tl_put_u16(acl + 22u, (uint16_t)(mode & 7u));
    tl_put_u32(acl + 24u, STFS_ACL_UNDEFINED_ID);
    if (out_len != NULL) { *out_len = 28u; }
    return STFS_OK;
}

/* ---- Windows self-relative SD → POSIX 权限位（只读归一） --------------------------- */
static stfs_status_t tl_sid_span(const uint8_t *p, uint32_t avail, uint32_t *out_span)
{
    uint32_t n;

    if (avail < 8u || p == NULL) { return STFS_ERR_CORRUPT; }
    if (p[0] != 1u) { return STFS_ERR_CORRUPT; }
    n = (uint32_t)p[1];
    if (n > 15u) { return STFS_ERR_CORRUPT; }
    if (8u + n * 4u > avail) { return STFS_ERR_CORRUPT; }
    *out_span = 8u + n * 4u;
    return STFS_OK;
}

static uint32_t tl_mask_to_perm(uint32_t m)
{
    uint32_t p = 0u;

    if ((m & (0x00000001u | 0x00000008u | 0x00000080u | 0x80000000u | 0x10000000u)) != 0u) { p |= 4u; }
    if ((m & (0x00000002u | 0x00000004u | 0x00000010u | 0x00000100u | 0x40000000u | 0x10000000u)) != 0u) { p |= 2u; }
    if ((m & (0x00000020u | 0x20000000u | 0x10000000u)) != 0u) { p |= 1u; }
    return p;
}

stfs_status_t stfs_sd_dacl_perms(const uint8_t *sd, uint32_t sd_len, uint32_t *owner_perm,
                                 uint32_t *group_perm, uint32_t *other_perm)
{
    static const uint8_t everyone[12] = { 1u, 1u, 0u,0u,0u,0u,0u,0u, 0u,0u,0u,0u };
    uint32_t ooff, goff, doff, ospan = 0u, gspan = 0u, dacl_size, ace_count, pos, end, i;
    uint32_t op = 0u, gp = 0u, tp = 0u;
    stfs_status_t rc;

    if (sd == NULL || owner_perm == NULL || group_perm == NULL || other_perm == NULL)
        { return STFS_ERR_INVALID_ARG; }
    if (sd_len < 20u) { return STFS_ERR_CORRUPT; }
    if (sd[0] != 1u) { return STFS_ERR_CORRUPT; }
    if ((tl_u16(sd + 2u) & 0x8000u) == 0u) { return STFS_ERR_INVALID_ARG; }
    ooff = tl_u32(sd + 4u);
    goff = tl_u32(sd + 8u);
    doff = tl_u32(sd + 16u);
    if (ooff == 0u || goff == 0u) { return STFS_ERR_CORRUPT; }
    if (ooff > sd_len || goff > sd_len) { return STFS_ERR_CORRUPT; }
    rc = tl_sid_span(sd + ooff, sd_len - ooff, &ospan);
    if (rc != STFS_OK) { return rc; }
    rc = tl_sid_span(sd + goff, sd_len - goff, &gspan);
    if (rc != STFS_OK) { return rc; }
    if (doff == 0u) { return STFS_ERR_NOT_FOUND; }
    if (doff + 8u > sd_len) { return STFS_ERR_CORRUPT; }
    dacl_size = tl_u16(sd + doff + 2u);
    ace_count = tl_u16(sd + doff + 4u);
    if (dacl_size < 8u || doff + dacl_size > sd_len) { return STFS_ERR_CORRUPT; }
    pos = doff + 8u;
    end = doff + dacl_size;
    for (i = 0u; i < ace_count; i++) {
        uint32_t asize, mask, sspan = 0u;
        uint8_t atype;

        if (pos + 4u > end) { return STFS_ERR_CORRUPT; }
        atype = sd[pos];
        asize = tl_u16(sd + pos + 2u);
        if (asize < 8u || pos + asize > end) { return STFS_ERR_CORRUPT; }
        if (atype == 0u) {
            mask = tl_u32(sd + pos + 4u);
            if (asize - 8u > 0u) {
                rc = tl_sid_span(sd + pos + 8u, asize - 8u, &sspan);
                if (rc == STFS_OK) {
                    uint32_t perm = tl_mask_to_perm(mask);

                    if (sspan == ospan && memcmp(sd + pos + 8u, sd + ooff, ospan) == 0)
                        { op |= perm; }
                    if (sspan == gspan && memcmp(sd + pos + 8u, sd + goff, gspan) == 0)
                        { gp |= perm; }
                    if (sspan == (uint32_t)sizeof(everyone) &&
                        memcmp(sd + pos + 8u, everyone, sizeof(everyone)) == 0)
                        { tp |= perm; }
                }
            }
        }
        pos += asize;
    }
    *owner_perm = op;
    *group_perm = gp;
    *other_perm = tp;
    return STFS_OK;
}
