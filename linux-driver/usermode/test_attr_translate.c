/* SPDX-License-Identifier: GPL-2.0 */
/*
 * test_attr_translate.c —— 属性/ACL/xattr 转译核心的宿主机判据（可执行 main）。
 * 编译（本机无 gcc/cl 时用 zig cc）：
 *   zig cc -std=c11 -Wall -Wextra -I fs-api-design -I linux-driver/usermode \
 *       linux-driver/usermode/stfs_attr_translate.c linux-driver/usermode/test_attr_translate.c -o test_attr_translate
 * 覆盖：xattr 链编解码/容量/损坏；user.stfs.* ↔ special_bits 双向同步（保留无关项）；
 *       POSIX ACL xattr ↔ mode（含 MASK 归一/setuid 保留）；SD DACL 只读归一（owner/group/Everyone）。
 */
#include "stfs_attr_translate.h"
#include <stdio.h>
#include <string.h>

static int g_checks;
static int g_fails;

#define CK(cond, what) do { g_checks++; if (!(cond)) { printf("FAIL %d: %s\n", __LINE__, what); g_fails++; } } while (0)

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xffu); p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu); p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu); p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t sid_make(uint8_t *out, uint8_t n, uint32_t auth, const uint32_t *subs)
{
    uint32_t i;

    out[0] = 1u; out[1] = n;
    out[2] = (uint8_t)(auth & 0xffu); out[3] = (uint8_t)((auth >> 8) & 0xffu);
    out[4] = (uint8_t)((auth >> 16) & 0xffu); out[5] = (uint8_t)((auth >> 24) & 0xffu);
    out[6] = 0u; out[7] = 0u;
    for (i = 0u; i < n; i++) { put32(out + 8u + i * 4u, subs[i]); }
    return 8u + (uint32_t)n * 4u;
}

static void acl_put(uint8_t *acl, uint32_t idx, uint16_t tag, uint16_t perm, uint32_t id)
{
    uint8_t *p = acl + 4u + idx * 8u;

    put16(p, tag); put16(p + 2u, perm); put32(p + 4u, id);
}

