/*
 * chunk_write.c — v4 压缩写侧最小切片（freestanding：无 libc、无堆、无全局状态）
 * ============================================================================
 * 产块的字节顺序（与 `chunk_read.c` 的校验/解码**同一份**口径）：
 *   1) 逐页（4 KiB）压缩：`stfs_lz4_compress()` 到调用方 scratch；只在
 *      `clen ≤ 4088 && clen < 页逻辑长度` 时存压缩页，否则存 raw 页（P4 的边界条件）；
 *   2) raw 4096 B 页的对齐 padding：数据区绝对偏移 mod 4088 > 4080 时补 ≤7 B 零字节，
 *      使**页对齐 4 KiB 读**几何上至多碰 2 个簇（P4 的读放大判据）；
 *   3) 每 K 页一个 CIX4 索引 blob，由 `stfs_ci_encode()` 生成（格式只有一处实现）；
 *   4) chunk 数据在 data run 里字节紧排（chunk 不是分配单位）；
 *   5) CKI4 表 = 32 B 头 + 24 B/描述符 + blob 紧排，末尾 CRC32C 覆盖 [0..28)+描述符+全部 blob。
 *
 * 为什么写侧必须自己「读回校验」：压缩器/索引/CRC 三处都可能错，而错的方向是「解回来不一样」。
 * 只看字节数对得上就交块，是「看起来在做」；本模块在打 handoff 标记前用**读侧**把块解一遍、
 * 逐页逐字节比对源，任何一处不符 ⇒ 清零产出 + CORRUPT（绝不留半块，绝不交可移交标记）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_write_internal.h"

#include "chunk_read_internal.h"
#include "lz4_block_internal.h"

#define CW_MAGIC0 'C'
#define CW_MAGIC1 'K'
#define CW_MAGIC2 'I'
#define CW_MAGIC3 '4'
#define CW_VERSION 1u
#define CW_ENTRY_BYTES 4u
#define CW_TABLE_FLAG_HAS_COMP 1u
#define CW_TABLE_FLAG_HAS_RAW  2u

/* 页索引条目上限：一个 chunk 最多 8 页（K ≤ 8）。 */
#define CW_MAX_PAGES_PER_CHUNK STFS_CI_MAX_PAGES

static uint32_t cw_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void cw_wr16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void cw_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void cw_wr64(uint8_t *p, uint64_t v)
{
    cw_wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
    cw_wr32(p + 4u, (uint32_t)(v >> 32));
}

static void cw_copy(uint8_t *dst, const uint8_t *src, uint32_t n)
{
    uint32_t i;

    for (i = 0u; i < n; i++) {
        dst[i] = src[i];
    }
}

static void cw_zero(uint8_t *dst, uint32_t n)
{
    uint32_t i;

    for (i = 0u; i < n; i++) {
        dst[i] = 0u;
    }
}

/* CRC32C（Castagnoli），逐位实现；与 chunk_index.c / chunk_read.c 同口径（不另建表）。 */
static uint32_t cw_crc32c_update(uint32_t crc, const uint8_t *p, uint32_t n)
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

/* 覆盖 [0..28) + descriptors + 全部 index blob（连续尾部），与读侧 cr_table_crc 逐字同口径。 */
static uint32_t cw_table_crc(const uint8_t *buf, uint32_t len, uint32_t chunk_count)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t body = STFS_CR_TABLE_HEADER_BYTES + chunk_count * STFS_CR_DESC_BYTES;

    crc = cw_crc32c_update(crc, buf, 28u);
    crc = cw_crc32c_update(crc, buf + STFS_CR_TABLE_HEADER_BYTES,
                           body - STFS_CR_TABLE_HEADER_BYTES);
    crc = cw_crc32c_update(crc, buf + body, len - body);
    return crc ^ 0xFFFFFFFFu;
}

static uint32_t cw_page_logical(uint32_t file_size, uint32_t page)
{
    uint64_t start = (uint64_t)page * (uint64_t)STFS_CW_PAGE_BYTES;
    uint64_t left = (uint64_t)file_size - start;

    return (left >= (uint64_t)STFS_CW_PAGE_BYTES) ? STFS_CW_PAGE_BYTES : (uint32_t)left;
}

