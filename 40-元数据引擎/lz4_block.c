/*
 * lz4_block.c — LZ4 block 编解码 kernel（freestanding：无 libc、无堆、无全局状态）
 * ============================================================================
 * 设计见 lz4_block_internal.h。这里只做三件事：读 4B 小端、写 token/扩展/offset、
 * 按 LZ4 block 规范匹配/回拷；所有缓冲由调用方给，边界先查后写。
 *
 * 变异负对照用 #if 直接编译期剪掉被检行为（见头文件宏说明）。
 * SPDX-License-Identifier: Apache-2.0
 */
#include "lz4_block_internal.h"

#define LZ4_MINMATCH 4u
#define LZ4_LASTLITERALS 5u
#define LZ4_MFLIMIT 12u
#define LZ4_MAX_OFFSET 65535u
#define LZ4_MAX_INPUT 0x7FFFFFFFu

static uint32_t lz4_read32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint32_t lz4_hash4(const uint8_t *p)
{
    return (lz4_read32(p) * 2654435761u) >> (32u - STFS_LZ4_HASH_LOG2);
}

static void lz4_copy_bytes(uint8_t *dst, const uint8_t *src, uint32_t n)
{
    uint32_t i;

    for (i = 0u; i < n; i++) {
        dst[i] = src[i];
    }
}

uint32_t stfs_lz4_compress_bound(uint32_t src_len)
{
    uint64_t b = (uint64_t)src_len + ((uint64_t)src_len / 255u) + 16u;

    if (b > 0xFFFFFFFFu) {
        return 0xFFFFFFFFu;
    }
    return (uint32_t)b;
}

