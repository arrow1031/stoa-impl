/*
 * chunk_read.c — v4 压缩卷解压读路径（freestanding：无 libc、无堆、无全局状态）
 * ============================================================================
 * 逐字节布局（CKI4 chunk table，见提案 §3.3）：
 *   [0..4)   'C' 'K' 'I' '4'
 *   [4]      version = 1
 *   [5]      page_shift = 12
 *   [6..8)   chunk_pages K (u16 LE, ∈ {1,2,4,8})
 *   [8]      entry_bytes = 4
 *   [9]      flags (bit0 有压缩页 / bit1 有 raw 页；仅提示，不参与判定)
 *   [10..12) reserved = 0
 *   [12..16) chunk_count u32 LE
 *   [16..24) data_first_cluster u64 LE
 *   [24..28) data_clusters u32 LE（= ceil(数据区存储字节/4088)）
 *   [28..32) crc32c（覆盖 [0..28) + descriptors + 全部 index blob，按字节顺序）
 *   [32..)   chunk descriptor × chunk_count（24 B/条）
 *   之后    每个 chunk 一个 CIX4 索引 blob（24 B 头 + 4 B/页），紧排
 *
 * 本切片把「索引缺失 / 布局不认识 / 数据损坏」分成三类返回，不合并成一个错误：
 *   缺失/魔数/CRC/链断/解压流坏 ⇒ CORRUPT（坏数据）
 *   认得是 v4 但本读方不支持（version>1 / page_shift≠12 / K∉{1,2,4,8} / entry_bytes≠4 /
 *     描述符 flags≠0）⇒ NOT_SUPPORTED（不猜、不降级、不当 raw 读）
 *   请求越界 ⇒ OUT_OF_RANGE；调用方存储字节不够 ⇒ SHORT
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_read_internal.h"

#include "lz4_block_internal.h"

#define CR_MAGIC0 'C'
#define CR_MAGIC1 'K'
#define CR_MAGIC2 'I'
#define CR_MAGIC3 '4'
#define CR_VERSION 1u
#define CR_PAGE_SHIFT 12u
#define CR_ENTRY_BYTES 4u

static uint16_t cr_rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t cr_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t cr_rd64(const uint8_t *p)
{
    return (uint64_t)cr_rd32(p) | ((uint64_t)cr_rd32(p + 4u) << 32);
}

static void cr_copy(uint8_t *dst, const uint8_t *src, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; i++) {
        dst[i] = src[i];
    }
}

/* CRC32C（Castagnoli），逐位实现；表不大，不建表（与 chunk_index.c 同口径）。 */
static uint32_t cr_crc32c_update(uint32_t crc, const uint8_t *p, uint32_t n)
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

/* 覆盖 [0..28) + descriptors + 全部 index blob（连续尾部），返回最终 CRC。 */
static uint32_t cr_table_crc(const uint8_t *buf, uint32_t len, uint32_t chunk_count)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t body = STFS_CR_TABLE_HEADER_BYTES + chunk_count * STFS_CR_DESC_BYTES;

    crc = cr_crc32c_update(crc, buf, 28u);
    crc = cr_crc32c_update(crc, buf + STFS_CR_TABLE_HEADER_BYTES,
                           body - STFS_CR_TABLE_HEADER_BYTES);
    crc = cr_crc32c_update(crc, buf + body, len - body);
    return crc ^ 0xFFFFFFFFu;
}

static uint32_t cr_page_logical(const stfs_cr_t *cr, uint32_t page)
{
    uint64_t start = (uint64_t)page * (uint64_t)STFS_CR_PAGE_BYTES;
    uint64_t left = cr->file_size - start;
    return (left >= (uint64_t)STFS_CR_PAGE_BYTES) ? STFS_CR_PAGE_BYTES : (uint32_t)left;
}

/* 本 chunk 的页数（最后一 chunk 可能是部分页）。 */
static uint32_t cr_blob_pages(uint32_t per, uint32_t chunk_count, uint32_t page_count,
                              uint32_t chunk)
{
    if (chunk + 1u < chunk_count) {
        return per;
    }
    return page_count - chunk * per;
}

