/*
 * test_main.c — 开发包 30 验收测试（AC-30.1 ~ AC-30.14，含 AC-30.11/.12 批量簇读写）
 * ============================================================================
 * 覆盖（逐条对应 meta 仓 `StFS开发包/30-存储抽象层/开发包.md` 的验收表）：
 *   AC-30.1  簇读写往返一致，含跨界（非 4 KB 对齐）读写
 *   AC-30.2  CRC32C 校验失败返回 CORRUPT 且上报**具体簇号**
 *   AC-30.3  读错误触发一次写修复；该写失败时返回**写类**错误（非读类）
 *   AC-30.4  坏道位图损坏时可从扫描重建，且不导致挂载失败
 *   AC-30.5  位图分片变更只影响该分片的世代号
 *   AC-30.6  常规写入不占用紧急保留空间（分配之前检查）
 *   AC-30.7  S.M.A.R.T. 属性映射为统一语义；smart_available == 0 时不报错
 *   AC-30.8  批量簇读写按顺序落盘（设备侧 LBA 轨迹）
 *   AC-30.9  NAND 能力探测恒返回"不可用"，且不产生 NAND 相关调用
 *   AC-30.10 只读设备上任何写路径返回 READ_ONLY 或 DEVICE_WRITE_PROTECTED
 *   AC-30.13 写入即修复：介质类写失败登记坏道；权限类失败不登记；批量不过判
 *   AC-30.14 bitmap_needs_rescan：置位/盘上可见/扫描清除/清除落盘四处外部判据
 *   AC-30.15 只读挂载发现坏道：位置可见（bad_cluster/bad_lba）、登记为零（不许假装修好）
 *   AC-30.16 位图可用性查询：trusted 位与"未启用/待重扫/脏片丢失"三种成因一一对应
 *   AC-30.18 坏道上报的降级可见：action_status 在错误路径上必须 == rc（不许留 OK）
 *   AC-30.19 flush 报**真实写入字节**：bytes_flushed == shards_written * 1024（可复算）；
 *            没有脏分片 ⇒ 0 且返回码不是错误（0 是合法事实，不是"没测"）
 * 另含：几何推导与入参边界、簇头 CRC 助手、统计与句柄生命周期。
 *
 * 测试设备见 test/test_device.c（RAM 镜像 + 坏道列表 + LBA 轨迹 + S.M.A.R.T. 桩）。
 */

/* POSIX 特性测试宏须早于任何系统头 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "test_device.h"
#include "storage_internal.h"
#include "safepath.h"
#include <stddef.h>   /* 包内 SPI：批量原语（表面收窄后不在公开头） */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 微型测试框架                                                        */
/* ------------------------------------------------------------------ */

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (cond) {                                                            \
            g_pass++;                                                          \
        } else {                                                               \
            g_fail++;                                                          \
            printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                      \
    } while (0)

typedef void (*test_fn)(void);

static void run_test(const char *name, test_fn fn)
{
    int p0 = g_pass;
    int f0 = g_fail;

    printf("[ RUN  ] %s\n", name);
    fn();
    printf("[ %s ] %s  (%d 项检查%s)\n", g_fail == f0 ? " OK " : "FAIL", name,
           g_pass - p0, g_fail == f0 ? "" : ", 有失败");
}

/* ------------------------------------------------------------------ */
/* 夹具：设备 + 上下文 + 调用方缓冲                                    */
/* ------------------------------------------------------------------ */

#define FX_CLUSTER_SIZE 4096u
#define FX_PAYLOAD (FX_CLUSTER_SIZE - STFS_STORAGE_CLUSTER_HEAD_BYTES)
#define FX_SCRATCH_BYTES 65536u
#define FX_CACHE_BYTES (STFS_ST_BITMAP_CACHE_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES)

#define FX_RING_SLOTS 4u

typedef struct fixture {
    test_device_t td;
    stfs_st_context_t ctx;
    stfs_handle_t h;
    uint32_t cluster_size;
    uint32_t reserved0;      /* 显式补齐：保证后面的缓冲 8 字节对齐 */
    uint8_t scratch[FX_SCRATCH_BYTES];
    /* 位图缓存必须 8 字节对齐（槽内存就是盘上记录，本层按结构体访问） */
    _Alignas(8) uint8_t cache[FX_CACHE_BYTES];
    uint8_t buf[FX_SCRATCH_BYTES];
    uint8_t buf2[FX_SCRATCH_BYTES];
} fixture_t;

static fixture_t g_fx1;

/* 上下文重建（保留设备与镜像，模拟"卸载后重新挂载"） */
static int fx_open_ctx(fixture_t *fx, uint32_t flags)
{
    memset(&fx->ctx, 0, sizeof(fx->ctx));
    memset(fx->cache, 0, sizeof(fx->cache));
    td_mk_safe_ctx(&fx->td, &fx->ctx.safe);
    fx->ctx.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    fx->ctx.flags = flags;
    fx->ctx.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    fx->ctx.geometry.cluster_size = fx->cluster_size;
    fx->ctx.cache_slots = STFS_ST_BITMAP_CACHE_SLOTS;
    fx->ctx.cache_memory = fx->cache;
    /* 2026-11-20：位图缓存的**事实大小**必须给（open 会按格式常量校验"够不够"）。 */
    fx->ctx.cache_bytes = (uint32_t)sizeof(fx->cache);
    fx->ctx.cluster_scratch = fx->scratch;
    fx->ctx.cluster_scratch_bytes = (uint32_t)sizeof(fx->scratch);
    fx->ctx.host.struct_size = (uint32_t)sizeof(stfs_st_host_fns_t);
    fx->ctx.host.cookie = &fx->td;
    fx->ctx.host.smart_read = td_smart_read;
    fx->ctx.host.event_notify = td_notify;
    return stfs_st_open(&fx->ctx, &fx->h) == STFS_OK ? 1 : 0;
}

/* 位图缓存契约用例专用：显式给 slots/mem/bytes（默认夹具走 fx_open_ctx 的固定值）。
 * 2026-11-20：`cache_bytes` 是"这块内存多大"的**事实**，open 会按格式常量校验它。 */
static int fx_open_raw(fixture_t *fx, uint32_t flags, uint32_t cluster_size,
                       uint32_t slots, uint8_t *mem, uint32_t bytes)
{
    memset(fx->scratch, 0, sizeof(fx->scratch));
    memset(fx->buf, 0, sizeof(fx->buf));
    memset(fx->buf2, 0, sizeof(fx->buf2));
    if (td_init(&fx->td, TD_VOLUME_SECTORS) != STFS_OK) {
        return 0;
    }
    fx->cluster_size = cluster_size;
    memset(&fx->ctx, 0, sizeof(fx->ctx));
    memset(fx->cache, 0, sizeof(fx->cache));
    td_mk_safe_ctx(&fx->td, &fx->ctx.safe);
    fx->ctx.struct_size = (uint32_t)sizeof(fx->ctx);
    fx->ctx.flags = flags;
    fx->ctx.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    fx->ctx.geometry.cluster_size = cluster_size;
    fx->ctx.cache_slots = slots;
    fx->ctx.cache_memory = mem;
    fx->ctx.cache_bytes = bytes;
    fx->ctx.cluster_scratch = fx->scratch;
    fx->ctx.cluster_scratch_bytes = (uint32_t)sizeof(fx->scratch);
    fx->ctx.host.struct_size = (uint32_t)sizeof(stfs_st_host_fns_t);
    fx->ctx.host.cookie = &fx->td;
    fx->ctx.host.smart_read = td_smart_read;
    fx->ctx.host.event_notify = td_notify;
    return stfs_st_open(&fx->ctx, &fx->h) == STFS_OK ? 1 : 0;
}

static int fx_open(fixture_t *fx, uint32_t flags, uint32_t cluster_size)
{
    memset(fx->scratch, 0, sizeof(fx->scratch));
    memset(fx->buf, 0, sizeof(fx->buf));
    memset(fx->buf2, 0, sizeof(fx->buf2));
    if (td_init(&fx->td, TD_VOLUME_SECTORS) != STFS_OK) {
        return 0;
    }
    fx->cluster_size = cluster_size;
    return fx_open_ctx(fx, flags);
}

static void fx_close(fixture_t *fx)
{
    (void)stfs_st_close(fx->h);
    fx->h = STFS_HANDLE_INVALID;
}

static void fx_dispose(fixture_t *fx)
{
    td_free(&fx->td);
}

/* 独立复算簇 → LBA（与实现互为交叉验证：实现算错时 AC-30.1 的往返会先红） */
static uint64_t fx_cluster_lba(const fixture_t *fx, uint32_t cluster)
{
    uint32_t i;

    for (i = 0; i < fx->ctx.segment_count; i++) {
        uint64_t base = fx->ctx.segment_cluster_base[i];
        uint64_t n = fx->ctx.segment_cluster_count[i];
        if ((uint64_t)cluster >= base && (uint64_t)cluster < base + n) {
            return fx->ctx.geometry.segments[i].start_lba +
                   ((uint64_t)cluster - base) * fx->ctx.cluster_sectors;
        }
    }
    return 0;
}

static uint64_t fx_shard_lba(const fixture_t *fx, uint32_t shard)
{
    return fx->ctx.geometry.bitmap_lba + STFS_STORAGE_BITMAP_HEADER_SECTORS +
           (uint64_t)shard * STFS_STORAGE_BITMAP_SHARD_SECTORS;
}

static void fill_pattern(uint8_t *p, uint32_t n, uint8_t seed)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        p[i] = (uint8_t)(seed + (uint8_t)(i * 31u) + (uint8_t)(i >> 3));
    }
}

/*
 * 确定性伪随机（AC-30.1 的"随机偏移往返测试"用）。
 * 固定种子 ⇒ 用例可复现、失败可重放；不要换成 rand()（跨平台实现不同）。
 */
static uint32_t g_rng = 0x5EED1234u;

static uint32_t rng_next(void)
{
    g_rng = g_rng * 1103515245u + 12345u;
    return (g_rng >> 9) & 0x00FFFFFFu;
}

static void init_io_result(stfs_st_io_result_t *r)
{
    memset(r, 0, sizeof(*r));
    r->struct_size = (uint32_t)sizeof(*r);
}

static void init_io_opts(stfs_st_io_options_t *o, uint64_t offset, uint32_t len,
                         uint8_t *buf, uint32_t verify)
{
    memset(o, 0, sizeof(*o));
    o->struct_size = (uint32_t)sizeof(*o);
    o->offset = offset;
    o->length = len;
    o->buf = buf;
    o->buf_len = len;
    o->verify = verify;
    o->purpose = STFS_ST_PURPOSE_NORMAL;
}

static void init_report(stfs_st_report_result_t *r)
{
    memset(r, 0, sizeof(*r));
    r->struct_size = (uint32_t)sizeof(*r);
}

/* ------------------------------------------------------------------ */
/* AC-30.1 簇读写往返一致，含跨界（非 4 KB 对齐）读写                   */
/* ------------------------------------------------------------------ */

/* test_ac30_1_roundtrip：整簇往返 + 非对齐字节范围往返（跨簇） + 三档簇大小 */
static void test_ac30_1_roundtrip(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_result_t r;
    uint32_t cases[5];
    uint32_t i;
    uint64_t lba;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    CHECK(fx->ctx.payload_bytes == (uint64_t)FX_PAYLOAD);
    CHECK(fx->ctx.cluster_count > 0u);
    CHECK(fx->ctx.segment_count >= 1u);

    cases[0] = 0u;
    cases[1] = 1u;
    cases[2] = 7u;
    cases[3] = 123u;
    cases[4] = (uint32_t)(fx->ctx.cluster_count - 1u);

    for (i = 0; i < 5u; i++) {
        uint32_t c = cases[i];
        init_io_result(&r);
        fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, (uint8_t)(c + 1u));
        CHECK(stfs_st_cluster_write(fx->h, c, fx->buf, (uint32_t)FX_PAYLOAD,
                                    STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
        CHECK(r.bytes_done == (uint32_t)FX_PAYLOAD);
        memset(fx->buf2, 0, (size_t)FX_PAYLOAD);
        init_io_result(&r);
        CHECK(stfs_st_cluster_read(fx->h, c, fx->buf2, (uint32_t)FX_PAYLOAD,
                                   STFS_VERIFY_CRC32C, &r) == STFS_OK);
        CHECK(memcmp(fx->buf, fx->buf2, FX_PAYLOAD) == 0);
        CHECK(r.bad_cluster == STFS_ST_CLUSTER_NONE);
    }

    /* 簇头在盘上自洽：CRC 助手独立核验（AC-30.1 的"校验和真的写对了"） */
    lba = fx_cluster_lba(fx, 7u);
    {
        uint8_t *raw = td_at(&fx->td, lba);
        CHECK(raw != NULL);
        CHECK(stfs_st_cluster_verify(raw, FX_CLUSTER_SIZE) == 1);
        CHECK(stfs_st_read_u32le(raw) == stfs_st_cluster_crc(raw, FX_CLUSTER_SIZE));
        CHECK(stfs_st_read_u32le(raw + 4) == 0u); /* flags 必须为 0 */
    }

    /* 非 4 KB 对齐、跨簇边界的字节范围往返 */
    {
        struct {
            uint64_t off;
            uint32_t len;
        } spans[5];
        uint32_t k;

        spans[0].off = 0u;
        spans[0].len = 1u;
        spans[1].off = 3u;
        spans[1].len = (uint32_t)FX_PAYLOAD - 1u;
        spans[2].off = (uint64_t)FX_PAYLOAD * 2u + 1u;
        spans[2].len = 9u;
        spans[3].off = (uint64_t)FX_PAYLOAD * 3u - 1u;
        spans[3].len = 3u; /* 恰好跨簇边界 */
        spans[4].off = (uint64_t)FX_PAYLOAD * 5u - 100u;
        spans[4].len = (uint32_t)FX_PAYLOAD + 500u; /* 跨两簇的偏斜范围 */

        for (k = 0; k < 5u; k++) {
            stfs_st_io_options_t o;
            stfs_st_io_result_t w;
            stfs_st_io_result_t rd;

            fill_pattern(fx->buf, spans[k].len, (uint8_t)(0x40u + k));
            init_io_opts(&o, spans[k].off, spans[k].len, fx->buf, STFS_VERIFY_NONE);
            init_io_result(&w);
            CHECK(stfs_st_write(fx->h, &o, &w) == STFS_OK);
            CHECK(w.bytes_done == spans[k].len);

            memset(fx->buf2, 0, spans[k].len);
            init_io_opts(&o, spans[k].off, spans[k].len, fx->buf2, STFS_VERIFY_CRC32C);
            init_io_result(&rd);
            CHECK(stfs_st_read(fx->h, &o, &rd) == STFS_OK);
            CHECK(rd.bytes_done == spans[k].len);
            CHECK(memcmp(fx->buf, fx->buf2, spans[k].len) == 0);
        }
    }

    /* 随机偏移往返（对应 AC-30.1 的"随机偏移往返测试"）：固定种子、64 组非对齐偏移与长度 */
    {
        uint32_t k;

        for (k = 0; k < 64u; k++) {
            stfs_st_io_options_t o;
            stfs_st_io_result_t w;
            stfs_st_io_result_t rd;
            uint64_t max_off = fx->ctx.capacity_bytes - 4096u;
            uint64_t off = (((uint64_t)rng_next() << 12) | (uint64_t)rng_next()) % max_off;
            uint32_t len = 1u + (rng_next() % 3000u);

            fill_pattern(fx->buf, len, (uint8_t)(0x10u + k));
            init_io_opts(&o, off, len, fx->buf, STFS_VERIFY_NONE);
            init_io_result(&w);
            CHECK(stfs_st_write(fx->h, &o, &w) == STFS_OK);
            CHECK(w.bytes_done == len);

            memset(fx->buf2, 0, len);
            init_io_opts(&o, off, len, fx->buf2, STFS_VERIFY_CRC32C);
            init_io_result(&rd);
            CHECK(stfs_st_read(fx->h, &o, &rd) == STFS_OK);
            CHECK(rd.bytes_done == len);
            CHECK(memcmp(fx->buf, fx->buf2, len) == 0);
        }
    }

    /* 另两档簇大小各来一次整簇 + 跨界往返 */
    {
        static const uint32_t sizes[2] = {16384u, 65536u};
        uint32_t k;

        fx_close(fx);
        for (k = 0; k < 2u; k++) {
            uint32_t cs = sizes[k];
            uint32_t payload = cs - STFS_STORAGE_CLUSTER_HEAD_BYTES;
            stfs_st_io_options_t o;
            stfs_st_io_result_t rd;

            fx_dispose(fx);
            CHECK(fx_open(fx, 0u, cs));
            CHECK(fx->ctx.payload_bytes == payload);

            fill_pattern(fx->buf, payload, (uint8_t)(0x80u + k));
            init_io_result(&rd);
            CHECK(stfs_st_cluster_write(fx->h, 2u, fx->buf, payload,
                                        STFS_ST_PURPOSE_NORMAL, &rd) == STFS_OK);
            memset(fx->buf2, 0, payload);
            init_io_result(&rd);
            CHECK(stfs_st_cluster_read(fx->h, 2u, fx->buf2, payload, STFS_VERIFY_CRC32C,
                                       &rd) == STFS_OK);
            CHECK(memcmp(fx->buf, fx->buf2, payload) == 0);

            /* 跨簇边界：从倒数第 7 字节写 32 字节 */
            fill_pattern(fx->buf, 32u, 0xC3u);
            init_io_opts(&o, (uint64_t)payload - 7u, 32u, fx->buf, STFS_VERIFY_NONE);
            init_io_result(&rd);
            CHECK(stfs_st_write(fx->h, &o, &rd) == STFS_OK);
            memset(fx->buf2, 0, 32u);
            init_io_opts(&o, (uint64_t)payload - 7u, 32u, fx->buf2, STFS_VERIFY_CRC32C);
            init_io_result(&rd);
            CHECK(stfs_st_read(fx->h, &o, &rd) == STFS_OK);
            CHECK(memcmp(fx->buf, fx->buf2, 32u) == 0);

            fx_close(fx);
            fx_dispose(fx);
        }
    }
}

/* ------------------------------------------------------------------ */
/* AC-30.2 校验失败 → CORRUPT 且上报具体簇号                            */
/* ------------------------------------------------------------------ */

/* test_ac30_2_crc_mismatch：篡改单簇载荷/簇头，核对簇号与 CRC 事实链 */
static void test_ac30_2_crc_mismatch(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_result_t r;
    uint64_t lba4;
    uint64_t lba5;
    uint8_t *raw;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x11u);
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 4u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x22u);
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 5u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);

    lba4 = fx_cluster_lba(fx, 4u);
    lba5 = fx_cluster_lba(fx, 5u);
    raw = td_at(&fx->td, lba4);
    CHECK(raw != NULL);
    raw[STFS_STORAGE_CLUSTER_HEAD_BYTES + 100u] ^= 0xFFu; /* 篡改载荷一个字节 */

    /* 校验模式下必须报 CORRUPT，并给出具体簇号与 LBA */
    memset(fx->buf2, 0, (size_t)FX_PAYLOAD);
    init_io_result(&r);
    CHECK(stfs_st_cluster_read(fx->h, 4u, fx->buf2, (uint32_t)FX_PAYLOAD,
                               STFS_VERIFY_CRC32C, &r) == STFS_ERR_CORRUPT);
    CHECK(r.bad_cluster == 4u);
    CHECK(r.bad_lba == lba4);
    CHECK(r.crc_expected != r.crc_actual);
    CHECK(r.bytes_done == 0u);

    /* CRC32C_AND_REPAIR 对"校验失败"不做重映射（修复动作不同：损坏要重建） */
    init_io_result(&r);
    CHECK(stfs_st_cluster_read(fx->h, 4u, fx->buf2, (uint32_t)FX_PAYLOAD,
                               STFS_VERIFY_CRC32C_AND_REPAIR, &r) == STFS_ERR_CORRUPT);
    CHECK(r.repair_attempted == 0u);

    /* verify = NONE：本层只搬簇、不解释（INV-4），读到的是被篡改的数据 */
    init_io_result(&r);
    CHECK(stfs_st_cluster_read(fx->h, 4u, fx->buf2, (uint32_t)FX_PAYLOAD,
                               STFS_VERIFY_NONE, &r) == STFS_OK);

    /* 篡改簇头 CRC 本身：同样必须报 CORRUPT 并点名该簇 */
    raw = td_at(&fx->td, lba4);
    raw[0] ^= 0x01u;
    init_io_result(&r);
    CHECK(stfs_st_cluster_read(fx->h, 4u, fx->buf2, (uint32_t)FX_PAYLOAD,
                               STFS_VERIFY_CRC32C, &r) == STFS_ERR_CORRUPT);
    CHECK(r.bad_cluster == 4u);
    CHECK(r.bad_lba == lba4);

    /* 跨簇读：坏的是第二簇 → bytes_done = 第一簇的载荷字节数 */
    {
        stfs_st_io_options_t o;
        uint32_t len = (uint32_t)FX_PAYLOAD * 2u;

        /* 先把簇 4 重新写回有效内容（前面为验证报文链篡改过它） */
        fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x34u);
        init_io_result(&r);
        CHECK(stfs_st_cluster_write(fx->h, 4u, fx->buf, (uint32_t)FX_PAYLOAD,
                                    STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
        raw = td_at(&fx->td, lba5);
        raw[STFS_STORAGE_CLUSTER_HEAD_BYTES] ^= 0x5Au;
        init_io_opts(&o, (uint64_t)FX_PAYLOAD * 4u, len, fx->buf2, STFS_VERIFY_CRC32C);
        init_io_result(&r);
        CHECK(stfs_st_read(fx->h, &o, &r) == STFS_ERR_CORRUPT);
        CHECK(r.bad_cluster == 5u);
        CHECK(r.bytes_done == (uint32_t)FX_PAYLOAD);
    }

    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.3 读错误 → 一次写修复；写失败返回写类错误                      */
/* ------------------------------------------------------------------ */

/* test_ac30_3_read_error_repair：三段（修复成功 / 修复写失败 / 非修复模式保守登记） */
static void test_ac30_3_read_error_repair(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_result_t r;
    uint32_t writes_before;

    /* —— 第一段：读错误触发**恰好一次**写修复，随后读回成功 —— */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x44u);
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 3u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    fx->td.fail_next_reads = 1u;
    fx->td.read_fail_mode = TD_FAIL_TIMEOUT;
    writes_before = fx->td.write_calls;
    init_io_result(&r);
    CHECK(stfs_st_cluster_read(fx->h, 3u, fx->buf2, (uint32_t)FX_PAYLOAD,
                               STFS_VERIFY_CRC32C_AND_REPAIR, &r) == STFS_OK);
    CHECK(r.repair_attempted == 1u);
    CHECK(r.repair_succeeded == 1u);
    CHECK(fx->td.write_calls - writes_before == 1u);
    CHECK(memcmp(fx->buf, fx->buf2, FX_PAYLOAD) == 0);
    fx_close(fx);
    fx_dispose(fx);

    /* —— 第二段：修复写失败 → 必须返回**写类**错误（AC-30.3 后半） —— */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x55u);
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 3u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    fx->td.fail_next_reads = 1u;
    fx->td.read_fail_mode = TD_FAIL_TIMEOUT;
    fx->td.fail_next_writes = 16u; /* 持续失败：连 L4 的快速重试也失败 */
    fx->td.write_fail_mode = TD_FAIL_WRITE_PROTECT;
    init_io_result(&r);
    {
        stfs_status_t rc = stfs_st_cluster_read(fx->h, 3u, fx->buf2, (uint32_t)FX_PAYLOAD,
                                                STFS_VERIFY_CRC32C_AND_REPAIR, &r);
        CHECK(rc == STFS_ERR_DEVICE_WRITE_PROTECTED);
        CHECK(rc != STFS_ERR_TIMEOUT);
        CHECK(rc != STFS_ERR_CORRUPT);
    }
    CHECK(r.repair_attempted == 1u);
    CHECK(r.repair_succeeded == 0u);
    fx_close(fx);
    fx_dispose(fx);

    /* —— 第三段：非修复模式（纯校验）下不升级为写，只保守登记坏道 —— */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x66u);
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 6u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    fx->td.fail_next_reads = 1u;
    fx->td.read_fail_mode = TD_FAIL_TIMEOUT;
    td_trace_clear(&fx->td);
    init_io_result(&r);
    CHECK(stfs_st_cluster_read(fx->h, 6u, fx->buf2, (uint32_t)FX_PAYLOAD,
                               STFS_VERIFY_CRC32C, &r) == STFS_ERR_TIMEOUT);
    /* 没有偷偷写**这个簇**（位图登记会写位图区，那不是数据修复） */
    {
        uint64_t cl = fx_cluster_lba(fx, 6u);
        uint32_t k;
        int data_write = 0;

        for (k = 0; k < fx->td.trace_count; k++) {
            if (fx->td.trace_op[k] == 1u && fx->td.trace_lba[k] == cl) {
                data_write = 1;
            }
        }
        CHECK(data_write == 0);
    }
    CHECK(r.repair_attempted == 0u);
    {
        uint32_t isbad = 0;
        uint64_t lba = fx_cluster_lba(fx, 6u);
        CHECK(stfs_st_is_bad_sector(fx->h, lba, &isbad) == STFS_OK);
        CHECK(isbad == 1u);
        CHECK(r.bad_sector_reported >= 1u);
    }
    fx_close(fx);
    fx_dispose(fx);

    /* —— 第四段（2026-11-13 收窄）：`AND_REPAIR` 读**未写**簇 ⇒ 不修、**设备零写** ——
     * 为什么必须有：`AND_REPAIR` 的前提是"这簇应当有数据"。未写簇没有内容可救，
     * 整簇写 0 只会是无谓写、甚至覆盖证据；而"读错⇒修一次"的旧行为会**每读必写**。
     * 判据不认"没崩/没变坏"，只认三个可测事实：错误码原样、`repairs_attempted` 不动、
     * 设备 `write_calls` 一个字都不增（连坏道位图也不写 —— 位图是持久化状态，过判）。 */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    CHECK(stfs_st_mark_unwritten(fx->h, 9u, 1u) == STFS_OK);   /* 9 号簇：**从未写过** */
    fx->td.fail_next_reads = 1u;
    fx->td.read_fail_mode = TD_FAIL_TIMEOUT;
    td_trace_clear(&fx->td);
    {
        uint32_t writes_before = fx->td.write_calls;
        uint64_t repairs_before = stfs_st_stats(fx->h)->repairs_attempted;

        init_io_result(&r);
        CHECK(stfs_st_cluster_read(fx->h, 9u, fx->buf2, (uint32_t)FX_PAYLOAD,
                                   STFS_VERIFY_CRC32C_AND_REPAIR, &r) == STFS_ERR_TIMEOUT);
        CHECK(r.bad_cluster == 9u);                       /* 位置照样可见（不静默） */
        CHECK(r.repair_attempted == 0u);                  /* 没尝试修复 */
        CHECK(stfs_st_stats(fx->h)->repairs_attempted == repairs_before);
        CHECK(fx->td.write_calls == writes_before);        /* **设备零写** */
        {
            uint32_t k;
            int any_write = 0;

            for (k = 0; k < fx->td.trace_count; k++) {
                if (fx->td.trace_op[k] == 1u) {   /* 1 = 写 */
                    any_write = 1;
                }
            }
            CHECK(any_write == 0);             /* 设备轨迹里没有任何一次写 */
        }
    }
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.4 位图损坏可从扫描重建，且不导致挂载失败                       */
/* ------------------------------------------------------------------ */

