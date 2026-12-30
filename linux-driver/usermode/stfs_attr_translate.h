/* SPDX-License-Identifier: GPL-2.0 */
/*
 * StFS Linux 薄层 —— 属性/ACL/xattr 转译核心（用户态可编译部分；不含内核头）
 * ============================================================================
 * 依据 docs/ATTR-UNION-DESIGN-2026-12-21.md §3：一份盘上并集存储（属性记录 v2 +
 * xattr blob 链 + SD blob），两侧原生视图由转译层给。本文件只做「纯字节 <-> 并集字段」
 * 的无状态转译，供内核对 xattr/ACL 回调与驱动侧 NDIS 工具共用；不碰盘、不分配、不发事务。
 *
 * 已做（可测）：
 *   ① xattr blob 链编解码（ATTR_BLOB_XATTR 载荷；little-endian；magic "XAT1"）；
 *   ② `user.stfs.*` xattr ↔ special_bits 同步（6 个可跨 Win/POSIX 位：hidden/system/archive/
 *      temporary/offline/not_indexed；值 "1"/"0"；无关 xattr 原样保留）；
 *   ③ POSIX ACL xattr (`system.posix_acl_access`, version 2) ↔ mode 权限位（owner/group/other，
 *      MASK 归一；setuid/setgid/sticky 由 mode 保留）；
 *   ④ Windows self-relative SD 的 DACL 只读归一 → owner/group/other 允许位（owner/group SID
 *      匹配、Everyone=S-1-1-0；不理解的 ACE 留在 SD 侧、不伪造）。
 * 未做（如实列清，不假装）：
 *   · Win DACL 写回（POSIX mode → SD）需要 SID 生成/idmap，本层不做（无映射不伪造 SID）；
 *   · DACL 拒绝 ACE/条件 ACE/对象 ACE 的优先级求值不做（归一 = allow 位或；语义执行留给宿主）；
 *   · SACL/审计、完整性、EFS/压缩位（设计 §6 明确不支持）。
 */
#ifndef STFS_ATTR_TRANSLATE_H
#define STFS_ATTR_TRANSLATE_H

#include <stdint.h>
#include "stfs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- xattr blob 链（载荷格式；u32 一律 little-endian） -------------------------------
 *   头 8 B：magic = 0x31415458 ("XAT1") + count(u32)
 *   每项：name_len(u32, 1..255) + val_len(u32, 0..) + name 字节 + value 字节 + 0..3 字节 0 填充
 *        （填充到 4 字节边界；空链 = blob_len 0）。整链上限 STFS_ATTR_BLOB_MAX_BYTES。
 *   任何越界/截断/名字非法/尾部非零填充 ⇒ STFS_ERR_CORRUPT（读验证与写校验同口径）。 */
#define STFS_XATTR_BLOB_MAGIC      0x31415458u
#define STFS_XATTR_NAME_MAX        255u
#define STFS_XATTR_HDR_BYTES       8u

stfs_status_t stfs_xattr_blob_validate(const uint8_t *blob, uint32_t blob_len);
/** 取一个 xattr：找到 ⇒ OK 并拷出（cap 不足 ⇒ BUFFER_TOO_SMALL，*out_len=需要值长，含 out_len 可 NULL）；
 *  未找到 ⇒ NOT_FOUND（*out_len=0）。blob 结构坏 ⇒ CORRUPT。 */
stfs_status_t stfs_xattr_get(const uint8_t *blob, uint32_t blob_len, const char *name,
                             uint8_t *out, uint32_t cap, uint32_t *out_len);
/** 写/替换（value 可为 NULL 且 val_len==0 表示空值）：超 cap ⇒ BUFFER_TOO_SMALL（不半写）。 */
stfs_status_t stfs_xattr_set(uint8_t *blob, uint32_t cap, uint32_t *blob_len_io,
                             const char *name, const uint8_t *val, uint32_t val_len);
stfs_status_t stfs_xattr_del(uint8_t *blob, uint32_t *blob_len_io, const char *name);