static void cr_desc_at(const uint8_t *table, uint32_t chunk, stfs_cr_desc_t *d)
{
    const uint8_t *p = table + STFS_CR_TABLE_HEADER_BYTES + chunk * STFS_CR_DESC_BYTES;

    d->data_off = cr_rd64(p);
    d->stored_bytes = cr_rd32(p + 8u);
    d->index_off = cr_rd32(p + 12u);
    d->index_bytes = cr_rd32(p + 16u);
    d->flags = cr_rd32(p + 20u);
}

static int32_t cr_read_desc(const stfs_cr_t *cr, uint32_t chunk, stfs_cr_desc_t *d)
{
    if (cr == NULL || d == NULL) {
        return STFS_CR_ERR_BAD_ARG;
    }
    if (chunk >= cr->chunk_count) {
        return STFS_CR_ERR_OUT_OF_RANGE;
    }
    cr_desc_at(cr->table, chunk, d);
    return STFS_CR_OK;
}

int32_t stfs_cr_open(const uint8_t *table, uint32_t table_len, uint64_t file_size,
                     uint64_t data_bytes, stfs_cr_t *out)
{
    uint32_t page_count;
    uint32_t expect_chunks;
    uint32_t chunk_pages;
    uint32_t chunk_count;
    uint32_t data_clusters;
    uint32_t body;
    uint32_t index_end;
    uint64_t data_run;
    uint64_t data_cap;
    uint32_t i;

    if (out == NULL) {
        return STFS_CR_ERR_BAD_ARG;
    }
    out->table = NULL;
    out->table_len = 0u;
    out->chunk_pages = 0u;
    out->chunk_count = 0u;
    out->table_flags = 0u;
    out->data_clusters = 0u;
    out->data_first_cluster = 0u;
    out->file_size = 0u;
    out->page_count = 0u;
    out->raw_passthrough = 0u;

    if (file_size == 0u) {
        return STFS_CR_ERR_CORRUPT;
    }
    {
        uint64_t pages64 = (file_size + (uint64_t)STFS_CR_PAGE_BYTES - 1u) /
                           (uint64_t)STFS_CR_PAGE_BYTES;
        if (pages64 > 0x7FFFFFFFu) {
            return STFS_CR_ERR_OUT_OF_RANGE;
        }
        page_count = (uint32_t)pages64;
    }
#if STFS_CR_MUT_MISSING_AS_RAW
    /* 变异负对照：把「索引缺失」静默当成「整个文件都是 raw 页」，直接读原始字节。
     * 正确实现绝不能这样：没有 chunk table 就没有压缩事实，只能如实 CORRUPT。 */
    if (table == NULL || table_len < STFS_CR_TABLE_HEADER_BYTES ||
        table[0] != CR_MAGIC0 || table[1] != CR_MAGIC1 || table[2] != CR_MAGIC2 ||
        table[3] != CR_MAGIC3) {
        out->raw_passthrough = 1u;
        out->chunk_pages = 1u;
        out->chunk_count = page_count;
        out->file_size = file_size;
        out->page_count = page_count;
        return STFS_CR_OK;
    }
#endif

    if (table == NULL || table_len < STFS_CR_TABLE_HEADER_BYTES) {
        return STFS_CR_ERR_CORRUPT;   /* 索引缺失 ⇒ 如实拒绝，不返回原始数据 */
    }
    if (table[0] != CR_MAGIC0 || table[1] != CR_MAGIC1 || table[2] != CR_MAGIC2 ||
        table[3] != CR_MAGIC3) {
        return STFS_CR_ERR_CORRUPT;
    }
    if (table[4] != (uint8_t)CR_VERSION) {
        return STFS_CR_ERR_NOT_SUPPORTED;   /* 版本更高：认得是 v4 家族，但本读方不读 */
    }
    if (table[5] != (uint8_t)CR_PAGE_SHIFT) {
        return STFS_CR_ERR_NOT_SUPPORTED;   /* 页大小不是 4 KiB */
    }
    chunk_pages = cr_rd16(table + 6u);
    if (chunk_pages != 1u && chunk_pages != 2u && chunk_pages != 4u && chunk_pages != 8u) {
        return STFS_CR_ERR_NOT_SUPPORTED;
    }
    if (table[8] != (uint8_t)CR_ENTRY_BYTES) {
        return STFS_CR_ERR_NOT_SUPPORTED;
    }
    if (cr_rd16(table + 10u) != 0u) {
        return STFS_CR_ERR_CORRUPT;
    }
    chunk_count = cr_rd32(table + 12u);
    data_clusters = cr_rd32(table + 24u);
    if (chunk_count == 0u || data_clusters == 0u) {
        return STFS_CR_ERR_CORRUPT;
    }
    expect_chunks = (page_count + chunk_pages - 1u) / chunk_pages;
    if (chunk_count != expect_chunks) {
        return STFS_CR_ERR_CORRUPT;   /* 表的 chunk 数与文件大小对不上 */
    }
    data_cap = (uint64_t)data_clusters * (uint64_t)STFS_CR_CLUSTER_PAYLOAD;
    if (data_bytes != 0u &&
        (uint64_t)data_clusters != (data_bytes + (uint64_t)STFS_CR_CLUSTER_PAYLOAD - 1u) /
                                     (uint64_t)STFS_CR_CLUSTER_PAYLOAD) {
        return STFS_CR_ERR_CORRUPT;
    }
    body = STFS_CR_TABLE_HEADER_BYTES + chunk_count * STFS_CR_DESC_BYTES;
    if (table_len < body) {
        return STFS_CR_ERR_CORRUPT;
    }
    if (cr_table_crc(table, table_len, chunk_count) != cr_rd32(table + 28u)) {
        return STFS_CR_ERR_CORRUPT;
    }
    /* 描述符链：chunk 数据紧排、索引 blob 紧排、blob 长度与页数吻合。 */
    data_run = 0u;
    index_end = body;
    for (i = 0u; i < chunk_count; i++) {
        stfs_cr_desc_t d;
        uint32_t blob_pages;

        cr_desc_at(table, i, &d);
        blob_pages = cr_blob_pages(chunk_pages, chunk_count, page_count, i);
        if (d.flags != 0u) {
            return STFS_CR_ERR_NOT_SUPPORTED;   /* 未知 codec / CRC 口径 */
        }
        if (d.stored_bytes == 0u || d.data_off != data_run) {
            return STFS_CR_ERR_CORRUPT;
        }
        if (d.data_off + (uint64_t)d.stored_bytes > data_cap) {
            return STFS_CR_ERR_CORRUPT;
        }
        if (d.index_off != index_end) {
            return STFS_CR_ERR_CORRUPT;
        }
        if (d.index_bytes != STFS_CI_HEADER_BYTES + blob_pages * STFS_CI_ENTRY_BYTES) {
            return STFS_CR_ERR_CORRUPT;
        }
        if ((uint64_t)index_end + (uint64_t)d.index_bytes > (uint64_t)table_len) {
            return STFS_CR_ERR_CORRUPT;
        }
        data_run += (uint64_t)d.stored_bytes;
        index_end += d.index_bytes;
    }
    if (index_end != table_len) {
        return STFS_CR_ERR_CORRUPT;
    }
    if (data_bytes != 0u && data_run != data_bytes) {
        return STFS_CR_ERR_CORRUPT;
    }

    out->table = table;
    out->table_len = table_len;
    out->chunk_pages = chunk_pages;
    out->chunk_count = chunk_count;
    out->table_flags = (uint32_t)table[9];
    out->data_clusters = data_clusters;
    out->data_first_cluster = cr_rd64(table + 16u);
    out->file_size = file_size;
    out->page_count = page_count;
    out->raw_passthrough = 0u;
    return STFS_CR_OK;
}