int32_t stfs_lz4_compress(const uint8_t *src, uint32_t src_len,
                          uint8_t *dst, uint32_t dst_cap,
                          void *workspace, uint32_t workspace_bytes,
                          uint32_t *out_len)
{
    uint32_t *table;
    uint32_t h, i;
    uint32_t miss_streak = 0u;
    const uint8_t *ip, *anchor, *iend, *mflimit_plus1, *matchlimit;
    uint8_t *op, *oend;

    if (out_len == NULL) {
        return STFS_LZ4_ERR_BAD_ARG;
    }
    *out_len = 0u;
    if ((src == NULL && src_len != 0u) || dst == NULL) {
        return STFS_LZ4_ERR_BAD_ARG;
    }
    if (src_len > LZ4_MAX_INPUT) {
        return STFS_LZ4_ERR_SRC_TOO_LARGE;
    }
    if (workspace == NULL || workspace_bytes < STFS_LZ4_WORKSPACE_BYTES ||
        (((uintptr_t)workspace) & (STFS_LZ4_WORKSPACE_ALIGN - 1u)) != 0u) {
        return STFS_LZ4_ERR_WORKSPACE;
    }
    if (dst_cap < 1u) {
        return STFS_LZ4_ERR_DST_TOO_SMALL;
    }

    table = (uint32_t *)workspace;
    for (i = 0u; i < (1u << STFS_LZ4_HASH_LOG2); i++) {
        table[i] = 0u;
    }
    op = dst;
    oend = dst + dst_cap;

    if (src_len == 0u) {
        dst[0] = 0u;
        *out_len = 1u;
        return STFS_LZ4_OK;
    }

    ip = src;
    anchor = src;
    iend = src + src_len;
    matchlimit = iend;
    mflimit_plus1 = src;
    if (src_len >= (LZ4_MFLIMIT + 1u)) {
        mflimit_plus1 = iend - LZ4_MFLIMIT + 1u; /* ip < 此值 ⇔ ip <= end-12 */
        matchlimit = iend - LZ4_LASTLITERALS;    /* 匹配不得吃掉末尾 5 字节 */

        while (ip < mflimit_plus1) {
            uint32_t cand_pos;

            h = lz4_hash4(ip);
            cand_pos = table[h]; /* 存位置+1（0=空） */
            table[h] = (uint32_t)(ip - src) + 1u;

            if (STFS_LZ4_MUT_LITERAL_ONLY == 0 && cand_pos != 0u) {
                const uint8_t *cand = src + (cand_pos - 1u);
                uint32_t dist = (uint32_t)(ip - cand);

                if (dist != 0u && dist <= LZ4_MAX_OFFSET &&
                    lz4_read32(cand) == lz4_read32(ip)) {
                    uint32_t lit_len = (uint32_t)(ip - anchor);
                    uint32_t match_len = LZ4_MINMATCH;
                    uint32_t match_code;
                    uint32_t lit_tok;
                    uint32_t m_tok;
                    uint32_t rem;

                    while (ip + match_len < matchlimit &&
                           src[(uint32_t)(ip - src) + match_len] ==
                               src[(uint32_t)(cand - src) + match_len]) {
                        match_len++;
                    }
                    match_code = match_len - LZ4_MINMATCH;
                    lit_tok = (lit_len < 15u) ? lit_len : 15u;
                    m_tok = (match_code < 15u) ? match_code : 15u;

                    if ((uint32_t)(oend - op) < 1u) {
                        return STFS_LZ4_ERR_DST_TOO_SMALL;
                    }
                    *op++ = (uint8_t)((lit_tok << 4) | m_tok);
                    if (lit_tok == 15u) {
                        rem = lit_len - 15u;
                        while (rem >= 255u) {
                            if ((uint32_t)(oend - op) < 1u) {
                                return STFS_LZ4_ERR_DST_TOO_SMALL;
                            }
                            *op++ = 255u;
                            rem -= 255u;
                        }
                        if ((uint32_t)(oend - op) < 1u) {
                            return STFS_LZ4_ERR_DST_TOO_SMALL;
                        }
                        *op++ = (uint8_t)rem;
                    }
                    if ((uint32_t)(oend - op) < lit_len) {
                        return STFS_LZ4_ERR_DST_TOO_SMALL;
                    }
                    lz4_copy_bytes(op, anchor, lit_len);
                    op += lit_len;
                    if ((uint32_t)(oend - op) < 2u) {
                        return STFS_LZ4_ERR_DST_TOO_SMALL;
                    }
                    *op++ = (uint8_t)(dist & 0xFFu);
                    *op++ = (uint8_t)((dist >> 8) & 0xFFu);
                    if (m_tok == 15u) {
                        rem = match_code - 15u;
                        while (rem >= 255u) {
                            if ((uint32_t)(oend - op) < 1u) {
                                return STFS_LZ4_ERR_DST_TOO_SMALL;
                            }
                            *op++ = 255u;
                            rem -= 255u;
                        }
                        if ((uint32_t)(oend - op) < 1u) {
                            return STFS_LZ4_ERR_DST_TOO_SMALL;
                        }
                        *op++ = (uint8_t)rem;
                    }

                    ip += match_len;
                    anchor = ip;
                    miss_streak = 0u;
                    /* 标准 LZ4 fast 做法：把匹配尾前 2 字节补进哈希表。 */
                    if (ip > src + 1u) {
                        uint32_t p2 = (uint32_t)(ip - src) - 2u;
                        table[lz4_hash4(src + p2)] = p2 + 1u;
                    }
                    continue;
                }
            }
            /* 无匹配：跳过步进（标准 LZ4 的 acceleration 简化版，上限 16）。 */
            i = 1u + (miss_streak >> 6);
            if (i > 16u) {
                i = 16u;
            }
            miss_streak++;
            if ((uint32_t)(mflimit_plus1 - ip) <= i) {
                ip = mflimit_plus1;
            } else {
                ip += i;
            }
        }
    }

    /* 末序列：纯字面量（可能为整块，当块 < 13 B 或没有匹配时）。 */
    {
        uint32_t lit_len = (uint32_t)(iend - anchor);
        uint32_t lit_tok = (lit_len < 15u) ? lit_len : 15u;
        uint32_t rem;

        if ((uint32_t)(oend - op) < 1u) {
            return STFS_LZ4_ERR_DST_TOO_SMALL;
        }
        *op++ = (uint8_t)(lit_tok << 4);
        if (lit_tok == 15u) {
            rem = lit_len - 15u;
            while (rem >= 255u) {
                if ((uint32_t)(oend - op) < 1u) {
                    return STFS_LZ4_ERR_DST_TOO_SMALL;
                }
                *op++ = 255u;
                rem -= 255u;
            }
            if ((uint32_t)(oend - op) < 1u) {
                return STFS_LZ4_ERR_DST_TOO_SMALL;
            }
            *op++ = (uint8_t)rem;
        }
        if ((uint32_t)(oend - op) < lit_len) {
            return STFS_LZ4_ERR_DST_TOO_SMALL;
        }
        lz4_copy_bytes(op, anchor, lit_len);
        op += lit_len;
    }
    *out_len = (uint32_t)(op - dst);
    return STFS_LZ4_OK;
}

