/*
 * chunk_index.c — v4 页级 chunk 索引编解码 / 随机读定位（freestanding：无 libc、无堆、无全局状态）
 * ============================================================================
 * 逐字节布局：
 *   [0..4)   'C' 'I' 'X' '4'
 *   [4]      version = 1
 *   [5]      page_shift = 12
 *   [6..8)   page_count u16 LE
 *   [8..12)  stored_bytes u32 LE
 *   [12..16) flags u32 LE（bit0 = 有压缩页；bit1 = 有 raw 页）
 *   [16..20) crc32c（覆盖 [0..16) + entries）
 *   [20..24) reserved = 0
 *   [24..)   entries：每页 {u16 off, u16 len_flags}；off 相对 chunk 数据起点；
 *            len = len_flags & 0x1FFF（1..4096），bit15 = raw。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_index_internal.h"

#define CI_MAGIC0 'C'
#define CI_MAGIC1 'I'
#define CI_MAGIC2 'X'
#define CI_MAGIC3 '4'
#define CI_VERSION 1u
#define CI_LEN_MASK 0x1FFFu
#define CI_RAW_BIT  0x8000u

static uint16_t ci_rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t ci_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void ci_wr16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void ci_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* CRC32C（Castagnoli），逐位实现；索引很小，不建表。 */
static uint32_t ci_crc32c_update(uint32_t crc, const uint8_t *p, uint32_t n)
{
    uint32_t i;
    uint32_t b;

    for (i = 0u; i < n; i++) {
        crc ^= (uint32_t)p[i];
        for (b = 0u; b < 8u; b++) {
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
        }
    }
    return crc;
}

static uint32_t ci_index_crc(const uint8_t *buf, uint32_t page_count)
{
    uint32_t crc = 0xFFFFFFFFu;
    crc = ci_crc32c_update(crc, buf, 16u);
    crc = ci_crc32c_update(crc, buf + STFS_CI_HEADER_BYTES,
                           page_count * STFS_CI_ENTRY_BYTES);
    return crc ^ 0xFFFFFFFFu;
}

uint32_t stfs_ci_encoded_bytes(uint32_t page_count)
{
    if (page_count < 1u || page_count > STFS_CI_MAX_PAGES) {
        return 0u;
    }
    return STFS_CI_HEADER_BYTES + page_count * STFS_CI_ENTRY_BYTES;
}

int32_t stfs_ci_encode(const stfs_ci_page_t *pages, uint32_t page_count,
                       uint8_t *buf, uint32_t cap, uint32_t *out_len)
{
    uint32_t i;
    uint32_t prev_end = 0u;
    uint32_t end = 0u;
    uint32_t flags = 0u;
    uint32_t need;

    if (out_len == NULL) {
        return STFS_CI_ERR_BAD_ARG;
    }
    *out_len = 0u;
    if (pages == NULL || buf == NULL || page_count < 1u || page_count > STFS_CI_MAX_PAGES) {
        return STFS_CI_ERR_BAD_ARG;
    }
    need = stfs_ci_encoded_bytes(page_count);
    if (cap < need) {
        return STFS_CI_ERR_BUFFER_SMALL;
    }
    for (i = 0u; i < page_count; i++) {
        uint32_t off = pages[i].off;
        uint32_t len = pages[i].length;
        if (len < 1u || len > STFS_CI_PAGE_BYTES || off < prev_end) {
            return STFS_CI_ERR_BAD_ARG;
        }
        if (off + len > STFS_CI_MAX_STORED_BYTES) {
            return STFS_CI_ERR_BAD_ARG;
        }
        if (pages[i].raw != 0u) {
            flags |= 2u;
        } else {
            flags |= 1u;
        }
        ci_wr16(buf + STFS_CI_HEADER_BYTES + i * STFS_CI_ENTRY_BYTES, off);
        ci_wr16(buf + STFS_CI_HEADER_BYTES + i * STFS_CI_ENTRY_BYTES + 2u,
                len | (pages[i].raw != 0u ? CI_RAW_BIT : 0u));
        prev_end = off + len;
        end = prev_end;
    }
    buf[0] = CI_MAGIC0;
    buf[1] = CI_MAGIC1;
    buf[2] = CI_MAGIC2;
    buf[3] = CI_MAGIC3;
    buf[4] = (uint8_t)CI_VERSION;
    buf[5] = (uint8_t)STFS_CI_PAGE_SHIFT;
    ci_wr16(buf + 6u, page_count);
    ci_wr32(buf + 8u, end);
    ci_wr32(buf + 12u, flags);
    ci_wr32(buf + 16u, 0u);
    ci_wr32(buf + 20u, 0u);
    ci_wr32(buf + 16u, ci_index_crc(buf, page_count));
    *out_len = need;
    return STFS_CI_OK;
}