int32_t stfs_cr_desc(const stfs_cr_t *cr, uint32_t chunk, stfs_cr_desc_t *out)
{
    if (cr == NULL || out == NULL || cr->table == NULL) {
        return STFS_CR_ERR_BAD_ARG;
    }
    if (cr->raw_passthrough != 0u) {
        return STFS_CR_ERR_NOT_SUPPORTED;
    }
    return cr_read_desc(cr, chunk, out);
}

/* 页 → 存储位置；mutation 只改这一处的 chunk 换算（K=4 布局是判据的前提）。 */
static int32_t cr_page_entry(const stfs_cr_t *cr, uint32_t page,
                             uint64_t *stored_off, uint32_t *stored_len, uint32_t *raw,
                             stfs_cr_desc_t *desc_out)
{
    uint32_t per;
    uint32_t chunk;
    uint32_t page_in;
    uint32_t off;
    uint32_t len;
    uint32_t is_raw;
    uint64_t abs_off;
    stfs_cr_desc_t d;
    stfs_ci_view_t view;
    int32_t rc;

    if (cr == NULL || stored_off == NULL || stored_len == NULL || raw == NULL) {
        return STFS_CR_ERR_BAD_ARG;
    }
    if (page >= cr->page_count) {
        return STFS_CR_ERR_OUT_OF_RANGE;
    }
    if (cr->raw_passthrough != 0u) {
        *stored_off = (uint64_t)page * (uint64_t)STFS_CR_PAGE_BYTES;
        *stored_len = cr_page_logical(cr, page);
        *raw = 1u;
        return STFS_CR_OK;
    }
#if STFS_CR_MUT_K_ONE
    per = 1u;
#else
    per = cr->chunk_pages;
#endif
    chunk = page / per;
    if (chunk >= cr->chunk_count) {
        return STFS_CR_ERR_CORRUPT;
    }
    rc = cr_read_desc(cr, chunk, &d);
    if (rc != STFS_CR_OK) {
        return rc;
    }
    if ((uint64_t)d.index_off + (uint64_t)d.index_bytes > (uint64_t)cr->table_len) {
        return STFS_CR_ERR_CORRUPT;
    }
    rc = stfs_ci_decode(cr->table + d.index_off, d.index_bytes, &view);
    if (rc != STFS_CI_OK) {
        return STFS_CR_ERR_CORRUPT;   /* 非法/损坏的页索引 ⇒ 坏数据 */
    }
    page_in = page % per;
    if (page_in >= view.page_count) {
        return STFS_CR_ERR_CORRUPT;
    }
    rc = stfs_ci_page(&view, page_in, &off, &len, &is_raw);
    if (rc != STFS_CI_OK) {
        return STFS_CR_ERR_CORRUPT;
    }
    abs_off = d.data_off + (uint64_t)off;
    if (abs_off + (uint64_t)len > d.data_off + (uint64_t)d.stored_bytes) {
        return STFS_CR_ERR_CORRUPT;   /* 越出本 chunk 存储区间 */
    }
    if (abs_off + (uint64_t)len > (uint64_t)cr->data_clusters *
        (uint64_t)STFS_CR_CLUSTER_PAYLOAD) {
        return STFS_CR_ERR_CORRUPT;
    }
    *stored_off = abs_off;
    *stored_len = len;
    *raw = is_raw;
    if (desc_out != NULL) {
        desc_out->data_off = d.data_off;
        desc_out->stored_bytes = d.stored_bytes;
        desc_out->index_off = d.index_off;
        desc_out->index_bytes = d.index_bytes;
        desc_out->flags = d.flags;
    }
    return STFS_CR_OK;
}