/* test_ac30_4_bitmap_rebuild：清空位图区 → 挂载成功 → 重扫重新发现坏道 */
static void test_ac30_4_bitmap_rebuild(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_report_result_t rep;
    uint64_t bad_lba;
    uint64_t bm_lba;
    uint32_t bm_sectors;
    uint32_t isbad = 0;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    bad_lba = fx_cluster_lba(fx, 50u) + 3u;
    bm_lba = fx->ctx.geometry.bitmap_lba;
    bm_sectors = fx->ctx.geometry.bitmap_sectors;
    CHECK(bm_lba > 0u);
    CHECK(bm_sectors >= STFS_STORAGE_BITMAP_MIN_SECTORS);

    init_report(&rep);
    CHECK(stfs_st_bad_sector_report(fx->h, bad_lba, 1u, STFS_BADSECTOR_MARK_ONLY,
                                    &rep) == STFS_OK);
    CHECK(rep.marked == 1u);
    CHECK(rep.already_marked == 0u);
    CHECK(rep.affected_valid == 1u);
    CHECK(rep.affected_shard.kind == (uint32_t)STFS_SUBJECT_BAD_SECTOR_SHARD);
    CHECK(stfs_st_is_bad_sector(fx->h, bad_lba, &isbad) == STFS_OK);
    CHECK(isbad == 1u);
    fx_close(fx);

    /* 清空整个位图区（模拟位图损坏），并让该扇区成为**永久**读失败 */
    td_zero(&fx->td, bm_lba, bm_sectors);
    td_add_bad(&fx->td, bad_lba);

    /* (1) 不带重扫重开：挂载**不失败**，位图被重建为空（派生数据，不阻断挂载） */
    CHECK(fx_open_ctx(fx, 0u));
    CHECK(fx->ctx.bitmap_rebuilt > 0u);
    CHECK(fx->ctx.bitmap_needs_rescan == 1u);
    CHECK(stfs_st_is_bad_sector(fx->h, bad_lba, &isbad) == STFS_OK);
    CHECK(isbad == 0u);
    /* 关卷会把重建后的空位图落盘；再清一次，让下一段重新面对"位图损坏" */
    fx_close(fx);
    td_zero(&fx->td, bm_lba, bm_sectors);

    /* (2) 带"重建后重扫"重开：坏道由**扫描**重新推导出来 */
    CHECK(fx_open_ctx(fx, STFS_ST_OPEN_RESCAN_ON_REBUILD));
    CHECK(fx->ctx.bitmap_rebuilt > 0u);
    CHECK(stfs_st_is_bad_sector(fx->h, bad_lba, &isbad) == STFS_OK);
    CHECK(isbad == 1u);
    CHECK(fx->ctx.bitmap_needs_rescan == 0u); /* 重扫跑完，标记已清 */
    fx_close(fx);

    /*
     * (3) 旧格式镜像（版本号不符）：本层的格式版本升级路径。
     * B8 起本层格式版本统一为 1（人类裁定：未发布，不做多版本），
     * 故造一个"自洽但版本是 2"的头部（CRC 按当前布局算，故意只让 version 不对）；
     * 版本 2 正是 B8 之前本树写出的旧值，即真实存在的旧镜像。
     * 期望：版本检查判无效 → 重建 + 置 needs_rescan，**仍然不阻断挂载**。
     */
    {
        stfs_storage_bitmap_header_t old;
        uint8_t *sec = td_at(&fx->td, bm_lba);

        CHECK(sec != NULL);
        if (sec != NULL) {
            memset(&old, 0, sizeof(old));
            old.magic = STFS_STORAGE_BITMAP_MAGIC;
            old.struct_size = (uint32_t)sizeof(old);
            old.version = 2u; /* 旧版本（B8 前本树写出的 2u；当前 1u） */
            old.region_lba = bm_lba;
            old.covered_sectors = fx->ctx.partition_sectors;
            old.region_sectors = bm_sectors;
            old.shard_count = fx->ctx.shard_count;
            old.cover_sectors = STFS_STORAGE_BITMAP_COVER_SECTORS;
            old.partition_sectors = fx->ctx.partition_sectors;
            old.epoch = 1u;
            old.crc32c = stfs_st_bitmap_header_crc(&old); /* CRC 自洽，只有版本不对 */
            memset(sec, 0, STFS_ST_SECTOR_BYTES);
            memcpy(sec, &old, sizeof(old));

            CHECK(fx_open_ctx(fx, 0u));
            CHECK(fx->ctx.bitmap_rebuilt > 0u);
            CHECK(fx->ctx.bitmap_needs_rescan == 1u);
            fx_close(fx);
        }
    }

    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.5 位图分片变更只影响该分片的世代号                             */
/* ------------------------------------------------------------------ */

/* test_ac30_5_shard_generation：分片 2 变更 → 只有分片 2 的世代号与盘上记录变 */
static void test_ac30_5_shard_generation(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_report_result_t rep;
    stfs_subject_t subj;
    uint8_t snap[4][STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES];
    uint32_t s;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    CHECK(fx->ctx.shard_count >= 4u);

    /* 先在分片 0..3 各登记一个扇区，让四片都真实落盘 */
    for (s = 0; s < 4u; s++) {
        uint64_t lba = (uint64_t)s * STFS_STORAGE_BITMAP_COVER_SECTORS + 10u;
        init_report(&rep);
        CHECK(stfs_st_bad_sector_report(fx->h, lba, 1u, STFS_BADSECTOR_MARK_ONLY,
                                        &rep) == STFS_OK);
    }
    for (s = 0; s < 4u; s++) {
        uint8_t *rec = td_at(&fx->td, fx_shard_lba(fx, s));
        CHECK(rec != NULL);
        memcpy(snap[s], rec, STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
        memset(&subj, 0, sizeof(subj));
        CHECK(stfs_st_shard_subject(fx->h, s, &subj) == STFS_OK);
        CHECK(subj.kind == (uint32_t)STFS_SUBJECT_BAD_SECTOR_SHARD);
        CHECK(subj.a == s);
        CHECK(subj.gen == 2u); /* 新片从 1 起，第一次变更 → 2 */
    }

    /* 只动分片 2 */
    init_report(&rep);
    CHECK(stfs_st_bad_sector_report(fx->h,
                                    (uint64_t)2u * STFS_STORAGE_BITMAP_COVER_SECTORS + 20u,
                                    1u, STFS_BADSECTOR_MARK_ONLY, &rep) == STFS_OK);
    CHECK(rep.shards_changed == 1u);
    CHECK(rep.affected_shard.a == 2u);
    CHECK(rep.affected_shard.gen == 3u);

    for (s = 0; s < 4u; s++) {
        uint8_t *rec = td_at(&fx->td, fx_shard_lba(fx, s));
        memset(&subj, 0, sizeof(subj));
        CHECK(stfs_st_shard_subject(fx->h, s, &subj) == STFS_OK);
        if (s == 2u) {
            CHECK(subj.gen == 3u);
            CHECK(memcmp(snap[s], rec, STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES) != 0);
        } else {
            CHECK(subj.gen == 2u); /* 其它分片的世代号不受影响 */
            CHECK(memcmp(snap[s], rec, STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES) == 0);
        }
    }
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.6 常规写入不占用紧急保留空间                                   */
/* ------------------------------------------------------------------ */

/* test_ac30_6_emergency_reserve：95% 水位下常规分配 NO_SPACE，且一个字节都没写 */
static void test_ac30_6_emergency_reserve(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_space_t sp;
    stfs_st_io_options_t o;
    stfs_st_io_result_t r;
    uint64_t capacity;
    uint64_t expect_reserve;
    uint32_t writes_before;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    capacity = fx->ctx.capacity_bytes;
    CHECK(capacity > 0u);
    expect_reserve = (capacity * (uint64_t)STFS_STORAGE_EMERGENCY_RESERVE_PERMYRIAD +
                      (uint64_t)STFS_STORAGE_PERMYRIAD_BASE - 1u) /
                     (uint64_t)STFS_STORAGE_PERMYRIAD_BASE;
    CHECK(fx->ctx.reserved_bytes == expect_reserve);

    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    CHECK(stfs_st_space_query(fx->h, &sp) == STFS_OK);
    CHECK(sp.capacity_bytes == capacity);
    CHECK(sp.reserved_bytes == expect_reserve);
    CHECK(sp.reserve_permyriad == STFS_STORAGE_EMERGENCY_RESERVE_PERMYRIAD);
    CHECK(sp.allocatable_free_bytes == capacity - expect_reserve);

    /* 填到 95%（= 容量 - 紧急保留） */
    CHECK(stfs_st_space_set_used(fx->h, capacity - expect_reserve, 0u) == STFS_OK);
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    CHECK(stfs_st_space_query(fx->h, &sp) == STFS_OK);
    CHECK(sp.allocatable_free_bytes == 0u);
    CHECK(sp.free_bytes == expect_reserve);

    /* 常规写入（带新分配）：分配之前就被挡下，**设备一个字节都没写** */
    fill_pattern(fx->buf, 100u, 0x77u);
    writes_before = fx->td.write_calls;
    init_io_opts(&o, 0u, 100u, fx->buf, STFS_VERIFY_NONE);
    o.account_bytes = 100u;
    o.purpose = STFS_ST_PURPOSE_NORMAL;
    init_io_result(&r);
    CHECK(stfs_st_write(fx->h, &o, &r) == STFS_ERR_NO_SPACE);
    CHECK(fx->td.write_calls == writes_before);
    CHECK(stfs_st_space_check(fx->h, 1u, STFS_ST_PURPOSE_NORMAL) == STFS_ERR_NO_SPACE);

    /* 紧急借用可以动保留（INV-8 的唯一出口） */
    CHECK(stfs_st_space_check(fx->h, 1u, STFS_ST_PURPOSE_EMERGENCY) == STFS_OK);
    CHECK(stfs_st_space_check(fx->h, expect_reserve, STFS_ST_PURPOSE_EMERGENCY) == STFS_OK);
    /* 超过物理空闲：任何用途都 NO_SPACE */
    CHECK(stfs_st_space_check(fx->h, expect_reserve + 1u, STFS_ST_PURPOSE_EMERGENCY) ==
          STFS_ERR_NO_SPACE);
    init_io_result(&r);
    o.account_bytes = 100u;
    o.purpose = STFS_ST_PURPOSE_EMERGENCY;
    CHECK(stfs_st_write(fx->h, &o, &r) == STFS_OK);
    CHECK(fx->td.write_calls > writes_before);

    /* 原地写（不申请新空间）在 95% 水位上照旧可行 */
    init_io_opts(&o, 0u, 100u, fx->buf, STFS_VERIFY_NONE);
    o.account_bytes = 0u;
    init_io_result(&r);
    CHECK(stfs_st_write(fx->h, &o, &r) == STFS_OK);

    /* 分配器回报已用量：越界/自相矛盾的回报是入参错误 */
    CHECK(stfs_st_space_set_used(fx->h, capacity + 1u, 0u) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_st_space_set_used(fx->h, 0u, expect_reserve + 1u) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_st_space_set_used(fx->h, 10u, 20u) == STFS_ERR_INVALID_ARG);
    /* 保留已借空：紧急请求再要空间 → EMERGENCY_RESERVE_CONSUMED */
    CHECK(stfs_st_space_set_used(fx->h, capacity - expect_reserve, expect_reserve) ==
          STFS_OK);
    CHECK(stfs_st_space_check(fx->h, 1u, STFS_ST_PURPOSE_EMERGENCY) ==
          STFS_ERR_EMERGENCY_RESERVE_CONSUMED);
    CHECK(stfs_st_space_check(fx->h, 1u, STFS_ST_PURPOSE_NORMAL) == STFS_ERR_NO_SPACE);

    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.7 S.M.A.R.T. 归一化；不可用时不报错                            */
/* ------------------------------------------------------------------ */

/* test_ac30_7_smart_normalize：语义映射 + 阈值跃迁登记事件 + 无 SMART 宿主 */
static void test_ac30_7_smart_normalize(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_smart_attr_t attrs[7];
    stfs_st_smart_state_t state;
    stfs_device_health_t health;
    stfs_st_smart_policy_t policy;
    const stfs_st_stats_t *stats;

    memset(attrs, 0, sizeof(attrs));
    attrs[0].id = 5u;   attrs[0].sem = 0u;   attrs[0].raw = 42u;   /* 重映射 */
    attrs[1].id = 197u; attrs[1].sem = 0u;   attrs[1].raw = 3u;    /* 待处理 */
    attrs[2].id = 187u; attrs[2].sem = 0u;   attrs[2].raw = 7u;    /* 不可纠正 */
    attrs[3].id = 198u; attrs[3].sem = 0u;   attrs[3].raw = 9u;    /* 不可纠正（重叠语义取大） */
    attrs[4].id = 9u;   attrs[4].sem = 0u;   attrs[4].raw = 1234u; /* 通电小时 */
    attrs[5].id = 0xABu; attrs[5].sem = STFS_ST_SMART_SEM_HEALTH_PERCENT; attrs[5].raw = 88u;
    attrs[6].id = 200u; attrs[6].sem = 0u;   attrs[6].raw = 999u;  /* 未知语义：忽略 */

    CHECK(stfs_st_smart_normalize(attrs, 7u, &state) == STFS_OK);
    CHECK(state.available == 1u);
    CHECK(state.reallocated_sectors == 42u);
    CHECK(state.pending_sectors == 3u);
    CHECK(state.uncorrectable_sectors == 9u);
    CHECK(state.power_on_hours == 1234u);
    CHECK(state.health_percent == 88u);

    /* 归一化是纯函数：非法入参要拒 */
    CHECK(stfs_st_smart_normalize(NULL, 1u, &state) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_st_smart_normalize(attrs, 1u, NULL) == STFS_ERR_INVALID_ARG);

    /* 采集 → 阈值跃迁 → 登记迁移事件（低优先，走宿主回调） */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fx->td.attr_count = 7u;
    memcpy(fx->td.attrs, attrs, sizeof(attrs));
    memset(&policy, 0, sizeof(policy));
    policy.struct_size = (uint32_t)sizeof(policy);
    policy.reallocated_threshold = STFS_ST_SMART_DEFAULT_REALLOCATED_THRESHOLD;
    policy.pending_threshold = 1u;
    policy.uncorrectable_threshold = 1u;
    policy.poll_interval_ms = 1000u;

    memset(&health, 0, sizeof(health));
    health.struct_size = (uint32_t)sizeof(health);
    CHECK(stfs_st_smart_poll(fx->h, &policy, &health) == STFS_OK);
    CHECK(health.smart_available == 1u);
    CHECK(health.reallocated_sectors == 42u);
    CHECK(health.pending_sectors == 3u);
    CHECK(health.uncorrectable_sectors == 9u);
    CHECK(health.degraded == 1u);
    CHECK(health.migrations_triggered == 1u);
    CHECK(fx->td.notify_calls == 1u);
    CHECK(fx->td.last_notify_kind == (uint32_t)STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING);
    CHECK(fx->td.last_notify_subject.kind == (uint32_t)STFS_SUBJECT_DEFERRED_EVENT);
    stats = stfs_st_stats(fx->h);
    CHECK(stats != NULL);
    if (stats != NULL) {
        CHECK(stats->events_notified == 1u);
    }

    /* 再次采集：状态未跃迁 → **不重复登记**（避免事件风暴） */
    memset(&health, 0, sizeof(health));
    health.struct_size = (uint32_t)sizeof(health);
    CHECK(stfs_st_smart_poll(fx->h, &policy, &health) == STFS_OK);
    CHECK(fx->td.notify_calls == 1u);
    CHECK(health.migrations_triggered == 1u);

    /* device_health 是不重采的查询面 */
    memset(&health, 0, sizeof(health));
    health.struct_size = (uint32_t)sizeof(health);
    CHECK(stfs_st_device_health(fx->h, &health) == STFS_OK);
    CHECK(health.degraded == 1u);

    /* 跨包边界实证（决策 R-2）：L4 只收高优先事件，本迁移事件是低优先 → 被拒 */
    {
        stfs_safepath_v1_t sp;
        stfs_safe_context_t safe;
        stfs_safe_event_append_options_t ev;
        stfs_safe_event_append_result_t evr;

        memset(&sp, 0, sizeof(sp));
        sp.struct_size = (uint32_t)sizeof(sp);
        CHECK(stfs_sp_get_safepath_v1(&sp) == STFS_OK);
        td_mk_safe_ctx(&fx->td, &safe);
        memset(&ev, 0, sizeof(ev));
        ev.struct_size = (uint32_t)sizeof(ev);
        ev.kind = (uint32_t)STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING;
        ev.subject.kind = (uint32_t)STFS_SUBJECT_DEFERRED_EVENT;
        memset(&evr, 0, sizeof(evr));
        evr.struct_size = (uint32_t)sizeof(evr);
        CHECK(sp.event_append(&safe, &ev, &evr) == STFS_ERR_SAFEPATH_FORBIDDEN);
    }
    fx_close(fx);
    fx_dispose(fx);

    /* 无 S.M.A.R.T. 的宿主：返回 OK + smart_available = 0（AC-30.7 后半） */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fx->ctx.host.smart_read = NULL;
    memset(&health, 0, sizeof(health));
    health.struct_size = (uint32_t)sizeof(health);
    CHECK(stfs_st_smart_poll(fx->h, NULL, &health) == STFS_OK);
    CHECK(health.smart_available == 0u);
    CHECK(health.degraded == 0u);
    CHECK(health.reallocated_sectors == 0u);
    memset(&health, 0, sizeof(health));
    health.struct_size = (uint32_t)sizeof(health);
    CHECK(stfs_st_device_health(fx->h, &health) == STFS_OK);
    CHECK(health.smart_available == 0u);

    /* 宿主回调报"不支持"：同样不报错 */
    fx->ctx.host.smart_read = td_smart_read;
    fx->td.smart_not_supported = 1u;
    memset(&health, 0, sizeof(health));
    health.struct_size = (uint32_t)sizeof(health);
    CHECK(stfs_st_smart_poll(fx->h, NULL, &health) == STFS_OK);
    CHECK(health.smart_available == 0u);
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.8 批量簇读写按顺序落盘                                        */
/* ------------------------------------------------------------------ */

/* 测试用 ring 载荷（opcode 解码属 L3，测试里给一个最小解码器） */
typedef struct test_ring_payload {
    uint32_t kind;    /* STFS_ST_OP_* */
    uint32_t cluster;
    uint32_t pattern;
    uint32_t reserved0;
} test_ring_payload_t;

static uint8_t g_ring_mem[sizeof(stfs_ring_header_t) + FX_RING_SLOTS * STFS_RING_SLOT_SIZE];
static uint8_t g_ring_op_buf[FX_SCRATCH_BYTES];
static uint32_t g_decode_calls;

static stfs_status_t test_slot_decode(void *cookie, const stfs_ring_slot_t *slot,
                                      const uint8_t *payload, uint32_t payload_len,
                                      stfs_st_batch_op_t *out_op)
{
    test_ring_payload_t pl;

    (void)cookie;
    (void)slot;
    if (payload_len < sizeof(pl)) {
        return STFS_ERR_INVALID_ARG;
    }
    memcpy(&pl, payload, sizeof(pl));
    g_decode_calls++;
    memset(out_op, 0, sizeof(*out_op));
    out_op->struct_size = (uint32_t)sizeof(*out_op);
    out_op->kind = pl.kind;
    out_op->offset = (uint64_t)pl.cluster * FX_PAYLOAD;
    out_op->length = (uint32_t)FX_PAYLOAD;
    fill_pattern(g_ring_op_buf, (uint32_t)FX_PAYLOAD, (uint8_t)pl.pattern);
    out_op->buf = g_ring_op_buf;
    out_op->verify = STFS_VERIFY_CRC32C;
    out_op->purpose = STFS_ST_PURPOSE_NORMAL;
    return STFS_OK;
}

static void mk_ring_slot(uint32_t index, uint64_t seq, uint32_t state,
                         const test_ring_payload_t *pl)
{
    uint8_t *base = g_ring_mem + sizeof(stfs_ring_header_t) +
                    (size_t)index * STFS_RING_SLOT_SIZE;
    stfs_ring_slot_t *slot = (stfs_ring_slot_t *)(void *)base;

    memset(base, 0, STFS_RING_SLOT_SIZE);
    slot->index = index;
    slot->seq = seq;
    slot->state = state;
    slot->payload_len = (uint32_t)sizeof(*pl);
    memcpy(base + sizeof(stfs_ring_slot_t), pl, sizeof(*pl));
    slot->crc32c = stfs_sp_crc32c(base + sizeof(stfs_ring_slot_t), sizeof(*pl));
}

static void mk_ring_header(uint64_t committed, uint64_t acked)
{
    stfs_ring_header_t *h = (stfs_ring_header_t *)(void *)g_ring_mem;

    memset(g_ring_mem, 0, sizeof(g_ring_mem));
    h->magic = STFS_RING_MAGIC;
    h->struct_size = (uint32_t)sizeof(*h);
    h->abi_major = 1u;
    h->abi_minor = 1u;
    h->capacity = FX_RING_SLOTS;
    h->slot_size = STFS_RING_SLOT_SIZE;
    h->total_bytes = (uint64_t)sizeof(g_ring_mem);
    h->head = committed;
    h->committed_seq = committed;
    h->acked_seq = acked;
    h->free_slots = FX_RING_SLOTS;
}

/* test_ac30_8_batch_order：设备侧 LBA 轨迹断言"严格按提交顺序落盘" + ring 消费 */
static void test_ac30_8_batch_order(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_batch_op_t ops[4];
    stfs_st_batch_result_t res;
    uint32_t i;
    uint32_t w = 0;
    uint64_t expect[3];

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));

    /* 先让被读的簇成为有效数据（批量里的 READ 走 CRC32C 校验） */
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x90u);
    {
        stfs_st_io_result_t pre;
        init_io_result(&pre);
        CHECK(stfs_st_cluster_write(fx->h, 5u, fx->buf, (uint32_t)FX_PAYLOAD,
                                    STFS_ST_PURPOSE_NORMAL, &pre) == STFS_OK);
    }

    memset(ops, 0, sizeof(ops));
    /* 刻意让 LBA 顺序与提交顺序**不一致**：只有真按提交顺序落盘才能通过 */
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x91u);
    ops[0].struct_size = (uint32_t)sizeof(ops[0]);
    ops[0].kind = STFS_ST_OP_WRITE;
    ops[0].offset = (uint64_t)100u * FX_PAYLOAD;
    ops[0].length = (uint32_t)FX_PAYLOAD;
    ops[0].buf = fx->buf;
    ops[0].purpose = STFS_ST_PURPOSE_NORMAL;

    ops[1].struct_size = (uint32_t)sizeof(ops[1]);
    ops[1].kind = STFS_ST_OP_READ;
    ops[1].offset = (uint64_t)5u * FX_PAYLOAD;
    ops[1].length = (uint32_t)FX_PAYLOAD;
    ops[1].buf = fx->buf2;
    ops[1].verify = STFS_VERIFY_CRC32C;

    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x92u);
    ops[2].struct_size = (uint32_t)sizeof(ops[2]);
    ops[2].kind = STFS_ST_OP_WRITE;
    ops[2].offset = (uint64_t)3u * FX_PAYLOAD;
    ops[2].length = (uint32_t)FX_PAYLOAD;
    ops[2].buf = fx->buf;
    ops[2].purpose = STFS_ST_PURPOSE_NORMAL;

    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x93u);
    ops[3].struct_size = (uint32_t)sizeof(ops[3]);
    ops[3].kind = STFS_ST_OP_WRITE;
    ops[3].offset = (uint64_t)200u * FX_PAYLOAD;
    ops[3].length = (uint32_t)FX_PAYLOAD;
    ops[3].buf = fx->buf;
    ops[3].purpose = STFS_ST_PURPOSE_NORMAL;

    td_trace_clear(&fx->td);
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    CHECK(stfs_st_batch_run(fx->h, ops, 4u, 0u, &res) == STFS_OK);
    CHECK(res.ops_done == 4u);
    CHECK(res.ops_failed == 0u);
    CHECK(res.writes_issued == 3u);
    CHECK(res.commit_seq == 1u);

    expect[0] = fx_cluster_lba(fx, 100u);
    expect[1] = fx_cluster_lba(fx, 3u);
    expect[2] = fx_cluster_lba(fx, 200u);

    /* 整批的设备侧轨迹必须与提交顺序逐条一致（读也在序内） */
    CHECK(fx->td.trace_count == 4u);
    if (fx->td.trace_count == 4u) {
        CHECK(fx->td.trace_op[0] == 1u && fx->td.trace_lba[0] == expect[0]);
        CHECK(fx->td.trace_op[1] == 0u &&
              fx->td.trace_lba[1] == fx_cluster_lba(fx, 5u));
        CHECK(fx->td.trace_op[2] == 1u && fx->td.trace_lba[2] == expect[1]);
        CHECK(fx->td.trace_op[3] == 1u && fx->td.trace_lba[3] == expect[2]);
    }
    for (i = 0; i < fx->td.trace_count; i++) {
        if (fx->td.trace_op[i] == 1u) {
            CHECK(w < 3u && fx->td.trace_lba[i] == expect[w]);
            w++;
        }
    }
    CHECK(w == 3u);

    /* —— ring 适配：只消费 COMMITTED；ABORTED 跳过（acked_seq 可跳跃）；WRITING 停 —— */
    {
        test_ring_payload_t pl;
        uint8_t payload_buf[STFS_RING_PAYLOAD_MAX];
        stfs_ring_header_t *hdr;

        memset(&pl, 0, sizeof(pl));
        pl.kind = STFS_ST_OP_WRITE;
        pl.cluster = 300u;
        pl.pattern = 0xA1u;
        mk_ring_header(4u, 0u);
        mk_ring_slot(0u, 1u, (uint32_t)STFS_SLOT_COMMITTED, &pl);
        pl.cluster = 301u;
        mk_ring_slot(1u, 2u, (uint32_t)STFS_SLOT_ABORTED, &pl);
        pl.cluster = 302u;
        mk_ring_slot(2u, 3u, (uint32_t)STFS_SLOT_COMMITTED, &pl);
        pl.cluster = 303u;
        mk_ring_slot(3u, 4u, (uint32_t)STFS_SLOT_WRITING, &pl);

        td_trace_clear(&fx->td);
        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        CHECK(stfs_st_batch_run_ring(fx->h, (stfs_ring_header_t *)(void *)g_ring_mem,
                                    8u, 0u, test_slot_decode, NULL, payload_buf,
                                    (uint32_t)sizeof(payload_buf), &res) == STFS_OK);
        CHECK(res.ops_done == 2u);
        CHECK(res.slots_acked == 2u);
        CHECK(res.slots_skipped == 1u);
        CHECK(res.crc_mismatch == 0u);
        CHECK(res.acked_seq == 3u); /* 跳过序号 2 之后仍然确认到 3：**可跳跃** */
        hdr = (stfs_ring_header_t *)(void *)g_ring_mem;
        CHECK(hdr->acked_seq == 3u);
        {
            stfs_ring_slot_t *s0 = (stfs_ring_slot_t *)(void *)(g_ring_mem +
                sizeof(stfs_ring_header_t));
            stfs_ring_slot_t *s3 = (stfs_ring_slot_t *)(void *)(g_ring_mem +
                sizeof(stfs_ring_header_t) + 3u * STFS_RING_SLOT_SIZE);
            CHECK(s0->state == (uint32_t)STFS_SLOT_ACKED);
            CHECK(s3->state == (uint32_t)STFS_SLOT_WRITING); /* 未提交者决不触碰 */
        }
        CHECK(fx->td.trace_count == 2u);
        if (fx->td.trace_count == 2u) {
            CHECK(fx->td.trace_lba[0] == fx_cluster_lba(fx, 300u));
            CHECK(fx->td.trace_lba[1] == fx_cluster_lba(fx, 302u));
        }

        /* 载荷 CRC 不符：不得执行，也不确认 */
        memset(&pl, 0, sizeof(pl));
        pl.kind = STFS_ST_OP_WRITE;
        pl.cluster = 400u;
        pl.pattern = 0xB1u;
        mk_ring_header(1u, 0u);
        mk_ring_slot(0u, 1u, (uint32_t)STFS_SLOT_COMMITTED, &pl);
        {
            stfs_ring_slot_t *s0 = (stfs_ring_slot_t *)(void *)(g_ring_mem +
                sizeof(stfs_ring_header_t));
            s0->crc32c ^= 0xFFFFu; /* 破坏完整性 */
        }
        td_trace_clear(&fx->td);
        g_decode_calls = 0u;
        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(res);
        CHECK(stfs_st_batch_run_ring(fx->h, (stfs_ring_header_t *)(void *)g_ring_mem,
                                    8u, 0u, test_slot_decode, NULL, payload_buf,
                                    (uint32_t)sizeof(payload_buf), &res) ==
              STFS_ERR_CORRUPT);
        CHECK(res.crc_mismatch == 1u);
        CHECK(res.ops_done == 0u);
        CHECK(g_decode_calls == 0u);   /* 解码器都没被调用 = 真的没执行 */
        CHECK(fx->td.trace_count == 0u); /* 设备侧也没有任何 I/O */
    }

    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.9 NAND 能力探测恒"不可用"                                      */
