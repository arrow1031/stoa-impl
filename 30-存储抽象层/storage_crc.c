/*
 * storage_crc.c — 簇头 CRC32C 与位图记录校验和（开发包 30 交付物）
 * ============================================================================
 *
 * 分工（开发包 30 关键设计点 1）：
 *   - **CRC32C 本体**复用包 20 的 `stfs_sp_crc32c()`（Castagnoli，反射
 *     0x82F63B78，init/xor 0xFFFFFFFF；有 SSE4.2 走硬件指令，否则表驱动），
 *     其两条路径已由 AC-20.13 用 12 组向量交叉验证。本文件**不重写多项式**
 *     ——开发包 30 常见坑 2 点名过这件事，两份实现是漂移的温床。
 *   - 本文件负责的是**格式纪律**：覆盖哪一段字节、校验和放在哪、
 *     小端怎么读写、端序怎么判。这些是包 30 的磁盘格式（stfs_storage_layout.h）。
 *
 * 为什么小端读写要自己写（而不是把 uint32_t 强转指针）：
 *   - 强转会引入对齐与严格别名两类未定义行为，且让代码在宿主端序 ≠ 小端时
 *     静默错读——"绝不静默错读"是本项目反复强调的纪律；
 *   - 展开成 4 个字节运算后，行为与宿主端序无关，可读性也更好。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "storage.h"

/* ------------------------------------------------------------------ */
/* 端序与小端读写                                                      */
/* ------------------------------------------------------------------ */

int stfs_st_host_is_little_endian(void)
{
    const uint16_t probe = 0x0001u;
    const uint8_t *bytes = (const uint8_t *)(const void *)&probe;
    return bytes[0] == 0x01u;
}

uint32_t stfs_st_read_u32le(const uint8_t *p)
{
    if (p == NULL) {
        return 0u;
    }
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

void stfs_st_write_u32le(uint8_t *p, uint32_t v)
{
    if (p == NULL) {
        return;
    }
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* ------------------------------------------------------------------ */
/* 簇头                                                                */
/* ------------------------------------------------------------------ */

uint32_t stfs_st_cluster_crc(const uint8_t *cluster, uint32_t cluster_size)
{
    if (cluster == NULL || cluster_size <= STFS_STORAGE_CLUSTER_HEAD_BYTES) {
        return 0u;
    }
    return stfs_sp_crc32c(cluster + STFS_STORAGE_CLUSTER_HEAD_BYTES,
                          (size_t)(cluster_size - STFS_STORAGE_CLUSTER_HEAD_BYTES));
}

void stfs_st_cluster_seal(uint8_t *cluster, uint32_t cluster_size)
{
    if (cluster == NULL || cluster_size <= STFS_STORAGE_CLUSTER_HEAD_BYTES) {
        return;
    }
    /* v1 的 flags 必须为 0；它不在 CRC 覆盖范围内（CRC 只覆盖载荷），
     * 因此必须在落盘前显式清零，不能靠"缓冲区恰好是干净的"。 */
    stfs_st_write_u32le(cluster, 0u);
    stfs_st_write_u32le(cluster + 4, 0u);
    stfs_st_write_u32le(cluster, stfs_st_cluster_crc(cluster, cluster_size));
}

int stfs_st_cluster_verify(const uint8_t *cluster, uint32_t cluster_size)
{
    uint32_t stored;
    uint32_t actual;

    if (cluster == NULL || cluster_size <= STFS_STORAGE_CLUSTER_HEAD_BYTES) {
        return 0;
    }
    stored = stfs_st_read_u32le(cluster);
    actual = stfs_st_cluster_crc(cluster, cluster_size);
    return stored == actual ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* 位图头部与分片                                                      */
/* ------------------------------------------------------------------ */

/*
 * CRC 覆盖范围是"crc32c 字段之前的所有字节"（与包 20 的磁盘结构同一约定）。
 * 结构体里的对齐填充与保留区因此**必须先整体清零**再填字段，
 * 否则同一份逻辑内容会算出两个不同的 CRC（跨进程/跨版本不可复现）。
 * 本包的写路径一律 memset 后填字段（见 storage_badsector.c）。
 */

uint32_t stfs_st_bitmap_header_crc(const stfs_storage_bitmap_header_t *h)
{
    if (h == NULL) {
        return 0u;
    }
    return stfs_sp_crc32c((const uint8_t *)(const void *)h,
                          offsetof(stfs_storage_bitmap_header_t, crc32c));
}

uint32_t stfs_st_bitmap_shard_crc(const stfs_storage_bitmap_shard_t *s)
{
    if (s == NULL) {
        return 0u;
    }
    return stfs_sp_crc32c((const uint8_t *)(const void *)s,
                          offsetof(stfs_storage_bitmap_shard_t, crc32c));
}
