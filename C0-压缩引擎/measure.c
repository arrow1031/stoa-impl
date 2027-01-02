/*
 * measure.c — 可压缩性测量工具（宿主 CLI；只读，不改任何盘上状态）
 * ============================================================================
 * 目的：把「值不值得为压缩改盘上格式（P2）」从推测变成读数。读一批真实文件，
 *   按候选 K 簇 chunk 用 lz4_block kernel 实压/实解，输出：
 *     · 省簇百分比（raw fallback 时存原样；全零 chunk 单列 HOLE 候选）
 *     · 随机 4 KiB 读放大分布（压缩 chunk 需读整 chunk 的 stored 簇数）
 *     · 压缩/解压耗时与吞吐
 *     · 4 KiB 采样 order-0 熵跳过的错判/漏判/可省 CPU
 *
 * 模型假设（写死在本文件顶部并在 JSON model 段回显；不是已定格式）：
 *   CLUSTER_PAYLOAD = 4072 B（今日 4096 簇 = 8 B 簇头 + 16 B 块头 + 4072 B 载荷）
 *   CHUNK_HEADER    = 16 B/chunk（保守给压缩容器头留位；--chunk-header 可调）
 *   stored(K')      = ceil((lz4_len + chunk_header) / cluster_payload)
 *   raw fallback    = 不压缩时沿用今日逐块映射（读放大 1 簇）
 *   全零 chunk      = 单独计数，不计入压缩收益；读放大按 1 簇保守记
 *   压缩 chunk 随机 4 KiB 读 = 必须读整个 chunk（K' 簇），放大 = K'
 *   输入读取        = 只读文件；不改属性、不改格式、能力位无关
 *
 * 用法：
 *   measure --manifest - --chunks 1,2,4,8,16 [--payload 4072] [--chunk-header 16]
 *           [--entropy-threshold 7.5] [--probe-sample 4096] [--json] [--out FILE]
 *   manifest（UTF-8，一行一条）：`category<TAB>path` 或 `path`（category=all）
 *   以 # 开头/空行跳过；路径按 UTF-8 → 宽字符打开（Windows 中文路径安全）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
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

#define MAX_CHUNKS 16
#define AMP_HIST_MAX 257u
#define MEASURE_SCHEMA "stfs-compress-readout-v1"

typedef struct {
    uint32_t k;
    uint32_t payload;
    uint32_t chunk_header;
    uint32_t probe_sample;
    double entropy_threshold;
} measure_cfg_t;

typedef struct {
    uint32_t chunk_clusters;
    uint64_t chunks_total;
    uint64_t chunks_zero;
    uint64_t chunks_nonzero;
    uint64_t chunks_compressed;
    uint64_t chunks_raw;
    uint64_t bytes_total;
    uint64_t bytes_zero;
    uint64_t bytes_nonzero;
    uint64_t raw_clusters_nonzero;
    uint64_t raw_clusters_zero;
    uint64_t clusters_after;
    uint64_t saved_clusters;
    uint64_t compressed_input_bytes;
    uint64_t compressed_stream_bytes;
    uint64_t comp_ns;
    uint64_t decomp_ns;
    uint64_t probe_ns;
    uint64_t probe_bytes;
    uint64_t comp_skipped_ns;
    uint64_t probe_skip_chunks;
    uint64_t probe_skip_bytes;
    uint64_t probe_true_skip;
    uint64_t probe_false_skip;
    uint64_t probe_wasted;
    uint64_t probe_true_compress;
    uint64_t probe_false_skip_saved;
    uint64_t amp_hist[AMP_HIST_MAX];
    uint64_t amp_reads;
    uint64_t amp_sum;
} kstats_t;

typedef struct {
    uint32_t len;
    uint32_t baseline_clusters;
    uint32_t stored_clusters;
    uint32_t blocks_4k;
    uint32_t clen;
    uint32_t amp;
    int zero;
    int compressed;
    int probe_skip;
    uint64_t comp_ns;
    uint64_t decomp_ns;
    uint64_t probe_ns;
    uint64_t saved_clusters;
    int false_skip;
} chunk_res_t;

static uint64_t now_ns(void)
{
#ifdef _WIN32
    static LARGE_INTEGER freq;
    static int init = 0;
    LARGE_INTEGER c;
    if (!init) {
        QueryPerformanceFrequency(&freq);
        init = 1;
    }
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
    if (n <= 0) {
        return NULL;
    }
    w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (w == NULL) {
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w, n) == 0) {
        free(w);
        return NULL;
    }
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

    if (f == NULL) {
        return -1;
    }
    if (FSEEK64(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -2;
    }
    sz = (int64_t)FTELL64(f);
    if (sz < 0) {
        fclose(f);
        return -2;
    }
    if (FSEEK64(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -2;
    }
    buf = (uint8_t *)malloc(sz > 0 ? (size_t)sz : 1u);
    if (buf == NULL) {
        fclose(f);
        return -3;
    }
    got = (sz > 0) ? fread(buf, 1u, (size_t)sz, f) : 0u;
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        return -4;
    }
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
        if (end == p) {
            return -1;
        }
        if (v < 1ul || v > 256ul) {
            return -1;
        }
        ks[n++] = (uint32_t)v;
        if (*end == ',') {
            p = end + 1;
        } else if (*end == '\0') {
            break;
        } else {
            return -1;
        }
    }
    if (n == 0) {
        return -1;
    }
    *kcount = n;
    return 0;
}

static void trim_crlf(char *line)
{
    size_t n = strlen(line);
    while (n > 0u && (line[n - 1u] == '\n' || line[n - 1u] == '\r')) {
        line[--n] = '\0';
    }
}

static void entropy_probe(const uint8_t *data, uint32_t len, uint32_t sample_cap,
                          double *out_entropy)
{
    uint64_t freq[256];
    uint32_t sample = (len < sample_cap) ? len : sample_cap;
    uint32_t i;
    double h = 0.0;

    memset(freq, 0, sizeof(freq));
    for (i = 0u; i < sample; i++) {
        freq[data[i]]++;
    }
    if (sample > 0u) {
        for (i = 0u; i < 256u; i++) {
            if (freq[i] != 0u) {
                double p = (double)freq[i] / (double)sample;
                h -= p * log2(p);
            }
        }
    }
    *out_entropy = h;
}

static int process_chunk(const uint8_t *data, uint32_t len, const measure_cfg_t *cfg,
                         uint8_t *comp, uint32_t comp_cap, uint8_t *dec, void *ws,
                         chunk_res_t *res, double *out_entropy)
{
    uint32_t i;
    int all_zero = 1;
    uint64_t t0, t1;
    uint64_t stored;
    int32_t rc;
    uint32_t clen = 0u;
    uint32_t bound_len;

    memset(res, 0, sizeof(*res));
    res->len = len;
    res->baseline_clusters = (len + cfg->payload - 1u) / cfg->payload;
    res->blocks_4k = (len + 4095u) / 4096u;
    for (i = 0u; i < len; i++) {
        if (data[i] != 0u) {
            all_zero = 0;
            break;
        }
    }
    if (all_zero) {
        res->zero = 1;
        res->stored_clusters = res->baseline_clusters;
        res->amp = 1u;
        *out_entropy = 0.0;
        return 0;
    }

    t0 = now_ns();
    entropy_probe(data, len, cfg->probe_sample, out_entropy);
    t1 = now_ns();
    res->probe_ns = (t1 >= t0) ? (t1 - t0) : 0u;
    res->probe_skip = (*out_entropy >= cfg->entropy_threshold) ? 1 : 0;

    bound_len = stfs_lz4_compress_bound(len);
    if (bound_len > comp_cap) {
        return -10;
    }
    t0 = now_ns();
    rc = stfs_lz4_compress(data, len, comp, bound_len, ws, STFS_LZ4_WORKSPACE_BYTES, &clen);
    t1 = now_ns();
    res->comp_ns = (t1 >= t0) ? (t1 - t0) : 0u;
    if (rc != STFS_LZ4_OK) {
        return -11;
    }
    res->clen = clen;
    stored = ((uint64_t)clen + (uint64_t)cfg->chunk_header + (uint64_t)cfg->payload - 1u) /
             (uint64_t)cfg->payload;
    if (stored < (uint64_t)res->baseline_clusters) {
        uint32_t dlen = 0u;
        res->compressed = 1;
        res->stored_clusters = (uint32_t)stored;
        res->saved_clusters = (uint64_t)res->baseline_clusters - stored;
        res->amp = (uint32_t)stored;
        t0 = now_ns();
        rc = stfs_lz4_decompress(comp, clen, dec, len, &dlen);
        t1 = now_ns();
        res->decomp_ns = (t1 >= t0) ? (t1 - t0) : 0u;
        if (rc != STFS_LZ4_OK) {
            return -12;
        }
        if (dlen != len) {
            return -13;
        }
        if (memcmp(dec, data, len) != 0) {
            return -14;
        }
    } else {
        res->compressed = 0;
        res->stored_clusters = res->baseline_clusters;
        res->saved_clusters = 0u;
        res->amp = 1u;
    }
    if (res->probe_skip && res->compressed) {
        res->false_skip = 1;
    }
    return 0;
}

static void accumulate(kstats_t *s, const chunk_res_t *r, double entropy, uint32_t sample_cap)
{
    s->chunks_total++;
    s->bytes_total += r->len;
    s->amp_hist[r->amp] += r->blocks_4k;
    s->amp_reads += r->blocks_4k;
    s->amp_sum += (uint64_t)r->amp * (uint64_t)r->blocks_4k;

    if (r->zero) {
        s->chunks_zero++;
        s->bytes_zero += r->len;
        s->raw_clusters_zero += r->baseline_clusters;
        return;
    }
    s->chunks_nonzero++;
    s->bytes_nonzero += r->len;
    s->raw_clusters_nonzero += r->baseline_clusters;
    s->clusters_after += r->stored_clusters;
    s->saved_clusters += r->saved_clusters;
    s->comp_ns += r->comp_ns;
    s->decomp_ns += r->decomp_ns;
    s->probe_ns += r->probe_ns;
    s->probe_bytes += (r->len < sample_cap) ? r->len : sample_cap;
    if (r->probe_skip) {
        s->probe_skip_chunks++;
        s->probe_skip_bytes += r->len;
        s->comp_skipped_ns += r->comp_ns;
    }
    if (r->probe_skip) {
        if (r->compressed) {
            s->probe_false_skip++;
            s->probe_false_skip_saved += r->saved_clusters;
        } else {
            s->probe_true_skip++;
        }
    } else {
        if (r->compressed) {
            s->probe_true_compress++;
        } else {
            s->probe_wasted++;
        }
    }
    if (r->compressed) {
        s->chunks_compressed++;
        s->compressed_input_bytes += r->len;
        s->compressed_stream_bytes += r->clen;
    } else {
        s->chunks_raw++;
    }
    (void)entropy;
}

static void amp_summary(const kstats_t *s, double *avg, int *p95, int *mx, double *frac_le2)
{
    uint64_t target, cum = 0u;
    uint32_t a;

    *avg = (s->amp_reads > 0u) ? ((double)s->amp_sum / (double)s->amp_reads) : 0.0;
    *p95 = 0;
    *mx = 0;
    *frac_le2 = 0.0;
    if (s->amp_reads == 0u) {
        return;
    }
    target = (s->amp_reads * 95u + 99u) / 100u;
    for (a = 0u; a < AMP_HIST_MAX; a++) {
        if (s->amp_hist[a] != 0u) {
            *mx = (int)a;
        }
        cum += s->amp_hist[a];
        if (*p95 == 0 && cum >= target) {
            *p95 = (int)a;
        }
    }
    *frac_le2 = (double)(s->amp_hist[0] + s->amp_hist[1] + s->amp_hist[2]) / (double)s->amp_reads;
}

static void print_kstats_json(FILE *out, const kstats_t *s, const measure_cfg_t *cfg)
{
    double map_pct = (s->raw_clusters_nonzero > 0u)
                         ? (100.0 * (double)s->saved_clusters / (double)s->raw_clusters_nonzero)
                         : 0.0;
    double comp_s = (double)s->comp_ns / 1e9;
    double decomp_s = (double)s->decomp_ns / 1e9;
    double probe_s = (double)s->probe_ns / 1e9;
    double comp_mbs = (comp_s > 0.0) ? ((double)s->bytes_nonzero / 1e6 / comp_s) : 0.0;
    double decomp_mbs = (decomp_s > 0.0) ? ((double)s->compressed_input_bytes / 1e6 / decomp_s) : 0.0;
    double probe_mbs = (probe_s > 0.0) ? ((double)s->probe_bytes / 1e6 / probe_s) : 0.0;
    double avg, frac_le2;
    int p95, mx;

    amp_summary(s, &avg, &p95, &mx, &frac_le2);
    fprintf(out, "{");
    fprintf(out, "\"chunk_clusters\":%u,", (unsigned)s->chunk_clusters);
    fprintf(out, "\"chunk_bytes\":%llu,", (unsigned long long)s->chunk_clusters * (unsigned long long)cfg->payload);
    fprintf(out, "\"chunks_total\":%llu,", (unsigned long long)s->chunks_total);
    fprintf(out, "\"chunks_nonzero\":%llu,", (unsigned long long)s->chunks_nonzero);
    fprintf(out, "\"chunks_zero\":%llu,", (unsigned long long)s->chunks_zero);
    fprintf(out, "\"chunks_compressed\":%llu,", (unsigned long long)s->chunks_compressed);
    fprintf(out, "\"chunks_raw_fallback\":%llu,", (unsigned long long)s->chunks_raw);
    fprintf(out, "\"bytes_total\":%llu,", (unsigned long long)s->bytes_total);
    fprintf(out, "\"bytes_nonzero\":%llu,", (unsigned long long)s->bytes_nonzero);
    fprintf(out, "\"bytes_zero\":%llu,", (unsigned long long)s->bytes_zero);
    fprintf(out, "\"raw_clusters_nonzero\":%llu,", (unsigned long long)s->raw_clusters_nonzero);
    fprintf(out, "\"raw_clusters_zero\":%llu,", (unsigned long long)s->raw_clusters_zero);
    fprintf(out, "\"clusters_after\":%llu,", (unsigned long long)s->clusters_after);
    fprintf(out, "\"saved_clusters\":%llu,", (unsigned long long)s->saved_clusters);
    fprintf(out, "\"saved_pct\":%.4f,", map_pct);
    fprintf(out, "\"compressed_input_bytes\":%llu,", (unsigned long long)s->compressed_input_bytes);
    fprintf(out, "\"compressed_stream_bytes\":%llu,", (unsigned long long)s->compressed_stream_bytes);
    fprintf(out, "\"compress_seconds\":%.6f,", comp_s);
    fprintf(out, "\"compress_mb_s\":%.2f,", comp_mbs);
    fprintf(out, "\"decompress_seconds\":%.6f,", decomp_s);
    fprintf(out, "\"decompress_mb_s\":%.2f,", decomp_mbs);
    fprintf(out, "\"probe_seconds\":%.6f,", probe_s);
    fprintf(out, "\"probe_mb_s\":%.2f,", probe_mbs);
    fprintf(out, "\"probe_skip_chunks\":%llu,", (unsigned long long)s->probe_skip_chunks);
    fprintf(out, "\"probe_skip_bytes\":%llu,", (unsigned long long)s->probe_skip_bytes);
    fprintf(out, "\"probe_true_skip\":%llu,", (unsigned long long)s->probe_true_skip);
    fprintf(out, "\"probe_false_skip\":%llu,", (unsigned long long)s->probe_false_skip);
    fprintf(out, "\"probe_wasted\":%llu,", (unsigned long long)s->probe_wasted);
    fprintf(out, "\"probe_true_compress\":%llu,", (unsigned long long)s->probe_true_compress);
    fprintf(out, "\"probe_false_skip_saved_clusters\":%llu,", (unsigned long long)s->probe_false_skip_saved);
    fprintf(out, "\"probe_skipped_compress_seconds\":%.6f,", (double)s->comp_skipped_ns / 1e9);
    fprintf(out, "\"read_4k_units\":%llu,", (unsigned long long)s->amp_reads);
    fprintf(out, "\"read_amp_avg\":%.4f,", avg);
    fprintf(out, "\"read_amp_p95\":%d,", p95);
    fprintf(out, "\"read_amp_max\":%d,", mx);
    fprintf(out, "\"read_frac_le_2x\":%.6f", frac_le2);
    fprintf(out, "}");
}

static void print_human_row(const char *name, const kstats_t *s, const measure_cfg_t *cfg)
{
    double map_pct = (s->raw_clusters_nonzero > 0u)
                         ? (100.0 * (double)s->saved_clusters / (double)s->raw_clusters_nonzero)
                         : 0.0;
    double avg, frac_le2;
    int p95, mx;
    double comp_s = (double)s->comp_ns / 1e9;
    double decomp_s = (double)s->decomp_ns / 1e9;
    double comp_mbs = (comp_s > 0.0) ? ((double)s->bytes_nonzero / 1e6 / comp_s) : 0.0;
    double decomp_mbs = (decomp_s > 0.0) ? ((double)s->compressed_input_bytes / 1e6 / decomp_s) : 0.0;
    double skip_chunk_pct = s->chunks_nonzero ? (100.0 * (double)s->probe_skip_chunks / (double)s->chunks_nonzero) : 0.0;
    double false_pct = s->chunks_nonzero ? (100.0 * (double)s->probe_false_skip / (double)s->chunks_nonzero) : 0.0;
    double skip_time_pct = s->comp_ns ? (100.0 * (double)s->comp_skipped_ns / (double)s->comp_ns) : 0.0;

    amp_summary(s, &avg, &p95, &mx, &frac_le2);
    printf("%-6s K=%-3u chunk=%-6lluB  nz=%-8lluB  saved=%6.2f%%  chunks(cmp/raw)=%llu/%llu  amp avg=%.2f p95=%d max=%d <=2x=%.1f%%  comp=%.1fMB/s decomp=%.1fMB/s  probe_skip=%.1f%% false_skip=%.1f%% skip_comp_time=%.1f%%  zero_chunks=%llu\n",
           name, (unsigned)s->chunk_clusters,
           (unsigned long long)s->chunk_clusters * (unsigned long long)cfg->payload,
           (unsigned long long)s->bytes_nonzero, map_pct,
           (unsigned long long)s->chunks_compressed, (unsigned long long)s->chunks_raw,
           avg, p95, mx, frac_le2 * 100.0, comp_mbs, decomp_mbs,
           skip_chunk_pct, false_pct, skip_time_pct, (unsigned long long)s->chunks_zero);
}

typedef struct {
    int cat;
    char *path;
} entry_t;

static int find_or_add_cat(char ***cats, int *ncat, const char *name)
{
    int i;
    char *dup;
    for (i = 0; i < *ncat; i++) {
        if (strcmp((*cats)[i], name) == 0) {
            return i;
        }
    }
    if (*ncat >= 64) {
        return -1;
    }
    dup = (char *)malloc(strlen(name) + 1u);
    if (dup == NULL) {
        return -1;
    }
    strcpy(dup, name);
    *cats = (char **)realloc(*cats, (size_t)(*ncat + 1) * sizeof(char *));
    if (*cats == NULL) {
        return -1;
    }
    (*cats)[*ncat] = dup;
    return (*ncat)++;
}

int main(int argc, char **argv)
{
    measure_cfg_t cfg;
    uint32_t ks[MAX_CHUNKS];
    int kcount = 0;
    const char *manifest_path = "-";
    const char *out_path = NULL;
    int json_stdout = 0;
    int i;
    FILE *mf = NULL;
    char line[8192];
    char **cats = NULL;
    int ncat = 0;
    entry_t *entries = NULL;
    size_t nentries = 0u, entcap = 0u;
    kstats_t *cat_stats = NULL;
    kstats_t *total_stats = NULL;
    uint8_t *chunk_buf = NULL, *comp_buf = NULL, *dec_buf = NULL;
    void *ws = NULL;
    uint32_t max_k = 1u, max_chunk, max_bound;
    uint64_t corpus_bytes = 0u;
    size_t ei;
    int failed = 0;
    FILE *json_out = NULL;

    cfg.k = 1u;
    cfg.payload = 4072u;
    cfg.chunk_header = 16u;
    cfg.probe_sample = 4096u;
    cfg.entropy_threshold = 7.5;
    {
        static const uint32_t def_ks[] = {1u, 2u, 4u, 8u, 16u};
        memcpy(ks, def_ks, sizeof(def_ks));
        kcount = 5;
    }

#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) {
            manifest_path = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "--chunks") == 0 && i + 1 < argc) {
            if (parse_chunk_list(argv[++i], ks, &kcount) != 0) {
                fprintf(stderr, "measure: bad --chunks\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--payload") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v < 16 || v > 1048576) { fprintf(stderr, "measure: bad --payload\n"); return 2; }
            cfg.payload = (uint32_t)v;
        } else if (strcmp(argv[i], "--chunk-header") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v < 0 || v > 65536) { fprintf(stderr, "measure: bad --chunk-header\n"); return 2; }
            cfg.chunk_header = (uint32_t)v;
        } else if (strcmp(argv[i], "--probe-sample") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v < 1 || v > 65536) { fprintf(stderr, "measure: bad --probe-sample\n"); return 2; }
            cfg.probe_sample = (uint32_t)v;
        } else if (strcmp(argv[i], "--entropy-threshold") == 0 && i + 1 < argc) {
            cfg.entropy_threshold = strtod(argv[++i], NULL);
        } else if (strcmp(argv[i], "--json") == 0) {
            json_stdout = 1;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr, "usage: measure [--manifest -|FILE] [--chunks 1,2,4,8,16] [--payload 4072] [--chunk-header 16] [--entropy-threshold 7.5] [--probe-sample 4096] [--json] [--out FILE]\n");
            return 0;
        } else {
            fprintf(stderr, "measure: unknown option %s\n", argv[i]);
            return 2;
        }
    }

    if (strcmp(manifest_path, "-") == 0) {
        mf = stdin;
    } else {
        mf = open_utf8(manifest_path, 0);
        if (mf == NULL) {
            fprintf(stderr, "measure: cannot open manifest %s\n", manifest_path);
            return 2;
        }
    }
    while (fgets(line, sizeof(line), mf) != NULL) {
        char *tab;
        char *cat_s;
        char *path_s;
        int cat;
        entry_t *ne;
        if (nentries == 0u && (unsigned char)line[0] == 0xEFu &&
            (unsigned char)line[1] == 0xBBu && (unsigned char)line[2] == 0xBFu) {
            memmove(line, line + 3, strlen(line + 3) + 1u);
        }
        trim_crlf(line);
        if (line[0] == '\0' || line[0] == '#') {
            continue;
        }
        tab = strchr(line, '\t');
        if (tab != NULL) {
            *tab = '\0';
            cat_s = line;
            path_s = tab + 1;
        } else {
            cat_s = (char *)"all";
            path_s = line;
        }
        if (path_s[0] == '\0') {
            continue;
        }
        cat = find_or_add_cat(&cats, &ncat, cat_s);
        if (cat < 0) { fprintf(stderr, "measure: category overflow\n"); return 2; }
        if (nentries == entcap) {
            entcap = entcap ? entcap * 2u : 64u;
            entries = (entry_t *)realloc(entries, entcap * sizeof(entry_t));
            if (entries == NULL) { fprintf(stderr, "measure: OOM\n"); return 2; }
        }
        ne = &entries[nentries];
        ne->cat = cat;
        ne->path = (char *)malloc(strlen(path_s) + 1u);
        if (ne->path == NULL) { fprintf(stderr, "measure: OOM\n"); return 2; }
        strcpy(ne->path, path_s);
        nentries++;
    }
    if (mf != stdin) {
        fclose(mf);
    }
    if (nentries == 0u) {
        fprintf(stderr, "measure: empty manifest\n");
        return 2;
    }

    for (i = 0; i < kcount; i++) {
        if (ks[i] > max_k) { max_k = ks[i]; }
    }
    max_chunk = max_k * cfg.payload;
    max_bound = stfs_lz4_compress_bound(max_chunk);
    chunk_buf = (uint8_t *)malloc(max_chunk);
    comp_buf = (uint8_t *)malloc(max_bound);
    dec_buf = (uint8_t *)malloc(max_chunk);
    ws = malloc(STFS_LZ4_WORKSPACE_BYTES + 16u);
    if (chunk_buf == NULL || comp_buf == NULL || dec_buf == NULL || ws == NULL) {
        fprintf(stderr, "measure: OOM buffers\n");
        return 2;
    }
    ws = (void *)(((uintptr_t)ws + 15u) & ~(uintptr_t)15u);
    cat_stats = (kstats_t *)calloc((size_t)ncat * (size_t)kcount, sizeof(kstats_t));
    total_stats = (kstats_t *)calloc((size_t)kcount, sizeof(kstats_t));
    if (cat_stats == NULL || total_stats == NULL) {
        fprintf(stderr, "measure: OOM stats\n");
        return 2;
    }
    for (i = 0; i < kcount; i++) {
        total_stats[i].chunk_clusters = ks[i];
        for (int c = 0; c < ncat; c++) {
            cat_stats[(size_t)c * (size_t)kcount + (size_t)i].chunk_clusters = ks[i];
        }
    }

    for (ei = 0u; ei < nentries; ei++) {
        uint8_t *fbuf = NULL;
        uint64_t flen = 0u;
        int rrc;
        int ki;

        rrc = read_file_utf8(entries[ei].path, &fbuf, &flen);
        if (rrc != 0) {
            fprintf(stderr, "measure: cannot read (%d) %s\n", rrc, entries[ei].path);
            failed = 1;
            break;
        }
        corpus_bytes += flen;
        for (ki = 0; ki < kcount; ki++) {
            uint64_t chunk_bytes = (uint64_t)ks[ki] * (uint64_t)cfg.payload;
            uint64_t off = 0u;
            kstats_t *cs = &cat_stats[(size_t)entries[ei].cat * (size_t)kcount + (size_t)ki];
            kstats_t *ts = &total_stats[ki];
            while (off < flen) {
                uint64_t rem = flen - off;
                uint32_t len = (rem < chunk_bytes) ? (uint32_t)rem : (uint32_t)chunk_bytes;
                chunk_res_t res;
                double entropy = 0.0;
                int prc;
                prc = process_chunk(fbuf + off, len, &cfg, comp_buf, max_bound, dec_buf, ws, &res, &entropy);
                if (prc != 0) {
                    fprintf(stderr, "measure: kernel failure %d on %s offset=%llu K=%u len=%u\n",
                            prc, entries[ei].path, (unsigned long long)off, (unsigned)ks[ki], (unsigned)len);
                    failed = 1;
                    break;
                }
                accumulate(cs, &res, entropy, cfg.probe_sample);
                accumulate(ts, &res, entropy, cfg.probe_sample);
                off += len;
            }
            if (failed) { break; }
        }
        free(fbuf);
        if (failed) { break; }
    }

    if (!failed) {
        if (out_path != NULL) {
            json_out = open_utf8(out_path, 1);
            if (json_out == NULL) {
                fprintf(stderr, "measure: cannot write %s\n", out_path);
                failed = 1;
            }
        }
        FILE *jt = (json_out != NULL) ? json_out : (json_stdout ? stdout : NULL);
        if (!failed && jt != NULL) {
            fprintf(jt, "{");
            fprintf(jt, "\"schema\":\"%s\",", MEASURE_SCHEMA);
            fprintf(jt, "\"model\":{\"cluster_payload_bytes\":%u,\"chunk_header_bytes\":%u,\"entropy_threshold\":%.4f,\"probe_sample_bytes\":%u,\"lz4_hash_log2\":%u,\"lz4_workspace_bytes\":%u,\"raw_fallback_read_amp\":1,\"compressed_chunk_read_amp\":\"stored_clusters\"}",
                    cfg.payload, cfg.chunk_header, cfg.entropy_threshold, cfg.probe_sample,
                    (unsigned)STFS_LZ4_HASH_LOG2, (unsigned)STFS_LZ4_WORKSPACE_BYTES);
            fprintf(jt, ",\"file_count\":%llu,\"corpus_bytes\":%llu,",
                    (unsigned long long)nentries, (unsigned long long)corpus_bytes);
            fprintf(jt, "\"categories\":[");
            for (i = 0; i < ncat; i++) {
                fprintf(jt, "%s\"%s\"", (i ? "," : ""), cats[i]);
            }
            fprintf(jt, "],\"results\":{\"total\":[");
            for (i = 0; i < kcount; i++) {
                if (i) { fprintf(jt, ","); }
                print_kstats_json(jt, &total_stats[i], &cfg);
            }
            fprintf(jt, "]");
            for (int c = 0; c < ncat; c++) {
                fprintf(jt, ",\"%s\":[", cats[c]);
                for (i = 0; i < kcount; i++) {
                    if (i) { fprintf(jt, ","); }
                    print_kstats_json(jt, &cat_stats[(size_t)c * (size_t)kcount + (size_t)i], &cfg);
                }
                fprintf(jt, "]");
            }
            fprintf(jt, "}}\n");
            if (json_out != NULL) {
                fclose(json_out);
            }
        }
        if (!json_stdout) {
            printf("# model: payload=%u B, chunk_header=%u B, entropy_threshold=%.2f, probe_sample=%u B\n",
                   cfg.payload, cfg.chunk_header, cfg.entropy_threshold, cfg.probe_sample);
            printf("# corpus: files=%zu bytes=%llu\n", nentries, (unsigned long long)corpus_bytes);
            for (i = 0; i < kcount; i++) {
                print_human_row("total", &total_stats[i], &cfg);
            }
            for (int c = 0; c < ncat; c++) {
                printf("# category: %s\n", cats[c]);
                for (i = 0; i < kcount; i++) {
                    print_human_row(cats[c], &cat_stats[(size_t)c * (size_t)kcount + (size_t)i], &cfg);
                }
            }
        }
    }

    for (ei = 0u; ei < nentries; ei++) { free(entries[ei].path); }
    free(entries);
    for (i = 0; i < ncat; i++) { free(cats[i]); }
    free(cats);
    free(cat_stats); free(total_stats);
    free(chunk_buf); free(comp_buf); free(dec_buf); free(ws);
    return failed ? 1 : 0;
}