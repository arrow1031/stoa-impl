/*
 * attrs.c — 包 40（元数据引擎）· E2（§5.12）属性记录编解码 + 属性槽区
 * ============================================================================
 * 纯函数、零分配、freestanding。契约：
 *   · 固定 152 B 线格式（逐字段写，**不依赖内存布局/对齐** ⇒ 跨编译器一致）；
 *   · `struct_size == 152` 兼作占用标记；0 = 空闲；
 *   · 任何越界/不足/字段非法一律明确失败，**绝不半写**。
 */

#include "meta_internal.h"   /* 含 meta.h + 包内校验 */

#define ATTR_OFF_CLASS      4u
#define ATTR_OFF_FILE_ID    8u
#define ATTR_OFF_FOLDER_ID  16u
#define ATTR_OFF_SUBJECT    24u
#define ATTR_OFF_IN_PROG    64u
#define ATTR_OFF_PROG_FILE  68u
#define ATTR_OFF_SIZE       72u
#define ATTR_OFF_ALLOC      80u
#define ATTR_OFF_RESERVED   88u
#define ATTR_OFF_COMPRESS   96u
#define ATTR_OFF_ENCRYPT    100u
#define ATTR_OFF_DEDUP      104u
#define ATTR_OFF_CREATED    112u
#define ATTR_OFF_MODIFIED   120u
#define ATTR_OFF_ACCESSED   128u
#define ATTR_OFF_NTFS       136u
#define ATTR_OFF_CRC        140u
#define ATTR_OFF_EXTENT     144u
#define ATTR_OFF_LINK       148u

static void a_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu); p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu); p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void a_put_u64(uint8_t *p, uint64_t v)
{
    a_put_u32(p, (uint32_t)(v & 0xffffffffull));
    a_put_u32(p + 4u, (uint32_t)(v >> 32));
}

static uint32_t a_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t a_get_u64(const uint8_t *p)
{
    return (uint64_t)a_get_u32(p) | ((uint64_t)a_get_u32(p + 4u) << 32);
}

uint32_t stfs_meta_attr_encode(uint8_t *buf, uint32_t buf_len, const stfs_file_attrs_t *a)
{
    uint32_t i;

    if (buf == NULL || a == NULL || buf_len < STFS_META_ATTR_REC_BYTES) {
        return 0u;                       /* 不足即拒：不写半成品 */
    }
    if (a->struct_size != STFS_META_ATTR_REC_BYTES) {
        return 0u;                       /* 记录必须自报尺寸（与 API 约定一致） */
    }
    for (i = 0u; i < STFS_META_ATTR_REC_BYTES; i++) {
        buf[i] = 0u;                     /* 先整体归零 ⇒ 编码结果可复现（含保留字段） */
    }
    a_put_u32(buf + 0u, a->struct_size);
    a_put_u32(buf + ATTR_OFF_CLASS, a->class_);
    a_put_u64(buf + ATTR_OFF_FILE_ID, (uint64_t)a->file_id);
    a_put_u64(buf + ATTR_OFF_FOLDER_ID, (uint64_t)a->folder_id);
    a_put_u32(buf + ATTR_OFF_SUBJECT + 0u, a->subject.a);
    a_put_u32(buf + ATTR_OFF_SUBJECT + 4u, a->subject.b);
    a_put_u32(buf + ATTR_OFF_SUBJECT + 8u, a->subject.kind);
    a_put_u32(buf + ATTR_OFF_IN_PROG, a->in_program_folder);
    a_put_u32(buf + ATTR_OFF_PROG_FILE, a->program_file);
    a_put_u64(buf + ATTR_OFF_SIZE, a->size_bytes);
    a_put_u64(buf + ATTR_OFF_ALLOC, a->alloc_bytes);
    a_put_u64(buf + ATTR_OFF_RESERVED, a->reserved_bytes);
    a_put_u32(buf + ATTR_OFF_COMPRESS, a->compression);
    a_put_u32(buf + ATTR_OFF_ENCRYPT, a->encryption);
    a_put_u32(buf + ATTR_OFF_DEDUP, a->dedup);
    a_put_u64(buf + ATTR_OFF_CREATED, (uint64_t)a->created_ns);
    a_put_u64(buf + ATTR_OFF_MODIFIED, (uint64_t)a->modified_ns);
    a_put_u64(buf + ATTR_OFF_ACCESSED, (uint64_t)a->accessed_ns);
    a_put_u32(buf + ATTR_OFF_NTFS, a->ntfs_attrs);
    a_put_u32(buf + ATTR_OFF_CRC, a->crc32c);
    a_put_u32(buf + ATTR_OFF_EXTENT, a->extent_count);
    a_put_u32(buf + ATTR_OFF_LINK, a->link_count);
    return STFS_META_ATTR_REC_BYTES;
}