/* ------------------------------------------------------------------ */

/* test_ac30_9_nand_probe：available 恒 0、能力位不含 NAND、且不产生任何设备调用 */
static void test_ac30_9_nand_probe(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_nand_probe_result_t probe;
    uint64_t caps = 0;
    uint32_t reads_before;
    uint32_t writes_before;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    CHECK(stfs_st_impl_caps(&caps) == STFS_OK);
    CHECK((caps & STFS_CAP_NAND_CACHE) == 0u); /* 混合加速禁止：不暴露该能力位（不是"二期"） */
    CHECK((caps & STFS_CAP_BAD_SECTOR_BITMAP) != 0u);
    CHECK((caps & STFS_CAP_DEVICE_HEALTH_MONITOR) != 0u);
    /* ★少报也是假绿：S2 的 discard 引擎在本层实现完整（113 项 S2 用例）⇒ 实现位必须置位。
     * 设备不支持是**降级**（noop_reason 如实回报），不是"实现没这个能力"。 */
    CHECK((caps & STFS_CAP_DISCARD) != 0u);
    CHECK((caps & STFS_CAP_INTEGRITY_CHECKSUMS) != 0u);

    reads_before = fx->td.read_calls;
    writes_before = fx->td.write_calls;
    memset(&probe, 0, sizeof(probe));
    probe.struct_size = (uint32_t)sizeof(probe);
    CHECK(stfs_st_nand_cache_probe(fx->h, &probe) == STFS_OK);
    CHECK(probe.available == 0u);
    CHECK(probe.frozen == 1u);
    CHECK((probe.impl_caps & STFS_CAP_NAND_CACHE) == 0u);
    CHECK(fx->td.read_calls == reads_before); /* 没有 NAND 相关调用 */
    CHECK(fx->td.write_calls == writes_before);

    CHECK(stfs_st_impl_caps(NULL) == STFS_ERR_INVALID_ARG);
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.10 只读设备上任何写路径返回 READ_ONLY / DEVICE_WRITE_PROTECTED */
/* ------------------------------------------------------------------ */

/* test_ac30_10_read_only：只读挂载 / 宿主声明写保护 / 设备拒绝写，三条路径 */
static void test_ac30_10_read_only(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_result_t r;
    stfs_st_io_options_t o;
    stfs_st_report_result_t rep;
    stfs_st_flush_result_t fl;
    stfs_st_batch_op_t bop;
    stfs_st_batch_result_t bres;
    stfs_handle_t ro_handle;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x31u);
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 9u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    fx_close(fx);

    /* (A) 以只读挂载：读通、写一律 READ_ONLY */
    CHECK(fx_open_ctx(fx, STFS_ST_OPEN_READ_ONLY));
    CHECK(fx->ctx.read_only == 1u);
    ro_handle = fx->h;
    memset(fx->buf2, 0, (size_t)FX_PAYLOAD);
    init_io_result(&r);
    CHECK(stfs_st_cluster_read(ro_handle, 9u, fx->buf2, (uint32_t)FX_PAYLOAD,
                               STFS_VERIFY_CRC32C, &r) == STFS_OK);
    CHECK(memcmp(fx->buf, fx->buf2, FX_PAYLOAD) == 0);

    init_io_result(&r);
    CHECK(stfs_st_cluster_write(ro_handle, 9u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_ERR_READ_ONLY);
    init_io_opts(&o, 0u, 64u, fx->buf, STFS_VERIFY_NONE);
    init_io_result(&r);
    CHECK(stfs_st_write(ro_handle, &o, &r) == STFS_ERR_READ_ONLY);
    init_report(&rep);
    CHECK(stfs_st_bad_sector_report(ro_handle, 0u, 1u, STFS_BADSECTOR_MARK_ONLY, &rep) ==
          STFS_ERR_READ_ONLY);
    CHECK(stfs_st_bad_sector_report(ro_handle, 0u, 1u, STFS_BADSECTOR_WRITE_TO_REPAIR,
                                    &rep) == STFS_ERR_READ_ONLY);
    memset(&fl, 0, sizeof(fl));
    fl.struct_size = (uint32_t)sizeof(fl);
    CHECK(stfs_st_flush(ro_handle, 1u, &fl) == STFS_ERR_READ_ONLY);
    memset(&bop, 0, sizeof(bop));
    bop.struct_size = (uint32_t)sizeof(bop);
    bop.kind = STFS_ST_OP_WRITE;
    bop.offset = 0u;
    bop.length = 64u;
    bop.buf = fx->buf;
    memset(&bres, 0, sizeof(bres));
    bres.struct_size = (uint32_t)sizeof(bres);
    CHECK(stfs_st_batch_run(ro_handle, &bop, 1u, 0u, &bres) == STFS_ERR_READ_ONLY);
    CHECK(bres.ops_done == 0u);
    /* 只读下扫描（要写位图）也被拒 */
    {
        stfs_st_scan_options_t so;
        stfs_st_scan_result_t sr;

        memset(&so, 0, sizeof(so));
        so.struct_size = (uint32_t)sizeof(so);
        so.sectors = 512u;
        so.scratch = fx->scratch;
        so.scratch_len = 512u;
        memset(&sr, 0, sizeof(sr));
        sr.struct_size = (uint32_t)sizeof(sr);
        CHECK(stfs_st_bad_sector_scan(ro_handle, &so, &sr) == STFS_ERR_READ_ONLY);
    }
    CHECK(stfs_st_close(ro_handle) == STFS_OK);
    fx->h = STFS_HANDLE_INVALID;

    /* (B) 宿主声明介质写保护：写一律 DEVICE_WRITE_PROTECTED */
    CHECK(fx_open_ctx(fx, STFS_ST_OPEN_DEVICE_WRITE_PROTECTED));
    CHECK(fx->ctx.write_protected == 1u);
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 9u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) ==
          STFS_ERR_DEVICE_WRITE_PROTECTED);
    init_io_opts(&o, 0u, 64u, fx->buf, STFS_VERIFY_NONE);
    init_io_result(&r);
    CHECK(stfs_st_write(fx->h, &o, &r) == STFS_ERR_DEVICE_WRITE_PROTECTED);
    init_report(&rep);
    CHECK(stfs_st_bad_sector_report(fx->h, 1u, 1u, STFS_BADSECTOR_MARK_ONLY, &rep) ==
          STFS_ERR_DEVICE_WRITE_PROTECTED);
    memset(&fl, 0, sizeof(fl));
    fl.struct_size = (uint32_t)sizeof(fl);
    CHECK(stfs_st_flush(fx->h, 1u, &fl) == STFS_ERR_DEVICE_WRITE_PROTECTED);
    fx_close(fx);

    /* (C) 设备自己拒绝写（宿主没声明）：由 L4 映射为 DEVICE_WRITE_PROTECTED */
    CHECK(fx_open_ctx(fx, 0u));
    fx->td.fail_next_writes = 64u;
    fx->td.write_fail_mode = TD_FAIL_WRITE_PROTECT;
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 9u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) ==
          STFS_ERR_DEVICE_WRITE_PROTECTED);
    CHECK(fx->ctx.write_protected == 1u); /* 事实被粘住（诊断可见） */
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.13 写入即修复：介质类写失败 ⇒ 登记坏道 + 如实回报位置        */
/* ------------------------------------------------------------------ */