static void test_xattr(void)
{
    uint8_t blob[256], out[64], small[2];
    uint32_t len = 0u, olen = 0u, len0;
    static const char nm[256] = {0};
    char longname[260];
    uint32_t i;

    CK(stfs_xattr_blob_validate(NULL, 0u) == STFS_OK, "空链合法");
    CK(stfs_xattr_get(blob, 0u, "user.foo", out, sizeof(out), &olen) == STFS_ERR_NOT_FOUND && olen == 0u,
       "空链 get ⇒ NOT_FOUND");
    CK(stfs_xattr_set(blob, sizeof(blob), &len, "user.foo", (const uint8_t *)"bar", 3u) == STFS_OK && len > 0u,
       "set user.foo=bar");
    CK(stfs_xattr_blob_validate(blob, len) == STFS_OK, "写后链合法");
    olen = 0u;
    CK(stfs_xattr_get(blob, len, "user.foo", out, sizeof(out), &olen) == STFS_OK && olen == 3u &&
       memcmp(out, "bar", 3u) == 0, "get 回 bar");
    CK(stfs_xattr_get(blob, len, "user.foo", small, 2u, &olen) == STFS_ERR_BUFFER_TOO_SMALL && olen == 3u,
       "小缓冲 BUFFER_TOO_SMALL + out_len");
    CK(stfs_xattr_get(blob, len, "user.foo", NULL, 0u, &olen) == STFS_ERR_BUFFER_TOO_SMALL && olen == 3u,
       "NULL 缓冲问长");
    /* 替换更长再更短 */
    CK(stfs_xattr_set(blob, sizeof(blob), &len, "user.foo", (const uint8_t *)"0123456789", 10u) == STFS_OK,
       "替换更长");
    olen = 0u;
    CK(stfs_xattr_get(blob, len, "user.foo", out, sizeof(out), &olen) == STFS_OK && olen == 10u &&
       memcmp(out, "0123456789", 10u) == 0, "更长值回读");
    CK(stfs_xattr_set(blob, sizeof(blob), &len, "user.foo", (const uint8_t *)"x", 1u) == STFS_OK,
       "替换更短");
    olen = 0u;
    CK(stfs_xattr_get(blob, len, "user.foo", out, sizeof(out), &olen) == STFS_OK && olen == 1u && out[0] == 'x',
       "更短值回读");
    /* 容量不足不半写 */
    len0 = len; olen = 0u;
    CK(stfs_xattr_set(blob, 30u, &len, "user.foo", (const uint8_t *)"toolongvalue", 12u) == STFS_ERR_BUFFER_TOO_SMALL,
       "超 cap ⇒ BUFFER_TOO_SMALL");
    CK(len == len0, "失败不改 blob 长度");
    CK(stfs_xattr_get(blob, len, "user.foo", out, sizeof(out), &olen) == STFS_OK && out[0] == 'x',
       "失败后旧值仍在");
    /* 第二项 + 删除 */
    CK(stfs_xattr_set(blob, sizeof(blob), &len, "user.bar", (const uint8_t *)"zz", 2u) == STFS_OK, "set user.bar");
    CK(stfs_xattr_del(blob, &len, "user.foo") == STFS_OK, "del user.foo");
    CK(stfs_xattr_get(blob, len, "user.foo", out, sizeof(out), &olen) == STFS_ERR_NOT_FOUND, "删后 NOT_FOUND");
    CK(stfs_xattr_get(blob, len, "user.bar", out, sizeof(out), &olen) == STFS_OK && olen == 2u &&
       memcmp(out, "zz", 2u) == 0, "另一项保留");
    CK(stfs_xattr_del(blob, &len, "user.foo") == STFS_ERR_NOT_FOUND, "删不存在 ⇒ NOT_FOUND");
    CK(stfs_xattr_del(blob, &len, "user.bar") == STFS_OK && len == 0u, "删空 ⇒ len=0");
    /* 非法 */
    CK(stfs_xattr_set(blob, sizeof(blob), &len, "", (const uint8_t *)"a", 1u) == STFS_ERR_INVALID_ARG, "空名拒");
    for (i = 0u; i < 256u; i++) { longname[i] = 'a'; }
    longname[256] = '\0';
    CK(stfs_xattr_set(blob, sizeof(blob), &len, longname, (const uint8_t *)"a", 1u) == STFS_ERR_INVALID_ARG,
       "名 256B 拒");
    CK(stfs_xattr_set(blob, sizeof(blob), &len, "user.x", NULL, 1u) == STFS_ERR_INVALID_ARG, "NULL+len 拒");
    len = 0u;
    CK(stfs_xattr_set(blob, sizeof(blob), &len, "user.empty", NULL, 0u) == STFS_OK, "空值合法");
    olen = 99u;
    CK(stfs_xattr_get(blob, len, "user.empty", NULL, 0u, &olen) == STFS_OK && olen == 0u, "空值回读 0 长");
    /* 损坏 */
    blob[0] ^= 0xffu;
    CK(stfs_xattr_blob_validate(blob, len) == STFS_ERR_CORRUPT, "坏 magic ⇒ CORRUPT");
    blob[0] ^= 0xffu;
    CK(stfs_xattr_blob_validate(blob, len - 1u) == STFS_ERR_CORRUPT, "截断 ⇒ CORRUPT");
    blob[len] = 0u;
    CK(stfs_xattr_blob_validate(blob, len + 1u) == STFS_ERR_CORRUPT, "尾随垃圾 ⇒ CORRUPT");
    CK(stfs_xattr_get(blob, len + 1u, "user.empty", out, sizeof(out), &olen) == STFS_ERR_CORRUPT,
       "get 亦验证 ⇒ CORRUPT");
    (void)nm;
}

