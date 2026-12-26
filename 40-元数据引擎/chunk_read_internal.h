/*
 * chunk_read_internal.h — v4 压缩卷的**解压读路径**（独立小库，尚未接 40/30）
 * ============================================================================
 * 这一层是 P3 的落点：解压在**存储层之上、文件层之下**完成 —— 调用方（将来的 30/40
 * 数据面）只交来「文件数据区字节 + 文件大小」，本模块把逻辑页还原成原文字节；
 * 它不知道也不解释文件头、映射、属性（那些都在 40 的文件层，不在本层）。
 *
 * 读到的三样东西：
 *   ① chunk table（CKI4，32 B 头 + 24 B/chunk 描述符 + 每 chunk 一个 CIX4 索引 blob）
 *      放在 metadata side table，按 `docs/COMPRESS-FORMAT-V4-PROPOSAL-2026-12-15.md` §3.3；
 *   ② chunk 索引（CIX4，每页 4 B：{u16 off, u16 len_flags}），由 `chunk_index_internal.h` 解码；
 *      同一文件内 chunk = K 个连续 4 KiB 页，K ∈ {1,2,4,8}（P4 推荐 K=4）；
 *   ③ 数据区字节按页紧排（chunk 不是分配边界，页间只允许 raw 页对齐 padding ≤7 B）。
 *
 * 判据（本切片）：压缩入 ⇒ 解压出逐字节相同；跨 chunk 边界正确；索引缺失/损坏
 * **如实分类拒绝**（CORRUPT / NOT_SUPPORTED），绝不把压缩字节当原文返回。
 *
 * 变异负对照（默认 0；仅测试变异自证用，禁止在交付构建里置 1）：
 *   STFS_CR_MUT_SKIP_DECOMPRESS  页解码直接返回存储字节（不解压）⇒ roundtrip 必红
 *   STFS_CR_MUT_K_ONE            页→chunk 换算恒按 K=1（读错 chunk）⇒ 边界/映射用例必红
 *   STFS_CR_MUT_MISSING_AS_RAW   索引缺失时静默按「全 raw 页」读 ⇒ 损坏拒读用例必红
 *
 * 边界（本切片明确不做）：压缩写、压缩作业调度、移交协议、40/30/05/B0/Linux 接入、
 * 盘上格式冻结、ABI/能力位变更。本模块没有任何产品路径消费者（仍为 0）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_CHUNK_READ_H
#define STFS_CHUNK_READ_H

#include <stddef.h>
#include <stdint.h>

#include "chunk_index_internal.h"

/* 分类码（判据要求：损坏必须如实分类，不许静默返回原始数据）。 */
#define STFS_CR_OK                  0
#define STFS_CR_ERR_BAD_ARG        -1  /* 空指针 / 缓冲太小 / 调用方参数不对 */
#define STFS_CR_ERR_CORRUPT        -2  /* 魔数/CRC/描述符/索引/解压流损坏，或索引缺失 */
#define STFS_CR_ERR_NOT_SUPPORTED  -3  /* 认得是 v4 但本读方不支持（未知 K/版本/编解码） */
#define STFS_CR_ERR_OUT_OF_RANGE   -4  /* 请求超出文件大小 / 页号 */
#define STFS_CR_ERR_SHORT          -5  /* 调用方给的存储字节不足（读还没到位，不是盘上损坏） */

#define STFS_CR_TABLE_HEADER_BYTES 32u   /* CKI4 头 */
#define STFS_CR_DESC_BYTES         24u   /* chunk descriptor */
#define STFS_CR_PAGE_BYTES         STFS_CI_PAGE_BYTES  /* 4096 */
#define STFS_CR_CLUSTER_PAYLOAD    4088u /* 4096 簇 = 8 B 簇头 + 4088 B 载荷 */
#define STFS_CR_COMPRESSED_PAGE_MAX 4088u /* P4 写侧 invariant：压缩页 ≤ 4088 B */