/*
 * 设计稿 §十一.2 的三件套是「分区级坏道位图（分配器跳过）/ 写入触发修复 / 写入即修复」。
 * AC-30.3 只覆盖了**读**错误触发的写修复 ⇒「写入即修复」长期没有判据（本报告 ②B-4）。
 *
 * 本用例四段，正反两面都钉住：
 *   A 正路：单簇写终局失败（TIMEOUT）⇒ 该簇登记为坏 + `bad_cluster`/`bad_lba` 回报
 *           + 簇级查询（分配器输入侧）能看到它。
 *   B 闸门：**写权限类**失败（DEVICE_WRITE_PROTECTED）⇒ **不得**登记坏道
 *           （介质写不动 ≠ 介质坏；把权限问题记成坏道会永久吃掉容量）。
 *   C 不过判：批量写失败不知道是哪一簇 ⇒ 只回报起始位置，**一个簇都不登记**。
 *   D 精确化：调用方按 C 的回报逐簇重试 ⇒ 失败的那一簇才被登记，邻簇不受牵连。
 *
 * 判据只认外部事实（设备侧坏道位图 + 簇级查询），不认组件自报计数器。
 */
static void test_ac30_13_write_failure_marks_bad(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_result_t r;
    uint64_t lba3;
    uint32_t isbad = 0u;

    /* —— A 正路：单簇写 TIMEOUT ⇒ 登记坏道 —— */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x77u);
    lba3 = fx_cluster_lba(fx, 3u);
    fx->td.fail_next_writes = 2u;          /* 连 L4 的快速重试一起失败 ⇒ 终局 */
    fx->td.write_fail_mode = TD_FAIL_TIMEOUT;
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 3u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_ERR_TIMEOUT);
    CHECK(r.bad_cluster == 3u);            /* 如实回报"坏在哪" */
    CHECK(r.bad_lba == lba3);
    CHECK(r.bad_sector_reported >= 1u);    /* 真的登记了（不是只填字段） */
    isbad = 0u;
    CHECK(stfs_st_is_bad_sector(fx->h, lba3, &isbad) == STFS_OK);
    CHECK(isbad == 1u);                    /* 外部事实：位图里确实置位 */
    isbad = 0u;
    CHECK(stfs_st_cluster_is_bad(fx->h, 3u, &isbad) == STFS_OK);
    CHECK(isbad == 1u);                    /* 分配器（70）输入侧能看到 */
    fx_close(fx);
    fx_dispose(fx);

    /* —— B 闸门：写权限类失败**不得**登记坏道 —— */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x78u);
    fx->td.fail_next_writes = 2u;
    fx->td.write_fail_mode = TD_FAIL_WRITE_PROTECT;
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 5u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) ==
          STFS_ERR_DEVICE_WRITE_PROTECTED);
    CHECK(r.bad_lba == 0u);                /* 非介质类 ⇒ 不填位置 */
    isbad = 0u;
    CHECK(stfs_st_is_bad_sector(fx->h, fx_cluster_lba(fx, 5u), &isbad) == STFS_OK);
    CHECK(isbad == 0u);                    /* 关键负对照：没有把权限问题记成坏道 */
    fx_close(fx);
    fx_dispose(fx);

    /* —— B2 闸门加强：**数据类**失败（CORRUPT）同样不得登记 ——
     * 这一段是本用例的**主负对照**：设备是可写的，所以"错登记"会真的落到盘上位图里，
     * 判据看的是**外部事实**（位图里到底有没有这一位），不是组件自报的字段。
     * 为什么不用写保护做这段：位图登记本身也过写权限闸门 ⇒ 错登记会被第二层挡住，
     * 于是第一层（本函数的介质类闸门）的回归就看不见了。 */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x7Au);
    fx->td.fail_next_writes = 2u;
    fx->td.write_fail_mode = TD_FAIL_CORRUPT;
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 7u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_ERR_CORRUPT);
    isbad = 0u;
    CHECK(stfs_st_is_bad_sector(fx->h, fx_cluster_lba(fx, 7u), &isbad) == STFS_OK);
    CHECK(isbad == 0u);                    /* 数据问题不是介质定位问题 ⇒ 不登记 */
    fx_close(fx);
    fx_dispose(fx);

    /* —— C 不过判：批量写失败只回报起始位置，一个簇都不登记 —— */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x79u);
    memset(fx->buf2, 0, sizeof(fx->buf2));
    fx->td.fail_next_writes = 2u;
    fx->td.write_fail_mode = TD_FAIL_TIMEOUT;
    init_io_result(&r);
    CHECK(stfs_st_write_clusters_headed(fx->h, 10u, 2u,
                                        fx->buf, 0u,
                                        fx->buf, (uint32_t)FX_PAYLOAD,
                                        fx->buf2, (uint32_t)sizeof(fx->buf2),
                                        STFS_ST_PURPOSE_NORMAL, &r) == STFS_ERR_TIMEOUT);
    CHECK(r.bad_cluster == 10u);
    CHECK(r.bad_lba == fx_cluster_lba(fx, 10u));
    isbad = 0u;
    CHECK(stfs_st_is_bad_sector(fx->h, fx_cluster_lba(fx, 10u), &isbad) == STFS_OK);
    CHECK(isbad == 0u);
    isbad = 0u;
    CHECK(stfs_st_is_bad_sector(fx->h, fx_cluster_lba(fx, 11u), &isbad) == STFS_OK);
    CHECK(isbad == 0u);

    /* —— D 精确化：按回报逐簇重试 ⇒ 只有真的写不动的那一簇被登记 —— */
    fx->td.fail_next_writes = 2u;
    fx->td.write_fail_mode = TD_FAIL_TIMEOUT;
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 10u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_ERR_TIMEOUT);
    isbad = 0u;
    CHECK(stfs_st_is_bad_sector(fx->h, fx_cluster_lba(fx, 10u), &isbad) == STFS_OK);
    CHECK(isbad == 1u);                    /* 逐簇重试后才精确登记 */
    isbad = 0u;
    CHECK(stfs_st_is_bad_sector(fx->h, fx_cluster_lba(fx, 11u), &isbad) == STFS_OK);
    CHECK(isbad == 0u);                    /* 邻簇不受牵连 */
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.16 位图可用性查询：trusted 位与三种"知识缺失"成因一一对应      */
/* ------------------------------------------------------------------ */

/*
 * 为什么要有这条（报告 ②B-6 / Lead 2026-11-11 裁定）：
 * 分配器条目有 `STFS_ALLOC_FLAG_BITMAP_UNTRUSTED (1u << 4)`（`stfs.h:1360`：
 * "此时 BAD 类条目不可信，调用方不得据此丢弃/复用簇"），而本层原来**没有任何入口**
 * 能回答"现在到底可不可信" —— 调用方只能去读 `stfs_st_stats_t` 的三个内部计数器
 * （那是包内实现细节，且没有任何一条判据保证它们与"能不能信"一致）。
 * 本用例把 `stfs_st_bitmap_status()` 的 `trusted` 与三种成因逐一钉住：
 *   ① 未启用位图 ⇒ enabled=0、trusted=0；
 *   ② 重建过但没重扫 ⇒ needs_rescan=1、trusted=0；跑完一轮扫描 ⇒ trusted=1；
 *   ③ 只读挂载下脏片未持久化被淘汰 ⇒ evict_unpersisted>0、trusted=0。
 * 反面（正向）对照：干净挂载 ⇒ trusted=1（否则本用例等于恒 0 在测空气）。
 */
static void test_ac30_16_bitmap_status(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_bitmap_status_t st;
    stfs_st_scan_options_t scan;
    stfs_st_scan_result_t sres;
    uint64_t bm_lba;
    uint32_t bm_sectors;
    uint32_t isbad = 0u;
    uint32_t shard;

    /*
     * —— 段 A：全新卷 ⇒ 位图被**重建** ⇒ 待重扫 ⇒ 不可信 ——
     * 这里刻意先断言"不可信"：全新卷上"没有已知坏道"**不是**结论，
     * 因为位图是刚刚重建出来的空表（不是扫出来的）。这条正是否定"trusted 恒 1"。
     */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    CHECK(fx->ctx.bitmap_rebuilt > 0u);            /* 全新镜像：必然重建 */
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    CHECK(stfs_st_bitmap_status(fx->h, &st) == STFS_OK);
    CHECK(st.enabled == 1u);
    CHECK(st.needs_rescan == 1u);
    CHECK(st.evict_unpersisted == 0u);
    CHECK(st.trusted == 0u);                       /* 待重扫 ⇒ 不可信 */
    CHECK(st.shard_count > 0u);
    bm_lba = fx->ctx.geometry.bitmap_lba;
    bm_sectors = fx->ctx.geometry.bitmap_sectors;

    /* —— 段 B：跑完一整轮扫描 ⇒ 可信（关键正向：trusted 不是恒 0） —— */
    memset(&scan, 0, sizeof(scan));
    scan.struct_size = (uint32_t)sizeof(scan);
    scan.from_lba = 0u;
    scan.sectors = fx->ctx.partition_sectors;
    scan.scratch = fx->buf;
    scan.scratch_len = (uint32_t)sizeof(fx->buf);
    memset(&sres, 0, sizeof(sres));
    sres.struct_size = (uint32_t)sizeof(sres);
    CHECK(stfs_st_bad_sector_scan(fx->h, &scan, &sres) == STFS_OK);
    CHECK(sres.truncated == 0u);
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    CHECK(stfs_st_bitmap_status(fx->h, &st) == STFS_OK);
    CHECK(st.needs_rescan == 0u);
    CHECK(st.trusted == 1u);
    fx_close(fx);

    /* —— 段 B2：重挂后仍可信（标志与"已扫"事实都落盘了） —— */
    CHECK(fx_open_ctx(fx, 0u));
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    CHECK(stfs_st_bitmap_status(fx->h, &st) == STFS_OK);
    CHECK(st.needs_rescan == 0u);
    CHECK(st.trusted == 1u);
    fx_close(fx);

    /* —— 段 C：位图区损坏 ⇒ 重建 ⇒ 不可信；扫一轮 ⇒ 恢复可信 —— */
    td_zero(&fx->td, bm_lba, bm_sectors);   /* 位图区损坏 ⇒ 下次挂载重建 */
    CHECK(fx_open_ctx(fx, 0u));
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    CHECK(stfs_st_bitmap_status(fx->h, &st) == STFS_OK);
    CHECK(st.enabled == 1u);
    CHECK(st.needs_rescan == 1u);
    CHECK(st.trusted == 0u);              /* 待重扫 ⇒ 不可信 */
    memset(&scan, 0, sizeof(scan));
    scan.struct_size = (uint32_t)sizeof(scan);
    scan.from_lba = 0u;
    scan.sectors = fx->ctx.partition_sectors;
    scan.scratch = fx->buf;
    scan.scratch_len = (uint32_t)sizeof(fx->buf);
    memset(&sres, 0, sizeof(sres));
    sres.struct_size = (uint32_t)sizeof(sres);
    CHECK(stfs_st_bad_sector_scan(fx->h, &scan, &sres) == STFS_OK);
    CHECK(sres.truncated == 0u);
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    CHECK(stfs_st_bitmap_status(fx->h, &st) == STFS_OK);
    CHECK(st.needs_rescan == 0u);
    CHECK(st.trusted == 1u);              /* 扫完 ⇒ 恢复可信 */
    fx_close(fx);
    fx_dispose(fx);

    /* —— 段 D：未启用位图 ⇒ 不可信（"BAD 为空"不构成结论） —— */
    CHECK(fx_open(fx, STFS_ST_OPEN_NO_BITMAP, FX_CLUSTER_SIZE));
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    CHECK(stfs_st_bitmap_status(fx->h, &st) == STFS_OK);
    CHECK(st.enabled == 0u);
    CHECK(st.trusted == 0u);
    fx_close(fx);
    fx_dispose(fx);

    /* —— ③ 只读挂载 + 脏片未持久化被淘汰 ⇒ 不可信（R-9 路径） —— */
    CHECK(fx_open(fx, STFS_ST_OPEN_READ_ONLY, FX_CLUSTER_SIZE));
    CHECK(fx->ctx.slot_count < fx->ctx.shard_count);   /* 分片数 > 槽数 ⇒ 必淘汰 */
    for (shard = 0; shard < fx->ctx.slot_count + 2u; shard++) {
        CHECK(stfs_st_is_bad_sector(fx->h,
                                    (uint64_t)shard * STFS_STORAGE_BITMAP_COVER_SECTORS + 3u,
                                    &isbad) == STFS_OK);
    }
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);
    CHECK(stfs_st_bitmap_status(fx->h, &st) == STFS_OK);
    CHECK(st.enabled == 1u);
    CHECK(st.evict_unpersisted > 0u);
    CHECK(st.trusted == 0u);              /* 知识丢了 ⇒ 不可信 */
    CHECK(st.persisted == 0u);            /* 只读：一次都没落盘 */
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.15 只读挂载发现坏道：**位置必须可见、登记必须为零**          */
/* ------------------------------------------------------------------ */

/*
 * 为什么要有这条（报告 ②B-6 的库侧判据）：
 * 产品默认是**只读挂载**（`windows-driver/stfs_win.c:3166` `STFS_MOUNT_READ_ONLY`），
 * 而只读会话里 `stfs_st_bitmap_mark()` 一进门就被写权限闸门挡住（`storage_badsector.c:417` 起，
 * `30/README.md:315` 自述）⇒ **本次挂载内发现的新坏道不可能落盘**。
 * 这本身是设计允许的降级（位图是派生数据），但**降级必须可见**：
 * 调用方（驱动/70）必须能从结果里判出"我发现了坏道、但我记不下来"，
 * 否则就是"静默把坏道当没发生"。
 *
 * 本用例钉住三件事（全部外部可读）：
 *   ① 读失败如实上浮（不是 OK、不是 CORRUPT）；
 *   ② **位置可见**：`bad_cluster` / `bad_lba` 指向真正失败的那一簇；
 *   ③ **登记为零**：`bad_sector_reported == 0`、`stfs_st_is_bad_sector()` 仍为 0
 *      —— 两者**合起来**才是"发现了但记不下来"的可判读信号；
 *      只给 0 不给位置（或反之）都会让调用方误判。
 */
static void test_ac30_15_readonly_bad_sector_visibility(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_result_t r;
    uint64_t lba;

    /* 先用可写挂载把簇 12 写实（只读挂载下才能读到"已写实"的簇）。 */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x7Bu);
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 12u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    fx_close(fx);

    /* 只读挂载 + 该簇读失败（模拟"只读窗口里撞上坏道"） */
    CHECK(fx_open_ctx(fx, STFS_ST_OPEN_READ_ONLY));
    CHECK(fx->ctx.read_only == 1u);
    lba = fx_cluster_lba(fx, 12u);
    fx->td.fail_next_reads = 1u;
    fx->td.read_fail_mode = TD_FAIL_TIMEOUT;
    init_io_result(&r);
    CHECK(stfs_st_cluster_read(fx->h, 12u, fx->buf2, (uint32_t)FX_PAYLOAD,
                               STFS_VERIFY_CRC32C, &r) == STFS_ERR_TIMEOUT);
    /* ② 位置可见（调用方据此把这段介质报给宿主 / 交给 70 跳过） */
    CHECK(r.bad_cluster == 12u);
    CHECK(r.bad_lba == lba);
    /* ③ 登记为零（只读 ⇒ 位图写不进去；不许假装记下来了） */
    CHECK(r.bad_sector_reported == 0u);
    {
        uint32_t isbad = 1u;
        CHECK(stfs_st_is_bad_sector(fx->h, lba, &isbad) == STFS_OK);
        CHECK(isbad == 0u);
    }
    /* 反面对照：同一句判据在**可写**挂载上必须变成 1（否则本用例等于在测空气）。 */
    fx_close(fx);
    CHECK(fx_open_ctx(fx, 0u));
    fx->td.fail_next_reads = 1u;
    fx->td.read_fail_mode = TD_FAIL_TIMEOUT;
    init_io_result(&r);
    CHECK(stfs_st_cluster_read(fx->h, 12u, fx->buf2, (uint32_t)FX_PAYLOAD,
                               STFS_VERIFY_CRC32C, &r) == STFS_ERR_TIMEOUT);
    CHECK(r.bad_cluster == 12u);
    CHECK(r.bad_lba == lba);
    CHECK(r.bad_sector_reported >= 1u);        /* 可写 ⇒ 真的登记了 */
    {
        uint32_t isbad = 0u;
        CHECK(stfs_st_is_bad_sector(fx->h, lba, &isbad) == STFS_OK);
        CHECK(isbad == 1u);
    }
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.14 bitmap_needs_rescan 契约：置位 / 盘上可见 / 清除 / 落盘    */
/* ------------------------------------------------------------------ */

/*
 * 为什么要有这条（报告 ②B-5）：`30/FREEZE.md:101` 与 `30/README.md:302-303` 把
 * "`bitmap_needs_rescan == 0` 才可信、为 1 必须先跑完一轮 `stfs_st_bad_sector_scan()`"
 * 写成**契约**，但 AC-30.4 只看了 `ctx->bitmap_needs_rescan` 这个**内存字段**，
 * 没有量过"它到底有没有落进盘上头部"、"显式调用扫描到底清不清得掉"、"清掉之后重挂还在不在"。
 * 内存字段是组件自报，不算判据；本用例四处都改成**外部事实**：
 *   ① 重建后：盘上头部 `flags` 必须带 `NEEDS_RESCAN`；
 *   ② 不扫直接重挂：仍为 1（证明它来自盘上，不是会话内残留）；
 *   ③ 显式跑一整轮扫描：返回 OK 且未截断 ⇒ 内存标志清 0 **且盘上头部同步清 0**；
 *   ④ 再重挂：仍为 0（清掉的标志真的落盘了）。
 */