stfs_status_t stfs_meta_attr_decode(const uint8_t *buf, uint32_t buf_len,
                                   stfs_file_attrs_t *out)
{
    if (buf == NULL || out == NULL || buf_len < STFS_META_ATTR_REC_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    if (a_get_u32(buf + 0u) != STFS_META_ATTR_REC_BYTES) {
        return STFS_ERR_INVALID_ARG;     /* 尺寸不符 ⇒ 不是一条有效记录 */
    }
    out->struct_size = STFS_META_ATTR_REC_BYTES;
    out->class_ = a_get_u32(buf + ATTR_OFF_CLASS);
    out->file_id = (uint64_t)a_get_u64(buf + ATTR_OFF_FILE_ID);
    out->folder_id = (uint64_t)a_get_u64(buf + ATTR_OFF_FOLDER_ID);
    out->subject.a = a_get_u32(buf + ATTR_OFF_SUBJECT + 0u);
    out->subject.b = a_get_u32(buf + ATTR_OFF_SUBJECT + 4u);
    out->subject.kind = a_get_u32(buf + ATTR_OFF_SUBJECT + 8u);
    out->in_program_folder = a_get_u32(buf + ATTR_OFF_IN_PROG);
    out->program_file = a_get_u32(buf + ATTR_OFF_PROG_FILE);
    out->size_bytes = a_get_u64(buf + ATTR_OFF_SIZE);
    out->alloc_bytes = a_get_u64(buf + ATTR_OFF_ALLOC);
    out->reserved_bytes = a_get_u64(buf + ATTR_OFF_RESERVED);
    out->compression = a_get_u32(buf + ATTR_OFF_COMPRESS);
    out->encryption = a_get_u32(buf + ATTR_OFF_ENCRYPT);
    out->dedup = a_get_u32(buf + ATTR_OFF_DEDUP);
    out->reserved1 = 0u;
    out->created_ns = (int64_t)a_get_u64(buf + ATTR_OFF_CREATED);
    out->modified_ns = (int64_t)a_get_u64(buf + ATTR_OFF_MODIFIED);
    out->accessed_ns = (int64_t)a_get_u64(buf + ATTR_OFF_ACCESSED);
    out->ntfs_attrs = a_get_u32(buf + ATTR_OFF_NTFS);
    out->crc32c = a_get_u32(buf + ATTR_OFF_CRC);
    out->extent_count = a_get_u32(buf + ATTR_OFF_EXTENT);
    out->link_count = a_get_u32(buf + ATTR_OFF_LINK);
    return STFS_OK;
}

stfs_status_t stfs_meta_attrs_area_init(uint8_t *buf, uint32_t cap, uint32_t *out_slots)
{
    uint32_t i;
    if (buf == NULL || (cap % STFS_META_ATTR_REC_BYTES) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < cap; i++) {
        buf[i] = 0u;
    }
    if (out_slots != NULL) {
        *out_slots = cap / STFS_META_ATTR_REC_BYTES;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_attrs_area_alloc(const uint8_t *buf, uint32_t cap,
                                        uint32_t *out_slot)
{
    uint32_t slot;
    if (buf == NULL || out_slot == NULL || (cap % STFS_META_ATTR_REC_BYTES) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    for (slot = 0u; slot < cap / STFS_META_ATTR_REC_BYTES; slot++) {
        if (a_get_u32(buf + slot * STFS_META_ATTR_REC_BYTES) == 0u) {
            *out_slot = slot;
            return STFS_OK;
        }
    }
    return STFS_ERR_NO_SPACE;
}

stfs_status_t stfs_meta_attrs_area_put(uint8_t *buf, uint32_t cap, uint32_t slot,
                                      const stfs_file_attrs_t *a)
{
    uint32_t off;
    if (buf == NULL || a == NULL || (cap % STFS_META_ATTR_REC_BYTES) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    off = slot * STFS_META_ATTR_REC_BYTES;
    if (off + STFS_META_ATTR_REC_BYTES > cap) {
        return STFS_ERR_INVALID_ARG;     /* 越界 ⇒ 拒，不写半成品 */
    }
    if (stfs_meta_attr_encode(buf + off, STFS_META_ATTR_REC_BYTES, a) == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_attrs_area_get(const uint8_t *buf, uint32_t cap, uint32_t slot,
                                      stfs_file_attrs_t *out)
{
    uint32_t off;
    if (buf == NULL || out == NULL || (cap % STFS_META_ATTR_REC_BYTES) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    off = slot * STFS_META_ATTR_REC_BYTES;
    if (off + STFS_META_ATTR_REC_BYTES > cap) {
        return STFS_ERR_INVALID_ARG;
    }
    if (a_get_u32(buf + off) == 0u) {
        return STFS_ERR_NOT_FOUND;       /* 空槽 */
    }
    return stfs_meta_attr_decode(buf + off, STFS_META_ATTR_REC_BYTES, out);
}

/* ==========================================================================
 * 5. 属性面的能力闸门（2026-12-14，I3 语义缺陷修复）
 *
 * 映射表只有一处（这张表就是判据，用例逐位钉住）：
 *   `ATTR_PATCH_COMPRESSION` ⇒ `STFS_CAP_COMPRESSION`（bit 2）
 *   `ATTR_PATCH_ENCRYPTION`  ⇒ `STFS_CAP_ENCRYPTION` （bit 3）
 * 其余补丁位（SIZE_BYTES / CREATED_NS / MODIFIED_NS / ACCESSED_NS / NTFS_ATTRS / CLASS）
 * 不是能力位：只改本体属性、不需要任何引擎 ⇒ 返回 0。
 * ========================================================================== */
uint64_t stfs_meta_attr_patch_requires_caps(uint64_t mask)
{
    uint64_t need = 0u;

    if ((mask & (uint64_t)STFS_ATTR_PATCH_COMPRESSION) != 0u) {
        need |= (uint64_t)STFS_CAP_COMPRESSION;
    }
    if ((mask & (uint64_t)STFS_ATTR_PATCH_ENCRYPTION) != 0u) {
        need |= (uint64_t)STFS_CAP_ENCRYPTION;
    }
    return need;
}

uint64_t stfs_meta_attr_patch_missing_caps(uint64_t mask, uint64_t caps)
{
    return stfs_meta_attr_patch_requires_caps(mask) & ~caps;
}

/* ==========================================================================
 * 2026-12-21 属性并集 v2（docs/ATTR-UNION-DESIGN-2026-12-21.md）
 *   线格式 256 B：u32 struct_size=256（旧代码按 152 校验 → 明确拒绝，不误读）+ v1 字段同偏移（4..151）
 *   + 尾字段（152 起）。纯函数、零分配、逐字节小端。
 * ========================================================================== */
#define A2_OFF_VER       152u
#define A2_OFF_FLAGS     156u
#define A2_OFF_MODE      160u
#define A2_OFF_UID       164u
#define A2_OFF_GID       168u
#define A2_OFF_SPECIAL   172u
#define A2_OFF_SD_CLU    176u
#define A2_OFF_SD_BYTES  184u
#define A2_OFF_SD_CRC    188u
#define A2_OFF_XA_CLU    192u
#define A2_OFF_XA_BYTES  200u
#define A2_OFF_XA_CRC    204u
#define A2_OFF_SEC_FLAGS 208u
#define A2_OFF_RES0      212u
#define A2_OFF_RES       216u

static uint32_t a2_put_v1(uint8_t *tmp, const stfs_file_attrs_t *v1)
{
    stfs_file_attrs_t c = *v1;

    c.struct_size = STFS_META_ATTR_REC_BYTES;
    return stfs_meta_attr_encode(tmp, STFS_META_ATTR_REC_BYTES, &c);
}

static stfs_status_t a2_decode_v1(const uint8_t *buf, stfs_file_attrs_t *out)
{
    uint8_t tmp[STFS_META_ATTR_REC_BYTES];
    uint32_t i;

    for (i = 0u; i < STFS_META_ATTR_REC_BYTES; i++) { tmp[i] = buf[i]; }
    tmp[0] = (uint8_t)(STFS_META_ATTR_REC_BYTES & 0xffu);
    tmp[1] = (uint8_t)((STFS_META_ATTR_REC_BYTES >> 8) & 0xffu);
    tmp[2] = 0u;
    tmp[3] = 0u;
    return stfs_meta_attr_decode(tmp, STFS_META_ATTR_REC_BYTES, out);
}

static uint32_t a2_dirbit(const stfs_file_attrs_t *v1)
{
    return (v1->class_ == STFS_META_ATTR_CLASS_DIR) ? STFS_META_WIN_ATTR_DIRECTORY : 0u;
}

stfs_status_t stfs_meta_attr_v2_sync_to_win(stfs_meta_attr_v2_t *a)
{
    uint32_t derived, keep, v;

    if (a == NULL || a->attr_ver != STFS_META_ATTR_V2_VERSION) { return STFS_ERR_INVALID_ARG; }
    derived = ((a->posix_mode & 0222u) == 0u) ? STFS_META_WIN_ATTR_READONLY : 0u;
    derived |= (a->special_bits & STFS_META_ATTR_SPECIAL_MASK);
    derived |= a2_dirbit(&a->v1);
    keep = a->v1.ntfs_attrs & ~(STFS_META_WIN_ATTR_READONLY | STFS_META_WIN_ATTR_NORMAL |
                               STFS_META_WIN_ATTR_DIRECTORY | STFS_META_ATTR_SPECIAL_MASK);
    v = keep | derived;
    if (v == 0u) { v |= STFS_META_WIN_ATTR_NORMAL; }   /* 仅无任何属性时合成 NORMAL（目录只有 DIRECTORY 时不带 NORMAL） */
    a->v1.ntfs_attrs = v;
    return STFS_OK;
}

stfs_status_t stfs_meta_attr_v2_from_v1(const stfs_file_attrs_t *v1, stfs_meta_attr_v2_t *out)
{
    uint32_t i;

    if (v1 == NULL || out == NULL || v1->struct_size != STFS_META_ATTR_REC_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < (uint32_t)sizeof(*out); i++) { ((uint8_t *)out)[i] = 0u; }
    out->v1 = *v1;
    out->v1.struct_size = STFS_META_ATTR_REC_BYTES;
    out->attr_ver = STFS_META_ATTR_V2_VERSION;
    out->posix_mode = (v1->class_ == STFS_META_ATTR_CLASS_DIR) ? 0755u : 0644u;
    if ((v1->ntfs_attrs & STFS_META_WIN_ATTR_READONLY) != 0u) { out->posix_mode &= ~0222u; }
    out->special_bits = v1->ntfs_attrs & STFS_META_ATTR_SPECIAL_MASK;
    return stfs_meta_attr_v2_sync_to_win(out);
}

/* 2026-12-21 ②：创建模板纯函数 —— mode = (is_dir ? 0777 : 0666) & ~umask、
 * uid/gid = 创建者、special_bits = 请求位（文件另并 ARCHIVE）、sec_flags = 父继承位。 */
stfs_status_t stfs_meta_attr_v2_create_defaults(stfs_meta_attr_v2_t *out, const stfs_file_attrs_t *v1,
                                                uint32_t is_dir, uint32_t umask, uint32_t uid,
                                                uint32_t gid, uint32_t special_bits,
                                                uint32_t parent_sec_flags)
{
    stfs_status_t rc;
    uint32_t mode, sp;

    if (out == NULL || v1 == NULL || (umask & ~0777u) != 0u ||
        (special_bits & ~STFS_META_ATTR_SPECIAL_MASK) != 0u ||
        (parent_sec_flags & ~STFS_META_ATTR_SEC_MASK) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_attr_v2_from_v1(v1, out);
    if (rc != STFS_OK) { return rc; }
    if (is_dir != 0u) {
        mode = 0777u & ~umask;
        sp = special_bits;
    } else {
        mode = 0666u & ~umask;
        sp = special_bits | STFS_META_WIN_ATTR_ARCHIVE;
    }
    rc = stfs_meta_attr_v2_set_mode(out, mode);
    if (rc == STFS_OK) { rc = stfs_meta_attr_v2_set_owner(out, uid, gid); }
    if (rc == STFS_OK) { rc = stfs_meta_attr_v2_set_special(out, sp); }
    if (rc == STFS_OK) {
        out->sec_flags = parent_sec_flags & STFS_META_ATTR_SEC_MASK;
        rc = stfs_meta_attr_v2_validate(out);
    }
    return rc;
}
uint32_t stfs_meta_attr_v2_encode(uint8_t *buf, uint32_t buf_len, const stfs_meta_attr_v2_t *a)
{
    uint8_t tmp[STFS_META_ATTR_REC_BYTES];
    uint32_t i;

    if (buf == NULL || a == NULL || buf_len < STFS_META_ATTR_REC_V2_BYTES) { return 0u; }
    if (a->attr_ver != STFS_META_ATTR_V2_VERSION || a->v1.struct_size != STFS_META_ATTR_REC_BYTES) {
        return 0u;
    }
    if (a2_put_v1(tmp, &a->v1) != STFS_META_ATTR_REC_BYTES) { return 0u; }
    for (i = 0u; i < STFS_META_ATTR_REC_V2_BYTES; i++) { buf[i] = 0u; }
    a_put_u32(buf, STFS_META_ATTR_REC_V2_BYTES);
    for (i = 4u; i < STFS_META_ATTR_REC_BYTES; i++) { buf[i] = tmp[i]; }
    a_put_u32(buf + A2_OFF_VER, a->attr_ver);
    a_put_u32(buf + A2_OFF_FLAGS, a->attr_flags);
    a_put_u32(buf + A2_OFF_MODE, a->posix_mode);
    a_put_u32(buf + A2_OFF_UID, a->uid);
    a_put_u32(buf + A2_OFF_GID, a->gid);
    a_put_u32(buf + A2_OFF_SPECIAL, a->special_bits);
    a_put_u64(buf + A2_OFF_SD_CLU, a->sd_cluster);
    a_put_u32(buf + A2_OFF_SD_BYTES, a->sd_bytes);
    a_put_u32(buf + A2_OFF_SD_CRC, a->sd_crc32c);
    a_put_u64(buf + A2_OFF_XA_CLU, a->xattr_cluster);
    a_put_u32(buf + A2_OFF_XA_BYTES, a->xattr_bytes);
    a_put_u32(buf + A2_OFF_XA_CRC, a->xattr_crc32c);
    a_put_u32(buf + A2_OFF_SEC_FLAGS, a->sec_flags);
    a_put_u32(buf + A2_OFF_RES0, a->reserved0);
    for (i = 0u; i < 40u; i++) { buf[A2_OFF_RES + i] = a->reserved[i]; }
    return STFS_META_ATTR_REC_V2_BYTES;
}

stfs_status_t stfs_meta_attr_v2_decode(const uint8_t *buf, uint32_t buf_len,
                                       stfs_meta_attr_v2_t *out)
{
    uint32_t i;
    stfs_status_t rc;

    if (buf == NULL || out == NULL || buf_len < STFS_META_ATTR_REC_V2_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    if (a_get_u32(buf) != STFS_META_ATTR_REC_V2_BYTES) { return STFS_ERR_INVALID_ARG; }
    for (i = 0u; i < (uint32_t)sizeof(*out); i++) { ((uint8_t *)out)[i] = 0u; }
    rc = a2_decode_v1(buf, &out->v1);
    if (rc != STFS_OK) { return rc; }
    out->attr_ver = a_get_u32(buf + A2_OFF_VER);
    if (out->attr_ver != STFS_META_ATTR_V2_VERSION) { return STFS_ERR_INVALID_ARG; }
    out->attr_flags = a_get_u32(buf + A2_OFF_FLAGS);
    out->posix_mode = a_get_u32(buf + A2_OFF_MODE);
    out->uid = a_get_u32(buf + A2_OFF_UID);
    out->gid = a_get_u32(buf + A2_OFF_GID);
    out->special_bits = a_get_u32(buf + A2_OFF_SPECIAL);
    out->sd_cluster = a_get_u64(buf + A2_OFF_SD_CLU);
    out->sd_bytes = a_get_u32(buf + A2_OFF_SD_BYTES);
    out->sd_crc32c = a_get_u32(buf + A2_OFF_SD_CRC);
    out->xattr_cluster = a_get_u64(buf + A2_OFF_XA_CLU);
    out->xattr_bytes = a_get_u32(buf + A2_OFF_XA_BYTES);
    out->xattr_crc32c = a_get_u32(buf + A2_OFF_XA_CRC);
    out->sec_flags = a_get_u32(buf + A2_OFF_SEC_FLAGS);
    out->reserved0 = a_get_u32(buf + A2_OFF_RES0);
    for (i = 0u; i < 40u; i++) { out->reserved[i] = buf[A2_OFF_RES + i]; }
    return STFS_OK;
}

stfs_status_t stfs_meta_attr_v2_set_ntfs(stfs_meta_attr_v2_t *a, uint32_t ntfs_attrs)
{
    uint32_t dirbit, stored;

    if (a == NULL || a->attr_ver != STFS_META_ATTR_V2_VERSION) { return STFS_ERR_INVALID_ARG; }
    if ((ntfs_attrs & STFS_META_ATTR_UNSUPPORTED_MASK) != 0u) {
        return STFS_ERR_NOT_SUPPORTED;   /* REPARSE/COMPRESSED/ENCRYPTED：无底层特性，拒写不假装 */
    }
    dirbit = a2_dirbit(&a->v1);
    if ((ntfs_attrs & STFS_META_WIN_ATTR_DIRECTORY) != dirbit) {
        return STFS_ERR_INVALID_ARG;     /* DIRECTORY 由对象类型导出，不可改 */
    }
    /* 2026-12-21（sparse e2e 定位 -20）：SPARSE 是 NTFS 只能经 FSCTL_SET_SPARSE 改的属性；
     *  驱动该 FSCTL 走 file_set_attr(NTFS_ATTRS)。旧 v2 路径拒绝改 SPARSE ⇒ 驱动恒 -20(87)。
     *  现在允许 NTFS_ATTRS 补丁设置/清除；调用方（FileBasicInformation 文件路径）仍由驱动
     *  屏蔽 SPARSE，仅 FSCTL_SET_SPARSE 能改。 */

    if ((ntfs_attrs & STFS_META_WIN_ATTR_READONLY) != 0u) {
        a->posix_mode &= ~0222u;         /* Win 置 READONLY ⇒ 清全部写位 */
    } else {
        a->posix_mode |= 0200u;          /* Win 清 READONLY ⇒ 只恢复属主写（组/其它写 Win 不表达） */
    }
    a->special_bits = ntfs_attrs & STFS_META_ATTR_SPECIAL_MASK;
    stored = ntfs_attrs & ~(STFS_META_WIN_ATTR_NORMAL | STFS_META_WIN_ATTR_DIRECTORY);
    stored |= dirbit;
    a->v1.ntfs_attrs = stored;
    return stfs_meta_attr_v2_sync_to_win(a);
}

stfs_status_t stfs_meta_attr_v2_set_mode(stfs_meta_attr_v2_t *a, uint32_t mode)
{
    if (a == NULL || a->attr_ver != STFS_META_ATTR_V2_VERSION) { return STFS_ERR_INVALID_ARG; }
    if ((mode & ~07777u) != 0u) { return STFS_ERR_INVALID_ARG; }
    a->posix_mode = mode;
    return stfs_meta_attr_v2_sync_to_win(a);
}

stfs_status_t stfs_meta_attr_v2_set_owner(stfs_meta_attr_v2_t *a, uint32_t uid, uint32_t gid)
{
    if (a == NULL || a->attr_ver != STFS_META_ATTR_V2_VERSION) { return STFS_ERR_INVALID_ARG; }
    a->uid = uid;
    a->gid = gid;
    return STFS_OK;
}

stfs_status_t stfs_meta_attr_v2_set_special(stfs_meta_attr_v2_t *a, uint32_t special_bits)
{
    if (a == NULL || a->attr_ver != STFS_META_ATTR_V2_VERSION) { return STFS_ERR_INVALID_ARG; }
    if ((special_bits & ~STFS_META_ATTR_SPECIAL_MASK) != 0u) { return STFS_ERR_INVALID_ARG; }
    a->special_bits = special_bits;
    return stfs_meta_attr_v2_sync_to_win(a);
}

void stfs_meta_attr_v2_blob_get_ref(const stfs_meta_attr_v2_t *a, uint32_t which,
                                    stfs_cluster_t *out_cluster, uint32_t *out_bytes,
                                    uint32_t *out_crc)
{
    stfs_cluster_t c = 0u;
    uint32_t b = 0u, cr = 0u;

    if (a != NULL) {
        if (which == STFS_META_ATTR_BLOB_SD) {
            c = a->sd_cluster; b = a->sd_bytes; cr = a->sd_crc32c;
        } else if (which == STFS_META_ATTR_BLOB_XATTR) {
            c = a->xattr_cluster; b = a->xattr_bytes; cr = a->xattr_crc32c;
        }
    }
    if (out_cluster != NULL) { *out_cluster = c; }
    if (out_bytes != NULL) { *out_bytes = b; }
    if (out_crc != NULL) { *out_crc = cr; }
}

stfs_status_t stfs_meta_attr_v2_blob_put_ref(stfs_meta_attr_v2_t *a, uint32_t which,
                                             stfs_cluster_t cluster, uint32_t bytes,
                                             uint32_t crc)
{
    if (a == NULL || a->attr_ver != STFS_META_ATTR_V2_VERSION) { return STFS_ERR_INVALID_ARG; }
    if (which != STFS_META_ATTR_BLOB_SD && which != STFS_META_ATTR_BLOB_XATTR) {
        return STFS_ERR_INVALID_ARG;
    }
    if (cluster == 0u) {
        bytes = 0u;
        crc = 0u;                         /* 空引用必须三元组全零（validate 核对） */
    } else if (bytes == 0u || bytes > STFS_META_ATTR_BLOB_MAX_BYTES) {
        return STFS_ERR_INVALID_ARG;      /* 长度越界 ⇒ 拒绝，不写半条引用 */
    }
    if (which == STFS_META_ATTR_BLOB_SD) {
        a->sd_cluster = cluster; a->sd_bytes = bytes; a->sd_crc32c = crc;
        if (cluster != 0u) { a->attr_flags |= STFS_META_ATTR_FLAG_HAS_SD; }
        else { a->attr_flags &= ~STFS_META_ATTR_FLAG_HAS_SD; }
    } else {
        a->xattr_cluster = cluster; a->xattr_bytes = bytes; a->xattr_crc32c = crc;
        if (cluster != 0u) { a->attr_flags |= STFS_META_ATTR_FLAG_HAS_XATTR; }
        else { a->attr_flags &= ~STFS_META_ATTR_FLAG_HAS_XATTR; }
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_attr_v2_validate(const stfs_meta_attr_v2_t *a)
{
    uint32_t dirbit, want_ro, want_special;

    if (a == NULL || a->attr_ver != STFS_META_ATTR_V2_VERSION) { return STFS_ERR_INVALID_ARG; }
    if ((a->attr_flags & ~STFS_META_ATTR_FLAG_MASK) != 0u) { return STFS_ERR_CORRUPT; }
    if ((a->sec_flags & ~STFS_META_ATTR_SEC_MASK) != 0u) { return STFS_ERR_CORRUPT; }
    if ((a->posix_mode & ~07777u) != 0u) { return STFS_ERR_CORRUPT; }
    if (a->v1.struct_size != STFS_META_ATTR_REC_BYTES) { return STFS_ERR_CORRUPT; }
    if ((a->v1.ntfs_attrs & STFS_META_ATTR_UNSUPPORTED_MASK) != 0u) { return STFS_ERR_CORRUPT; }
    dirbit = a2_dirbit(&a->v1);
    if ((a->v1.ntfs_attrs & STFS_META_WIN_ATTR_DIRECTORY) != dirbit) { return STFS_ERR_CORRUPT; }
    want_ro = ((a->posix_mode & 0222u) == 0u) ? STFS_META_WIN_ATTR_READONLY : 0u;
    if ((a->v1.ntfs_attrs & STFS_META_WIN_ATTR_READONLY) != want_ro) { return STFS_ERR_CORRUPT; }
    want_special = a->special_bits & STFS_META_ATTR_SPECIAL_MASK;
    if ((a->v1.ntfs_attrs & STFS_META_ATTR_SPECIAL_MASK) != want_special) {
        return STFS_ERR_CORRUPT;
    }
    if (a->sd_cluster == 0u && (a->sd_bytes != 0u || a->sd_crc32c != 0u)) {
        return STFS_ERR_CORRUPT;
    }
    if (a->sd_cluster != 0u &&
        (a->sd_bytes == 0u || a->sd_bytes > STFS_META_ATTR_BLOB_MAX_BYTES)) {
        return STFS_ERR_CORRUPT;
    }
    if (((a->attr_flags & STFS_META_ATTR_FLAG_HAS_SD) != 0u) != (a->sd_cluster != 0u)) {
        return STFS_ERR_CORRUPT;          /* 存在位与引用必须同真同假 */
    }
    if (a->xattr_cluster == 0u && (a->xattr_bytes != 0u || a->xattr_crc32c != 0u)) {
        return STFS_ERR_CORRUPT;
    }
    if (a->xattr_cluster != 0u &&
        (a->xattr_bytes == 0u || a->xattr_bytes > STFS_META_ATTR_BLOB_MAX_BYTES)) {
        return STFS_ERR_CORRUPT;
    }
    if (((a->attr_flags & STFS_META_ATTR_FLAG_HAS_XATTR) != 0u) != (a->xattr_cluster != 0u)) {
        return STFS_ERR_CORRUPT;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 2026-12-21：按步长属性槽（目录 v1=152 / v2=256）——v1/v2 混读安全：
 *   · 旧代码对 v2 目录头按 version!=1 拒绝；v2 记录头 struct_size=256 也拒绝（双保险）。
 * ========================================================================== */
uint32_t stfs_meta_attr_stride_for_version(uint32_t dir_version)
{
    if (dir_version == 1u) { return STFS_META_ATTR_REC_BYTES; }
    if (dir_version == STFS_META_DIR_VERSION_V2) { return STFS_META_ATTR_REC_V2_BYTES; }
    return 0u;
}

stfs_status_t stfs_meta_attrs_area_alloc_s(const uint8_t *buf, uint32_t cap, uint32_t stride,
                                           uint32_t *out_slot)
{
    uint32_t slot;

    if (buf == NULL || out_slot == NULL ||
        (stride != STFS_META_ATTR_REC_BYTES && stride != STFS_META_ATTR_REC_V2_BYTES) ||
        (cap % stride) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    for (slot = 0u; slot < cap / stride; slot++) {
        if (a_get_u32(buf + slot * stride) == 0u) {
            *out_slot = slot;
            return STFS_OK;
        }
    }
    return STFS_ERR_NO_SPACE;
}

stfs_status_t stfs_meta_attrs_area_get_v2(const uint8_t *buf, uint32_t cap, uint32_t stride,
                                          uint32_t slot, stfs_file_attrs_t *out_v1,
                                          stfs_meta_attr_v2_t *out_v2)
{
    const uint8_t *rec;
    uint32_t head, off;
    stfs_status_t rc;

    if (buf == NULL || (out_v1 == NULL && out_v2 == NULL) ||
        (stride != STFS_META_ATTR_REC_BYTES && stride != STFS_META_ATTR_REC_V2_BYTES) ||
        (cap % stride) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    off = slot * stride;
    if (off + stride > cap) { return STFS_ERR_INVALID_ARG; }
    rec = buf + off;
    head = a_get_u32(rec);
    if (head == 0u) { return STFS_ERR_NOT_FOUND; }
    if (head == STFS_META_ATTR_REC_BYTES) {
        stfs_file_attrs_t v1;
        stfs_meta_attr_v2_t v2;

        rc = stfs_meta_attr_decode(rec, STFS_META_ATTR_REC_BYTES, &v1);
        if (rc != STFS_OK) { return rc; }
        if (out_v1 != NULL) { *out_v1 = v1; }
        if (out_v2 != NULL) {
            rc = stfs_meta_attr_v2_from_v1(&v1, &v2);
            if (rc != STFS_OK) { return rc; }
            *out_v2 = v2;
        }
        return STFS_OK;
    }
    if (head == STFS_META_ATTR_REC_V2_BYTES) {
        stfs_meta_attr_v2_t v2;

        if (off + STFS_META_ATTR_REC_V2_BYTES > cap) {
            return STFS_ERR_INVALID_ARG;   /* v2 记录落在 v1 步长尾部之外 ⇒ 不越界读 */
        }
        rc = stfs_meta_attr_v2_decode(rec, STFS_META_ATTR_REC_V2_BYTES, &v2);
        if (rc != STFS_OK) { return rc; }
        rc = stfs_meta_attr_v2_validate(&v2);
        if (rc != STFS_OK) { return rc; }
        if (out_v2 != NULL) { *out_v2 = v2; }
        if (out_v1 != NULL) { *out_v1 = v2.v1; }
        return STFS_OK;
    }
    return STFS_ERR_INVALID_ARG;
}

stfs_status_t stfs_meta_attrs_area_put_v2(uint8_t *buf, uint32_t cap, uint32_t stride,
                                          uint32_t slot, const stfs_meta_attr_v2_t *a)
{
    uint32_t off;
    stfs_status_t rc;

    if (buf == NULL || a == NULL || stride != STFS_META_ATTR_REC_V2_BYTES ||
        (cap % stride) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }

    rc = stfs_meta_attr_v2_validate(a);
    if (rc != STFS_OK) { return rc; }
    off = slot * stride;
    if (off + stride > cap) { return STFS_ERR_INVALID_ARG; }
    if (stfs_meta_attr_v2_encode(buf + off, STFS_META_ATTR_REC_V2_BYTES, a) != STFS_META_ATTR_REC_V2_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}

/* 2026-12-21：v1/v2 通用槽面（存量 dir/file 调用点迁移用）。 */
stfs_status_t stfs_meta_attrs_area_alloc_any(const uint8_t *buf, uint32_t cap, uint32_t stride,
                                            uint32_t *out_slot)
{
    return stfs_meta_attrs_area_alloc_s(buf, cap, stride, out_slot);
}

stfs_status_t stfs_meta_attrs_area_get_any(const uint8_t *buf, uint32_t cap, uint32_t stride,
                                          uint32_t slot, stfs_file_attrs_t *out)
{
    return stfs_meta_attrs_area_get_v2(buf, cap, stride, slot, out, NULL);
}

stfs_status_t stfs_meta_attrs_area_put_v1_any(uint8_t *buf, uint32_t cap, uint32_t stride,
                                             uint32_t slot, const stfs_file_attrs_t *a)
{
    stfs_meta_attr_v2_t v2;
    stfs_status_t rc;
    uint32_t off;

    if (buf == NULL || a == NULL || a->struct_size != STFS_META_ATTR_REC_BYTES ||
        (stride != STFS_META_ATTR_REC_BYTES && stride != STFS_META_ATTR_REC_V2_BYTES) ||
        (cap % stride) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (stride == STFS_META_ATTR_REC_BYTES) {
        return stfs_meta_attrs_area_put(buf, cap, slot, a);
    }
    off = slot * stride;
    if (off + stride > cap) { return STFS_ERR_INVALID_ARG; }
    if (a_get_u32(buf + off) == 0u) {
        rc = stfs_meta_attr_v2_from_v1(a, &v2);
        if (rc != STFS_OK) { return rc; }
    } else {
        rc = stfs_meta_attrs_area_get_v2(buf, cap, stride, slot, NULL, &v2);
        if (rc != STFS_OK) { return rc; }
        rc = stfs_meta_attr_v2_set_ntfs(&v2, a->ntfs_attrs);
        if (rc != STFS_OK) { return rc; }
        {
            uint32_t keep_attrs = v2.v1.ntfs_attrs;
            uint32_t keep_struct = v2.v1.struct_size;

            v2.v1 = *a;
            v2.v1.struct_size = keep_struct;
            v2.v1.ntfs_attrs = keep_attrs;
        }
        rc = stfs_meta_attr_v2_validate(&v2);
        if (rc != STFS_OK) { return rc; }
    }
    rc = stfs_meta_attrs_area_put_v2(buf, cap, stride, slot, &v2);
    if (rc != STFS_OK) { return rc; }
    return STFS_OK;
}

void stfs_meta_attrs_area_clear_any(uint8_t *buf, uint32_t cap, uint32_t stride, uint32_t slot)
{
    uint32_t off, i;

    if (buf == NULL ||
        (stride != STFS_META_ATTR_REC_BYTES && stride != STFS_META_ATTR_REC_V2_BYTES) ||
        (cap % stride) != 0u) {
        return;
    }
    off = slot * stride;
    if (off + stride > cap) { return; }
    for (i = 0u; i < stride; i++) { buf[off + i] = 0u; }
}