#ifndef STFS_CR_MUT_SKIP_DECOMPRESS
#define STFS_CR_MUT_SKIP_DECOMPRESS 0
#endif
#ifndef STFS_CR_MUT_K_ONE
#define STFS_CR_MUT_K_ONE 0
#endif
#ifndef STFS_CR_MUT_MISSING_AS_RAW
#define STFS_CR_MUT_MISSING_AS_RAW 0
#endif

/** CKI4 描述符（每个 chunk 一条，24 B）。 */
typedef struct {
    uint64_t data_off;      /* 本 chunk 数据在文件数据区内的字节偏移（chunk 紧排） */
    uint32_t stored_bytes;  /* 本 chunk 实际存储字节（含页间 padding） */
    uint32_t index_off;     /* 本 chunk 的 CIX4 blob 在 chunk table 内的偏移 */
    uint32_t index_bytes;   /* blob 长度 = 24 + 4*page_count */
    uint32_t flags;         /* 保留：codec/CRC 口径；v4 先 0（非 0 ⇒ NOT_SUPPORTED） */
} stfs_cr_desc_t;

/** 打开后的只读视图（不拥有内存：table 由调用方持有）。 */
typedef struct {
    const uint8_t *table;
    uint32_t table_len;
    uint32_t chunk_pages;   /* K：每 chunk 的 4 KiB 页数（1/2/4/8） */
    uint32_t chunk_count;
    uint32_t table_flags;
    uint32_t data_clusters;
    uint64_t data_first_cluster;
    uint64_t file_size;
    uint32_t page_count;
    uint32_t raw_passthrough; /* 恒 0（变异负对照用；产品构建里没有这条路径） */
} stfs_cr_t;

/* 打开：校验 CKI4 头/描述符链/索引 blob 布局/CRC，并按 file_size 推出页数与 chunk 数。
 * data_bytes = 调用方实际可读的数据区字节数（0 = 未提供，跳过交叉校验）。
 * 失败返回 STFS_CR_ERR_*；成功时 out 填满（table 指针借用调用方缓冲）。 */
int32_t stfs_cr_open(const uint8_t *table, uint32_t table_len, uint64_t file_size,
                     uint64_t data_bytes, stfs_cr_t *out);

/* 取第 chunk 个描述符。 */
int32_t stfs_cr_desc(const stfs_cr_t *cr, uint32_t chunk, stfs_cr_desc_t *out);

/* 页 → 存储字节位置（相对文件数据区起点）与 raw 位；同时做条目/范围校验。 */
int32_t stfs_cr_page_stored(const stfs_cr_t *cr, uint32_t page,
                            uint64_t *stored_off, uint32_t *stored_len, uint32_t *raw);

/* 页 → 物理簇区间（首簇 + 簇数；簇载荷 4088 B）。页对齐 4 KiB 读应 ≤2 簇（P4）。 */
int32_t stfs_cr_page_clusters(const stfs_cr_t *cr, uint32_t page,
                              uint64_t *first_cluster, uint32_t *cluster_count);

/* 单页解码：data/data_len = 该文件数据区（调用方按需装入/映射）；
 * dst 至少要 page 的逻辑长度（最后一页可 <4096）。raw 页按原样拷贝，压缩页 LZ4 解压。 */
int32_t stfs_cr_page_decode(const stfs_cr_t *cr, const uint8_t *data, uint32_t data_len,
                            uint32_t page, uint8_t *dst, uint32_t dst_cap, uint32_t *out_len);

/* 读任意区间（可跨页/跨 chunk；不要求页对齐）。scratch 由调用方给 ≥4096 B。
 * 区间必须落在 [0, file_size) 内（越界 ⇒ OUT_OF_RANGE；EOF 短读由调用方裁剪）。 */
int32_t stfs_cr_read(const stfs_cr_t *cr, const uint8_t *data, uint32_t data_len,
                     uint64_t file_offset, uint32_t read_len,
                     uint8_t *dst, uint32_t dst_cap, uint8_t *scratch, uint32_t *out_got);

#endif /* STFS_CHUNK_READ_H */