static void test_ac30_14_rescan_flag_contract(void)
{
    fixture_t *fx = &g_fx1;
    uint64_t bm_lba;
    uint32_t bm_sectors;
    stfs_st_scan_options_t scan;
    stfs_st_scan_result_t sres;
    const stfs_storage_bitmap_header_t *h;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    bm_lba = fx->ctx.geometry.bitmap_lba;
    bm_sectors = fx->ctx.geometry.bitmap_sectors;
    CHECK(bm_lba > 0u);
    CHECK(bm_sectors >= STFS_STORAGE_BITMAP_MIN_SECTORS);
    fx_close(fx);

    /* —— ① 位图区整体清零（模拟头部损坏）⇒ 重建 ⇒ 置位且**盘上可见** —— */
    td_zero(&fx->td, bm_lba, bm_sectors);
    CHECK(fx_open_ctx(fx, 0u));
    CHECK(fx->ctx.bitmap_rebuilt > 0u);
    CHECK(fx->ctx.bitmap_needs_rescan == 1u);
    h = (const stfs_storage_bitmap_header_t *)(const void *)td_at(&fx->td, bm_lba);
    CHECK(h != NULL);
    if (h != NULL) {
        CHECK((h->flags & (uint32_t)STFS_STORAGE_BITMAP_FLAG_NEEDS_RESCAN) != 0u);
    }
    fx_close(fx);

    /* —— ② 不扫直接重挂 ⇒ 仍为 1（标志来自盘上，不是内存残留） —— */
    CHECK(fx_open_ctx(fx, 0u));
    CHECK(fx->ctx.bitmap_rebuilt == 0u);   /* 这次没有重建：标志只能来自盘上头部 */
    CHECK(fx->ctx.bitmap_needs_rescan == 1u);

    /* —— ③ 显式跑一整轮扫描 ⇒ 清内存标志 **并同步落盘** —— */
    memset(&scan, 0, sizeof(scan));
    scan.struct_size = (uint32_t)sizeof(scan);
    scan.from_lba = 0u;
    scan.sectors = fx->ctx.partition_sectors;
    scan.scratch = fx->buf;
    scan.scratch_len = (uint32_t)sizeof(fx->buf);
    memset(&sres, 0, sizeof(sres));
    sres.struct_size = (uint32_t)sizeof(sres);
    CHECK(stfs_st_bad_sector_scan(fx->h, &scan, &sres) == STFS_OK);
    CHECK(sres.truncated == 0u);
    CHECK(fx->ctx.bitmap_needs_rescan == 0u);
    h = (const stfs_storage_bitmap_header_t *)(const void *)td_at(&fx->td, bm_lba);
    CHECK(h != NULL);
    if (h != NULL) {
        CHECK((h->flags & (uint32_t)STFS_STORAGE_BITMAP_FLAG_NEEDS_RESCAN) == 0u);
    }
    fx_close(fx);

    /* —— ④ 再重挂 ⇒ 仍为 0（清掉的标志已落盘，不会"复活"） —— */
    CHECK(fx_open_ctx(fx, 0u));
    CHECK(fx->ctx.bitmap_needs_rescan == 0u);
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* AC-30.18 坏道上报的"降级可见"：action_status 不得在错误路径上留 OK   */
/* ------------------------------------------------------------------ */

/*
 * 为什么要有这条（报告 ②B-2/B-3 的库侧可判读性，Lead 2026-11-11 指派）：
 * `stfs_st_report_result_t.action_status` 是"动作到底成没成"的唯一出口，但**此前全仓
 * 没有任何一条断言读过它**（grep 实测：只有实现里赋值，测试 0 命中）—— 典型的
 * "字段存在、无人验证"。而它在错误路径上原本会**留在 STFS_OK**：
 * 只读卷上 `WRITE_TO_REPAIR` 被写权限闸门挡住后直接 `return rc`，`action_status` 仍是
 * 进入函数时填的 OK ⇒ 调用方若只看这个字段，会读到"动作成功"，而实际**一个字节都没写**。
 *
 * 本用例把"降级可见"钉成五段（每段都读 action_status 这个外部字段）：
 *   A 只读卷 + WRITE_TO_REPAIR ⇒ 登记被拒：`rc == READ_ONLY`、`action_status == READ_ONLY`、
 *     `marked == 0`、`written_to_repair == 0`（三件事必须一致，不许一个说 OK）；
 *   B 宿主声明写保护 + MARK_ONLY ⇒ `rc == DEVICE_WRITE_PROTECTED`、`action_status` 同值；
 *   C 可写卷 + WRITE_TO_REPAIR 但**动作本身失败**（修复范围超簇工作区 ⇒ BUFFER_TOO_SMALL）
 *     ⇒ `marked >= 1`（登记成功）且 `written_to_repair == 0` 且 `action_status == BUFFER_TOO_SMALL`
 *     —— "登记了但没修好"三件事同时可见；
 *   D MIGRATE 且宿主**没装** `event_notify` ⇒ `rc == OK`、`migration_pending == 1`、
 *     `event_notified == 0`、`action_status == NOT_SUPPORTED`（事件没送出去必须可见）；
 *   E 正面对照：可写卷 + WRITE_TO_REPAIR 正常 ⇒ `action_status == OK`、`written_to_repair >= 1`
 *     （否则 A~D 可能是"恒报错"在测空气）。
 */
static void test_ac30_18_report_degradation_visible(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_report_result_t rep;
    uint64_t lba;

    /* —— A 只读卷 + WRITE_TO_REPAIR：登记被拒，三件事必须一致 —— */
    CHECK(fx_open(fx, STFS_ST_OPEN_READ_ONLY, FX_CLUSTER_SIZE));
    lba = fx_cluster_lba(fx, 20u) + 3u;
    init_report(&rep);
    CHECK(stfs_st_bad_sector_report(fx->h, lba, 1u, STFS_BADSECTOR_WRITE_TO_REPAIR, &rep) ==
          STFS_ERR_READ_ONLY);
    CHECK(rep.action_status == STFS_ERR_READ_ONLY);   /* ★ 关键：不是 OK */
    CHECK(rep.marked == 0u);
    CHECK(rep.written_to_repair == 0u);
    fx_close(fx);
    fx_dispose(fx);

    /* —— B 宿主声明写保护 + MARK_ONLY —— */
    CHECK(fx_open(fx, STFS_ST_OPEN_DEVICE_WRITE_PROTECTED, FX_CLUSTER_SIZE));
    init_report(&rep);
    CHECK(stfs_st_bad_sector_report(fx->h, lba, 1u, STFS_BADSECTOR_MARK_ONLY, &rep) ==
          STFS_ERR_DEVICE_WRITE_PROTECTED);
    CHECK(rep.action_status == STFS_ERR_DEVICE_WRITE_PROTECTED);
    CHECK(rep.marked == 0u);
    fx_close(fx);
    fx_dispose(fx);

    /* —— C 可写卷 + WRITE_TO_REPAIR 动作失败（范围超簇工作区） —— */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    lba = fx_cluster_lba(fx, 21u) + 3u;
    init_report(&rep);
    CHECK(stfs_st_bad_sector_report(fx->h, lba, 256u, STFS_BADSECTOR_WRITE_TO_REPAIR, &rep) ==
          STFS_ERR_BUFFER_TOO_SMALL);
    CHECK(rep.action_status == STFS_ERR_BUFFER_TOO_SMALL);
    CHECK(rep.marked >= 1u);            /* 登记确实成功了 */
    CHECK(rep.written_to_repair == 0u); /* 但一个修复写都没发 */
    fx_close(fx);
    fx_dispose(fx);

    /* —— D MIGRATE 且宿主没装 event_notify ⇒ 事件没送出去必须可见 —— */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fx->ctx.host.event_notify = NULL;   /* 模拟"宿主未装配低优先事件通道" */
    lba = fx_cluster_lba(fx, 22u) + 3u;
    init_report(&rep);
    CHECK(stfs_st_bad_sector_report(fx->h, lba, 1u, STFS_BADSECTOR_MIGRATE, &rep) == STFS_OK);
    CHECK(rep.migration_pending == 1u);
    CHECK(rep.event_notified == 0u);                        /* 没登记成功 */
    CHECK(rep.action_status == STFS_ERR_NOT_SUPPORTED);     /* 而且看得见 */
    CHECK(rep.marked >= 1u);                                /* 位图那半边照常完成 */
    fx_close(fx);
    fx_dispose(fx);

    /* —— E 正面对照：可写 + WRITE_TO_REPAIR 正常 —— */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    lba = fx_cluster_lba(fx, 23u) + 3u;
    init_report(&rep);
    CHECK(stfs_st_bad_sector_report(fx->h, lba, 1u, STFS_BADSECTOR_WRITE_TO_REPAIR, &rep) ==
          STFS_OK);
    CHECK(rep.action_status == STFS_OK);
    CHECK(rep.written_to_repair >= 1u);
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* 位图跨多分片写穿（非 AC，但为 AC-30.5 的缓存/淘汰路径提供压力证据）  */
/* ------------------------------------------------------------------ */

/*
 * test_bitmap_multi_shard：一次登记跨 10 个分片，而缓存只有 8 槽——
 * 强制走 LRU 淘汰路径。要证明两件事：
 *   1. 每片都被**持久化**（淘汰不能把还没落盘的片丢掉）；
 *   2. 世代号只在被触及的片上 +1，其余片一律不动。
 */
/* ------------------------------------------------------------------ */
/* AC-30.19 flush 必须报**真实写入字节**（不是恒 0 的摆设）              */
/* ------------------------------------------------------------------ */

/*
 * 为什么要有这条（Lead 2026-11-12 裁定）：API 的 `stfs_flush_result_t` 有
 * `bytes_flushed`，而本层此前**不报** ⇒ 装配层只能填恒 0 ⇒ 调用方读 0 会得出
 * "这次刷盘写了 0 字节"。**恒 0 的字段比没有字段更坏**：它看起来有答案。
 *
 * 判据三层：
 *   ① 有脏分片时 `bytes_flushed == shards_written * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES`
 *      （**可复算**），且 `shards_written > 0`（否则下面两条是空断言 —— 这是"恒 0 也能过"
 *      的漏洞，必须先把非平凡性钉住）；
 *   ② 没有脏分片时 `shards_written == 0 ∧ bytes_flushed == 0 ∧ 返回码不是错误`
 *      （**0 是合法事实**，不是"没测"）；
 *   ③ 写穿路径（`bad_sector_report MARK_ONLY` 自己就落盘）之后的 flush 仍报 0 ——
 *      不许把"别处写的字节"算进本次 flush。
 *
 * 负对照（`mutate.py`）：把 `storage.c` 里那行累加注掉 ⇒ 判据①立刻红。
 */
static void test_ac30_19_flush_bytes(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_flush_result_t fr;
    stfs_st_report_result_t rep;
    uint32_t shards;
    uint64_t expect;

    /* —— 段 A：**按需载入的脏分片**必须被 flush 报出非零字节 ----------------
     * 为什么要先查一次坏道：位图分片是**按需载入**的（`st_slot_alloc`），
     * 全新卷上第一次访问某分片时它是"重建出来的空表" ⇒ 该槽被标脏；
     * 而 `bad_sector_report` 那条路是**写穿**的（自己就落盘），不会留脏片。
     * ⇒ "查一次 ⇒ 再 flush"才是这条判据的**真实入口**（不是硬造脏状态）。 */
    {
        uint32_t bad = 0u;
        CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
        CHECK(stfs_st_cluster_is_bad(fx->h, 5u, &bad) == STFS_OK);
        CHECK(bad == 0u);
    }
    memset(&fr, 0, sizeof(fr));
    fr.struct_size = (uint32_t)sizeof(fr);
    CHECK(stfs_st_flush(fx->h, 1u, &fr) == STFS_OK);
    shards = fr.shards_written;
    expect = (uint64_t)shards * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
    CHECK(shards > 0u);                       /* 非平凡性：恒 0 的字段过不了这条 */
    CHECK(fr.bytes_flushed == expect);        /* 判据①：可复算 */
    CHECK(fr.bytes_flushed ==
          (uint64_t)fr.shards_written * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    CHECK(fr.struct_size == (uint32_t)sizeof(fr));

    /* —— 段 B：紧接着再 flush（没有脏分片）⇒ 0 字节且**不是错误** —— */
    memset(&fr, 0, sizeof(fr));
    fr.struct_size = (uint32_t)sizeof(fr);
    CHECK(stfs_st_flush(fx->h, 1u, &fr) == STFS_OK);
    CHECK(fr.shards_written == 0u);
    CHECK(fr.bytes_flushed == 0ull);          /* 判据②：0 是事实，不是"没测" */

    /* —— 段 C：写穿登记（MARK_ONLY 自己落盘）之后 flush 仍报 0 —— */
    memset(&rep, 0, sizeof(rep));
    rep.struct_size = (uint32_t)sizeof(rep);
    CHECK(stfs_st_bad_sector_report(fx->h, 100000ull, 1u,
                                    (uint32_t)STFS_BADSECTOR_MARK_ONLY, &rep) == STFS_OK);
    memset(&fr, 0, sizeof(fr));
    fr.struct_size = (uint32_t)sizeof(fr);
    CHECK(stfs_st_flush(fx->h, 1u, &fr) == STFS_OK);
    CHECK(fr.shards_written == 0u);           /* 别处已落盘 ⇒ 本次 flush 没写字节 */
    CHECK(fr.bytes_flushed == 0ull);

    fx_close(fx);
    fx_dispose(fx);
}

static void test_bitmap_multi_shard(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_report_result_t rep;
    stfs_subject_t subj;
    uint64_t span = (uint64_t)STFS_STORAGE_BITMAP_COVER_SECTORS * 10u;
    uint32_t isbad = 0;
    uint32_t s;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    CHECK(fx->ctx.shard_count > 10u);
    CHECK(fx->ctx.slot_count < 10u); /* 分片数 > 槽数 ⇒ 必然发生淘汰 */

    init_report(&rep);
    CHECK(stfs_st_bad_sector_report(fx->h, 0u, (uint32_t)span, STFS_BADSECTOR_MARK_ONLY,
                                    &rep) == STFS_OK);
    CHECK(rep.marked == (uint32_t)span);
    CHECK(rep.shards_changed == 10u);

    for (s = 0; s < 10u; s++) {
        uint64_t lba = (uint64_t)s * STFS_STORAGE_BITMAP_COVER_SECTORS + 7u;
        uint8_t *rec = td_at(&fx->td, fx_shard_lba(fx, s));
        const stfs_storage_bitmap_shard_t *shard;

        CHECK(stfs_st_is_bad_sector(fx->h, lba, &isbad) == STFS_OK);
        CHECK(isbad == 1u);
        memset(&subj, 0, sizeof(subj));
        CHECK(stfs_st_shard_subject(fx->h, s, &subj) == STFS_OK);
        CHECK(subj.gen == 2u); /* 新片 1 → 本片变更一次 → 2 */

        /* 盘上记录：魔数、CRC32C 自洽、且整片 4096 位全部置位 */
        CHECK(rec != NULL);
        shard = (const stfs_storage_bitmap_shard_t *)(const void *)rec;
        CHECK(shard->magic == STFS_STORAGE_BITMAP_SHARD_MAGIC);
        CHECK(shard->shard_index == s);
        CHECK(shard->generation == 2u);
        CHECK(shard->bad_count == STFS_STORAGE_BITMAP_COVER_SECTORS);
        CHECK(shard->crc32c == stfs_st_bitmap_shard_crc(shard));
    }

    /* 未被触及的分片：世代号仍为 1，且位图里没有坏道 */
    memset(&subj, 0, sizeof(subj));
    CHECK(stfs_st_shard_subject(fx->h, 11u, &subj) == STFS_OK);
    CHECK(subj.gen == 1u);
    CHECK(stfs_st_is_bad_sector(fx->h,
                                (uint64_t)11u * STFS_STORAGE_BITMAP_COVER_SECTORS + 7u,
                                &isbad) == STFS_OK);
    CHECK(isbad == 0u);

    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* 淘汰脏片时的写权限边界（② 面：无写权限 ≠ 位图不可信）               */
/* ------------------------------------------------------------------ */

/*
 * test_bitmap_evict_no_write_perm：钉住 ② 号功能面的**两侧**（必须能双向变红）。
 *
 * 背景：本层的"可判坏"依赖位图缓存，缓存只有 STFS_ST_BITMAP_CACHE_SLOTS 槽，
 * 分片数远大于槽数 ⇒ 任何第 9 片的装载都要走 LRU 淘汰，而淘汰脏片要先落盘
 * （st_slot_persist）。只读挂载 + 盘上位图无效时，每片装载都按"空片"重建并
 * 置脏（st_shard_load），于是"淘汰脏片"与"位图不许写"必然相撞。
 *
 * (A) 正向：只读挂载下淘汰被拒**不得**让查询失败。位图是派生数据，且只读
 *     会话内不可能新登记坏道（stfs_st_bitmap_mark 一进门就被写权限闸门
 *     挡住），所以被淘汰的脏片只可能是"空片"，丢掉它 ≡ 事实仍是"没有已知
 *     坏道"。要求：查询照常返回 STFS_OK/bad=0；计数可见
 *     （stats.bitmap_evict_unpersisted > 0）；needs_rescan 置起。若改回
 *     "直接返回 rc"，则"介质不许写"会被说成"位图不可信"，调用方只能看到
 *     "查不到任何簇是否坏"——这正是被测的功能降级。
 *
 * (B) 反面控制：可写挂载（read_only/write_protected 均为 0）、介质对写返回
 *     TIMEOUT（**非**写权限类错误）。同一条淘汰路径必须把错误原样抛出：
 *     若把它也吞掉，就等于把"真的写不动、刚登记的坏道没了"掩盖成"没有坏道"。
 *     同时要求计数不增长（没被当成"无写权限"记账），且 write_protected 未被
 *     粘住（超时不是写保护）。
 */
static void test_bitmap_evict_no_write_perm(void)
{
    fixture_t *fx = &g_fx1;
    uint32_t isbad = 0;
    uint32_t shard;
    uint64_t evicted_before;

    /* (A) 只读 + 无效位图：装载第 slot_count+1 片必然淘汰脏片 */
    CHECK(fx_open(fx, STFS_ST_OPEN_READ_ONLY, FX_CLUSTER_SIZE));
    CHECK(fx->ctx.read_only == 1u);
    CHECK(fx->ctx.slot_count < fx->ctx.shard_count); /* 分片数 > 槽数 ⇒ 必淘汰 */
    for (shard = 0; shard < fx->ctx.slot_count + 2u; shard++) {
        CHECK(stfs_st_is_bad_sector(fx->h,
                                    (uint64_t)shard * STFS_STORAGE_BITMAP_COVER_SECTORS + 3u,
                                    &isbad) == STFS_OK);
        CHECK(isbad == 0u);
    }
    CHECK(fx->ctx.stats.bitmap_evict_unpersisted > 0u); /* 被拒后仍照常淘汰 */
    CHECK(fx->ctx.stats.bitmap_persists == 0u);         /* 只读：一次都没落盘 */
    CHECK(fx->ctx.bitmap_needs_rescan != 0u);           /* 未持久化对人可见 */
    /* 簇级查询（② 要保住的正是"整卷坏道判据可用"） */
    CHECK(stfs_st_cluster_is_bad(fx->h, 1u, &isbad) == STFS_OK);
    CHECK(isbad == 0u);
    fx_close(fx);
    fx_dispose(fx);

    /* (B) 反面控制：可写挂载 + 写超时 ⇒ 淘汰失败必须向外报错 */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    CHECK(fx->ctx.read_only == 0u);
    CHECK(fx->ctx.write_protected == 0u);
    for (shard = 0; shard < fx->ctx.slot_count; shard++) {
        CHECK(stfs_st_is_bad_sector(fx->h,
                                    (uint64_t)shard * STFS_STORAGE_BITMAP_COVER_SECTORS + 3u,
                                    &isbad) == STFS_OK);
    }
    evicted_before = fx->ctx.stats.bitmap_evict_unpersisted;
    fx->td.fail_next_writes = 64u; /* 覆盖 L4 的快速重试 */
    fx->td.write_fail_mode = TD_FAIL_TIMEOUT;
    CHECK(stfs_st_is_bad_sector(fx->h,
                                (uint64_t)fx->ctx.slot_count *
                                        STFS_STORAGE_BITMAP_COVER_SECTORS +
                                    3u,
                                &isbad) == STFS_ERR_TIMEOUT);
    CHECK(fx->ctx.stats.bitmap_evict_unpersisted == evicted_before); /* 没被吞掉 */
    CHECK(fx->ctx.write_protected == 0u); /* 超时 ≠ 写保护，事实未粘住 */
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* 几何推导与入参边界（非 AC，但为 AC-30.4/30.6 的几何前提提供证据）    */
/* ------------------------------------------------------------------ */

/* test_geometry_and_bounds：默认几何不越界/不重叠；入参纪律与句柄生命周期 */
static void test_geometry_and_bounds(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_geometry_t g;
    stfs_st_io_result_t r;
    uint64_t total = (uint64_t)TD_VOLUME_SECTORS;

    memset(&g, 0, sizeof(g));
    g.struct_size = (uint32_t)sizeof(g);
    CHECK(stfs_st_geometry_default(total, FX_CLUSTER_SIZE, &g) == STFS_OK);
    CHECK(g.cluster_size == FX_CLUSTER_SIZE);
    CHECK(g.partition_sectors == total);
    CHECK(g.segment_count == 2u); /* 绕开分区中部的副总账区：天然两段 */
    CHECK(g.segments[0].start_lba == STFS_STORAGE_DEFAULT_DATA_START_LBA);
    CHECK(g.bitmap_lba + g.bitmap_sectors == total); /* 位图区贴分区尾 */
    CHECK(g.bitmap_sectors ==
          STFS_STORAGE_BITMAP_HEADER_SECTORS +
              STFS_STORAGE_BITMAP_SHARD_COUNT(total) * STFS_STORAGE_BITMAP_SHARD_SECTORS);
    CHECK(g.segments[0].sectors % (FX_CLUSTER_SIZE / 512u) == 0u);
    CHECK(g.segments[1].sectors % (FX_CLUSTER_SIZE / 512u) == 0u);
    /* 两段不得重叠，且都不得压到冻结布局的副总账/副引导表与位图区 */
    CHECK(g.segments[0].start_lba + g.segments[0].sectors <= g.segments[1].start_lba);
    {
        uint64_t secondary = STFS_STORAGE_SECONDARY_LBA(total);
        uint64_t meta_end = secondary + STFS_LAYOUT_LEDGER_SECTORS + 1u;
        CHECK(g.segments[0].start_lba + g.segments[0].sectors <= secondary);
        CHECK(g.segments[1].start_lba >= meta_end);
        CHECK(g.segments[1].start_lba + g.segments[1].sectors < g.bitmap_lba);
    }
    /* 最小分区（冻结布局下限）也能推出几何 */
    memset(&g, 0, sizeof(g));
    g.struct_size = (uint32_t)sizeof(g);
    CHECK(stfs_st_geometry_default((uint64_t)STFS_LAYOUT_MIN_PARTITION_SECTORS,
                                   FX_CLUSTER_SIZE, &g) == STFS_OK);
    CHECK(g.segment_count >= 1u);
    /* 过小分区 / 非法簇大小：明确拒绝 */
    CHECK(stfs_st_geometry_default(4096u, FX_CLUSTER_SIZE, &g) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_st_geometry_default(total, 5000u, &g) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_st_geometry_default(total, FX_CLUSTER_SIZE, NULL) == STFS_ERR_INVALID_ARG);

    /* 打开：入参纪律 */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    CHECK(stfs_st_open(NULL, &fx->h) == STFS_ERR_INVALID_ARG);
    CHECK(fx->ctx.geometry.segment_count == 2u);
    CHECK(fx->ctx.cluster_sectors == FX_CLUSTER_SIZE / 512u);
    CHECK(fx->ctx.read_only == 0u);

    /* 未知/过期句柄 */
    CHECK(stfs_st_read(STFS_HANDLE_INVALID, NULL, &r) == STFS_ERR_INVALID_HANDLE);
    {
        stfs_handle_t saved = fx->h;
        CHECK(stfs_st_close(fx->h) == STFS_OK);
        CHECK(stfs_st_read(saved, NULL, &r) == STFS_ERR_INVALID_HANDLE); /* 魔数已清 */
        CHECK(stfs_st_stats(saved) == NULL);
        fx->h = STFS_HANDLE_INVALID;
    }

    /* 统计与就读：句柄有效期内可观测 */
    CHECK(fx_open_ctx(fx, 0u));
    memset(fx->buf2, 0, (size_t)FX_PAYLOAD);
    init_io_result(&r);
    CHECK(stfs_st_cluster_read(fx->h, 0u, fx->buf2, (uint32_t)FX_PAYLOAD,
                               STFS_VERIFY_CRC32C, &r) == STFS_ERR_CORRUPT); /* 空簇不算有效 */
    {
        const stfs_st_stats_t *st = stfs_st_stats(fx->h);
        CHECK(st != NULL);
        if (st != NULL) {
            CHECK(st->sectors_read >= FX_CLUSTER_SIZE / 512u);
            CHECK(st->crc_failures >= 1u);
        }
    }
    /* 越界访问 */
    {
        stfs_st_io_options_t o;
        init_io_opts(&o, fx->ctx.capacity_bytes - 4u, 8u, fx->buf, STFS_VERIFY_NONE);
        init_io_result(&r);
        CHECK(stfs_st_write(fx->h, &o, &r) == STFS_ERR_INVALID_ARG);
        CHECK(stfs_st_cluster_read(fx->h, (stfs_cluster_t)fx->ctx.cluster_count, fx->buf2,
                                   (uint32_t)FX_PAYLOAD, STFS_VERIFY_NONE, &r) ==
              STFS_ERR_INVALID_ARG);
        init_io_opts(&o, 0u, 64u, NULL, STFS_VERIFY_NONE);
        init_io_result(&r);
        CHECK(stfs_st_write(fx->h, &o, &r) == STFS_ERR_INVALID_ARG);
    }
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* 盘面物理区域划分（W2）与簇级坏道查询（W1 的输入侧）—— 非 AC，属尾巴项 */
/* ------------------------------------------------------------------ */

/**
 * 测试侧**独立复算**："几何的每个段都必须整段避开冻结元数据区"。
 *
 * 与实现里的判据同源但**独立书写**（`10-公共约定`：测试侧独立复算允许）。
 * 这条就是"**区域边界不得被当成可写区域**"的可复算形式：只要有一段压住
 * 兼容区 / 主总账 / 引导表 / 事件区 / 借用区 / 副总账（含引导表与隔离带），
 * 划分就必须被拒绝——否则"外/中/内圈"里会有一片落在元数据上。
 */
static int geom_avoids_metadata(const stfs_st_geometry_t *g)
{
    uint64_t meta_lo_end = (uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA +
                           (uint64_t)STFS_LAYOUT_EVENT_BORROW_SECTORS +
                           (uint64_t)STFS_LAYOUT_SECONDARY_GAP_SECTORS;
    uint64_t sec = stfs_layout_secondary_ledger_lba(g->partition_sectors);
    uint64_t sec_lo = sec - (uint64_t)STFS_LAYOUT_SECONDARY_GAP_SECTORS;
    uint64_t sec_hi = sec + (uint64_t)STFS_LAYOUT_LEDGER_SECTORS + 1u +
                      (uint64_t)STFS_LAYOUT_SECONDARY_GAP_SECTORS;
    uint32_t i;

    for (i = 0u; i < g->segment_count; i++) {
        uint64_t s = g->segments[i].start_lba;
        uint64_t e = s + g->segments[i].sectors;

        if (s < meta_lo_end) {
            return 0;
        }
        if (s < sec_hi && e > sec_lo) {
            return 0;
        }
    }
    return 1;
}

static void test_zone_plan_and_bad_cluster(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_geometry_t g;
    stfs_st_zone_t z[8];
    uint32_t n = 0u;
    uint64_t total = (uint64_t)TD_VOLUME_SECTORS;
    uint64_t total_clusters = 0u;
    uint32_t i;

    /* ---------- A. 默认几何上的三档划分（设计稿"外/中/内圈"） ---------- */
    memset(&g, 0, sizeof(g));
    g.struct_size = (uint32_t)sizeof(g);
    CHECK(stfs_st_geometry_default(total, FX_CLUSTER_SIZE, &g) == STFS_OK);
    CHECK(geom_avoids_metadata(&g) == 1); /* 正方向：默认几何不含元数据 */
    for (i = 0u; i < g.segment_count; i++) {
        total_clusters += g.segments[i].sectors / (FX_CLUSTER_SIZE / 512u);
    }
    memset(z, 0, sizeof(z));
    CHECK(stfs_st_zone_plan(&g, STFS_STORAGE_ZONE_DEFAULT_COUNT, z, 8u, &n) == STFS_OK);
    CHECK(n == STFS_STORAGE_ZONE_DEFAULT_COUNT);
    CHECK(z[0].start_cluster == 0u);
    CHECK((uint64_t)z[0].clusters + z[1].clusters + z[2].clusters == total_clusters);
    CHECK((uint64_t)z[1].start_cluster == (uint64_t)z[0].clusters);
    CHECK((uint64_t)z[2].start_cluster ==
          (uint64_t)z[0].clusters + (uint64_t)z[1].clusters);
    CHECK(z[0].clusters >= z[1].clusters && z[1].clusters >= z[2].clusters);
    CHECK(z[0].clusters - z[2].clusters <= 1u); /* 等簇数切分，余数进前面的区 */
    CHECK(z[0].reserved0 == 0u && z[0].reserved1 == 0u);
    printf("    W2 zone_plan: total_clusters=%llu zones=%u+%u+%u (外/中/内圈)\n",
           (unsigned long long)total_clusters, (unsigned)z[0].clusters,
           (unsigned)z[1].clusters, (unsigned)z[2].clusters);
    /* 上限档也要能划分，且仍恰好覆盖 */
    memset(z, 0, sizeof(z));
    CHECK(stfs_st_zone_plan(&g, STFS_STORAGE_ZONE_MAX, z, 8u, &n) == STFS_OK);
    CHECK(n == STFS_STORAGE_ZONE_MAX);
    {
        uint64_t sum = 0u;
        uint64_t expect = 0u;
        int chain_ok = 1;
        for (i = 0u; i < n; i++) {
            if ((uint64_t)z[i].start_cluster != expect || z[i].clusters == 0u) {
                chain_ok = 0;
            }
            expect += (uint64_t)z[i].clusters;
            sum += (uint64_t)z[i].clusters;
        }
        CHECK(chain_ok == 1);
        CHECK(sum == total_clusters);
    }

    /* ---------- B. 负对照（能红）：段压到元数据区/段重叠 ⇒ 必须拒绝 ---------- */
    {
        stfs_st_geometry_t bad = g;
        /* ① 数据段挪到 LBA 0：压住兼容区 + 主总账 + 引导表 + 事件区 */
        bad.segments[0].start_lba = 0u;
        CHECK(geom_avoids_metadata(&bad) == 0); /* 测试侧判据也说它坏 */
        n = 111u;
        memset(z, 0, sizeof(z));
        CHECK(stfs_st_zone_plan(&bad, 3u, z, 8u, &n) == STFS_ERR_INVALID_ARG);
        CHECK(n == 0u); /* 失败时不得回填区数（不返回"差不多"的划分） */
        /* ② 段压住副总账（含其引导表与隔离带） */
        bad = g;
        bad.segments[0].start_lba =
            stfs_layout_secondary_ledger_lba(total) - 512u;
        bad.segments[0].sectors = 4096u;
        CHECK(geom_avoids_metadata(&bad) == 0);
        CHECK(stfs_st_zone_plan(&bad, 3u, z, 8u, &n) == STFS_ERR_INVALID_ARG);
        /* ③ 段与段重叠：簇空间会重复计数，同样拒绝 */
        bad = g;
        bad.segments[1].start_lba = g.segments[0].start_lba;
        bad.segments[1].sectors = g.segments[0].sectors;
        CHECK(stfs_st_zone_plan(&bad, 3u, z, 8u, &n) == STFS_ERR_INVALID_ARG);
    }

    /* ---------- C. 入参纪律与边界 ---------- */
    CHECK(stfs_st_zone_plan(NULL, 3u, z, 8u, &n) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_st_zone_plan(&g, 3u, NULL, 8u, &n) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_st_zone_plan(&g, 3u, z, 8u, NULL) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_st_zone_plan(&g, 0u, z, 8u, &n) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_st_zone_plan(&g, STFS_STORAGE_ZONE_MAX + 1u, z, 8u, &n) ==
          STFS_ERR_INVALID_ARG);
    CHECK(stfs_st_zone_plan(&g, 3u, z, 2u, &n) == STFS_ERR_BUFFER_TOO_SMALL);
    {
        stfs_st_geometry_t tiny;
        /* 只有 2 簇却要 3 片 ⇒ 凑不出"每片 ≥ 1 簇" */
        memset(&tiny, 0, sizeof(tiny));
        tiny.struct_size = (uint32_t)sizeof(tiny);
        tiny.cluster_size = FX_CLUSTER_SIZE;
        tiny.segment_count = 1u;
        tiny.segments[0].start_lba = STFS_STORAGE_DEFAULT_DATA_START_LBA;
        tiny.segments[0].sectors = 2u * (FX_CLUSTER_SIZE / 512u);
        CHECK(stfs_st_zone_plan(&tiny, 3u, z, 8u, &n) == STFS_ERR_NO_SPACE);
        memset(z, 0, sizeof(z));
        CHECK(stfs_st_zone_plan(&tiny, 2u, z, 8u, &n) == STFS_OK);
        CHECK(n == 2u && z[0].clusters == 1u && z[1].clusters == 1u);
    }
    /* 2026-12-30（#22）：单区簇数超出 u32 必须如实拒绝（不得强转截断）；边界恰好 u32 仍可划分。 */
    {
        stfs_st_geometry_t huge;
        uint64_t cs = (uint64_t)(FX_CLUSTER_SIZE / 512u);

        memset(&huge, 0, sizeof(huge));
        huge.struct_size = (uint32_t)sizeof(huge);
        huge.cluster_size = FX_CLUSTER_SIZE;
        huge.segment_count = 1u;
        huge.segments[0].start_lba = STFS_STORAGE_DEFAULT_DATA_START_LBA;
        /* 3 区 × (UINT32_MAX + 1) 簇 ⇒ 每区 = UINT32_MAX + 1，u32 装不下 */
        huge.segments[0].sectors = ((uint64_t)UINT32_MAX * 3u + 3u) * cs;
        memset(z, 0, sizeof(z));
        n = 111u;
        CHECK(stfs_st_zone_plan(&huge, 3u, z, 8u, &n) == STFS_ERR_NOT_SUPPORTED);
        CHECK(n == 0u);
        /* 边界：3 区 × UINT32_MAX 簇，每区恰为 u32 上限，照常划分且串联覆盖全段 */
        huge.segments[0].sectors = (uint64_t)UINT32_MAX * 3u * cs;
        memset(z, 0, sizeof(z));
        n = 0u;
        CHECK(stfs_st_zone_plan(&huge, 3u, z, 8u, &n) == STFS_OK);
        CHECK(n == 3u);
        CHECK(z[0].clusters == UINT32_MAX && z[1].clusters == UINT32_MAX &&
              z[2].clusters == UINT32_MAX);
        CHECK((uint64_t)z[1].start_cluster == (uint64_t)UINT32_MAX);
        CHECK((uint64_t)z[2].start_cluster == (uint64_t)UINT32_MAX * 2u);
    }

    /* ---------- D. 簇级坏道查询（W1 的输入侧；簇 → LBA 换算归本包） ---------- */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    {
        uint32_t bad = 0xFFFFu;
        uint32_t hit = 0xFFFFu;
        uint64_t lba = fx_cluster_lba(fx, 5u);
        stfs_st_report_result_t rep;

        memset(&rep, 0, sizeof(rep));
        rep.struct_size = (uint32_t)sizeof(rep);
        CHECK(stfs_st_cluster_is_bad(fx->h, 5u, &bad) == STFS_OK);
        CHECK(bad == 0u);
        CHECK(stfs_st_cluster_is_bad(fx->h, (stfs_cluster_t)fx->ctx.cluster_count, &bad) ==
              STFS_ERR_INVALID_ARG);
        CHECK(stfs_st_cluster_is_bad(fx->h, 5u, NULL) == STFS_ERR_INVALID_ARG);
        CHECK(stfs_st_cluster_is_bad(STFS_HANDLE_INVALID, 5u, &bad) ==
              STFS_ERR_INVALID_HANDLE);
        /* 簇内**一个**扇区坏 ⇒ 整簇判坏；**邻居不受影响**（粒度收敛为簇，不向外扩散） */
        CHECK(stfs_st_bad_sector_report(fx->h, lba + 1u, 1u, STFS_BADSECTOR_MARK_ONLY,
                                        &rep) == STFS_OK);
        bad = 0u;
        CHECK(stfs_st_cluster_is_bad(fx->h, 5u, &bad) == STFS_OK && bad == 1u);
        hit = bad;
        bad = 0xFFFFu;
        CHECK(stfs_st_cluster_is_bad(fx->h, 6u, &bad) == STFS_OK && bad == 0u);
        {
            uint32_t sec_bad = 0u;
            /* 扇区级查询（30 既有公开面）与簇级结论一致：只坏了那一个扇区 */
            CHECK(stfs_st_is_bad_sector(fx->h, lba + 1u, &sec_bad) == STFS_OK &&
                  sec_bad == 1u);
            CHECK(stfs_st_is_bad_sector(fx->h, lba + 2u, &sec_bad) == STFS_OK &&
                  sec_bad == 0u);
        }
        printf("    W1 cluster_is_bad: cluster 5 -> bad=%u（簇内 1 个坏扇区即判坏）\n",
               (unsigned)hit);
    }
    fx_close(fx);

    /* ---------- E. STFS_ST_OPEN_NO_BITMAP：查询与登记类操作都必须"明确不可用" ---------- */
    CHECK(fx_open(fx, STFS_ST_OPEN_NO_BITMAP, FX_CLUSTER_SIZE));
    {
        uint32_t bad = 0xFFFFu;
        stfs_st_report_result_t rep;

        memset(&rep, 0, sizeof(rep));
        rep.struct_size = (uint32_t)sizeof(rep);
        CHECK(fx->ctx.bitmap_enabled == 0u);
        CHECK(stfs_st_cluster_is_bad(fx->h, 5u, &bad) == STFS_ERR_NOT_SUPPORTED);
        CHECK(bad == 0u); /* 不猜：失败时输出归零，绝不把"不可用"当"不坏" */
        CHECK(stfs_st_is_bad_sector(fx->h, 0u, &bad) == STFS_ERR_NOT_SUPPORTED);
        CHECK(stfs_st_bad_sector_report(fx->h, 0u, 1u, STFS_BADSECTOR_MARK_ONLY, &rep) ==
              STFS_ERR_NOT_SUPPORTED);
    }
    fx_close(fx);
    fx_dispose(fx);

    /* ---------- F. 位图**未装载**（几何里没有位图区）：行为与 NO_BITMAP 同口径 ---------- */
    {
        stfs_st_geometry_t nobm;
        uint32_t bad = 0xFFFFu;

        CHECK(stfs_st_geometry_default(total, FX_CLUSTER_SIZE, &nobm) == STFS_OK);
        nobm.bitmap_lba = 0u;
        nobm.bitmap_sectors = 0u;
        CHECK(td_init(&fx->td, TD_VOLUME_SECTORS) == STFS_OK);
        memset(&fx->ctx, 0, sizeof(fx->ctx));
        memset(fx->cache, 0, sizeof(fx->cache));
        td_mk_safe_ctx(&fx->td, &fx->ctx.safe);
        fx->ctx.struct_size = (uint32_t)sizeof(stfs_st_context_t);
        fx->ctx.geometry = nobm;
        fx->ctx.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
        fx->ctx.cache_slots = STFS_ST_BITMAP_CACHE_SLOTS;
        fx->ctx.cache_memory = fx->cache;
        fx->ctx.cache_bytes = (uint32_t)sizeof(fx->cache);   /* 2026-11-20：有指针就必须给长度 */
        fx->ctx.cluster_scratch = fx->scratch;
        fx->ctx.cluster_scratch_bytes = (uint32_t)sizeof(fx->scratch);
        fx->ctx.host.struct_size = (uint32_t)sizeof(stfs_st_host_fns_t);
        fx->ctx.host.cookie = &fx->td;
        fx->ctx.host.smart_read = td_smart_read;
        fx->ctx.host.event_notify = td_notify;
        CHECK(stfs_st_open(&fx->ctx, &fx->h) == STFS_OK);
        CHECK(fx->ctx.bitmap_enabled == 0u);
        CHECK(stfs_st_cluster_is_bad(fx->h, 0u, &bad) == STFS_ERR_NOT_SUPPORTED);
        CHECK(stfs_st_is_bad_sector(fx->h, 0u, &bad) == STFS_ERR_NOT_SUPPORTED);
        fx_close(fx);
        fx_dispose(fx);
    }
}

/*
 * S2（SSD 小优化：TRIM / UNMAP）的取证用例。
 *
 * 用例体与计数在 `test/test_discard_s2.c`（独立 TU）。这里只把它接进本包既有的
 * `run_test()` 统计口径：检查数/失败数回填 `g_pass`/`g_fail`，
 * 于是退出码与既有用例共用同一条出口，且**不改动任何既有用例**。
 */

/* ★task-100（TRIM：stfs_st_deallocate_clusters / host.deallocate）的 30 侧判据：
 *   ① 旧宿主 struct_size（48，不含 deallocate）⇒ NOT_SUPPORTED 且**零回调**（安全降级，不读越界）；
 *   ② 新 struct_size 但 deallocate==NULL ⇒ NOT_SUPPORTED；
 *   ③ 连续簇同段 ⇒ 合一次回调（lba/sectors 正确，簇→LBA 换算归 30）；
 *   ④ 跨几何段 ⇒ 拆成两次回调（段间 LBA 不连续，不能误合）；
 *   ⑤ NO_DISCARD ⇒ NOT_SUPPORTED 且零回调；
 *   ⑥ 越界簇 / count==0 ⇒ INVALID_ARG 且零回调；
 *   ⑦ 回调失败原样上浮（调用方 40 忽略它，但 30 不掩盖）。 */
static uint32_t g_td_trim_calls;
static uint64_t g_td_trim_lba[8];
static uint64_t g_td_trim_sec[8];
static stfs_status_t g_td_trim_rc;
static stfs_status_t td_deallocate(void *cookie, uint64_t lba, uint64_t sectors)
{
    (void)cookie;
    if (g_td_trim_calls < 8u) {
        g_td_trim_lba[g_td_trim_calls] = lba;
        g_td_trim_sec[g_td_trim_calls] = sectors;
    }
    g_td_trim_calls++;
    return g_td_trim_rc;
}
static void test_trim_deallocate_clusters(void)
{
    fixture_t *fx = &g_fx1;
    uint64_t lba0;
    uint64_t csec;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    g_td_trim_calls = 0u;
    g_td_trim_rc = STFS_OK;
    csec = fx->ctx.cluster_sectors;
    CHECK(csec != 0u);

    /* ① 旧宿主：struct_size = 48（offsetof(deallocate)）⇒ 不读新字段、零回调 */
    fx->ctx.host.deallocate = td_deallocate;
    fx->ctx.host.struct_size = (uint32_t)(sizeof(stfs_st_host_fns_t) - sizeof(void *));
    CHECK(stfs_st_deallocate_clusters(fx->h, 1u, 2u) == STFS_ERR_NOT_SUPPORTED);
    CHECK(g_td_trim_calls == 0u);

    /* ② 新尺寸 + NULL ⇒ NOT_SUPPORTED */
    fx->ctx.host.struct_size = (uint32_t)sizeof(stfs_st_host_fns_t);
    fx->ctx.host.deallocate = NULL;
    CHECK(stfs_st_deallocate_clusters(fx->h, 1u, 2u) == STFS_ERR_NOT_SUPPORTED);

    /* ③ 同段连续 2 簇 ⇒ 一次回调，lba 为簇 1 的 LBA，sectors = 2×簇扇区 */
    fx->ctx.host.deallocate = td_deallocate;
    lba0 = fx_cluster_lba(fx, 1u);
    CHECK(fx_cluster_lba(fx, 2u) == lba0 + csec);
    g_td_trim_calls = 0u;
    CHECK(stfs_st_deallocate_clusters(fx->h, 1u, 2u) == STFS_OK);
    CHECK(g_td_trim_calls == 1u);
    CHECK(g_td_trim_lba[0] == lba0);
    CHECK(g_td_trim_sec[0] == 2u * csec);

    /* ④ 跨几何段：段 0 末簇 + 段 1 首簇 ⇒ 两次回调，LBA 不连续 */
    if (fx->ctx.segment_count >= 2u) {
        stfs_cluster_t last0 = (stfs_cluster_t)(fx->ctx.segment_cluster_base[0] +
                                                fx->ctx.segment_cluster_count[0] - 1u);
        stfs_cluster_t first1 = (stfs_cluster_t)fx->ctx.segment_cluster_base[1];

        CHECK(first1 == (stfs_cluster_t)(last0 + 1u));
        g_td_trim_calls = 0u;
        CHECK(stfs_st_deallocate_clusters(fx->h, last0, 2u) == STFS_OK);
        CHECK(g_td_trim_calls == 2u);
        CHECK(g_td_trim_lba[0] == fx_cluster_lba(fx, (uint32_t)last0));
        CHECK(g_td_trim_sec[0] == csec);
        CHECK(g_td_trim_lba[1] == fx_cluster_lba(fx, (uint32_t)first1));
        CHECK(g_td_trim_sec[1] == csec);
        CHECK(g_td_trim_lba[1] != g_td_trim_lba[0] + csec);
    }

    /* ⑤ NO_DISCARD ⇒ NOT_SUPPORTED 且零回调 */
    fx->ctx.flags |= STFS_ST_OPEN_NO_DISCARD;
    g_td_trim_calls = 0u;
    CHECK(stfs_st_deallocate_clusters(fx->h, 1u, 2u) == STFS_ERR_NOT_SUPPORTED);
    CHECK(g_td_trim_calls == 0u);
    fx->ctx.flags &= ~STFS_ST_OPEN_NO_DISCARD;

    /* ⑥ count==0 / 越界簇 ⇒ INVALID_ARG 且零回调 */
    g_td_trim_calls = 0u;
    CHECK(stfs_st_deallocate_clusters(fx->h, 1u, 0u) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_st_deallocate_clusters(fx->h, (stfs_cluster_t)fx->ctx.cluster_count, 1u) == STFS_ERR_INVALID_ARG);
    CHECK(g_td_trim_calls == 0u);

    /* ⑦ 回调失败原样上浮 */
    g_td_trim_calls = 0u;
    g_td_trim_rc = STFS_ERR_NOT_READY;
    CHECK(stfs_st_deallocate_clusters(fx->h, 1u, 2u) == STFS_ERR_NOT_READY);
    CHECK(g_td_trim_calls == 1u);
    g_td_trim_rc = STFS_OK;

    fx_close(fx);
    fx_dispose(fx);
}

static void test_s2_discard(void)
{
    extern int stfs_test_discard_s2_run(int *out_checks);
    int checks = 0;
    int fails = stfs_test_discard_s2_run(&checks);

    g_pass += checks;
    g_fail += fails;
}

/* ★2026-12-16：几何与单位算术（stfs_geo.c）—— 与 discard_s2 同一接法：独立 TU，
 *   由本文件的 run_test() 收编（检查数/失败数回填同一套统计）。 */
static void test_geo_arith(void)
{
    extern int stfs_test_geo_run(int *out_checks);
    int checks = 0;
    int fails = stfs_test_geo_run(&checks);

    g_pass += checks;
    g_fail += fails;
}

/* ★Step D0（2026-12-31）：可重入簇写/读（caller scratch）—— 独立 TU，同上收编。 */
static void test_reentrant_d0(void)
{
    extern int stfs_test_reentrant_run(int *out_checks);
    int checks = 0;
    int fails = stfs_test_reentrant_run(&checks);

    g_pass += checks;
    g_fail += fails;
}

/*
 * close 契约：**落盘失败不得谎报成功**（2026-10-26 人类授权小修）。
 *
 * A 成功路径：脏分片在 close 时**真的落盘**（重挂后坏道标记来自盘上分片，不是重扫重建）。
 * B 失败路径：注入位图写失败 ⇒ close 返回**真实错误**，且**仍然完成关闭**（旧句柄失效）。
 */
static void test_close_flush_contract(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_report_result_t rep;
    uint64_t bad_lba;
    uint32_t isbad = 0;
    uint32_t persists0;
    stfs_status_t rc;

    /* ---- A：上一次落盘失败留下的脏分片，close 必须把它补落盘 ---- */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    bad_lba = fx_cluster_lba(fx, 50u) + 3u;
    init_report(&rep);
    persists0 = fx->ctx.stats.bitmap_persists;   /* 挂载阶段可能有落盘：取基线 */
    /* 先注入写失败：mark 的写穿会失败并留下**脏分片**（写穿失败不清脏位）。 */
    fx->td.fail_next_writes = 8u;
    fx->td.write_fail_mode = TD_FAIL_GENERIC;
    rc = stfs_st_bad_sector_report(fx->h, bad_lba, 1u, STFS_BADSECTOR_MARK_ONLY, &rep);
    CHECK(rc != STFS_OK);                        /* 写穿失败如实上报 */
    CHECK(fx->ctx.stats.bitmap_persists == persists0);  /* 本次没落盘 ⇒ 脏片仍在 */

    /* 撤掉注入：close 应把这片脏分片**真的补落盘** */
    fx->td.fail_next_writes = 0u;
    CHECK(stfs_st_close(fx->h) == STFS_OK);      /* 落盘成功 ⇒ 返回 OK */
    CHECK(fx->ctx.stats.bitmap_persists > persists0); /* 补落盘确实发生 */
    CHECK(fx->ctx.magic == 0u);                  /* 已关闭 */
    fx->h = STFS_HANDLE_INVALID;

    /* 重挂：标记来自**盘上分片**（未重建） */
    CHECK(fx_open_ctx(fx, 0u));
    CHECK(fx->ctx.bitmap_rebuilt == 0u);
    CHECK(stfs_st_is_bad_sector(fx->h, bad_lba, &isbad) == STFS_OK);
    CHECK(isbad == 1u);
    fx_close(fx);
    fx_dispose(fx);

    /* ---- B：close 时落盘仍失败 ⇒ 返回**真实错误**，但关闭照常完成 ---- */
    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    bad_lba = fx_cluster_lba(fx, 50u) + 3u;
    init_report(&rep);
    fx->td.fail_next_writes = 8u;
    fx->td.write_fail_mode = TD_FAIL_GENERIC;
    (void)stfs_st_bad_sector_report(fx->h, bad_lba, 1u, STFS_BADSECTOR_MARK_ONLY, &rep);
    /* 注入保持：close 的 flush 再失败，close 必须报真实错误 */
    rc = stfs_st_close(fx->h);
    /* 设备写故障经 30 的写错误映射（storage.c st_map_write_error）：
     * NOT_READY 属"可能半写"⇒ INTEGRITY_UNCERTAIN；关键是**不是 OK**。 */
    CHECK(rc == STFS_ERR_INTEGRITY_UNCERTAIN);   /* **不谎报成功**：返回真实错误 */
    CHECK(fx->ctx.magic == 0u);                  /* 仍然完成关闭 */
    CHECK(stfs_st_is_bad_sector(fx->h, bad_lba, &isbad) == STFS_ERR_INVALID_HANDLE);
    fx->h = STFS_HANDLE_INVALID;
    fx_dispose(fx);
}

static void test_ac30_batch_read(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_result_t r;
    uint8_t *big;
    uint32_t n = 3u;
    uint32_t c = 10u;
    uint32_t i;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    big = (uint8_t *)malloc((size_t)n * (size_t)FX_CLUSTER_SIZE);
    CHECK(big != NULL);
    for (i = 0u; i < n; i++) {
        init_io_result(&r);
        fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, (uint8_t)(0x40u + i));
        CHECK(stfs_st_cluster_write(fx->h, (stfs_cluster_t)(c + i), fx->buf,
                                    (uint32_t)FX_PAYLOAD, STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    }
    init_io_result(&r);
    CHECK(stfs_st_read_clusters(fx->h, c, n, big, (uint32_t)(n * FX_CLUSTER_SIZE),
                                (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK);
    CHECK(r.bytes_done == (uint32_t)(n * FX_PAYLOAD));
    CHECK(r.clusters_touched == n);
    for (i = 0u; i < n; i++) {
        fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, (uint8_t)(0x40u + i));
        CHECK(memcmp(fx->buf, big + (size_t)i * (size_t)FX_PAYLOAD, FX_PAYLOAD) == 0);
    }
    /* 第 1 簇 CRC 破坏 ⇒ CORRUPT + **具体簇号** + **部分成功**（前 1 簇仍有效） */
    {
        uint8_t *raw = td_at(&fx->td, fx_cluster_lba(fx, c + 1u));

        CHECK(raw != NULL);
        raw[0] ^= 0xFFu;
    }
    init_io_result(&r);
    CHECK(stfs_st_read_clusters(fx->h, c, n, big, (uint32_t)(n * FX_CLUSTER_SIZE),
                                (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_ERR_CORRUPT);
    CHECK(r.bad_cluster == (stfs_cluster_t)(c + 1u));
    CHECK(r.bytes_done == (uint32_t)FX_PAYLOAD);
    free(big);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* 未写窗口容量上限（STFS_ST_UNWRITTEN_MAX = 64）：满额 64 / 超限 65    */
/* ------------------------------------------------------------------ */
static void test_unwritten_window_capacity(void)
{
    fixture_t *fx = &g_fx1;
    uint32_t i;
    uint32_t ok = 0u;
    stfs_status_t rc_over = STFS_OK;
    uint32_t fallback_before;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    /* 用**非相邻**簇填满窗口（相邻会自动合并，那就测不到条目上限了） */
    fallback_before = fx->ctx.unwritten_fallback_zero;
    for (i = 0u; i < (uint32_t)STFS_ST_UNWRITTEN_MAX + 1u; i++) {
        stfs_status_t rc = stfs_st_mark_unwritten(fx->h, (stfs_cluster_t)(2u + i * 2u), 1u);
        if (rc == STFS_OK) {
            ok++;
        } else if (i < (uint32_t)STFS_ST_UNWRITTEN_MAX) {
            printf("  FAIL  满额前就失败：n=%u rc=%d\n", (unsigned)(i + 1u), (int)rc);
        } else {
            rc_over = rc;
        }
    }
    printf("  [unwritten] 实测 metric n_ok=%u（上限 %u），超限 rc=%d，fallback_zero=%u->%u\n",
           (unsigned)ok, (unsigned)STFS_ST_UNWRITTEN_MAX, (int)rc_over,
           (unsigned)fallback_before, (unsigned)fx->ctx.unwritten_fallback_zero);
    CHECK(ok == (uint32_t)STFS_ST_UNWRITTEN_MAX);
    CHECK(rc_over != STFS_OK);                       /* 超限必须失败，不许静默丢弃 */
    CHECK(fx->ctx.unwritten_fallback_zero == fallback_before + 1u);  /* 且要可观测 */

    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* RMW 契约：部分写必须读回（不丢数据）；整簇完整写**不读**（storage.h:542 的契约，
 * 2026-11-11 实测已成立：设备读调用 +0。此前的"已知红，等 volid2"已过期，故删除该标注。） */
/* ------------------------------------------------------------------ */
static void test_rmw_partial_vs_full(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_result_t io;
    uint32_t r0, r1;
    uint32_t payload;

    CHECK(fx_open(fx, 0u, 4u * 1024u));
    payload = (uint32_t)fx->ctx.payload_bytes;

    /* 先把簇 8 写成"已写实"的内容，之后对它的部分写才需要 RMW */
    memset(fx->buf, 0xAA, sizeof(fx->buf));
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    CHECK(stfs_st_cluster_write(fx->h, (stfs_cluster_t)8u, fx->buf, payload,
                                (uint32_t)STFS_ST_PURPOSE_NORMAL, &io) == STFS_OK);

    /* ---- ① 整簇完整写 ⇒ **不读** ----
     *   注意：这**不是新行为**，而是 storage.h:542 本来就写明的契约：
     *   “写整簇载荷（buf_len ≥ payload_bytes；整簇写无需读-改-写）”。
     *   本用例是把这条契约**钉住**（防止将来为“优化”把它改掉），
     *   而不是验证 volid2 的新改造 —— 那个在**更高层**（文件层/调用方）。*/
    memset(fx->buf2, 0x22, sizeof(fx->buf2));
    r0 = fx->td.read_calls;
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    CHECK(stfs_st_cluster_write(fx->h, (stfs_cluster_t)9u, fx->buf2, payload,
                                (uint32_t)STFS_ST_PURPOSE_NORMAL, &io) == STFS_OK);
    r1 = fx->td.read_calls;
    printf("  [rmw] 整簇完整写：read_calls +%u（契约 +0，storage.h:542）\n", (unsigned)(r1 - r0));
    CHECK(r1 == r0);

    /* ---- ② 短写（100 B < payload）⇒ 本 API **按契约拒绝**，且不得破坏已有内容 ----
     *   实测结论（2026-11-10）：stfs_st_cluster_write 只接受整簇载荷；短写返回错误
     *   ⇒ **18,016 次 4 KiB 读不在本层**，而是更高层的读-改-写所致（这条线索给 volid2）。*/
    memset(fx->buf2, 0x11, sizeof(fx->buf2));
    r0 = fx->td.read_calls;
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    {
        stfs_status_t rc_short = stfs_st_cluster_write(fx->h, (stfs_cluster_t)8u, fx->buf2, 100u,
                                                       (uint32_t)STFS_ST_PURPOSE_NORMAL, &io);
        r1 = fx->td.read_calls;
        printf("  [rmw] 短写(100B)：rc=%d，read_calls +%u（契约：拒绝，不 RMW、不写坏）\n",
               (int)rc_short, (unsigned)(r1 - r0));
        CHECK(rc_short != STFS_OK);
    }
    memset(fx->buf, 0, sizeof(fx->buf));
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    CHECK(stfs_st_cluster_read(fx->h, (stfs_cluster_t)8u, fx->buf, payload, 1u, &io) == STFS_OK);
    printf("  [rmw] 短写被拒后簇 8 首字节=0x%02X（应仍为 0xAA ⇒ 没被写坏）\n", (unsigned)fx->buf[0]);
    CHECK(fx->buf[0] == 0xAAu && fx->buf[payload - 1u] == 0xAAu);

    fx_close(fx);
    fx_dispose(fx);
}

static void test_ac30_batch_write(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_result_t r;
    uint8_t heads[3u * 16u];
    uint8_t *datas;
    uint8_t *stag;
    uint8_t *back;
    uint32_t cs = FX_CLUSTER_SIZE;
    uint32_t i;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    datas = (uint8_t *)malloc((size_t)3u * (FX_PAYLOAD - 16u));
    stag = (uint8_t *)malloc((size_t)3u * cs);
    back = (uint8_t *)malloc((size_t)3u * cs);
    CHECK(datas != NULL && stag != NULL && back != NULL);
    for (i = 0u; i < 3u; i++) {
        fill_pattern(heads + (size_t)i * 16u,
                     (uint32_t)16u, (uint8_t)(0x11u + i));
        fill_pattern(datas + (size_t)i * (FX_PAYLOAD - 16u), (uint32_t)(FX_PAYLOAD - 16u), (uint8_t)(0x21u + i));
    }
    init_io_result(&r);
    CHECK(stfs_st_write_clusters_headed(fx->h, 40u, 3u, heads,
                                        (uint32_t)16u,
                                        datas, (uint32_t)(FX_PAYLOAD - 16u), stag, 3u * cs,
                                        (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    CHECK(r.clusters_touched == 3u);
    /* 一次读回：payload = [块头][数据] 逐字节相等 */
    init_io_result(&r);
    CHECK(stfs_st_read_clusters(fx->h, 40u, 3u, back, 3u * cs,
                                (uint32_t)STFS_VERIFY_CRC32C, &r) == STFS_OK);
    for (i = 0u; i < 3u; i++) {
        CHECK(memcmp(back + (size_t)i * FX_PAYLOAD,
                     heads + (size_t)i * 16u,
                     (size_t)16u) == 0);
        CHECK(memcmp(back + (size_t)i * FX_PAYLOAD + 16u,
                     datas + (size_t)i * (FX_PAYLOAD - 16u),
                     (size_t)(FX_PAYLOAD - 16u)) == 0);
    }
    free(datas); free(stag); free(back);
    fx_dispose(fx);
}

/* 2026-12-30：stfs_st_cluster_write_headed 的容量判据 = head_len+data_len <= payload_bytes。
 *   两段都从 payload 起点写；旧判据加 8B 簇头会放行 payload+1..payload+8，
 *   拷贝越过簇尾（码表/下一簇数据）。边界：恰好 payload 允许，多 1 字节必拒且零设备写。 */
static void test_headed_write_bounds(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_result_t r;
    uint32_t w0;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x61u);
    fill_pattern(fx->buf2, (uint32_t)FX_PAYLOAD, 0x62u);

    /* 负对照：head=payload、data=1 ⇒ 合计 payload+1（旧判据放行）⇒ 必须 BUFFER_TOO_SMALL 且不写盘 */
    w0 = fx->td.write_calls;
    init_io_result(&r);
    CHECK(stfs_st_cluster_write_headed(fx->h, (stfs_cluster_t)50u,
                                       fx->buf, (uint32_t)FX_PAYLOAD,
                                       fx->buf2, 1u,
                                       (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) ==
          STFS_ERR_BUFFER_TOO_SMALL);
    /* 负对照：head=8、data=payload ⇒ 同样超限 */
    init_io_result(&r);
    CHECK(stfs_st_cluster_write_headed(fx->h, (stfs_cluster_t)50u,
                                       fx->buf, 8u,
                                       fx->buf2, (uint32_t)FX_PAYLOAD,
                                       (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) ==
          STFS_ERR_BUFFER_TOO_SMALL);
    CHECK(fx->td.write_calls == w0);

    /* 正边界：head=8、data=payload-8 ⇒ 恰好占满 payload，允许并读回一致 */
    init_io_result(&r);
    CHECK(stfs_st_cluster_write_headed(fx->h, (stfs_cluster_t)50u,
                                       fx->buf, 8u,
                                       fx->buf2, (uint32_t)(FX_PAYLOAD - 8u),
                                       (uint32_t)STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    CHECK(r.bytes_done == (uint32_t)FX_PAYLOAD);
    init_io_result(&r);
    CHECK(stfs_st_cluster_read(fx->h, (stfs_cluster_t)50u, fx->buf2, (uint32_t)FX_PAYLOAD,
                               1u, &r) == STFS_OK);
    CHECK(memcmp(fx->buf2, fx->buf, 8u) == 0);

    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* 观测口径：`cluster_reads/writes` 与 `clusters_*_total` 的**语义差** */
/* ------------------------------------------------------------------ */

/*
 * 为什么要有这条（Lead 2026-11-13）：一次排障把 `cluster_reads/cluster_writes` 当成**簇数**
 * 去算放大倍数，得出一整套错误结论。查实现才发现它们的**覆盖范围不统一**：
 *   · 范围读写按簇 +1（一次覆盖 N 簇 ⇒ +N，**不是** +1）；
 *   · 单簇写与批量写**历史上完全不计数**；批量读是 `+= n`。
 * ⇒ 名字会骗下一个读代码的人。本用例钉两件事：
 *   ① 新加的 `clusters_read_total` / `clusters_written_total` **跨所有路径按簇**；
 *   ② 它与旧计数在某些路径上**给出不同数字**（批量写：新 +3、旧 +0）—— 混用算放大倍数时立刻能看出来。
 */
static void test_stats_cluster_units(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_options_t o;
    stfs_st_io_result_t r;
    const stfs_st_stats_t *st;
    uint64_t cw0, wt0, cr0, rt0;
    static uint8_t big[FX_PAYLOAD * 3u];

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    st = stfs_st_stats(fx->h);
    CHECK(st != NULL);

    /* —— ① 范围写覆盖 3 簇：新计数 +3；旧计数也是 +3（范围路径按簇，不是"调用次数"）—— */
    fill_pattern(big, (uint32_t)sizeof(big), 0x5Au);
    cw0 = st->cluster_writes; wt0 = st->clusters_written_total;
    init_io_opts(&o, 0u, (uint32_t)sizeof(big), big, STFS_VERIFY_NONE);
    init_io_result(&r);
    CHECK(stfs_st_write(fx->h, &o, &r) == STFS_OK);
    CHECK(st->clusters_written_total - wt0 == 3u);
    printf("  [口径] 范围写 3 簇：clusters_written_total +%llu，cluster_writes +%llu\n",
           (unsigned long long)(st->clusters_written_total - wt0),
           (unsigned long long)(st->cluster_writes - cw0));

    /* —— ② 批量写 3 簇：新计数 +3；旧计数 **+0**（"混用会红"的分辨点）—— */
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x33u);
    memset(fx->buf2, 0, sizeof(fx->buf2));
    cw0 = st->cluster_writes; wt0 = st->clusters_written_total;
    init_io_result(&r);
    CHECK(stfs_st_write_clusters_headed(fx->h, 20u, 3u,
                                        fx->buf, 0u,
                                        fx->buf, (uint32_t)FX_PAYLOAD,
                                        fx->buf2, (uint32_t)sizeof(fx->buf2),
                                        STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    CHECK(st->clusters_written_total - wt0 == 3u);
    CHECK(st->cluster_writes - cw0 == 0u);
    printf("  [口径] 批量写 3 簇：clusters_written_total +%llu，cluster_writes +%llu（旧计数漏计）\n",
           (unsigned long long)(st->clusters_written_total - wt0),
           (unsigned long long)(st->cluster_writes - cw0));

    /* —— ③ 单簇写：新计数 +1；旧计数 +0 —— */
    fill_pattern(fx->buf, (uint32_t)FX_PAYLOAD, 0x44u);
    cw0 = st->cluster_writes; wt0 = st->clusters_written_total;
    init_io_result(&r);
    CHECK(stfs_st_cluster_write(fx->h, 30u, fx->buf, (uint32_t)FX_PAYLOAD,
                                STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    CHECK(st->clusters_written_total - wt0 == 1u);
    CHECK(st->cluster_writes - cw0 == 0u);

    /* —— ④ 范围读 3 簇：新计数 +3（读侧旧计数也 +3，两条路径一致）—— */
    memset(fx->buf2, 0, (size_t)sizeof(big));
    cr0 = st->cluster_reads; rt0 = st->clusters_read_total;
    init_io_opts(&o, 0u, (uint32_t)sizeof(big), fx->buf2, STFS_VERIFY_NONE);
    init_io_result(&r);
    CHECK(stfs_st_read(fx->h, &o, &r) == STFS_OK);
    CHECK(st->clusters_read_total - rt0 == 3u);
    CHECK(st->cluster_reads - cr0 == 3u);
    printf("  [口径] 范围读 3 簇：clusters_read_total +%llu，cluster_reads +%llu\n",
           (unsigned long long)(st->clusters_read_total - rt0),
           (unsigned long long)(st->cluster_reads - cr0));

    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* 批量读写**跨数据段边界**（2026-11-13 根因：簇号线性 ≠ LBA 线性）        */
/* ------------------------------------------------------------------ */

/*
 * 为什么必须专门挑边界簇（选点教训）：
 *   30 的数据区是**分两段**的（绕开副总账区，见 `stfs_st_geometry_default`），
 *   `stfs_st_cluster_lba()` 是**分段映射**。批量入口若只映射首簇再做一次线性 IO，
 *   跨段那一批就会写到 `lba(first)+i*cs` —— 那不是它自己的 LBA（落在段间 gap 里），
 *   真簇没人写 ⇒ 读回 CRC 不过；读方向更糟：**返回 OK 却静默回错数据**。
 *   既有 AC-30.11/30.12 的簇号都在同一段内，所以这个缺陷长期是绿的。
 * ⇒ 本用例固定取 `segment_cluster_base[1] - 1` 作为 `first`（段 0 末簇），让 n=2 必然跨段。
 */
static void test_batch_segment_boundary(void)
{
    fixture_t *fx = &g_fx1;
    stfs_st_io_result_t r;
    stfs_cluster_t first;
    uint8_t heads[2u * 16u];
    uint8_t *datas;
    uint8_t *stag;
    uint8_t *back;
    uint8_t *two;
    uint32_t i;
    const uint32_t data_len = FX_PAYLOAD - 16u;

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    if (fx->ctx.segment_count < 2u) {
        printf("  [边界] 本卷只有 %u 段：本判据无法选点（跳过）\n",
               (unsigned)fx->ctx.segment_count);
        fx_close(fx);
        fx_dispose(fx);
        return;
    }
    first = (stfs_cluster_t)(fx->ctx.segment_cluster_base[1] - 1u);
    printf("  [边界] first=%u（段 0 末簇）/ first+1=%u（段 1 首簇），lba(%u)=%llu lba(%u)=%llu\n",
           (unsigned)first, (unsigned)(first + 1u),
           (unsigned)first, (unsigned long long)fx_cluster_lba(fx, (uint32_t)first),
           (unsigned)(first + 1u), (unsigned long long)fx_cluster_lba(fx, (uint32_t)(first + 1u)));

    datas = (uint8_t *)malloc((size_t)2u * data_len);
    stag = (uint8_t *)malloc((size_t)2u * FX_CLUSTER_SIZE);
    back = (uint8_t *)malloc((size_t)FX_PAYLOAD);
    two = (uint8_t *)malloc((size_t)2u * FX_CLUSTER_SIZE);
    CHECK(datas != NULL && stag != NULL && back != NULL && two != NULL);
    if (datas == NULL || stag == NULL || back == NULL || two == NULL) {
        fx_close(fx);
        fx_dispose(fx);
        return;
    }

    /* —— ① 写方向：两簇**可区分内容**（头 0x10/0x11、数据 0xA1/0xA2）—— */
    memset(heads, 0x10, 16u);
    memset(heads + 16u, 0x11, 16u);
    memset(datas, 0xA1, (size_t)data_len);
    memset(datas + data_len, 0xA2, (size_t)data_len);
    init_io_result(&r);
    CHECK(stfs_st_write_clusters_headed(fx->h, first, 2u, heads, 16u,
                                        datas, data_len,
                                        stag, 2u * FX_CLUSTER_SIZE,
                                        STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    for (i = 0u; i < 2u; i++) {
        memset(back, 0, FX_PAYLOAD);
        init_io_result(&r);
        CHECK(stfs_st_cluster_read(fx->h, (stfs_cluster_t)(first + i), back,
                                   (uint32_t)FX_PAYLOAD, STFS_VERIFY_CRC32C, &r) == STFS_OK);
        CHECK(memcmp(back, heads + i * 16u, 16u) == 0);
        CHECK(memcmp(back + 16u, datas + i * data_len, (size_t)data_len) == 0);
    }

    /* —— ② 读方向：先**逐簇**写对（逐簇走的是正确分段映射），再批量读 —— */
    for (i = 0u; i < 2u; i++) {
        memset(fx->buf, (int)(0xB1u + i), (size_t)FX_PAYLOAD);
        init_io_result(&r);
        CHECK(stfs_st_cluster_write(fx->h, (stfs_cluster_t)(first + i), fx->buf,
                                    (uint32_t)FX_PAYLOAD, STFS_ST_PURPOSE_NORMAL, &r) == STFS_OK);
    }
    memset(two, 0, (size_t)2u * FX_CLUSTER_SIZE);
    init_io_result(&r);
    CHECK(stfs_st_read_clusters(fx->h, first, 2u, two, 2u * FX_CLUSTER_SIZE,
                                STFS_VERIFY_CRC32C, &r) == STFS_OK);
    CHECK(two[0] == 0xB1u);                       /* 段 0 末簇 */
    CHECK(two[FX_CLUSTER_SIZE] == 0xB2u);         /* 段 1 首簇：今天会读到 gap 里的旧字节 */

    free(datas);
    free(stag);
    free(back);
    free(two);
    fx_close(fx);
    fx_dispose(fx);
}

/* ------------------------------------------------------------------ */
/* 位图缓存的**事实大小**契约（2026-11-20：库自证，不靠驱动崩溃暴露）      */
/* ------------------------------------------------------------------ */

/*
 * 背景（真事故）：Windows 驱动把 `slots × stride` 算成 0 ⇒ 申请 0 字节 + 传非 NULL 指针，
 * 而 30 当时**只拿到指针和槽数、没有字节数**，于是按默认 8 槽跨步 ⇒ 静默越界写。
 * 修法：ctx 尾部加性追加 `cache_bytes`（事实大小），`stfs_st_open` 用**格式常量**判"够不够"，
 * 不够就 `BUFFER_TOO_SMALL`（**在任何设备 IO 之前**）。
 *
 * 这六条就是"表值 == 30 跨步"的强制绑定：驱动按表值分配、30 按常量跨步，
 * 两者一旦不等（例如有人把表值改成 512/2048），**第一次 open 就红**，而不是写缓存才越界。
 */
static void test_cache_bytes_contract(void)
{
    fixture_t *fx = &g_fx1;
    const uint32_t stride = (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
    const uint32_t slots = (uint32_t)STFS_ST_BITMAP_CACHE_SLOTS;
    uint32_t writes_before;
    char bad_mem[STFS_ST_BITMAP_CACHE_SLOTS * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES + 8u];

    /* —— ① 少 1 字节 ⇒ BUFFER_TOO_SMALL，且**一个字节都不写** —— */
    writes_before = 0u;
    CHECK(fx_open_raw(fx, 0u, FX_CLUSTER_SIZE, slots, fx->cache,
                      slots * stride - 1u) == 0);
    writes_before = fx->td.write_calls;
    CHECK(writes_before == 0u);                    /* 失败发生在任何设备 IO 之前 */
    CHECK(fx->ctx.magic == 0u);                    /* 不留"半开"上下文 */
    fx_dispose(fx);

    /* —— ② cache_slots == 0 + 长度够默认 8 槽 ⇒ 成功，slot_count == 8 —— */
    CHECK(fx_open_raw(fx, 0u, FX_CLUSTER_SIZE, 0u, fx->cache, slots * stride) == 1);
    CHECK(fx->ctx.slot_count == slots);
    fx_close(fx);
    fx_dispose(fx);

    /* —— ③ cache_slots == 0 + 长度 0（指针非 NULL）⇒ **拒**（驱动那种形态）—— */
    CHECK(fx_open_raw(fx, 0u, FX_CLUSTER_SIZE, 0u, fx->cache, 0u) == 0);
    CHECK(fx->ctx.magic == 0u);
    fx_dispose(fx);

    /* —— ④ slots=32 但长度按 32 槽给 ⇒ 成功，且 slot_count 被夹到 8（设计边界）—— */
    CHECK(fx_open_raw(fx, 0u, FX_CLUSTER_SIZE, 32u, fx->cache, 32u * stride) == 1);
    CHECK(fx->ctx.slot_count == slots);            /* 夹取到上界，不是 32 */
    fx_close(fx);
    fx_dispose(fx);

    /* —— ⑤ cache_memory 错位 4 字节（对齐不足）⇒ INVALID_ARG —— */
    CHECK(fx_open_raw(fx, 0u, FX_CLUSTER_SIZE, slots, (uint8_t *)bad_mem + 4u,
                      slots * stride) == 0);
    fx_dispose(fx);

    /* —— ⑥ 若**表值**被改成别的宽度（这里用 512 演示）⇒ 按它分配必然不足 ⇒ 拒 ——
     * 这就是"表值 == 30 跨步"的强制绑定：绑定不靠"今天恰好相等"，靠 open 拒绝。 */
    CHECK(fx_open_raw(fx, 0u, FX_CLUSTER_SIZE, slots, fx->cache, slots * 512u) == 0);
    CHECK(fx->ctx.magic == 0u);
    fx_dispose(fx);

    /* —— 附：NO_BITMAP 时不参与判定（位图根本不装载）—— */
    CHECK(fx_open_raw(fx, STFS_ST_OPEN_NO_BITMAP, FX_CLUSTER_SIZE, slots, fx->cache, 0u) == 1);
    CHECK(fx->ctx.bitmap_enabled == 0u);
    fx_close(fx);
    fx_dispose(fx);
}


/* ==========================================================================
 * 写放大判据（2026-12-20，隐式写普查 P0/A1）：L4 快速重试是**声明外多出的写**
 * ==========================================================================
 * 目的考古：20 README R-1 表「首次失败，重试成功，事件已登记 → -130 且 done=1/
 *   succeeded=1/registered=1」，R-3「收到 QUICK_RETRY_DONE 之后该做的是排空高优先事件」。
 *   于是**任何**经 L4 的单扇区写，只要首写失败一次，设备层实际收到的写是：首败 1 + 重试 1
 *   + 事件槽 1 = 3 笔（声明的只有 1 笔）。
 * 判据（带牙：数字精确到 1 —— 把 event_append 那一笔去掉这里就红）：
 *   ① 正常写：write_calls 增量 = 1；
 *   ② 注入首写超时一次：rc=STFS_OK、out_quick_retry=1、out_integrity_gap=0、
 *      write_calls 增量 = **3**；数据落盘；事件槽 0（LBA 66049）kind =
 *      STFS_EVENT_QUICK_RETRY_SUPPLEMENT_PENDING；
 *   ③ 事件区填满 320 槽：同样注入 → rc=STFS_OK（写已生效）、retry=1、**gap=1**（补登未成）、
 *      write_calls 增量 = **2**（首败+重试，没写到事件槽）；
 *   ④ 负对照：首写失败且重试也失败（持续写保护）→ rc≠OK、gap/retry=0、write_calls 增量 = 2。
 */
static void test_write_amplification_quick_retry(void)
{
    fixture_t *fx = &g_fx1;
    stfs_safepath_v1_t sp;
    stfs_safe_event_append_options_t eo;
    stfs_safe_event_append_result_t er;
    uint32_t gap, retry, w0, i, kind;
    stfs_status_t rc;
    uint8_t *sec;
    const uint64_t ev_lba = 66049ull; /* STFS_LAYOUT_EVENT_LOG_LBA = BOOT_TABLE_LBA + 1 */

    CHECK(fx_open(fx, 0u, FX_CLUSTER_SIZE));
    fill_pattern(fx->buf, 512u, 0x5Au);

    /* ① 正常写：写放大 = 1（只声明的那一笔） */
    w0 = fx->td.write_calls;
    gap = retry = 7u;
    rc = stfs_st_sector_write_site(&fx->ctx, 2000u, 1u, fx->buf, &gap, &retry,
                                   STFS_ST_WB_SITE_SITE_LESS);
    CHECK(rc == STFS_OK);
    CHECK(gap == 0u && retry == 0u);
    CHECK(fx->td.write_calls - w0 == 1u);

    /* ② 注入首写超时一次 → 3 笔（首败 + 重试 + 事件槽） */
    fx->td.fail_next_writes = 1u;
    fx->td.write_fail_mode = TD_FAIL_TIMEOUT;
    w0 = fx->td.write_calls;
    gap = retry = 7u;
    rc = stfs_st_sector_write_site(&fx->ctx, 2001u, 1u, fx->buf, &gap, &retry,
                                   STFS_ST_WB_SITE_SITE_LESS);
    CHECK(rc == STFS_OK);            /* 写已生效（防双写铁律：不重发） */
    CHECK(retry == 1u);
    CHECK(gap == 0u);
    CHECK(fx->td.write_calls - w0 == 3u); /* 声明 1 扇区，设备实际 3 笔写 */
    CHECK(memcmp(td_at(&fx->td, 2001u), fx->buf, 512u) == 0);
    sec = td_at(&fx->td, ev_lba);
    CHECK(sec != NULL);
    if (sec != NULL) {
        memcpy(&kind, sec + offsetof(stfs_disk_event_record_t, kind), sizeof(kind));
        CHECK(kind == (uint32_t)STFS_EVENT_QUICK_RETRY_SUPPLEMENT_PENDING);
    }

    /* ③ 填满 320 槽 → 补登失败：gap=1、写放大降为 2（没有事件槽这一笔） */
    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    CHECK(stfs_sp_get_safepath_v1(&sp) == STFS_OK);
    for (i = 1u; i < 320u; i++) {
        memset(&eo, 0, sizeof(eo));
        eo.struct_size = (uint32_t)sizeof(eo);
        eo.kind = (uint32_t)STFS_EVENT_QUICK_RETRY_SUPPLEMENT_PENDING;
        eo.subject.kind = (uint32_t)STFS_SUBJECT_DEFERRED_EVENT;
        eo.subject.a = 100000u + i;
        eo.subject.b = 1ull;
        eo.subject.gen = 1u;
        eo.offset = 100000u + i;
        eo.length = 0u;
        memset(&er, 0, sizeof(er));
        er.struct_size = (uint32_t)sizeof(er);
        CHECK(sp.event_append(&fx->ctx.safe, &eo, &er) == STFS_OK);
    }
    fx->td.fail_next_writes = 1u;
    fx->td.write_fail_mode = TD_FAIL_TIMEOUT;
    w0 = fx->td.write_calls;
    gap = retry = 7u;
    rc = stfs_st_sector_write_site(&fx->ctx, 2002u, 1u, fx->buf, &gap, &retry,
                                   STFS_ST_WB_SITE_SITE_LESS);
    CHECK(rc == STFS_OK);            /* 写已生效；缺口只能靠 out/stat 看 */
    CHECK(retry == 1u);
    CHECK(gap == 1u);                /* **完整性缺口**：补充登记未成 */
    CHECK(fx->td.write_calls - w0 == 2u); /* 首败 + 重试；没写到事件槽 */

    /* ④ 负对照：首写失败且重试也失败 → 终局错、gap/retry 不置位、写 2 笔 */
    fx->td.fail_next_writes = 16u;
    fx->td.write_fail_mode = TD_FAIL_WRITE_PROTECT;
    w0 = fx->td.write_calls;
    gap = retry = 7u;
    rc = stfs_st_sector_write_site(&fx->ctx, 2003u, 1u, fx->buf, &gap, &retry,
                                   STFS_ST_WB_SITE_SITE_LESS);
    CHECK(rc != STFS_OK);
    CHECK(gap == 0u && retry == 0u);
    CHECK(fx->td.write_calls - w0 == 2u);
    fx->td.fail_next_writes = 0u;

    fx_close(fx);
    fx_dispose(fx);
}

int main(void)
{
    printf("StFS 开发包 30（存储抽象层）验收测试\n");
    run_test("几何与单位算术（stfs_geo：单位/宽度与上界/换算三档/拒因分类）", test_geo_arith);
    run_test("未写窗口容量上限（STFS_ST_UNWRITTEN_MAX 满额/超限）", test_unwritten_window_capacity);
    run_test("RMW 契约：部分写必读、整簇完整写不读", test_rmw_partial_vs_full);
    run_test("AC-30.12 批量簇写（一次设备写 3 簇 + 30 生成簇头/CRC，读回一致）", test_ac30_batch_write);
    run_test("单簇 headed 写容量边界（head+data <= payload；超界拒且零写）", test_headed_write_bounds);
    run_test("Step D0 可重入簇写/读（caller scratch 并发安全 + 共享状态隔离 + 失败回收）", test_reentrant_d0);
    run_test("AC-30.11 批量簇读（一次设备读 + 逐簇 CRC + 部分成功）", test_ac30_batch_read);
    run_test("AC-30.1 簇读写往返（含非对齐跨界）", test_ac30_1_roundtrip);
    run_test("AC-30.2 校验失败报具体簇号", test_ac30_2_crc_mismatch);
    run_test("AC-30.3 读错误触发写修复", test_ac30_3_read_error_repair);
    run_test("AC-30.4 位图可从扫描重建", test_ac30_4_bitmap_rebuild);
    run_test("AC-30.5 分片世代号隔离", test_ac30_5_shard_generation);
    run_test("AC-30.6 紧急保留空间闸门", test_ac30_6_emergency_reserve);
    run_test("AC-30.7 S.M.A.R.T. 归一化", test_ac30_7_smart_normalize);
    run_test("AC-30.8 批量顺序落盘 + ring", test_ac30_8_batch_order);
    run_test("AC-30.9 NAND 探测恒不可用", test_ac30_9_nand_probe);
    run_test("AC-30.10 只读设备写路径", test_ac30_10_read_only);
    run_test("AC-30.13 写入即修复（介质类写失败登记坏道 + 不过判）",
             test_ac30_13_write_failure_marks_bad);
    run_test("AC-30.14 bitmap_needs_rescan 契约（置位/盘上可见/清除/落盘）",
             test_ac30_14_rescan_flag_contract);
    run_test("AC-30.15 只读挂载发现坏道：位置可见、登记为零",
             test_ac30_15_readonly_bad_sector_visibility);
    run_test("AC-30.16 位图可用性查询（trusted 与三种知识缺失成因）",
             test_ac30_16_bitmap_status);
    run_test("AC-30.18 坏道上报降级可见（action_status 不得在错误路径留 OK）",
             test_ac30_18_report_degradation_visible);
    run_test("AC-30.19 flush 报真实写入字节（bytes_flushed 可复算 + 0 是合法事实）",
             test_ac30_19_flush_bytes);
    run_test("位图跨多分片写穿（淘汰路径）", test_bitmap_multi_shard);
    run_test("淘汰脏片时的写权限边界（只读容错 + 真错必报）",
             test_bitmap_evict_no_write_perm);
    run_test("close 契约：落盘失败不谎报成功 + 成功后旧句柄失效",
             test_close_flush_contract);
    run_test("几何与入参边界", test_geometry_and_bounds);
    run_test("盘面区域划分（W2）+ 簇级坏道查询（W1 输入侧）",
             test_zone_plan_and_bad_cluster);
    run_test("S2      TRIM/UNMAP：能力降级 + 提交后丢弃 + 元数据区保护",
             test_s2_discard);
    run_test("观测口径：cluster_* 是按簇还是按调用（与 clusters_*_total 的语义差）",
             test_stats_cluster_units);
    run_test("批量读写跨数据段边界（簇号线性 ≠ LBA 线性）", test_batch_segment_boundary);
    run_test("位图缓存的实际大小契约（cache_bytes：不够就拒，0 也拒）",
             test_cache_bytes_contract);
    run_test("TRIM 退还（task-100）：struct_size 门 + 旧宿主降级 + 簇→LBA 合并/跨段拆分",
             test_trim_deallocate_clusters);

    run_test("写放大：首写超时→设备写=3（重试+事件槽）/ 满 320→gap=1 写=2 / 两次均败→2",
             test_write_amplification_quick_retry);
    printf("\n通过 %d 项，失败 %d 项\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