static void test_stfsx(void)
{
    uint8_t blob[512], v[8];
    uint32_t len = 0u, vlen = 0u, sp = 0u;

    CK(stfs_xattr_set(blob, sizeof(blob), &len, "user.foo", (const uint8_t *)"keep", 4u) == STFS_OK,
       "前置无关项");
    CK(stfs_stfsx_sync_from_special(0x0022u, blob, sizeof(blob), &len) == STFS_OK, "special→xattr 同步");
    CK(stfs_xattr_get(blob, len, STFS_STFSX_HIDDEN, v, sizeof(v), &vlen) == STFS_OK && vlen == 1u && v[0] == '1',
       "hidden=1");
    CK(stfs_xattr_get(blob, len, STFS_STFSX_ARCHIVE, v, sizeof(v), &vlen) == STFS_OK && v[0] == '1', "archive=1");
    CK(stfs_xattr_get(blob, len, STFS_STFSX_SYSTEM, v, sizeof(v), &vlen) == STFS_OK && v[0] == '0', "system=0");
    CK(stfs_xattr_get(blob, len, "user.foo", v, sizeof(v), &vlen) == STFS_OK && vlen == 4u &&
       memcmp(v, "keep", 4u) == 0, "同步保留无关 xattr");
    CK(stfs_stfsx_apply_to_special(blob, len, &sp) == STFS_OK && sp == 0x0022u, "xattr→special");
    /* 改 hidden=0 → apply 清 HIDDEN、保 ARCHIVE */
    CK(stfs_xattr_set(blob, sizeof(blob), &len, STFS_STFSX_HIDDEN, (const uint8_t *)"0", 1u) == STFS_OK, "改 hidden=0");
    sp = 0x0022u;
    CK(stfs_stfsx_apply_to_special(blob, len, &sp) == STFS_OK && sp == 0x0020u, "hidden 清零/archive 保留");
    /* 坏值 */
    CK(stfs_xattr_set(blob, sizeof(blob), &len, STFS_STFSX_HIDDEN, (const uint8_t *)"yes", 3u) == STFS_OK, "写坏值");
    sp = 0x0004u;
    CK(stfs_stfsx_apply_to_special(blob, len, &sp) == STFS_ERR_INVALID_ARG && sp == 0x0004u,
       "坏值 INVALID_ARG 且 special 不变");
    CK(stfs_stfsx_sync_from_special(0x8000u, blob, sizeof(blob), &len) == STFS_ERR_INVALID_ARG, "出掩码拒");
    /* 容量不足可复现 */
    len = 0u;
    CK(stfs_stfsx_sync_from_special(0x0000u, blob, 8u, &len) == STFS_ERR_BUFFER_TOO_SMALL, "cap 不足 ⇒ BUFFER_TOO_SMALL");
}

