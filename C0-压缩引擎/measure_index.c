/*
 * measure_index.c — v4 页级 chunk 索引测量（宿主 CLI；只读，不改盘上状态）
 * ============================================================================
 * 用真实文件模拟 v4：page = 4096 B，chunk = N 页（N ∈ {1,2,4,8}）。每页独立 LZ4：
 *   out_len < page_len ⇒ 存 LZ4 stream；否则存 raw page；每页一条 4 B 索引条目。
 * data 区按 4088 B/簇（v4 压缩 chunk 不再有 16 B 块头，只留 8 B 簇头）打包；
 * 索引表按提案放在 metadata side table（32 B 表头 + 24 B/chunk descriptor + 24+4N B/chunk 条目），
 * 每个文件可复用它原有的 1 个 v3 映射簇 ⇒ 新增 metadata 簇 = max(0, ceil(index_bytes/4088)-1)。
 *
 * 读出：
 *   · 省簇：baseline = ceil(file_len/4072)（今日数据簇），after = data 簇 + index 新增簇
 *   · 随机 4 KiB **对齐**读：每页 range len ≤4096，4088 B/簇 ⇒ 几何上至多 2 簇；实测分布
 *   · 非对齐 4 KiB 读（跨页）单独记，可能 >2（需要 P3 读路径/调用方按页对齐）
 *   · 压缩页/raw 页计数、索引字节、耗时/吞吐、索引编解码耗时
 *
 * 变异：STFS_CI_MUT_WHOLE_CHUNK=1 时 locate 返回整 chunk ⇒ 对齐读放大 = stored_clusters >2，
 *       test_chunk_index 的 test_index_read_amp 必红（本工具不内置变异）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_index_internal.h"
#include "lz4_block_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#define FSEEK64 _fseeki64
#define FTELL64 _ftelli64
#else
#include <time.h>
#define FSEEK64 fseeko
#define FTELL64 ftello
#endif

#define MAX_CHUNKS 8
#define AMP_HIST_MAX 32u
#define CLUSTER_PAYLOAD 4088u
#define BASELINE_PAYLOAD 4072u
#define INLINE_LIMIT 1992u
#define INDEX_TABLE_HEADER_BYTES 32u
#define INDEX_CHUNK_DESC_BYTES 24u
#define MEASURE_INDEX_SCHEMA "stfs-compress-index-readout-v1"

typedef struct {
    uint32_t chunk_pages;
    uint64_t files_modeled;
    uint64_t chunks;
    uint64_t pages;
    uint64_t logical_bytes;
    uint64_t baseline_clusters;
    uint64_t data_clusters_after;
    uint64_t index_extra_clusters;
    uint64_t clusters_after;
    uint64_t compressed_pages;
    uint64_t raw_pages;
    uint64_t page_input_bytes;
    uint64_t page_stored_bytes;
    uint64_t index_bytes;
    uint64_t comp_ns;
    uint64_t decomp_ns;
    uint64_t index_ns;
    uint64_t amp_hist[AMP_HIST_MAX];
    uint64_t amp_reads;
    uint64_t amp_sum;
    uint64_t uamp_hist[AMP_HIST_MAX];
    uint64_t uamp_reads;
    uint64_t uamp_sum;
} istats_t;

static uint64_t now_ns(void)
{
#ifdef _WIN32
    static LARGE_INTEGER freq;
    static int init = 0;
    LARGE_INTEGER c;
    if (!init) { QueryPerformanceFrequency(&freq); init = 1; }
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

#ifdef _WIN32
static FILE *open_utf8(const char *path, int write_mode)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t *w;
    FILE *f;
    if (n <= 0) { return NULL; }
    w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (w == NULL) { return NULL; }
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w, n) == 0) { free(w); return NULL; }
    f = _wfopen(w, write_mode ? L"wb" : L"rb");
    free(w);
    return f;
}
#else
static FILE *open_utf8(const char *path, int write_mode)
{
    return fopen(path, write_mode ? "wb" : "rb");
}
#endif

static int read_file_utf8(const char *path, uint8_t **out_buf, uint64_t *out_len)
{
    FILE *f = open_utf8(path, 0);
    int64_t sz;
    uint8_t *buf;
    size_t got;

    if (f == NULL) { return -1; }
    if (FSEEK64(f, 0, SEEK_END) != 0) { fclose(f); return -2; }
    sz = (int64_t)FTELL64(f);
    if (sz < 0 || FSEEK64(f, 0, SEEK_SET) != 0) { fclose(f); return -2; }
    buf = (uint8_t *)malloc(sz > 0 ? (size_t)sz : 1u);
    if (buf == NULL) { fclose(f); return -3; }
    got = (sz > 0) ? fread(buf, 1u, (size_t)sz, f) : 0u;
    fclose(f);
    if (got != (size_t)sz) { free(buf); return -4; }
    *out_buf = buf;
    *out_len = (uint64_t)sz;
    return 0;
}

static int parse_chunk_list(const char *s, uint32_t *ks, int *kcount)
{
    int n = 0;
    const char *p = s;
    while (*p != '\0' && n < MAX_CHUNKS) {
        char *end = NULL;
        unsigned long v = strtoul(p, &end, 10);
        if (end == p || v < 1ul || v > 8ul) { return -1; }
        ks[n++] = (uint32_t)v;
        if (*end == ',') { p = end + 1; }
        else if (*end == '\0') { break; }
        else { return -1; }
    }
    if (n == 0) { return -1; }
    *kcount = n;
    return 0;
}

static void trim_crlf(char *line)
{
    size_t n = strlen(line);
    while (n > 0u && (line[n - 1u] == '\n' || line[n - 1u] == '\r')) { line[--n] = '\0'; }
}

static uint64_t ceil_div_u64(uint64_t a, uint64_t b)
{
    return (a + b - 1u) / b;
}

static double pct(double num, double den)
{
    return (den > 0.0) ? (100.0 * num / den) : 0.0;
}

static double saved_pct_u64(uint64_t before, uint64_t after)
{
    if (before == 0u) { return 0.0; }
    if (after >= before) { return -pct((double)(after - before), (double)before); }
    return pct((double)(before - after), (double)before);
}

static void hist_add(uint64_t *hist, uint64_t *reads, uint64_t *sum, uint32_t amp)
{
    if (amp >= AMP_HIST_MAX) { amp = AMP_HIST_MAX - 1u; }
    hist[amp]++;
    (*reads)++;
    *sum += amp;
}

static void hist_summary(const uint64_t *hist, uint64_t reads, uint64_t sum,
                         double *avg, int *p95, int *mx)
{
    uint64_t target, cum = 0u;
    uint32_t a;

    *avg = reads ? ((double)sum / (double)reads) : 0.0;
    *p95 = 0;
    *mx = 0;
    if (reads == 0u) { return; }
    target = (reads * 95u + 99u) / 100u;
    for (a = 0u; a < AMP_HIST_MAX; a++) {
        if (hist[a] != 0u) { *mx = (int)a; }
        cum += hist[a];
        if (*p95 == 0 && cum >= target) { *p95 = (int)a; }
    }
}

static int process_file(const uint8_t *data, uint64_t len,
                        const uint32_t *ks, int kcount, istats_t *stats,
                        uint8_t *stored_buf, uint8_t *comp_buf, uint8_t *dec_buf,
                        void *ws, char *errbuf, size_t errcap)
{
    uint64_t baseline = ceil_div_u64(len, BASELINE_PAYLOAD);
    int ki;

    for (ki = 0; ki < kcount; ki++) {
        istats_t *s = &stats[ki];
        uint32_t n = ks[ki];
        uint64_t chunk_bytes = (uint64_t)n * STFS_CI_PAGE_BYTES;
        uint64_t off = 0u;

        s->baseline_clusters += baseline;
        if (len <= INLINE_LIMIT) {
            s->data_clusters_after += baseline;
            s->clusters_after += baseline;
            continue;
        }
        s->files_modeled++;
        {
        uint64_t file_index_bytes = INDEX_TABLE_HEADER_BYTES;
        uint64_t file_stored_bytes = 0u;
        while (off < len) {
            uint64_t chunk_len = len - off;
            uint64_t chunk_base = file_stored_bytes;
            uint32_t page_count = 0u;
            uint32_t p;
            uint32_t idx_len = 0u;
            uint64_t t0, t1;
            uint8_t idx_buf[STFS_CI_HEADER_BYTES + STFS_CI_MAX_PAGES * STFS_CI_ENTRY_BYTES];
            stfs_ci_page_t pages[STFS_CI_MAX_PAGES];
            stfs_ci_view_t view;
            stfs_ci_chunk_t chunk;
            int32_t rc;

            if (chunk_len > chunk_bytes) { chunk_len = chunk_bytes; }
            page_count = (uint32_t)ceil_div_u64(chunk_len, STFS_CI_PAGE_BYTES);
            if (page_count < 1u || page_count > n || page_count > STFS_CI_MAX_PAGES) {
                snprintf(errbuf, errcap, "bad page_count %u", page_count);
                return -1;
            }
            memset(pages, 0, sizeof(pages));
            for (p = 0u; p < page_count; p++) {
                uint64_t remain = chunk_len - (uint64_t)p * STFS_CI_PAGE_BYTES;
                uint32_t plen = (remain < STFS_CI_PAGE_BYTES) ? (uint32_t)remain : STFS_CI_PAGE_BYTES;
                const uint8_t *pp = data + off + (uint64_t)p * STFS_CI_PAGE_BYTES;
                uint32_t clen = 0u;
                uint32_t bound = stfs_lz4_compress_bound(plen);
                int use_raw;

                if (bound > STFS_CI_PAGE_BYTES * 2u) {
                    snprintf(errbuf, errcap, "lz4 bound too big");
                    return -1;
                }
                t0 = now_ns();
                rc = stfs_lz4_compress(pp, plen, comp_buf, bound, ws, STFS_LZ4_WORKSPACE_BYTES, &clen);
                t1 = now_ns();
                s->comp_ns += (t1 - t0);
                if (rc != STFS_LZ4_OK) {
                    snprintf(errbuf, errcap, "lz4 compress rc=%d page=%u", (int)rc, p);
                    return -1;
                }
                /* 压缩页必须 ≤4088 B，否则读一个 page 可能跨 3 簇；超过就走 raw。 */
                use_raw = (clen >= plen || clen > (STFS_CI_PAGE_BYTES - 8u)) ? 1 : 0;
                if (use_raw) {
                    uint32_t local_off;
                    /* 页存储长度 ≤4088 时任意起点都只跨 ≤2 簇；只有 4096 B raw page
                     * 在 start_mod > 2*4088-4096 时需要补到下一簇边界（概率 7/4088）。 */
                    if (plen > (STFS_CI_PAGE_BYTES - 8u)) {
                        uint32_t mod = (uint32_t)(file_stored_bytes % (STFS_CI_PAGE_BYTES - 8u));
                        if ((uint64_t)mod + (uint64_t)plen > (uint64_t)2u * (STFS_CI_PAGE_BYTES - 8u)) {
                            file_stored_bytes += (uint64_t)((STFS_CI_PAGE_BYTES - 8u) - mod);
                        }
                    }
                    local_off = (uint32_t)(file_stored_bytes - chunk_base);
                    pages[p].off = local_off;
                    pages[p].length = plen;
                    pages[p].raw = 1u;
                    memcpy(stored_buf + local_off, pp, plen);
                    file_stored_bytes += plen;
                    s->raw_pages++;
                    s->page_stored_bytes += plen;
                } else {
                    uint32_t dlen = 0u;
                    uint32_t local_off = (uint32_t)(file_stored_bytes - chunk_base);
                    pages[p].off = local_off;
                    pages[p].length = clen;
                    pages[p].raw = 0u;
                    memcpy(stored_buf + local_off, comp_buf, clen);
                    file_stored_bytes += clen;
                    s->compressed_pages++;
                    s->page_stored_bytes += clen;
                    t0 = now_ns();
                    rc = stfs_lz4_decompress(comp_buf, clen, dec_buf, plen, &dlen);
                    t1 = now_ns();
                    s->decomp_ns += (t1 - t0);
                    if (rc != STFS_LZ4_OK || dlen != plen || memcmp(dec_buf, pp, plen) != 0) {
                        snprintf(errbuf, errcap, "compressed page roundtrip failed page=%u", p);
                        return -1;
                    }
                }
                s->page_input_bytes += plen;
                s->pages++;
            }
            s->chunks++;
            s->logical_bytes += chunk_len;
            file_index_bytes += INDEX_CHUNK_DESC_BYTES;
            {
                uint32_t want = stfs_ci_encoded_bytes(page_count);
                t0 = now_ns();
                rc = stfs_ci_encode(pages, page_count, idx_buf, sizeof(idx_buf), &idx_len);
                t1 = now_ns();
                s->index_ns += (t1 - t0);
                if (rc != STFS_CI_OK || idx_len != want) {
                    snprintf(errbuf, errcap, "chunk index encode failed rc=%d", (int)rc);
                    return -1;
                }
                file_index_bytes += idx_len;
                t0 = now_ns();
                rc = stfs_ci_decode(idx_buf, idx_len, &view);
                t1 = now_ns();
                s->index_ns += (t1 - t0);
                if (rc != STFS_CI_OK) {
                    snprintf(errbuf, errcap, "chunk index decode failed rc=%d", (int)rc);
                    return -1;
                }
            }
            chunk.first_cluster = 0u;
            chunk.stored_base = chunk_base;
            chunk.stored_clusters = (uint32_t)ceil_div_u64(file_stored_bytes, CLUSTER_PAYLOAD);
            for (p = 0u; p < page_count; p++) {
                stfs_ci_read_t r;
                uint64_t remain = chunk_len - (uint64_t)p * STFS_CI_PAGE_BYTES;
                uint32_t plen = (remain < STFS_CI_PAGE_BYTES) ? (uint32_t)remain : STFS_CI_PAGE_BYTES;
                rc = stfs_ci_locate(&view, &chunk, (uint64_t)p * STFS_CI_PAGE_BYTES, plen, CLUSTER_PAYLOAD, &r);
                if (rc != STFS_CI_OK) {
                    snprintf(errbuf, errcap, "locate failed page=%u rc=%d", p, (int)rc);
                    return -1;
                }
                hist_add(s->amp_hist, &s->amp_reads, &s->amp_sum, r.cluster_count);
            }
            /* 非对齐 4 KiB 读：取页边界前后各 2 KiB，跨两页；单独统计，不混进对齐判据。 */
            for (p = 1u; p < page_count; p++) {
                stfs_ci_read_t r;
                uint64_t lo = (uint64_t)p * STFS_CI_PAGE_BYTES;
                uint64_t roff = lo - 2048u;
                if (roff + 4096u > chunk_len) { continue; }
                rc = stfs_ci_locate(&view, &chunk, roff, 4096u, CLUSTER_PAYLOAD, &r);
                if (rc == STFS_CI_OK) {
                    hist_add(s->uamp_hist, &s->uamp_reads, &s->uamp_sum, r.cluster_count);
                }
            }
            off += chunk_len;
        }
        s->data_clusters_after += ceil_div_u64(file_stored_bytes, CLUSTER_PAYLOAD);
        s->index_bytes += file_index_bytes;
        {
            uint64_t ic = ceil_div_u64(file_index_bytes, CLUSTER_PAYLOAD);
            /* 文件原有的 v3 映射簇可复用 1 个；小文件不建索引。 */
            s->index_extra_clusters += (ic > 1u) ? (ic - 1u) : 0u;
        }
        }
        s->clusters_after = s->data_clusters_after + s->index_extra_clusters;
    }
    return 0;
}