uint32_t stfs_cw_table_bytes_needed(uint32_t file_size, uint32_t chunk_pages)
{
    uint64_t pages;
    uint64_t chunks;
    uint64_t need;

    if (file_size == 0u || (chunk_pages != 1u && chunk_pages != 2u &&
                           chunk_pages != 4u && chunk_pages != 8u)) {
        return 0u;
    }
    pages = ((uint64_t)file_size + (uint64_t)STFS_CW_PAGE_BYTES - 1u) /
            (uint64_t)STFS_CW_PAGE_BYTES;
    chunks = (pages + (uint64_t)chunk_pages - 1u) / (uint64_t)chunk_pages;
    /* 32 + 24*chunks（描述符）+ Σ(24 + 4*chunk_pages) = 32 + 48*chunks + 4*pages */
    need = (uint64_t)STFS_CR_TABLE_HEADER_BYTES + 2ull * (uint64_t)STFS_CR_DESC_BYTES * chunks +
           (uint64_t)STFS_CI_ENTRY_BYTES * pages;
    if (need > 0xFFFFFFFFull) {
        return 0u;
    }
    return (uint32_t)need;
}

uint32_t stfs_cw_data_bytes_max(uint32_t file_size)
{
    uint64_t pages = ((uint64_t)file_size + (uint64_t)STFS_CW_PAGE_BYTES - 1u) /
                     (uint64_t)STFS_CW_PAGE_BYTES;
    uint64_t worst = (uint64_t)file_size + (uint64_t)STFS_CW_MAX_PADDING * pages;

    if (worst > 0xFFFFFFFFull) {
        return 0u;
    }
    return (uint32_t)worst;
}

static uint32_t cw_clusters_of(uint32_t bytes)
{
    if (bytes == 0u) {
        return 0u;
    }
    return (uint32_t)(((uint64_t)bytes + (uint64_t)STFS_CW_CLUSTER_PAYLOAD - 1u) /
                      (uint64_t)STFS_CW_CLUSTER_PAYLOAD);
}

/* 绑定 data run 首簇到 CKI4 表头并重算表 CRC（口径 = cw_table_crc，与读侧同一枚 CRC）。 */
int32_t stfs_cw_bind_data_first(uint8_t *table, uint32_t table_len, uint64_t data_first_cluster)
{
    uint32_t chunk_count;
    uint32_t crc;

    if (table == 0 || table_len < STFS_CR_TABLE_HEADER_BYTES) {
        return STFS_CW_ERR_BAD_ARG;
    }
    if (table[0] != (uint8_t)CW_MAGIC0 || table[1] != (uint8_t)CW_MAGIC1 ||
        table[2] != (uint8_t)CW_MAGIC2 || table[3] != (uint8_t)CW_MAGIC3 ||
        table[4] != (uint8_t)CW_VERSION) {
        return STFS_CW_ERR_BAD_ARG;
    }
    chunk_count = cw_rd32(table + 12u);
    cw_wr64(table + 16u, data_first_cluster);
    crc = cw_table_crc(table, table_len, chunk_count);
    cw_wr32(table + 28u, crc);
    return STFS_CW_OK;
}

/* ── 卷闸门：**已迁出本包**（★task-200，2026-12-16）─────────────────────────────────
 * 原来这里是 `stfs_cw_volume_gate()`（版本/incompat 三档的唯一实现点）。卷头 v3 落地时它
 * 迁到了 **包 20 的 `stfs_volhead_gate()`**（`20-兼容层与安全路径/stfs_volhead.c`）：
 *   · 判据是**格式语义**（version / incompat 位怎么解释），归格式所有者；
 *   · 三端（Win/Linux/UEFI）与库都必须能调它，而它们**不链接 C0**（C0 带 LZ4/索引，
 *     进固件与内核栈不合适）⇒ 留在 C0 等于逼人抄第二份。
 * 本包不再有第二份判定逻辑：读写两侧只关心「字节怎么排」，不关心「这卷能不能读」。 */

