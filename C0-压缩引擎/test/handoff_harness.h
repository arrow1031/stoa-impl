/*
 * handoff_harness.h — 移交协议的**宿主侧内存簇存储**（测试/探针共用的脚手架，不是产品路径）
 * ============================================================================
 * 它把 chunk_handoff_internal.h 的 stfs_ch_store_t 全部回调实现成一块内存里的簇数组：
 *   · 簇 4096 B = 8 B 头（恒 0）+ 4088 B 载荷；data run / chunk table 按 4088 载荷紧排；
 *   · 文件条目：map_version 0 = 原文 run（簇数组里紧排 4088/簇），3 = chunk 表 + data run；
 *   · 分配：首次适配找连续空闲簇；alloc_run 按 (job_id, role) 记账（幂等），free_job_run 释放；
 *   · 掉电注入：每个回调一进来计数，命中 crash_at 就**不执行**、返回 STFS_CH_STORE_CRASH；
 *     命中 fail_at 返回 -5（普通 I/O 失败）；
 *   · Journal：单条 96 B；write 直接覆盖（模拟已落盘）。
 * 它只模拟「簇位图 + 文件映射 + 日志」三样持久状态，验证移交协议的幂等/回滚/哈希不变。
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef STFS_HANDOFF_HARNESS_H
#define STFS_HANDOFF_HARNESS_H

#include "chunk_handoff_internal.h"
#include "chunk_read_internal.h"
#include "lz4_block_internal.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define HV_CLUSTER_BYTES 4096u
#define HV_PAYLOAD       4088u
#define HV_MAX_ALLOCS    4u

typedef struct {
    uint32_t active;
    uint64_t job;
    uint32_t role;
    uint64_t first;
    uint32_t n;
} hv_alloc_t;

typedef struct {
    uint8_t *mem;              /* nclusters * 4096 */
    uint8_t *used;             /* nclusters (0/1) */
    uint32_t nclusters;
    uint32_t used_count;
    uint32_t ops;
    uint32_t crash_at;
    uint32_t fail_at;
    uint32_t journal_writes;
    uint8_t  journal[STFS_CH_JOURNAL_BYTES];
    uint32_t journal_len;
    hv_alloc_t al[HV_MAX_ALLOCS];
    /* 文件条目 */
    uint32_t map_version;
    uint64_t orig_first;
    uint32_t orig_clusters;
    uint64_t data_first;
    uint32_t data_clusters;
    uint32_t data_bytes;
    uint64_t table_first;
    uint32_t table_clusters;
    uint32_t table_bytes;
    uint32_t file_size;
    uint32_t chunk_pages;
    uint64_t committed_job;
    uint32_t double_frees;
} hv_t;