int32_t stfs_cr_page_stored(const stfs_cr_t *cr, uint32_t page,
                            uint64_t *stored_off, uint32_t *stored_len, uint32_t *raw)
{
    return cr_page_entry(cr, page, stored_off, stored_len, raw, NULL);
}

int32_t stfs_cr_page_clusters(const stfs_cr_t *cr, uint32_t page,
                              uint64_t *first_cluster, uint32_t *cluster_count)
{
    uint64_t off;
    uint32_t len;
    uint32_t raw;
    uint64_t first_rel;
    uint64_t last_rel;
    int32_t rc;

    if (first_cluster == NULL || cluster_count == NULL) {
        return STFS_CR_ERR_BAD_ARG;
    }
    rc = cr_page_entry(cr, page, &off, &len, &raw, NULL);
    if (rc != STFS_CR_OK) {
        return rc;
    }
    (void)raw;
    first_rel = off / (uint64_t)STFS_CR_CLUSTER_PAYLOAD;
    last_rel = (off + (uint64_t)len - 1u) / (uint64_t)STFS_CR_CLUSTER_PAYLOAD;
    if (last_rel >= (uint64_t)cr->data_clusters) {
        return STFS_CR_ERR_CORRUPT;
    }
    *first_cluster = cr->data_first_cluster + first_rel;
    *cluster_count = (uint32_t)(last_rel - first_rel + 1u);
    return STFS_CR_OK;
}