int32_t stfs_ci_decode(const uint8_t *buf, uint32_t len, stfs_ci_view_t *view)
{
    uint32_t page_count;
    uint32_t stored_bytes;
    uint32_t flags;
    uint32_t need;
    uint32_t end = 0u;
    uint32_t i;
    uint32_t crc_stored;

    if (view == NULL) {
        return STFS_CI_ERR_BAD_ARG;
    }
    view->page_count = 0u;
    view->stored_bytes = 0u;
    view->flags = 0u;
    view->entries = NULL;
    if (buf == NULL || len < STFS_CI_HEADER_BYTES) {
        return STFS_CI_ERR_BAD_INDEX;
    }
    if (buf[0] != CI_MAGIC0 || buf[1] != CI_MAGIC1 || buf[2] != CI_MAGIC2 ||
        buf[3] != CI_MAGIC3 || buf[4] != (uint8_t)CI_VERSION ||
        buf[5] != (uint8_t)STFS_CI_PAGE_SHIFT) {
        return STFS_CI_ERR_BAD_INDEX;
    }
    page_count = ci_rd16(buf + 6u);
    stored_bytes = ci_rd32(buf + 8u);
    flags = ci_rd32(buf + 12u);
    crc_stored = ci_rd32(buf + 16u);
    (void)crc_stored;
    if (page_count < 1u || page_count > STFS_CI_MAX_PAGES ||
        stored_bytes < 1u || stored_bytes > STFS_CI_MAX_STORED_BYTES ||
        ci_rd32(buf + 20u) != 0u) {
        return STFS_CI_ERR_BAD_INDEX;
    }
    need = stfs_ci_encoded_bytes(page_count);
    if (len < need) {
        return STFS_CI_ERR_BAD_INDEX;
    }
#if STFS_CI_MUT_SKIP_CRC == 0
    if (ci_index_crc(buf, page_count) != crc_stored) {
        return STFS_CI_ERR_BAD_INDEX;
    }
#endif
    for (i = 0u; i < page_count; i++) {
        uint32_t off = ci_rd16(buf + STFS_CI_HEADER_BYTES + i * STFS_CI_ENTRY_BYTES);
        uint32_t lf = ci_rd16(buf + STFS_CI_HEADER_BYTES + i * STFS_CI_ENTRY_BYTES + 2u);
        uint32_t l = lf & CI_LEN_MASK;
        if (off < end || l < 1u || l > STFS_CI_PAGE_BYTES ||
            off + l > stored_bytes || (lf & 0x6000u) != 0u) {
            return STFS_CI_ERR_BAD_INDEX;
        }
        end = off + l;
    }
    if (end != stored_bytes) {
        return STFS_CI_ERR_BAD_INDEX;
    }
    view->page_count = page_count;
    view->stored_bytes = stored_bytes;
    view->flags = flags;
    view->entries = buf + STFS_CI_HEADER_BYTES;
    return STFS_CI_OK;
}

int32_t stfs_ci_page(const stfs_ci_view_t *view, uint32_t page_index,
                     uint32_t *off, uint32_t *len, uint32_t *raw)
{
    const uint8_t *e;
    uint32_t lf;

    if (view == NULL || view->entries == NULL || page_index >= view->page_count ||
        off == NULL || len == NULL || raw == NULL) {
        return STFS_CI_ERR_BAD_ARG;
    }
    e = view->entries + page_index * STFS_CI_ENTRY_BYTES;
    *off = ci_rd16(e);
    lf = ci_rd16(e + 2u);
    *len = lf & CI_LEN_MASK;
    *raw = (lf & CI_RAW_BIT) != 0u;
    return STFS_CI_OK;
}

int32_t stfs_ci_locate(const stfs_ci_view_t *view, const stfs_ci_chunk_t *chunk,
                       uint64_t logical_offset, uint32_t read_len,
                       uint32_t cluster_payload, stfs_ci_read_t *out)
{
    uint32_t first_page;
    uint32_t last_page;
    uint32_t p;
    uint32_t first_off = 0u;
    uint32_t end_byte = 0u;
    uint64_t total_logical;

    if (view == NULL || chunk == NULL || out == NULL || read_len == 0u ||
        cluster_payload == 0u || chunk->stored_clusters == 0u) {
        return STFS_CI_ERR_BAD_ARG;
    }
    total_logical = (uint64_t)view->page_count * (uint64_t)STFS_CI_PAGE_BYTES;
    if (logical_offset >= total_logical ||
        logical_offset + (uint64_t)read_len > total_logical) {
        return STFS_CI_ERR_OUT_OF_RANGE;
    }
    first_page = (uint32_t)(logical_offset >> STFS_CI_PAGE_SHIFT);
    last_page = (uint32_t)((logical_offset + (uint64_t)read_len - 1u) >> STFS_CI_PAGE_SHIFT);
    if (last_page >= view->page_count) {
        return STFS_CI_ERR_OUT_OF_RANGE;
    }
#if STFS_CI_MUT_WHOLE_CHUNK
    (void)first_page;
    (void)p;
    (void)first_off;
    (void)end_byte;
    out->first_cluster = chunk->first_cluster;
    out->cluster_count = chunk->stored_clusters;
    out->stored_off = 0u;
    out->stored_len = view->stored_bytes;
    out->page_first = 0u;
    out->page_count = view->page_count;
    return STFS_CI_OK;
#else
    for (p = first_page; p <= last_page; p++) {
        uint32_t off;
        uint32_t len;
        uint32_t raw;
        int32_t rc = stfs_ci_page(view, p, &off, &len, &raw);
        (void)raw;
        if (rc != STFS_CI_OK) {
            return rc;
        }
        if (p == first_page) {
            first_off = off;
        }
        end_byte = off + len;
    }
    {
        uint64_t abs_off = chunk->stored_base + (uint64_t)first_off;
        uint64_t abs_end = chunk->stored_base + (uint64_t)end_byte;
        uint64_t first_rel = abs_off / cluster_payload;
        uint64_t last_rel = (abs_end - 1u) / cluster_payload;
        if (last_rel >= (uint64_t)chunk->stored_clusters) {
            return STFS_CI_ERR_BAD_INDEX;
        }
        out->first_cluster = chunk->first_cluster + first_rel;
        out->cluster_count = (uint32_t)(last_rel - first_rel + 1u);
        out->stored_off = first_off;
        out->stored_len = end_byte - first_off;
        out->page_first = first_page;
        out->page_count = last_page - first_page + 1u;
    }
    return STFS_CI_OK;
#endif
}