static void test_posix_acl(void)
{
    uint8_t acl[64];
    uint32_t len = 0u, mode = 0u;

    mode = 0u;
    CK(stfs_mode_to_posix_acl(0640u, acl, sizeof(acl), &len) == STFS_OK && len == 28u, "0640→ACL 28B");
    CK(acl[0] == 2u && acl[1] == 0u && acl[2] == 0u && acl[3] == 0u, "version=2 LE");
    CK(stfs_posix_acl_to_mode(acl, len, &mode) == STFS_OK && mode == 0640u, "ACL→0640");
    mode = 04750u;
    CK(stfs_mode_to_posix_acl(mode, acl, sizeof(acl), &len) == STFS_OK, "04750→ACL");
    mode = 04750u;
    CK(stfs_posix_acl_to_mode(acl, len, &mode) == STFS_OK && mode == 04750u, "保留 setuid + 0750");
    /* 扩展 ACL（USER/ named + MASK）：mode 的 group 位来自 MASK */
    put32(acl, 2u);
    acl_put(acl, 0u, STFS_ACL_USER_OBJ, 7u, STFS_ACL_UNDEFINED_ID);
    acl_put(acl, 1u, STFS_ACL_USER, 4u, 1000u);
    acl_put(acl, 2u, STFS_ACL_GROUP_OBJ, 5u, STFS_ACL_UNDEFINED_ID);
    acl_put(acl, 3u, STFS_ACL_MASK, 4u, STFS_ACL_UNDEFINED_ID);
    acl_put(acl, 4u, STFS_ACL_OTHER, 0u, STFS_ACL_UNDEFINED_ID);
    mode = 0u;
    CK(stfs_posix_acl_to_mode(acl, 4u + 5u * 8u, &mode) == STFS_OK && mode == 0740u, "扩展 ACL：MASK=4 归一 0740");
    acl_put(acl, 3u, STFS_ACL_MASK, 7u, STFS_ACL_UNDEFINED_ID);
    mode = 0u;
    CK(stfs_posix_acl_to_mode(acl, 4u + 5u * 8u, &mode) == STFS_OK && mode == 0770u, "扩展 ACL：MASK=7 归一 0770");
    /* 非法 */
    put32(acl, 1u);
    mode = 0u;
    CK(stfs_posix_acl_to_mode(acl, 4u + 5u * 8u, &mode) == STFS_ERR_INVALID_ARG, "坏 version 拒");
    put32(acl, 2u);
    CK(stfs_posix_acl_to_mode(acl, 4u + 2u * 8u, &mode) == STFS_ERR_INVALID_ARG, "缺 OTHER 拒");
    CK(stfs_posix_acl_to_mode(acl, 7u, &mode) == STFS_ERR_INVALID_ARG, "长度非 8 倍数拒");
    mode = 0u;
    CK(stfs_mode_to_posix_acl(0640u, acl, 20u, &len) == STFS_ERR_BUFFER_TOO_SMALL && len == 28u,
       "cap 不足 ⇒ BUFFER_TOO_SMALL + 需要长度");
}

/* 合成 self-relative SD：owner/group SID + 若干 ACCESS_ALLOWED/DENIED ACE。 */
static uint32_t ace_add(uint8_t *p, uint8_t type, uint32_t mask, const uint8_t *sid, uint32_t slen)
{
    put16(p + 2u, (uint16_t)(8u + slen));
    p[0] = type; p[1] = 0u;
    put32(p + 4u, mask);
    memcpy(p + 8u, sid, slen);
    return 8u + slen;
}

