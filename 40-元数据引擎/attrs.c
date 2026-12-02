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