static inline uint32_t hv_crc32c(const uint8_t *p, uint32_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i;
    uint32_t b;
    for (i = 0u; i < n; i++) {
        crc ^= (uint32_t)p[i];
        for (b = 0u; b < 8u; b++) {
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static inline int hv_init(hv_t *h, uint32_t nclusters)
{
    memset(h, 0, sizeof(*h));
    h->nclusters = nclusters;
    h->mem = (uint8_t *)calloc((size_t)nclusters, HV_CLUSTER_BYTES);
    h->used = (uint8_t *)calloc((size_t)nclusters, 1u);
    if (h->mem == NULL || h->used == NULL) {
        return -1;
    }
    return 0;
}

static inline void hv_destroy(hv_t *h)
{
    free(h->mem);
    free(h->used);
    h->mem = NULL;
    h->used = NULL;
}

/* 在簇位图里写一个 run 的字节（4088/簇；簇头 8 B 清零）。 */
static inline void hv_put_run(hv_t *h, uint64_t first, uint32_t n, const uint8_t *bytes, uint32_t count)
{
    uint32_t c;
    uint32_t off = 0u;
    for (c = 0u; c < n; c++) {
        uint8_t *cl = h->mem + (size_t)(first + c) * HV_CLUSTER_BYTES;
        uint32_t take = count - off;
        memset(cl, 0, HV_CLUSTER_BYTES);
        if (take > HV_PAYLOAD) { take = HV_PAYLOAD; }
        if (take > 0u) { memcpy(cl + 8u, bytes + off, take); }
        off += take;
    }
}

static inline void hv_get_run(hv_t *h, uint64_t first, uint32_t n, uint8_t *bytes, uint32_t count)
{
    uint32_t c;
    uint32_t off = 0u;
    for (c = 0u; c < n; c++) {
        const uint8_t *cl = h->mem + (size_t)(first + c) * HV_CLUSTER_BYTES;
        uint32_t take = count - off;
        if (take > HV_PAYLOAD) { take = HV_PAYLOAD; }
        if (take > 0u) { memcpy(bytes + off, cl + 8u, take); }
        off += take;
    }
}

/* 装载一份原文：占簇 [0, orig_clusters)，map_version = 0。 */
static inline void hv_load(hv_t *h, const uint8_t *src, uint32_t size, uint32_t chunk_pages)
{
    uint32_t orig = (uint32_t)(((uint64_t)size + HV_PAYLOAD - 1u) / HV_PAYLOAD);
    uint32_t i;
    memset(h->mem, 0, (size_t)h->nclusters * HV_CLUSTER_BYTES);
    memset(h->used, 0, (size_t)h->nclusters);
    memset(h->journal, 0, sizeof(h->journal));
    memset(h->al, 0, sizeof(h->al));
    h->ops = 0u; h->crash_at = 0u; h->fail_at = 0u;
    h->journal_writes = 0u; h->journal_len = 0u;
    h->double_frees = 0u;
    h->map_version = 0u;
    h->orig_first = 0ull;
    h->orig_clusters = orig;
    h->data_first = 0ull; h->data_clusters = 0u; h->data_bytes = 0u;
    h->table_first = 0ull; h->table_clusters = 0u; h->table_bytes = 0u;
    h->file_size = size;
    h->chunk_pages = chunk_pages;
    h->committed_job = 0ull;
    for (i = 0u; i < orig; i++) { h->used[i] = 1u; }
    h->used_count = orig;
    hv_put_run(h, 0ull, orig, src, size);
}

static inline uint32_t hv_used_in_range(const hv_t *h, uint64_t first, uint32_t n)
{
    uint32_t i;
    uint32_t cnt = 0u;
    for (i = 0u; i < n; i++) {
        if (h->used[first + i] != 0u) { cnt++; }
    }
    return cnt;
}

static inline int32_t hv_gate(hv_t *h)
{
    h->ops++;
    if (h->crash_at != 0u && h->ops == h->crash_at) {
        return STFS_CH_STORE_CRASH;
    }
    if (h->fail_at != 0u && h->ops == h->fail_at) {
        return -5;
    }
    return 0;
}

static inline int32_t hv_src_read(void *ctx, uint64_t job_id, uint32_t off, uint8_t *buf, uint32_t len)
{
    hv_t *h = (hv_t *)ctx;
    int32_t g = hv_gate(h);
    (void)job_id;
    if (g != 0) { return g; }
    if (off != 0u || len != h->file_size) { return -9; }   /* 本 harness 只支持整文件读 */
    hv_get_run(h, h->orig_first, h->orig_clusters, buf, h->file_size);
    return 0;
}

static inline int32_t hv_alloc_run(void *ctx, uint64_t job_id, uint32_t role, uint32_t n,
                                   uint64_t *first)
{
    hv_t *h = (hv_t *)ctx;
    int32_t g = hv_gate(h);
    uint32_t i;
    uint32_t j;
    if (g != 0) { return g; }
    for (i = 0u; i < HV_MAX_ALLOCS; i++) {
        if (h->al[i].active != 0u && h->al[i].job == job_id && h->al[i].role == role) {
            *first = h->al[i].first;   /* 幂等：同一 (job, role) 重试返回同一 run */
            return 0;
        }
    }
    for (i = 0u; i + n <= h->nclusters; i++) {
        uint32_t ok = 1u;
        for (j = 0u; j < n; j++) {
            if (h->used[i + j] != 0u) { ok = 0u; break; }
        }
        if (ok == 0u) { continue; }
        for (j = 0u; j < n; j++) { h->used[i + j] = 1u; }
        h->used_count += n;
        for (j = 0u; j < HV_MAX_ALLOCS; j++) {
            if (h->al[j].active == 0u) {
                h->al[j].active = 1u;
                h->al[j].job = job_id;
                h->al[j].role = role;
                h->al[j].first = (uint64_t)i;
                h->al[j].n = n;
                break;
            }
        }
        *first = (uint64_t)i;
        return 0;
    }
    return -10;   /* 没有连续空闲簇 */
}

static inline int32_t hv_free_job_run(void *ctx, uint64_t job_id, uint32_t role)
{
    hv_t *h = (hv_t *)ctx;
    int32_t g = hv_gate(h);
    uint32_t i;
    uint32_t j;
    if (g != 0) { return g; }
    for (i = 0u; i < HV_MAX_ALLOCS; i++) {
        if (h->al[i].active != 0u && h->al[i].job == job_id && h->al[i].role == role) {
            for (j = 0u; j < h->al[i].n; j++) {
                uint32_t c = (uint32_t)(h->al[i].first + j);
                if (h->used[c] != 0u) { h->used[c] = 0u; h->used_count--; }
            }
            h->al[i].active = 0u;
            return 0;
        }
    }
    return 0;   /* 幂等：没有就 no-op */
}

static inline int32_t hv_free_run(void *ctx, uint64_t first, uint32_t n)
{
    hv_t *h = (hv_t *)ctx;
    int32_t g = hv_gate(h);
    uint32_t i;
    if (g != 0) { return g; }
    for (i = 0u; i < n; i++) {
        uint32_t c = (uint32_t)(first + i);
        if (c >= h->nclusters) { return -8; }
        if (h->used[c] != 0u) {
            h->used[c] = 0u;
            h->used_count--;
        } else {
            h->double_frees++;   /* 幂等：已空闲的再释放只计数、不损坏位图 */
        }
    }
    return 0;
}

static inline int32_t hv_write_run(void *ctx, uint64_t first, uint32_t n,
                                   const uint8_t *bytes, uint32_t byte_count)
{
    hv_t *h = (hv_t *)ctx;
    int32_t g = hv_gate(h);
    if (g != 0) { return g; }
    if ((uint64_t)first + n > h->nclusters) { return -8; }
    if (byte_count > n * HV_PAYLOAD) { return -9; }
    hv_put_run(h, first, n, bytes, byte_count);
    return 0;
}

static inline int32_t hv_read_run(void *ctx, uint64_t first, uint32_t n,
                                  uint8_t *bytes, uint32_t byte_count)
{
    hv_t *h = (hv_t *)ctx;
    int32_t g = hv_gate(h);
    if (g != 0) { return g; }
    if ((uint64_t)first + n > h->nclusters) { return -8; }
    if (byte_count > n * HV_PAYLOAD) { return -9; }
    hv_get_run(h, first, n, bytes, byte_count);
    return 0;
}

static inline int32_t hv_commit_map(void *ctx, const stfs_ch_newmap_t *m, const stfs_ch_job_t *j)
{
    hv_t *h = (hv_t *)ctx;
    int32_t g = hv_gate(h);
    if (g != 0) { return g; }
    if (m->job_id != j->job_id) { return -9; }
    h->map_version = 3u;
    h->data_first = m->data_first_cluster;
    h->data_clusters = m->data_clusters;
    h->data_bytes = m->data_bytes;
    h->table_first = m->table_first_cluster;
    h->table_clusters = m->table_clusters;
    h->table_bytes = m->table_bytes;
    h->file_size = m->file_size;
    h->chunk_pages = m->chunk_pages;
    h->committed_job = m->job_id;
    return 0;
}

static inline int32_t hv_map_is_new(void *ctx, const stfs_ch_newmap_t *m, int32_t *is_new)
{
    hv_t *h = (hv_t *)ctx;
    int32_t g = hv_gate(h);
    if (g != 0) { return g; }
    *is_new = (h->map_version == 3u && h->committed_job == m->job_id &&
               h->data_first == m->data_first_cluster &&
               h->table_first == m->table_first_cluster &&
               h->file_size == m->file_size &&
               h->data_bytes == m->data_bytes && h->table_bytes == m->table_bytes) ? 1 : 0;
    return 0;
}

static inline int32_t hv_journal_read(void *ctx, uint8_t *buf, uint32_t cap, uint32_t *len)
{
    hv_t *h = (hv_t *)ctx;
    int32_t g = hv_gate(h);
    if (g != 0) { return g; }
    if (h->journal_len == 0u) { *len = 0u; return 0; }
    if (cap < h->journal_len) { return -9; }
    memcpy(buf, h->journal, h->journal_len);
    *len = h->journal_len;
    return 0;
}

static inline int32_t hv_journal_write(void *ctx, const uint8_t *buf, uint32_t len)
{
    hv_t *h = (hv_t *)ctx;
    int32_t g = hv_gate(h);
    if (g != 0) { return g; }
    if (len != STFS_CH_JOURNAL_BYTES) { return -9; }
    memcpy(h->journal, buf, len);
    h->journal_len = len;
    h->journal_writes++;
    return 0;
}

static inline void hv_store(hv_t *h, stfs_ch_store_t *st)
{
    memset(st, 0, sizeof(*st));
    st->ctx = h;
    st->src_read = hv_src_read;
    st->alloc_run = hv_alloc_run;
    st->free_job_run = hv_free_job_run;
    st->free_run = hv_free_run;
    st->write_run = hv_write_run;
    st->read_run = hv_read_run;
    st->commit_map = hv_commit_map;
    st->map_is_new = hv_map_is_new;
    st->journal_read = hv_journal_read;
    st->journal_write = hv_journal_write;
}

/* 按文件当前映射读出整份逻辑文件（map0=原文 run；map3=解压读侧）。返回 0 成功。 */
static inline int32_t hv_read_file(hv_t *h, uint8_t *out, uint32_t cap)
{
    if (cap < h->file_size) { return -1; }
    if (h->map_version == 0u) {
        hv_get_run(h, h->orig_first, h->orig_clusters, out, h->file_size);
        return 0;
    }
    if (h->map_version == 3u) {
        uint8_t *dbuf = (uint8_t *)malloc(h->data_bytes ? h->data_bytes : 1u);
        uint8_t *tbuf = (uint8_t *)malloc(h->table_bytes ? h->table_bytes : 1u);
        uint8_t scratch[STFS_CR_PAGE_BYTES];
        stfs_cr_t cr;
        uint32_t got = 0u;
        int32_t rc;
        if (dbuf == NULL || tbuf == NULL) { free(dbuf); free(tbuf); return -2; }
        hv_get_run(h, h->data_first, h->data_clusters, dbuf, h->data_bytes);
        hv_get_run(h, h->table_first, h->table_clusters, tbuf, h->table_bytes);
        rc = stfs_cr_open(tbuf, h->table_bytes, (uint64_t)h->file_size,
                          (uint64_t)h->data_bytes, &cr);
        if (rc == STFS_CR_OK) {
            rc = stfs_cr_read(&cr, dbuf, h->data_bytes, 0u, h->file_size, out, cap,
                              scratch, &got);
        }
        free(dbuf);
        free(tbuf);
        if (rc != STFS_CR_OK) { return rc; }
        return (got == h->file_size) ? 0 : -3;
    }
    return -4;
}

/* 持久状态指纹：位图 + 文件条目 + journal + 已用簇的载荷区（用于「中断后重跑结果一致」）。 */
static inline uint32_t hv_state_hash(const hv_t *h)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint8_t ent[80];
    uint32_t i;
    uint32_t b;
    memset(ent, 0, sizeof(ent));
    ent[0] = (uint8_t)h->map_version;
    for (i = 0u; i < 8u; i++) { ent[8u + i] = (uint8_t)((h->orig_first >> (8u * i)) & 0xFFu); }
    for (i = 0u; i < 4u; i++) { ent[16u + i] = (uint8_t)((h->orig_clusters >> (8u * i)) & 0xFFu); }
    for (i = 0u; i < 8u; i++) { ent[20u + i] = (uint8_t)((h->data_first >> (8u * i)) & 0xFFu); }
    for (i = 0u; i < 4u; i++) { ent[28u + i] = (uint8_t)((h->data_clusters >> (8u * i)) & 0xFFu); }
    for (i = 0u; i < 4u; i++) { ent[32u + i] = (uint8_t)((h->data_bytes >> (8u * i)) & 0xFFu); }
    for (i = 0u; i < 8u; i++) { ent[36u + i] = (uint8_t)((h->table_first >> (8u * i)) & 0xFFu); }
    for (i = 0u; i < 4u; i++) { ent[44u + i] = (uint8_t)((h->table_clusters >> (8u * i)) & 0xFFu); }
    for (i = 0u; i < 4u; i++) { ent[48u + i] = (uint8_t)((h->table_bytes >> (8u * i)) & 0xFFu); }
    for (i = 0u; i < 4u; i++) { ent[52u + i] = (uint8_t)((h->file_size >> (8u * i)) & 0xFFu); }
    for (i = 0u; i < 4u; i++) { ent[56u + i] = (uint8_t)((h->chunk_pages >> (8u * i)) & 0xFFu); }
    for (i = 0u; i < 8u; i++) { ent[60u + i] = (uint8_t)((h->committed_job >> (8u * i)) & 0xFFu); }
    /* crc 更新（与 hv_crc32c 同口径，但要连续喂多段） */
    for (i = 0u; i < h->nclusters; i++) {
        crc ^= (uint32_t)h->used[i];
        for (b = 0u; b < 8u; b++) { crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u))); }
    }
    for (i = 0u; i < 80u; i++) {
        crc ^= (uint32_t)ent[i];
        for (b = 0u; b < 8u; b++) { crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u))); }
    }
    for (i = 0u; i < h->journal_len; i++) {
        crc ^= (uint32_t)h->journal[i];
        for (b = 0u; b < 8u; b++) { crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u))); }
    }
    for (i = 0u; i < h->nclusters; i++) {
        if (h->used[i] != 0u) {
            const uint8_t *p = h->mem + (size_t)i * HV_CLUSTER_BYTES;
            uint32_t k;
            for (k = 0u; k < HV_CLUSTER_BYTES; k++) {
                crc ^= (uint32_t)p[k];
                for (b = 0u; b < 8u; b++) { crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u))); }
            }
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

#endif /* STFS_HANDOFF_HARNESS_H */