/* ---- user.stfs.* ↔ special_bits ----------------------------------------------------- */
#define STFS_STFSX_HIDDEN      "user.stfs.hidden"
#define STFS_STFSX_SYSTEM      "user.stfs.system"
#define STFS_STFSX_ARCHIVE     "user.stfs.archive"
#define STFS_STFSX_TEMPORARY   "user.stfs.temporary"
#define STFS_STFSX_OFFLINE     "user.stfs.offline"
#define STFS_STFSX_NOT_INDEXED "user.stfs.not_indexed"
/** 把 special_bits（STFS_ATTR_SPECIAL_MASK 内位）同步进 xattr 链：6 个 user.stfs.* 各写 "1"/"0"
 *  （新值覆盖；其它 xattr 原样保留）。超 cap ⇒ BUFFER_TOO_SMALL（blob 不半写：调用方用临时缓冲）。 */
stfs_status_t stfs_stfsx_sync_from_special(uint32_t special_bits, uint8_t *blob, uint32_t cap,
                                           uint32_t *blob_len_io);
/** 把 xattr 链里的 user.stfs.* 应用进 *special_io（只改这 6 位；未出现的名字不动对应位；值必须
 *  "0" 或 "1"，否则 INVALID_ARG 且 *special_io 不变）。xor 无关 xattr 忽略。 */
stfs_status_t stfs_stfsx_apply_to_special(const uint8_t *blob, uint32_t blob_len, uint32_t *special_io);

/* ---- POSIX ACL xattr (system.posix_acl_access) ↔ mode 权限位 ------------------------
 *   线格式（Linux ABI）：u32 version=2；随后 count 个条目 {u16 tag, u16 perm, u32 id}（各 8 B）。
 *   tag：USER_OBJ=0x01 / USER=0x02 / GROUP_OBJ=0x04 / GROUP=0x08 / MASK=0x10 / OTHER=0x20；
 *   perm 低 3 位 rwx；*_OBJ/MASK 的 id 约定 0xFFFFFFFF（读时不校验该 id）。
 *   归一：mode 的 group 三位 = 有 MASK 时的 MASK.perm，否则 GROUP_OBJ.perm；setuid/setgid/sticky
 *   （07000）由 *mode_io 原样保留（ACL xattr 不表达它们）。 */
#define STFS_POSIX_ACL_XATTR_VERSION 2u
#define STFS_ACL_USER_OBJ  0x01u
#define STFS_ACL_USER      0x02u
#define STFS_ACL_GROUP_OBJ 0x04u
#define STFS_ACL_GROUP     0x08u
#define STFS_ACL_MASK      0x10u
#define STFS_ACL_OTHER     0x20u
#define STFS_ACL_UNDEFINED_ID 0xFFFFFFFFu
stfs_status_t stfs_posix_acl_to_mode(const uint8_t *acl, uint32_t acl_len, uint32_t *mode_io);
/** 最小 ACL（USER_OBJ/GROUP_OBJ/OTHER 三项，无 MASK）：mode 低 0777 拆三位。out_len=4+24=28。 */
stfs_status_t stfs_mode_to_posix_acl(uint32_t mode, uint8_t *acl, uint32_t cap, uint32_t *out_len);

/* ---- Windows self-relative SD → POSIX 权限位（只读归一） ----------------------------- */
/** 解析 SD 的 DACL：ACCESS_ALLOWED ACE 按 SID 归类（== owner SID / == group SID / Everyone
 *  S-1-1-0），把访问掩码归一为 POSIX 权限位（bit2=r, bit1=w, bit0=x）。无 DACL ⇒ NOT_FOUND；
 *  结构/越界损坏 ⇒ CORRUPT。拒绝 ACE/未知 ACE 跳过（仍由 SD 持有，不丢）。 */
stfs_status_t stfs_sd_dacl_perms(const uint8_t *sd, uint32_t sd_len, uint32_t *owner_perm,
                                 uint32_t *group_perm, uint32_t *other_perm);

#ifdef __cplusplus
}
#endif
#endif /* STFS_ATTR_TRANSLATE_H */