static uint32_t sd_build(uint8_t *sd, const uint8_t *owner, uint32_t olen,
                         const uint8_t *group, uint32_t glen, int with_dacl)
{
    uint32_t off, dstart, pos, nace = 0u;
    static const uint32_t sr[4] = { 21u, 111u, 222u, 1001u };
    static const uint32_t gr[4] = { 21u, 111u, 222u, 513u };
    static const uint32_t or_uid[4] = { 21u, 111u, 222u, 1002u };
    static const uint32_t ev[1] = { 0u };
    uint8_t s_owner[24], s_group[24], s_other[24], s_ev[12];
    uint32_t lo, lg, loth, lev;

    lo = (olen != 0u) ? olen : sid_make(s_owner, 4u, 5u, sr);
    if (olen != 0u) { memcpy(s_owner, owner, olen); }
    lg = (glen != 0u) ? glen : sid_make(s_group, 4u, 5u, gr);
    if (glen != 0u) { memcpy(s_group, group, glen); }
    loth = sid_make(s_other, 4u, 5u, or_uid);
    lev = sid_make(s_ev, 1u, 0u, ev);
    memset(sd, 0, 512u);
    sd[0] = 1u;
    put16(sd + 2u, 0x8000u);
    off = 20u;
    if (lo == 0u || off + lo > 512u) { return 0u; }
    put32(sd + 4u, off); memcpy(sd + off, s_owner, lo); off += lo;
    if (lg == 0u || off + lg > 512u) { return 0u; }
    put32(sd + 8u, off); memcpy(sd + off, s_group, lg); off += lg;
    if (!with_dacl) { put32(sd + 16u, 0u); return off; }
    dstart = off;
    put32(sd + 16u, dstart);
    pos = dstart + 8u;
    {   /* allow owner: read|write */
        pos += ace_add(sd + pos, 0u, 0x00000001u | 0x00000002u, s_owner, lo); nace++;
    }
    {   /* allow group: execute */
        pos += ace_add(sd + pos, 0u, 0x00000020u, s_group, lg); nace++;
    }
    {   /* allow Everyone: read|write|execute */
        pos += ace_add(sd + pos, 0u, 0x00000007u | 0x00000020u, s_ev, lev); nace++;
    }
    {   /* allow other SID: ignored */
        pos += ace_add(sd + pos, 0u, 0x00000001u, s_other, loth); nace++;
    }
    {   /* deny Everyone: read (归一不参与) */
        pos += ace_add(sd + pos, 1u, 0x00000001u, s_ev, lev); nace++;
    }
    sd[dstart] = 2u; sd[dstart + 1u] = 0u;
    put16(sd + dstart + 2u, (uint16_t)(pos - dstart));
    put16(sd + dstart + 4u, (uint16_t)nace);
    return pos;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void test_sd(void)
{
    uint8_t sd[512];
    uint32_t len, op = 0u, gp = 0u, tp = 0u, doff;

    len = sd_build(sd, NULL, 0u, NULL, 0u, 1);
    CK(stfs_sd_dacl_perms(sd, len, &op, &gp, &tp) == STFS_OK, "SD 归一成功");
    CK(op == 6u && gp == 1u && tp == 7u, "owner=rw(6) group=x(1) other=rwx(7)");
    /* 无 DACL */
    len = sd_build(sd, NULL, 0u, NULL, 0u, 0);
    CK(stfs_sd_dacl_perms(sd, len, &op, &gp, &tp) == STFS_ERR_NOT_FOUND, "无 DACL ⇒ NOT_FOUND");
    /* 非法/损坏 */
    CK(stfs_sd_dacl_perms(sd, 10u, &op, &gp, &tp) == STFS_ERR_CORRUPT, "过短 ⇒ CORRUPT");
    sd[0] = 2u;
    CK(stfs_sd_dacl_perms(sd, len, &op, &gp, &tp) == STFS_ERR_CORRUPT, "坏 revision ⇒ CORRUPT");
    sd[0] = 1u;
    put16(sd + 2u, 0u);
    CK(stfs_sd_dacl_perms(sd, len, &op, &gp, &tp) == STFS_ERR_INVALID_ARG, "非 self-relative ⇒ INVALID_ARG");
    len = sd_build(sd, NULL, 0u, NULL, 0u, 1);
    doff = rd32(sd + 16u);
    put16(sd + doff + 2u, 0x7fffu);
    CK(stfs_sd_dacl_perms(sd, len, &op, &gp, &tp) == STFS_ERR_CORRUPT, "DACL size 越界 ⇒ CORRUPT");
    /* 掩码归一：GENERIC_ALL ⇒ 7 */
    len = sd_build(sd, NULL, 0u, NULL, 0u, 1);
    doff = rd32(sd + 16u);
    put32(sd + doff + 8u + 4u, 0x10000000u);
    CK(stfs_sd_dacl_perms(sd, len, &op, &gp, &tp) == STFS_OK &&
       (op & 7u) == 7u && (gp & 7u) == 1u && tp == 7u, "GENERIC_ALL ⇒ owner rwx(7)");
}

int main(void)
{
    test_xattr();
    test_stfsx();
    test_posix_acl();
    test_sd();
    printf("test_attr_translate: checks=%d fails=%d\n", g_checks, g_fails);
    if (g_fails == 0) { printf("PASS\n"); }
    return g_fails == 0 ? 0 : 1;
}