int32_t stfs_cr_page_decode(const stfs_cr_t *cr, const uint8_t *data, uint32_t data_len,
                            uint32_t page, uint8_t *dst, uint32_t dst_cap, uint32_t *out_len)
{
    uint64_t off;
    uint32_t len;
    uint32_t raw;
    uint32_t logical;
    uint32_t dec = 0u;
    int32_t rc;

    if (out_len == NULL) {
        return STFS_CR_ERR_BAD_ARG;
    }
    *out_len = 0u;
    if (cr == NULL || data == NULL || dst == NULL) {
        return STFS_CR_ERR_BAD_ARG;
    }
    if (page >= cr->page_count) {
        return STFS_CR_ERR_OUT_OF_RANGE;
    }
    logical = cr_page_logical(cr, page);
    if (dst_cap < logical) {
        return STFS_CR_ERR_BAD_ARG;
    }
    rc = cr_page_entry(cr, page, &off, &len, &raw, NULL);
    if (rc != STFS_CR_OK) {
        return rc;
    }
    if (off + (uint64_t)len > (uint64_t)data_len) {
        return STFS_CR_ERR_SHORT;   /* 调用方还没把这段存储字节读进来 */
    }
#if STFS_CR_MUT_SKIP_DECOMPRESS
    /* 变异负对照：直接返回存储字节（不解压）⇒ roundtrip 必须红。 */
    if (len > dst_cap) {
        return STFS_CR_ERR_BAD_ARG;
    }
    cr_copy(dst, data + off, len);
    dec = len;
    *out_len = dec;
    return STFS_CR_OK;
#else
    if (raw != 0u) {
        if (len != logical) {
            return STFS_CR_ERR_CORRUPT;   /* raw 页长度必须等于页逻辑长度 */
        }
        cr_copy(dst, data + off, len);
        *out_len = len;
        return STFS_CR_OK;
    }
    if (len > STFS_CR_COMPRESSED_PAGE_MAX) {
        return STFS_CR_ERR_CORRUPT;   /* 违反 P4 写侧 invariant（压缩页 ≤ 4088 B） */
    }
    rc = stfs_lz4_decompress(data + off, len, dst, logical, &dec);
    if (rc != STFS_LZ4_OK) {
        return STFS_CR_ERR_CORRUPT;   /* 解压流损坏 ⇒ 坏数据，不交半页 */
    }
    if (dec != logical) {
        return STFS_CR_ERR_CORRUPT;
    }
    *out_len = dec;
    return STFS_CR_OK;
#endif
}

int32_t stfs_cr_read(const stfs_cr_t *cr, const uint8_t *data, uint32_t data_len,
                     uint64_t file_offset, uint32_t read_len,
                     uint8_t *dst, uint32_t dst_cap, uint8_t *scratch, uint32_t *out_got)
{
    uint64_t end;
    uint32_t first;
    uint32_t last;
    uint32_t page;
    uint32_t got = 0u;

    if (out_got == NULL) {
        return STFS_CR_ERR_BAD_ARG;
    }
    *out_got = 0u;
    if (cr == NULL || data == NULL || dst == NULL || scratch == NULL) {
        return STFS_CR_ERR_BAD_ARG;
    }
    if (read_len == 0u || dst_cap < read_len) {
        return STFS_CR_ERR_BAD_ARG;
    }
    if (file_offset >= cr->file_size) {
        return STFS_CR_ERR_OUT_OF_RANGE;
    }
    end = file_offset + (uint64_t)read_len;
    if (end > cr->file_size) {
        return STFS_CR_ERR_OUT_OF_RANGE;   /* EOF 短读由调用方按 size 裁剪 */
    }
    first = (uint32_t)(file_offset >> CR_PAGE_SHIFT);
    last = (uint32_t)((end - 1u) >> CR_PAGE_SHIFT);
    for (page = first; page <= last; page++) {
        uint64_t page_start = (uint64_t)page * (uint64_t)STFS_CR_PAGE_BYTES;
        uint64_t lo;
        uint64_t hi;
        uint32_t dec = 0u;
        uint64_t i;
        int32_t rc = stfs_cr_page_decode(cr, data, data_len, page, scratch,
                                         STFS_CR_PAGE_BYTES, &dec);
        if (rc != STFS_CR_OK) {
            return rc;
        }
        lo = (file_offset > page_start) ? file_offset : page_start;
        hi = page_start + (uint64_t)dec;
        if (end < hi) {
            hi = end;
        }
        for (i = lo; i < hi; i++) {
            dst[(uint32_t)(i - file_offset)] = scratch[(uint32_t)(i - page_start)];
        }
        got += (uint32_t)(hi - lo);
    }
    *out_got = got;
    return STFS_CR_OK;
}
