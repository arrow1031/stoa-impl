/*
 * cw_probe.c — **显式发起**入口（诊断探针，不是产品路径）：把普通文件压成 v4 可移交块
 * ============================================================================
 * 这一支回答判据①「产品路径消费者」：40 侧要等卷头闸门，本卡给的是 **tools 的显式入口**——
 * 人（或脚本）点名发起：「读这个文件 → 压缩 → 写新块（不动原文）→ 读回校验 → 打可移交」；
 * 不自动、不空闲触发、不删原文（那是移交卡）。产物落 `--out` 目录：
 *   <name>.ckdata   data run（页紧排，raw 页带 ≤7 B 对齐 padding）
 *   <name>.cktable  chunk table（CKI4，32 B 头 + 24 B/描述符 + 每 chunk 一个 CIX4）
 * SKIP（不可压缩/省簇不达标）时**一个字节都不写**，只打一行读数。
 *
 * 为什么探针也走真库：它是同一份 `chunk_write.c` 的调用方（不复制逻辑、不特判），
 * 所以探针的读数就是引擎的读数；探针只负责「读文件、备缓冲、打表、落产物」。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_write_internal.h"

#include "lz4_block_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROBE_MAX_TABLE  (16u * 1024u * 1024u)   /* 探针能接受的最大表缓冲（诊断用） */

static uint8_t *read_file(const char *path, uint32_t *out_len)
{
    FILE *f = fopen(path, "rb");
    long sz;
    uint8_t *buf;

    if (f == NULL) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    sz = ftell(f);
    if (sz <= 0 || (unsigned long)sz > 0x7FFFFFFFul) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = (uint8_t *)malloc((size_t)sz);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1u, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = (uint32_t)sz;
    return buf;
}

static int write_file(const char *path, const uint8_t *p, uint32_t n)
{
    FILE *f = fopen(path, "wb");

    if (f == NULL) {
        return -1;
    }
    if (n != 0u && fwrite(p, 1u, n, f) != n) {
        fclose(f);
        return -1;
    }
    fclose(f);
    return 0;
}

static const char *base_name(const char *path)
{
    const char *p = path;
    const char *base = path;

    while (*p != '\0') {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
        p++;
    }
    return base;
}

static int probe_one(const char *path, const char *out_dir, uint32_t k, uint32_t min_permille)
{
    uint32_t len = 0u;
    uint8_t *src = read_file(path, &len);
    uint8_t *data;
    uint8_t *table;
    uint8_t *scratch;
    uint8_t *page_buf;
    uint8_t *ws_raw;
    void *ws;
    stfs_cw_options_t o;
    stfs_cw_io_t io;
    stfs_cw_result_t r;
    uint32_t table_need;
    uint32_t data_cap;
    int32_t rc;
    const char *name;

    if (src == NULL) {
        printf("FILE %s ERROR cannot-read\n", path);
        return 1;
    }
    name = base_name(path);
    table_need = stfs_cw_table_bytes_needed(len, k);
    if (table_need == 0u || table_need > PROBE_MAX_TABLE) {
        printf("FILE %s ERROR table-too-big need=%u\n", name, (unsigned)table_need);
        free(src);
        return 1;
    }
    data_cap = stfs_cw_data_bytes_max(len);
    data = (uint8_t *)malloc(data_cap ? data_cap : 1u);
    table = (uint8_t *)malloc(table_need);
    scratch = (uint8_t *)malloc(STFS_CW_SCRATCH_BYTES);
    page_buf = (uint8_t *)malloc(STFS_CW_PAGE_BYTES);
    ws_raw = (uint8_t *)malloc((size_t)STFS_LZ4_WORKSPACE_BYTES + 4u);
    if (data == NULL || table == NULL || scratch == NULL || page_buf == NULL ||
        ws_raw == NULL) {
        printf("FILE %s ERROR out-of-memory\n", name);
        free(src);
        free(data);
        free(table);
        free(scratch);
        free(page_buf);
        free(ws_raw);
        return 1;
    }
    ws = (void *)(((uintptr_t)ws_raw + 3u) & ~(uintptr_t)3u);
    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.chunk_pages = k;
    o.min_saving_permille = min_permille;
    memset(&io, 0, sizeof(io));
    io.data_out = data;
    io.data_cap = data_cap;
    io.table_out = table;
    io.table_cap = table_need;
    io.scratch = scratch;
    io.scratch_cap = STFS_CW_SCRATCH_BYTES;
    io.page_buf = page_buf;
    io.page_buf_cap = STFS_CW_PAGE_BYTES;
    io.lz4_workspace = ws;
    io.lz4_workspace_bytes = STFS_LZ4_WORKSPACE_BYTES;

    rc = stfs_cw_compress(src, len, &o, &io, &r);
    printf("FILE %-42s size=%8u k=%u verdict=%-10s pages=%5u chunks=%5u raw=%5u comp=%5u pad=%3u"
           " data=%9u table=%7u clusters=%7u/%7u saved=%4u%%o verify=%5u maxcl=%u handoff=%u crc=%08x\n",
           name, (unsigned)len, (unsigned)k,
           (rc == STFS_CW_OK) ? "COMPRESSED" : ((rc == STFS_CW_SKIP) ? "SKIP" : "ERROR"),
           (unsigned)r.page_count, (unsigned)r.chunk_count, (unsigned)r.raw_pages,
           (unsigned)r.comp_pages, (unsigned)r.padded_pages, (unsigned)r.data_bytes,
           (unsigned)r.table_bytes, (unsigned)r.data_clusters, (unsigned)r.orig_clusters,
           (unsigned)r.saved_permille, (unsigned)r.verify_pages,
           (unsigned)r.max_read_clusters, (unsigned)r.handoff_ready,
           (unsigned)r.source_crc32c);
    if (rc == STFS_CW_OK && out_dir != NULL) {
        char path_data[1024];
        char path_table[1024];

        snprintf(path_data, sizeof(path_data), "%s/%s.ckdata", out_dir, name);
        snprintf(path_table, sizeof(path_table), "%s/%s.cktable", out_dir, name);
        if (write_file(path_data, data, r.data_bytes) != 0 ||
            write_file(path_table, table, r.table_bytes) != 0) {
            printf("FILE %s ERROR cannot-write-artifacts\n", name);
            rc = STFS_CW_ERR_NO_SPACE;
        } else {
            printf("      -> %s (%u B) + %s (%u B)\n", path_data, (unsigned)r.data_bytes,
                   path_table, (unsigned)r.table_bytes);
        }
    }
    free(src);
    free(data);
    free(table);
    free(scratch);
    free(page_buf);
    free(ws_raw);
    return (rc == STFS_CW_OK || rc == STFS_CW_SKIP) ? 0 : 1;
}

int main(int argc, char **argv)
{
    const char *out_dir = NULL;
    uint32_t k = 4u;
    uint32_t min_permille = STFS_CW_DEFAULT_MIN_SAVING_PERMILLE;
    int files = 0;
    int bad = 0;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (strcmp(argv[i], "--k") == 0 && i + 1 < argc) {
            k = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--min-permille") == 0 && i + 1 < argc) {
            min_permille = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (argv[i][0] == '-' && argv[i][1] == '-') {
            printf("usage: cw_probe [--out DIR] [--k N] [--min-permille N] FILE...\n");
            return 2;
        } else {
            files++;
            bad |= probe_one(argv[i], out_dir, k, min_permille);
        }
    }
    if (files == 0) {
        printf("usage: cw_probe [--out DIR] [--k N] [--min-permille N] FILE...\n");
        return 2;
    }
    return (bad == 0) ? 0 : 1;
}