static void print_json(FILE *f, const istats_t *stats, const uint32_t *ks, int kcount,
                       uint64_t files, uint64_t corpus_bytes)
{
    int i;
    fprintf(f, "{\"schema\":\"%s\",", MEASURE_INDEX_SCHEMA);
    fprintf(f, "\"model\":{\"page_bytes\":%u,\"cluster_payload_bytes\":%u,\"baseline_payload_bytes\":%u,\"inline_limit\":%u,\"index_table_header_bytes\":%u,\"index_chunk_desc_bytes\":%u,\"index_entry_bytes\":%u,\"raw_fallback_read_amp\":1,\"aligned_4k_read\":\"one page; <=2 clusters\"}",
            STFS_CI_PAGE_BYTES, CLUSTER_PAYLOAD, BASELINE_PAYLOAD, INLINE_LIMIT,
            INDEX_TABLE_HEADER_BYTES, INDEX_CHUNK_DESC_BYTES, STFS_CI_ENTRY_BYTES);
    fprintf(f, ",\"file_count\":%llu,\"corpus_bytes\":%llu,\"results\":[",
            (unsigned long long)files, (unsigned long long)corpus_bytes);
    for (i = 0; i < kcount; i++) {
        const istats_t *s = &stats[i];
        double avg, uavg;
        int p95, mx, up95, umx;
        double saved_data = saved_pct_u64(s->baseline_clusters, s->data_clusters_after);
        double saved_total = saved_pct_u64(s->baseline_clusters, s->clusters_after);
        uint64_t saved_clusters = (s->baseline_clusters > s->data_clusters_after) ? (s->baseline_clusters - s->data_clusters_after) : 0u;
        double comp_s = (double)s->comp_ns / 1e9;
        double decomp_s = (double)s->decomp_ns / 1e9;
        double comp_mbs = (comp_s > 0.0) ? ((double)s->page_input_bytes / 1e6 / comp_s) : 0.0;
        double decomp_mbs = (decomp_s > 0.0) ? ((double)s->page_input_bytes / 1e6 / decomp_s) : 0.0;

        hist_summary(s->amp_hist, s->amp_reads, s->amp_sum, &avg, &p95, &mx);
        hist_summary(s->uamp_hist, s->uamp_reads, s->uamp_sum, &uavg, &up95, &umx);
        if (i) { fprintf(f, ","); }
        fprintf(f, "{\"chunk_pages\":%u,\"chunk_bytes\":%llu,\"files_modeled\":%llu,\"chunks\":%llu,\"pages\":%llu,\"logical_bytes\":%llu,",
                ks[i], (unsigned long long)ks[i] * STFS_CI_PAGE_BYTES,
                (unsigned long long)s->files_modeled, (unsigned long long)s->chunks,
                (unsigned long long)s->pages, (unsigned long long)s->logical_bytes);
        fprintf(f, "\"baseline_clusters\":%llu,\"data_clusters_after\":%llu,\"index_extra_clusters\":%llu,\"clusters_after\":%llu,\"saved_clusters_data\":%llu,\"saved_pct_data\":%.4f,\"saved_pct_total\":%.4f,",
                (unsigned long long)s->baseline_clusters, (unsigned long long)s->data_clusters_after,
                (unsigned long long)s->index_extra_clusters, (unsigned long long)s->clusters_after,
                (unsigned long long)saved_clusters, saved_data, saved_total);
        fprintf(f, "\"compressed_pages\":%llu,\"raw_pages\":%llu,\"page_input_bytes\":%llu,\"page_stored_bytes\":%llu,\"index_bytes\":%llu,",
                (unsigned long long)s->compressed_pages, (unsigned long long)s->raw_pages,
                (unsigned long long)s->page_input_bytes, (unsigned long long)s->page_stored_bytes,
                (unsigned long long)s->index_bytes);
        fprintf(f, "\"compress_seconds\":%.6f,\"compress_mb_s\":%.2f,\"decompress_seconds\":%.6f,\"decompress_mb_s\":%.2f,\"index_seconds\":%.6f,",
                comp_s, comp_mbs, decomp_s, decomp_mbs, (double)s->index_ns / 1e9);
        fprintf(f, "\"read_4k_units\":%llu,\"read_amp_avg\":%.4f,\"read_amp_p95\":%d,\"read_amp_max\":%d,\"read_frac_le_2x\":%.6f,\"read_ok_2x\":%s,",
                (unsigned long long)s->amp_reads, avg, p95, mx,
                (s->amp_reads > 0u) ? (double)(s->amp_hist[0] + s->amp_hist[1] + s->amp_hist[2]) / (double)s->amp_reads : 0.0,
                (mx <= 2) ? "true" : "false");
        fprintf(f, "\"unaligned_reads\":%llu,\"unaligned_amp_avg\":%.4f,\"unaligned_amp_p95\":%d,\"unaligned_amp_max\":%d,\"space_ok_25pct\":%s}",
                (unsigned long long)s->uamp_reads, uavg, up95, umx,
                (saved_data >= 25.0) ? "true" : "false");
    }
    fprintf(f, "]}\n");
}

