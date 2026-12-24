/*
 * lz4_block_internal.h — StFS 压缩引擎（独立小库）：LZ4 block 编解码 kernel
 * ============================================================================
 * 定位：40 文件数据面的**候选编码器**（独立小库，尚未接进 40；不动盘上格式/ABI）。
 * 依据：docs/COMPRESSION-DESIGN-2026-12-15.md §3(a)「现实候选只有 LZ4 block」——
 *   内核 freestanding（无 libc、无堆、无全局状态）；解码器零工作区，压缩器工作区由
 *   调用方提供（STFS_LZ4_WORKSPACE_BYTES = 16 KiB）。
 *
 * 编码格式：标准 LZ4 block（序列 = token/literal length/ literals / 2B LE offset /
 *   match length；末序列纯字面量且 ≥5 B（总长短于 5 B 时按原样字面量）；末匹配
 *   起点不晚于输出末尾前 12 B）。解码器对上述末块规则、越界、零/越界 offset、
 *   截断全部**明确拒绝**（STFS_LZ4_ERR_BAD_STREAM / DST_TOO_SMALL），不静默吞错。
 *
 * 负对照宏（默认 0；仅测试变异自证用，禁止在交付构建里置 1）：
 *   STFS_LZ4_MUT_CORRUPT            解码成功时翻转 dst[0]（roundtrip 必红）
 *   STFS_LZ4_MUT_LITERAL_ONLY       压缩器只发字面量（压缩比判据必红）
 *   STFS_LZ4_MUT_ACCEPT_BAD_OFFSET  解码器把非法 offset 改成 1（畸形拒绝判据必红）
 *   STFS_LZ4_MUT_SKIP_END_RULES     解码器跳过末块规则校验（畸形拒绝判据必红）
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_LZ4_BLOCK_H
#define STFS_LZ4_BLOCK_H

#include <stddef.h>
#include <stdint.h>

/* 返回码：0 = 成功；负值 = 失败（不写半个结果：*out_len 失败时为 0）。 */
#define STFS_LZ4_OK                    0
#define STFS_LZ4_ERR_BAD_ARG          -1  /* 空指针 / 非法参数 */
#define STFS_LZ4_ERR_BAD_STREAM       -2  /* 畸形流：截断 / 非法 offset / 违反末块规则 */
#define STFS_LZ4_ERR_DST_TOO_SMALL    -3  /* 输出缓冲容量不足（输出/压缩界） */
#define STFS_LZ4_ERR_SRC_TOO_LARGE    -4  /* 输入长度超过本实现上限（< 2 GiB） */
#define STFS_LZ4_ERR_WORKSPACE        -5  /* 工作区为空 / 太小 / 未 4 字节对齐 */

/* 压缩器哈希表：4096 槽 × u32（位置+1，0 表示空）= 16 KiB，由调用方提供。 */
#define STFS_LZ4_HASH_LOG2           12u
#define STFS_LZ4_WORKSPACE_ALIGN     4u
#define STFS_LZ4_WORKSPACE_BYTES     (1u << (STFS_LZ4_HASH_LOG2 + 2u))

#ifndef STFS_LZ4_MUT_CORRUPT
#define STFS_LZ4_MUT_CORRUPT 0
#endif
#ifndef STFS_LZ4_MUT_LITERAL_ONLY
#define STFS_LZ4_MUT_LITERAL_ONLY 0
#endif
#ifndef STFS_LZ4_MUT_ACCEPT_BAD_OFFSET
#define STFS_LZ4_MUT_ACCEPT_BAD_OFFSET 0
#endif
#ifndef STFS_LZ4_MUT_SKIP_END_RULES
#define STFS_LZ4_MUT_SKIP_END_RULES 0
#endif

/* 最坏输出长度（LZ4 界：src + src/255 + 16）；溢出返回 UINT32_MAX。 */
uint32_t stfs_lz4_compress_bound(uint32_t src_len);

/* 压缩：src_len == 0 输出 1 字节 0x00；返回值 0 时 *out_len 为实际字节数。
 * dst_cap 不足 ⇒ STFS_LZ4_ERR_DST_TOO_SMALL（不越界写）。
 * workspace/workspace_bytes：调用方提供 ≥16 KiB 且 4 字节对齐的缓冲（内容会被重置）。 */
int32_t stfs_lz4_compress(const uint8_t *src, uint32_t src_len,
                          uint8_t *dst, uint32_t dst_cap,
                          void *workspace, uint32_t workspace_bytes,
                          uint32_t *out_len);

/* 解压：零工作区；dst_cap 不足 ⇒ STFS_LZ4_ERR_DST_TOO_SMALL；畸形流 ⇒ BAD_STREAM。 */
int32_t stfs_lz4_decompress(const uint8_t *src, uint32_t src_len,
                            uint8_t *dst, uint32_t dst_cap,
                            uint32_t *out_len);

#endif /* STFS_LZ4_BLOCK_H */