/* ── 读回校验：用读侧把产出的块解回来，逐页逐字节比对源 ──────────────────── */
int32_t stfs_cw_verify(const uint8_t *table, uint32_t table_len,
                       const uint8_t *data, uint32_t data_len,
                       const uint8_t *src, uint32_t src_len,
                       uint8_t *page_buf, uint32_t page_buf_cap,
                       uint32_t *pages_checked, uint32_t *bad_offset,
                       uint32_t *max_clusters)
{
    stfs_cr_t cr;
    uint32_t page;
    int32_t rc;

    if (pages_checked != NULL) {
        *pages_checked = 0u;
    }
    if (bad_offset != NULL) {
        *bad_offset = STFS_CW_NO_BAD_OFFSET;
    }
    if (max_clusters != NULL) {
        *max_clusters = 0u;
    }
    if (table == NULL || data == NULL || src == NULL || page_buf == NULL ||
        src_len == 0u || page_buf_cap < STFS_CW_PAGE_BYTES) {
        return STFS_CW_ERR_BAD_ARG;
    }
    rc = stfs_cr_open(table, table_len, src_len, data_len, &cr);
    if (rc == STFS_CR_ERR_NOT_SUPPORTED) {
        return STFS_CW_ERR_NOT_SUPPORTED;
    }
    if (rc != STFS_CR_OK) {
        return STFS_CW_ERR_CORRUPT;   /* 表本身就读不回来 ⇒ 产块失败 */
    }
    for (page = 0u; page < cr.page_count; page++) {
        uint32_t logical = cw_page_logical(src_len, page);
        uint32_t dec = 0u;
        uint32_t i;
        uint64_t first = 0ull;
        uint32_t clusters = 0u;
        uint64_t src_off = (uint64_t)page * (uint64_t)STFS_CW_PAGE_BYTES;

        rc = stfs_cr_page_decode(&cr, data, data_len, page, page_buf, page_buf_cap, &dec);
        if (rc != STFS_CR_OK || dec != logical) {
            if (bad_offset != NULL) {
                *bad_offset = (uint32_t)src_off;
            }
            return STFS_CW_ERR_CORRUPT;
        }
        for (i = 0u; i < logical; i++) {
            if (page_buf[i] != src[(uint32_t)src_off + i]) {
                if (bad_offset != NULL) {
                    *bad_offset = (uint32_t)(src_off + (uint64_t)i);
                }
                return STFS_CW_ERR_CORRUPT;
            }
        }
        rc = stfs_cr_page_clusters(&cr, page, &first, &clusters);
        if (rc != STFS_CR_OK) {
            if (bad_offset != NULL) {
                *bad_offset = (uint32_t)src_off;
            }
            return STFS_CW_ERR_CORRUPT;
        }
        (void)first;
        if (max_clusters != NULL && clusters > *max_clusters) {
            *max_clusters = clusters;
        }
        if (pages_checked != NULL) {
            *pages_checked = page + 1u;
        }
    }
    return STFS_CW_OK;
}

/* 产块失败/SKIP：把已经写过的输出区间清零，长度回 0 ⇒ 调用方手里没有可落盘的块。 */
static void cw_scrub(const stfs_cw_io_t *io, uint32_t data_bytes, uint32_t table_bytes)
{
    if (io->data_out != NULL && data_bytes != 0u) {
        cw_zero(io->data_out, data_bytes);
    }
    if (io->table_out != NULL && table_bytes != 0u) {
        cw_zero(io->table_out, table_bytes);
    }
}