typedef struct { int cat; char *path; } entry_t;

int main(int argc, char **argv)
{
    const char *manifest_path = "-";
    const char *out_path = NULL;
    int json_stdout = 0;
    uint32_t ks[MAX_CHUNKS];
    int kcount = 0;
    int i;
    FILE *mf = NULL;
    char line[8192];
    entry_t *entries = NULL;
    size_t nentries = 0u, entcap = 0u;
    istats_t stats[MAX_CHUNKS];
    uint8_t *chunk_buf = NULL, *comp_buf = NULL, *dec_buf = NULL, *stored_buf = NULL;
    void *ws = NULL;
    uint64_t corpus_bytes = 0u;
    int failed = 0;
    FILE *json_out = NULL;

    memset(stats, 0, sizeof(stats));
    {
        static const uint32_t defs[] = {1u, 2u, 4u, 8u};
        memcpy(ks, defs, sizeof(defs));
        kcount = 4;
    }
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) { manifest_path = argv[++i]; }
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) { out_path = argv[++i]; }
        else if (strcmp(argv[i], "--chunks") == 0 && i + 1 < argc) {
            if (parse_chunk_list(argv[++i], ks, &kcount) != 0) { fprintf(stderr, "bad --chunks\n"); return 2; }
        } else if (strcmp(argv[i], "--json") == 0) { json_stdout = 1; }
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr, "usage: measure_index [--manifest -|FILE] [--chunks 1,2,4,8] [--json] [--out FILE]\n");
            return 0;
        } else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    if (strcmp(manifest_path, "-") == 0) { mf = stdin; }
    else { mf = open_utf8(manifest_path, 0); if (mf == NULL) { fprintf(stderr, "cannot open manifest\n"); return 2; } }
    while (fgets(line, sizeof(line), mf) != NULL) {
        char *tab;
        char *path_s;
        entry_t *ne;
        trim_crlf(line);
        if (line[0] == '\0' || line[0] == '#') { continue; }
        tab = strchr(line, '\t');
        path_s = (tab != NULL) ? tab + 1 : line;
        if (path_s[0] == '\0') { continue; }
        if (nentries == entcap) {
            entcap = entcap ? entcap * 2u : 64u;
            entries = (entry_t *)realloc(entries, entcap * sizeof(entry_t));
            if (entries == NULL) { fprintf(stderr, "OOM\n"); return 2; }
        }
        ne = &entries[nentries];
        ne->cat = 0;
        ne->path = (char *)malloc(strlen(path_s) + 1u);
        if (ne->path == NULL) { fprintf(stderr, "OOM\n"); return 2; }
        strcpy(ne->path, path_s);
        nentries++;
    }
    if (mf != stdin) { fclose(mf); }
    if (nentries == 0u) { fprintf(stderr, "empty manifest\n"); return 2; }

    chunk_buf = (uint8_t *)malloc(MAX_CHUNKS * STFS_CI_PAGE_BYTES);
    stored_buf = (uint8_t *)malloc(STFS_CI_MAX_STORED_BYTES);
    comp_buf = (uint8_t *)malloc(stfs_lz4_compress_bound(STFS_CI_PAGE_BYTES));
    dec_buf = (uint8_t *)malloc(STFS_CI_PAGE_BYTES);
    ws = malloc(STFS_LZ4_WORKSPACE_BYTES + 16u);
    if (chunk_buf == NULL || stored_buf == NULL || comp_buf == NULL || dec_buf == NULL || ws == NULL) {
        fprintf(stderr, "OOM buffers\n");
        return 2;
    }
    (void)chunk_buf;
    { size_t ei; for (ei = 0u; ei < nentries; ei++) {
        uint8_t *fbuf = NULL;
        uint64_t flen = 0u;
        char err[256];
        int rc = read_file_utf8(entries[ei].path, &fbuf, &flen);
        if (rc != 0) { fprintf(stderr, "cannot read %s (%d)\n", entries[ei].path, rc); failed = 1; break; }
        corpus_bytes += flen;
        err[0] = '\0';
        rc = process_file(fbuf, flen, ks, kcount, stats,
                          stored_buf, comp_buf, dec_buf, ws, err, sizeof(err));
        free(fbuf);
        if (rc != 0) { fprintf(stderr, "process %s: %s\n", entries[ei].path, err); failed = 1; break; }
    } }
    if (!failed) {
        if (out_path != NULL) { json_out = open_utf8(out_path, 1); if (json_out == NULL) { failed = 1; } }
        if (!failed) {
            if (json_out != NULL || json_stdout) {
                FILE *jt = (json_out != NULL) ? json_out : stdout;
                print_json(jt, stats, ks, kcount, (uint64_t)nentries, corpus_bytes);
                if (json_out != NULL) { fclose(json_out); }
            }
            if (!json_stdout) {
                printf("# model: page=4096 B, payload=4088 B, baseline payload=4072 B, inline_limit=%u B\n", INLINE_LIMIT);
                printf("# corpus: files=%llu bytes=%llu\n", (unsigned long long)nentries, (unsigned long long)corpus_bytes);
                for (i = 0; i < kcount; i++) {
                    const istats_t *s = &stats[i];
                    double avg, uavg; int p95, mx, up95, umx;
                    char space_ok[8], amp_ok[8];
                    hist_summary(s->amp_hist, s->amp_reads, s->amp_sum, &avg, &p95, &mx);
                    hist_summary(s->uamp_hist, s->uamp_reads, s->uamp_sum, &uavg, &up95, &umx);
                    snprintf(space_ok, sizeof(space_ok), "%s", saved_pct_u64(s->baseline_clusters, s->data_clusters_after) >= 25.0 ? "OK" : "NO");
                    snprintf(amp_ok, sizeof(amp_ok), "%s", mx <= 2 ? "OK" : "NO");
                    printf("pages=%-2u chunk=%-6lluB  data_saved=%6.2f%%  total_saved=%6.2f%%  data_clusters=%llu->%llu (+idx %llu)  aligned_4k_amp avg=%.2f p95=%d max=%d  %s(<=2x)  unaligned_4k max=%d avg=%.2f  comp=%.1fMB/s decomp=%.1fMB/s  pages cmp/raw=%llu/%llu  %s(>=25%%)\n",
                           ks[i], (unsigned long long)ks[i] * STFS_CI_PAGE_BYTES,
                           saved_pct_u64(s->baseline_clusters, s->data_clusters_after),
                           saved_pct_u64(s->baseline_clusters, s->clusters_after),
                           (unsigned long long)s->baseline_clusters, (unsigned long long)s->data_clusters_after,
                           (unsigned long long)s->index_extra_clusters, avg, p95, mx, amp_ok,
                           umx, uavg,
                           (double)s->comp_ns > 0.0 ? ((double)s->page_input_bytes / 1e6 / ((double)s->comp_ns / 1e9)) : 0.0,
                           (double)s->decomp_ns > 0.0 ? ((double)s->page_input_bytes / 1e6 / ((double)s->decomp_ns / 1e9)) : 0.0,
                           (unsigned long long)s->compressed_pages, (unsigned long long)s->raw_pages, space_ok);
                }
            }
        }
    }
    for (i = 0; i < (int)nentries; i++) { free(entries[i].path); }
    free(entries); free(chunk_buf); free(stored_buf); free(comp_buf); free(dec_buf); free(ws);
    return failed ? 1 : 0;
}