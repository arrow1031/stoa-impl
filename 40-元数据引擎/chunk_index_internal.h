/*
 * chunk_index_internal.h — v4 chunk 索引（页级）编解码 + 随机读定位（独立小库，未接 40）
 * ============================================================================
 * 单位：
 *   page  = 4096 B（4 KiB 逻辑页，文件偏移按页对齐）
 *   chunk = N 个连续 page（N ∈ {1,2,4,8}；v4 允许按文件/段选择，同一文件内固定）
 *   索引 = 每个 page 一条 4 B：{u16 off, u16 len_flags}，off 相对 chunk 数据起点；
 *          len = len_flags & 0x1FFF（1..4096），bit15 = raw（1=未压缩原样，0=LZ4 stream）。
 *
 * 盘上位置（提案 docs/COMPRESS-FORMAT-V4-PROPOSAL-2026-12-15.md）：
 *   chunk 索引放在**新的 chunk table（metadata side table）**，不放进数据 chunk 的块头，
 *   也不塞进旧 12 B 映射记录；随机读不需要额外读一个索引簇（表在 open/首次定位时装载并缓存）。
 *
 * 随机 4 KiB 对齐读（读一个 page）：物理簇 = 该页存储区间覆盖的 4088 B 载荷簇数。
 *   写侧 invariant（v4 提案）：压缩页 len ≤ 4088；raw 4096 B 页若 start_mod > 2*4088-4096
 *   （=4080）则补 ≤7 B padding 到下一簇边界。满足该 invariant ⇒ 页对齐 4 KiB 读至多 2 簇。
 *   索引本身不替你检查数据页长度/对齐（它只编解码 entry）；写侧必须保证这个 invariant。
 *   非对齐、跨两个 page 的 4 KiB 读会读两页的并集，可能 >2 簇 —— 由调用方按页对齐读或在 P3 处理。
 *
 * 变异负对照（默认 0；仅测试构建使用，禁止在交付构建里开）：
 *   STFS_CI_MUT_WHOLE_CHUNK = 1  定位恒返回整个 chunk（读放大必 >2）
 *   STFS_CI_MUT_SKIP_CRC    = 1  解码不校验索引 CRC（损坏索引用例必红）
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_CHUNK_INDEX_H
#define STFS_CHUNK_INDEX_H

#include <stddef.h>
#include <stdint.h>

#define STFS_CI_PAGE_BYTES       4096u
#define STFS_CI_PAGE_SHIFT       12u
#define STFS_CI_MAX_PAGES        8u
#define STFS_CI_ENTRY_BYTES      4u
#define STFS_CI_HEADER_BYTES     24u
#define STFS_CI_MAX_STORED_BYTES 65535u  /* 页间允许对齐 padding；条目 off 为 u16 */

#define STFS_CI_OK                 0
#define STFS_CI_ERR_BAD_ARG       -1
#define STFS_CI_ERR_BAD_INDEX     -2
#define STFS_CI_ERR_BUFFER_SMALL  -3
#define STFS_CI_ERR_OUT_OF_RANGE  -4

#ifndef STFS_CI_MUT_WHOLE_CHUNK
#define STFS_CI_MUT_WHOLE_CHUNK 0
#endif
#ifndef STFS_CI_MUT_SKIP_CRC
#define STFS_CI_MUT_SKIP_CRC 0
#endif

/** 一页的存储描述：off = 相对 chunk 数据起点的字节偏移；length = 实际存储字节（1..4096）；
 *  raw=1 表示未压缩。off 允许大于前一页 end（页间对齐 padding）。 */
typedef struct {
    uint32_t off;
    uint32_t length;
    uint32_t raw;
} stfs_ci_page_t;

/** 解码后的索引视图（entries 指向调用方给的编码缓冲，不拥有内存）。 */
typedef struct {
    uint32_t page_count;
    uint32_t stored_bytes;
    uint32_t flags;
    const uint8_t *entries;
} stfs_ci_view_t;

/** chunk 的物理描述（由 chunk table 的 chunk descriptor 给出）。
 *  v4 的 chunk 数据在**文件级连续数据区**里字节紧排（chunk 边界不必对齐簇）；
 *  stored_base = 本 chunk 数据相对文件数据区起点的字节偏移。
 */
typedef struct {
    uint64_t first_cluster;   /* 文件数据区首簇 */
    uint64_t stored_base;     /* 本 chunk 在文件数据区内的字节偏移 */
    uint32_t stored_clusters; /* 文件数据区总簇数（locate 校验用） */
} stfs_ci_chunk_t;

/** 一次读取要碰的连续物理区间（含并集字节范围，供调用方一次读入后逐页解压）。 */
typedef struct {
    uint64_t first_cluster;
    uint32_t cluster_count;
    uint32_t stored_off;
    uint32_t stored_len;
    uint32_t page_first;
    uint32_t page_count;
} stfs_ci_read_t;

uint32_t stfs_ci_encoded_bytes(uint32_t page_count);

/* 把 pages[0..page_count) 编成索引 blob（header 24 B + 4 B/page）。 */
int32_t stfs_ci_encode(const stfs_ci_page_t *pages, uint32_t page_count,
                       uint8_t *buf, uint32_t cap, uint32_t *out_len);

/* 解码并逐项校验（magic/version/page_shift/page_count/stored_bytes/CRC/连续性/范围）。 */
int32_t stfs_ci_decode(const uint8_t *buf, uint32_t len, stfs_ci_view_t *view);

/* 读第 page_index 页的条目。 */
int32_t stfs_ci_page(const stfs_ci_view_t *view, uint32_t page_index,
                     uint32_t *off, uint32_t *len, uint32_t *raw);

/* 把 chunk 内逻辑区间 [logical_offset, logical_offset+read_len) 映射成物理簇区间。
 * cluster_payload = 该 chunk 簇的可用载荷（v4 压缩 chunk = 4096 - 8 = 4088）。 */
int32_t stfs_ci_locate(const stfs_ci_view_t *view, const stfs_ci_chunk_t *chunk,
                       uint64_t logical_offset, uint32_t read_len,
                       uint32_t cluster_payload, stfs_ci_read_t *out);

#endif /* STFS_CHUNK_INDEX_H */