int32_t stfs_lz4_decompress(const uint8_t *src, uint32_t src_len,
                            uint8_t *dst, uint32_t dst_cap,
                            uint32_t *out_len)
{
    uint32_t ip = 0u;
    uint32_t op = 0u;
    uint32_t last_match_start = 0u;
    uint32_t last_lit_len = 0u;
    uint32_t had_match = 0u;
    uint32_t ended_with_literals = 0u;

    if (out_len == NULL) {
        return STFS_LZ4_ERR_BAD_ARG;
    }
    *out_len = 0u;
    if (src == NULL || dst == NULL) {
        return STFS_LZ4_ERR_BAD_ARG;
    }
    if (src_len == 0u) {
        return STFS_LZ4_ERR_BAD_STREAM;
    }

    while (ip < src_len) {
        uint8_t token = src[ip++];
        uint32_t lit_len = (uint32_t)(token >> 4);
        uint32_t match_code = (uint32_t)(token & 0x0Fu);
        uint32_t offset;
        uint32_t match_len;
        uint32_t i;

        if (lit_len == 15u) {
            uint8_t b;
            do {
                if (ip >= src_len) {
                    return STFS_LZ4_ERR_BAD_STREAM;
                }
                b = src[ip++];
                if (lit_len > 0xFFFFFFFFu - (uint32_t)b) {
                    return STFS_LZ4_ERR_BAD_STREAM;
                }
                lit_len += (uint32_t)b;
            } while (b == 255u);
        }
        if (lit_len > src_len - ip) {
            return STFS_LZ4_ERR_BAD_STREAM;
        }
        if (lit_len > dst_cap - op) {
            return STFS_LZ4_ERR_DST_TOO_SMALL;
        }
        lz4_copy_bytes(dst + op, src + ip, lit_len);
        op += lit_len;
        ip += lit_len;
        last_lit_len = lit_len;
        if (ip == src_len) {
            ended_with_literals = 1u;
            break;
        }
        if (src_len - ip < 2u) {
            return STFS_LZ4_ERR_BAD_STREAM;
        }
        offset = (uint32_t)src[ip] | ((uint32_t)src[ip + 1] << 8);
        ip += 2u;
        if (offset == 0u || offset > op) {
#if STFS_LZ4_MUT_ACCEPT_BAD_OFFSET
            /* 负对照：把非法 offset 静默改成 1（安全可解码），畸形拒绝用例必须红。 */
            offset = (op > 0u) ? 1u : 0u;
            if (offset == 0u) {
                return STFS_LZ4_ERR_BAD_STREAM;
            }
#else
            return STFS_LZ4_ERR_BAD_STREAM;
#endif
        }
        match_len = match_code + LZ4_MINMATCH;
        if (match_code == 15u) {
            uint8_t b;
            do {
                if (ip >= src_len) {
                    return STFS_LZ4_ERR_BAD_STREAM;
                }
                b = src[ip++];
                if (match_len > 0xFFFFFFFFu - (uint32_t)b) {
                    return STFS_LZ4_ERR_BAD_STREAM;
                }
                match_len += (uint32_t)b;
            } while (b == 255u);
        }
        if (match_len > dst_cap - op) {
            return STFS_LZ4_ERR_DST_TOO_SMALL;
        }
        last_match_start = op;
        had_match = 1u;
        for (i = 0u; i < match_len; i++) {
            dst[op + i] = dst[op + i - offset];
        }
        op += match_len;
    }

    if (ended_with_literals == 0u) {
        return STFS_LZ4_ERR_BAD_STREAM;
    }
#if STFS_LZ4_MUT_SKIP_END_RULES == 0
    if (had_match != 0u) {
        if (op < LZ4_MFLIMIT || last_match_start > op - LZ4_MFLIMIT) {
            return STFS_LZ4_ERR_BAD_STREAM;
        }
    }
    if (op >= LZ4_LASTLITERALS && last_lit_len < LZ4_LASTLITERALS) {
        return STFS_LZ4_ERR_BAD_STREAM;
    }
#else
    (void)last_match_start;
    (void)last_lit_len;
    (void)had_match;
#endif
#if STFS_LZ4_MUT_CORRUPT
    if (op > 0u) {
        dst[0] ^= 0xFFu;
    }
#endif
    *out_len = op;
    return STFS_LZ4_OK;
}