int32_t stfs_cw_compress(const uint8_t *src, uint32_t src_len,
                         const stfs_cw_options_t *opts,
                         const stfs_cw_io_t *io,
                         stfs_cw_result_t *out)
{
    stfs_ci_page_t ent[CW_MAX_PAGES_PER_CHUNK];
    uint32_t k;
    uint32_t page_count;
    uint32_t chunk_count;
    uint32_t table_need;
    uint32_t data_pos = 0u;
    uint32_t table_pos;
    uint32_t blob_base;
    uint32_t chunk;
    uint32_t crc_src = 0xFFFFFFFFu;
    uint32_t fnv = 2166136261u;
    uint32_t threshold;
    uint32_t max_clusters = 0u;
    uint32_t verify_pages = 0u;
    uint32_t bad_off = STFS_CW_NO_BAD_OFFSET;
    int32_t rc = STFS_CW_OK;

    if (out == NULL) {
        return STFS_CW_ERR_BAD_ARG;
    }
    /* 结果清零（成功时逐项回填）。 */
    {
        uint8_t *p = (uint8_t *)out;
        uint32_t n = (uint32_t)sizeof(*out);
        cw_zero(p, n);
    }
    if (src == NULL || src_len == 0u || opts == NULL || io == NULL ||
        io->data_out == NULL || io->table_out == NULL || io->scratch == NULL ||
        io->page_buf == NULL) {
        return STFS_CW_ERR_BAD_ARG;
    }
    if (io->scratch_cap < STFS_CW_SCRATCH_BYTES ||
        io->page_buf_cap < STFS_CW_PAGE_BYTES) {
        return STFS_CW_ERR_BAD_ARG;
    }
    if (io->lz4_workspace == NULL ||
        io->lz4_workspace_bytes < STFS_LZ4_WORKSPACE_BYTES ||
        (((uintptr_t)io->lz4_workspace) & (uintptr_t)(STFS_LZ4_WORKSPACE_ALIGN - 1u)) != 0u) {
        return STFS_CW_ERR_WORKSPACE;
    }
    if (opts->flags != 0u) {
        return STFS_CW_ERR_BAD_ARG;   /* 保留位非 0：不猜 */
    }
    k = opts->chunk_pages;
    if (k != 1u && k != 2u && k != 4u && k != 8u) {
        return STFS_CW_ERR_NOT_SUPPORTED;
    }
    threshold = (opts->min_saving_permille == 0u) ? STFS_CW_DEFAULT_MIN_SAVING_PERMILLE
                                                  : opts->min_saving_permille;
    if (threshold > 1000u) {
        threshold = 1000u;
    }
    page_count = (uint32_t)(((uint64_t)src_len + (uint64_t)STFS_CW_PAGE_BYTES - 1u) /
                            (uint64_t)STFS_CW_PAGE_BYTES);
    chunk_count = (page_count + k - 1u) / k;
    table_need = stfs_cw_table_bytes_needed(src_len, k);
    if (table_need == 0u || io->table_cap < table_need) {
        return STFS_CW_ERR_NO_SPACE;
    }
    /* data 缓冲的下界：不压时至少 file_size 字节（每页的越界检查在循环里逐页做）。 */
    if ((uint64_t)src_len > (uint64_t)io->data_cap) {
        return STFS_CW_ERR_NO_SPACE;
    }
    out->file_size = src_len;
    out->chunk_pages = k;
    out->page_count = page_count;
    out->chunk_count = chunk_count;
    out->orig_clusters = cw_clusters_of(src_len);
    out->bad_offset = STFS_CW_NO_BAD_OFFSET;

    blob_base = STFS_CR_TABLE_HEADER_BYTES + chunk_count * STFS_CR_DESC_BYTES;
    table_pos = blob_base;

    for (chunk = 0u; chunk < chunk_count; chunk++) {
        uint32_t per = (chunk + 1u < chunk_count) ? k : (page_count - chunk * k);
        uint32_t chunk_start = data_pos;   /* 本 chunk 在 data run 里的字节起点 */
        uint32_t cur = 0u;                 /* 本 chunk 内的相对偏移 */
        uint32_t blob_len = 0u;
        uint32_t desc_off = STFS_CR_TABLE_HEADER_BYTES + chunk * STFS_CR_DESC_BYTES;
        uint32_t j;

        for (j = 0u; j < per; j++) {
            uint32_t page = chunk * k + j;
            uint64_t page_off = (uint64_t)page * (uint64_t)STFS_CW_PAGE_BYTES;
            uint32_t logical = cw_page_logical(src_len, page);
            uint32_t clen = 0u;
            uint32_t stored;
            uint32_t raw;
            uint32_t i;

            rc = stfs_lz4_compress(src + (uint32_t)page_off, logical,
                                   io->scratch, io->scratch_cap,
                                   io->lz4_workspace, io->lz4_workspace_bytes, &clen);
            if (rc != STFS_LZ4_OK) {
                cw_scrub(io, data_pos, table_pos);
                return (rc == STFS_LZ4_ERR_WORKSPACE) ? STFS_CW_ERR_WORKSPACE
                                                      : STFS_CW_ERR_BAD_ARG;
            }
            raw = (clen <= STFS_CW_COMPRESSED_PAGE_MAX && clen < logical) ? 0u : 1u;
            if (raw != 0u) {
                clen = logical;
                if (logical == STFS_CW_PAGE_BYTES && STFS_CW_MUT_NO_PADDING == 0) {
                    uint64_t abs_off = (uint64_t)chunk_start + (uint64_t)cur;
                    uint32_t rem = (uint32_t)(abs_off % (uint64_t)STFS_CW_CLUSTER_PAYLOAD);

                    if (rem > STFS_CW_RAW_ALIGN_LIMIT) {
                        uint32_t pad = STFS_CW_CLUSTER_PAYLOAD - rem;

                        if (cur + pad > STFS_CI_MAX_STORED_BYTES) {
                            cw_scrub(io, data_pos, table_pos);
                            return STFS_CW_ERR_NOT_SUPPORTED;
                        }
                        cw_zero(io->data_out + chunk_start + cur, pad);
                        cur += pad;
                        out->padded_pages++;
                    }
                }
            }
            stored = clen;
            if (cur + stored > STFS_CI_MAX_STORED_BYTES) {
                cw_scrub(io, data_pos, table_pos);
                return STFS_CW_ERR_NOT_SUPPORTED;   /* 单 chunk 超 u16 off/len 表达范围 */
            }
            if ((uint64_t)chunk_start + (uint64_t)cur + (uint64_t)stored > (uint64_t)io->data_cap) {
                cw_scrub(io, data_pos, table_pos);
                return STFS_CW_ERR_NO_SPACE;
            }
            if (raw != 0u) {
                cw_copy(io->data_out + chunk_start + cur, src + (uint32_t)page_off, stored);
                out->raw_pages++;
            } else {
                cw_copy(io->data_out + chunk_start + cur, io->scratch, stored);
                out->comp_pages++;
            }
            ent[j].off = cur;
            ent[j].length = stored;
            ent[j].raw = raw;
            cur += stored;
            /* 源指纹在这里顺带算一遍（只是遍历，不额外读）。 */
            crc_src = cw_crc32c_update(crc_src, src + (uint32_t)page_off, logical);
            for (i = 0u; i < logical; i++) {
                fnv ^= (uint32_t)src[(uint32_t)page_off + i];
                fnv *= 16777619u;
            }
        }
        rc = stfs_ci_encode(ent, per, io->table_out + table_pos,
                            io->table_cap - table_pos, &blob_len);
        if (rc != STFS_CI_OK) {
            cw_scrub(io, data_pos + cur, table_pos);
            return STFS_CW_ERR_BAD_ARG;
        }
        cw_wr64(io->table_out + desc_off, (uint64_t)chunk_start);
        cw_wr32(io->table_out + desc_off + 8u, cur);
        cw_wr32(io->table_out + desc_off + 12u, table_pos);
        cw_wr32(io->table_out + desc_off + 16u, blob_len);
        cw_wr32(io->table_out + desc_off + 20u, 0u);
        table_pos += blob_len;
        data_pos += cur;
    }

    /* 表头（CRC 最后算，覆盖已定稿的全体字节）。 */
    io->table_out[0] = (uint8_t)CW_MAGIC0;
    io->table_out[1] = (uint8_t)CW_MAGIC1;
    io->table_out[2] = (uint8_t)CW_MAGIC2;
    io->table_out[3] = (uint8_t)CW_MAGIC3;
    io->table_out[4] = (uint8_t)CW_VERSION;
    io->table_out[5] = (uint8_t)STFS_CW_PAGE_SHIFT;
    cw_wr16(io->table_out + 6u, k);
    io->table_out[8] = (uint8_t)CW_ENTRY_BYTES;
    io->table_out[9] = (uint8_t)((out->comp_pages != 0u ? CW_TABLE_FLAG_HAS_COMP : 0u) |
                                 (out->raw_pages != 0u ? CW_TABLE_FLAG_HAS_RAW : 0u));
    cw_wr16(io->table_out + 10u, 0u);
    cw_wr32(io->table_out + 12u, chunk_count);
    cw_wr64(io->table_out + 16u, opts->data_first_cluster);
    cw_wr32(io->table_out + 24u, cw_clusters_of(data_pos));
    cw_wr32(io->table_out + 28u, 0u);
    cw_wr32(io->table_out + 28u, cw_table_crc(io->table_out, table_pos, chunk_count));

    out->data_bytes = data_pos;
    out->table_bytes = table_pos;
    out->data_clusters = cw_clusters_of(data_pos);
    out->index_extra_clusters = (out->data_clusters > 0u &&
                                 cw_clusters_of(table_pos) > 1u)
                                    ? cw_clusters_of(table_pos) - 1u
                                    : 0u;
    {
        uint32_t orig = out->orig_clusters;
        uint32_t now = out->data_clusters;

        out->saved_permille = (orig != 0u && orig > now)
                                  ? (uint32_t)(((uint64_t)(orig - now) * 1000ull) /
                                               (uint64_t)orig)
                                  : 0u;
    }
    crc_src = crc_src ^ 0xFFFFFFFFu;
    out->source_crc32c = crc_src;
    out->source_fnv1a = fnv;
    out->table_crc32c = cw_rd32(io->table_out + 28u);

    /* 省簇不达标 ⇒ 如实 SKIP：不产块、不留半块（不许「假装压了」）。 */
#if STFS_CW_MUT_WRITE_INCOMPRESSIBLE
    threshold = 0u;   /* 变异负对照：无条件产块 ⇒ 不可压缩判据必红 */
#endif
    if (out->saved_permille < threshold) {
        uint32_t wrote_data = out->data_bytes;
        uint32_t wrote_table = out->table_bytes;

        cw_scrub(io, wrote_data, wrote_table);
        out->data_bytes = 0u;
        out->table_bytes = 0u;
        out->data_clusters = 0u;
        out->index_extra_clusters = 0u;
        out->handoff_ready = 0u;
        out->verify_pages = 0u;
        out->max_read_clusters = 0u;
        return STFS_CW_SKIP;
    }

    /* 读回校验：产块必须先被读侧解回来、逐页与源相同，才许打「可移交」。 */
#if STFS_CW_MUT_SKIP_VERIFY == 0
    rc = stfs_cw_verify(io->table_out, out->table_bytes, io->data_out, out->data_bytes,
                        src, src_len, io->page_buf, io->page_buf_cap,
                        &verify_pages, &bad_off, &max_clusters);
    out->verify_pages = verify_pages;
    out->bad_offset = bad_off;
    out->max_read_clusters = max_clusters;
    if (rc != STFS_CW_OK || bad_off != STFS_CW_NO_BAD_OFFSET ||
        verify_pages != page_count) {
        cw_scrub(io, out->data_bytes, out->table_bytes);
        out->data_bytes = 0u;
        out->table_bytes = 0u;
        out->data_clusters = 0u;
        out->handoff_ready = 0u;
        return STFS_CW_ERR_CORRUPT;
    }
    out->handoff_ready = 1u;
#else
    /* 变异负对照：不校验直接打标 ⇒ 校验判据必红。 */
    out->verify_pages = 0u;
    out->max_read_clusters = 0u;
    out->handoff_ready = 1u;
    (void)bad_off;
    (void)max_clusters;
    (void)verify_pages;
#endif
    return STFS_CW_OK;
}
