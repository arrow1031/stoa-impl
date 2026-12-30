/*
 * test_main.c — 开发包 20 验收测试（AC-20.1 ~ AC-20.13）
 * ============================================================================
 * 覆盖：
 *   AC-20.1  七个入口各自可独立调用      AC-20.8  事件区满借用紧急空间
 *   AC-20.2  超时必然返回错误、不阻塞     AC-20.9  追加失败终局且不重试
 *   AC-20.3  首写失败返回 QUICK_RETRY_DONE AC-20.10 无动态分配（build.py 符号表）
 *   AC-20.4  重试成功后 supplement_registered AC-20.11 无断言（build.py 源码扫描）
 *   AC-20.5  重试失败即终局（写调用 == 2）  AC-20.12 头文件 C11/C++17 双编译（build.py）
 *   AC-20.6  深度超限返回 DEPTH_EXCEEDED   AC-20.13 CRC32C 与参考向量逐位一致
 *   AC-20.7  主总账损坏降级副总账
 * 另含：边界/入参校验、内核读三条路径、UEFI 包装后端（含 4Kn 跨块读与对齐写）、
 *       用户态平台包装真实文件端到端。
 */

/* POSIX 特性测试宏须早于任何系统头（严格 C11 下 glibc 默认不暴露 clock_gettime） */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "test_device.h"
#include "safepath_uefi_types.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#  include <windows.h>
#else
#  include <unistd.h>   /* getpid：临时文件名带 pid（并发跑不互相踩，见 test_user_platform_file） */
#endif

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

static stfs_safepath_v1_t g_sp;

static double now_ms(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    /* POSIX：AC-20.2 的耗时上界在 Linux CI 上同样要能断言 */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
#endif
}

/* ------------------------------------------------------------------ */
/* 入参构造助手                                                        */
/* ------------------------------------------------------------------ */

static void mk_io_opts(stfs_safe_sector_options_t *o, uint64_t lba,
                       uint32_t count, uint8_t *buf)
{
    memset(o, 0, sizeof(*o));
    o->struct_size = (uint32_t)sizeof(*o);
    o->count = count;
    o->lba = lba;
    o->buf = buf;
    o->timeout_ms = 0;          /* 0 = 用 100ms 默认 */
    o->allow_quick_retry = 1;   /* 保留字段：必须传 1 */
}

static void mk_io_result(stfs_safe_io_result_t *r)
{
    memset(r, 0, sizeof(*r));
    r->struct_size = (uint32_t)sizeof(*r);
}

static void mk_event_opts(stfs_safe_event_append_options_t *e, uint32_t kind,
                          uint64_t a, uint64_t b, uint64_t off, uint64_t len)
{
    memset(e, 0, sizeof(*e));
    e->struct_size = (uint32_t)sizeof(*e);
    e->kind = kind;
    e->subject.kind = (uint32_t)STFS_SUBJECT_DEFERRED_EVENT;
    e->subject.a = a;
    e->subject.b = b;
    e->subject.gen = 1;         /* 0 为非法世代号 */
    e->offset = off;
    e->length = len;
    e->occurred_ns = 0;
}

static void mk_event_result(stfs_safe_event_append_result_t *r)
{
    memset(r, 0, sizeof(*r));
    r->struct_size = (uint32_t)sizeof(*r);
}

/* 便捷：追加一条高优先事件，返回状态码。 */
static stfs_status_t append_high_pri(const stfs_safe_context_t *ctx, uint64_t tag,
                                     stfs_safe_event_append_result_t *out)
{
    stfs_safe_event_append_options_t e;
    mk_event_opts(&e, (uint32_t)STFS_EVENT_QUICK_RETRY_SUPPLEMENT_PENDING,
                  tag, 1, tag, 0);
    mk_event_result(out);
    return g_sp.event_append(ctx, &e, out);
}

/* ------------------------------------------------------------------ */
/* AC-20.1 七个入口各自可独立调用                                       */
/* ------------------------------------------------------------------ */

static void test_ac20_1_independent_ops(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;
    stfs_safe_sector_options_t o;
    stfs_safe_io_result_t r;
    uint8_t sec[512];
    uint8_t wbuf[512];
    uint8_t kbuf[TD_KERNEL_BYTES];
    stfs_safe_boot_entry_t ke;
    stfs_disk_ledger_t led;
    stfs_safe_ledger_result_t lr;
    stfs_safe_boot_table_result_t bt;
    stfs_safe_event_append_result_t er;

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);

    /* 1) 读扇区 */
    mk_io_opts(&o, STFS_LAYOUT_LEDGER_PRIMARY_LBA, 1, sec);
    mk_io_result(&r);
    CHECK(g_sp.sector_read(&ctx, &o, &r) == STFS_OK);
    CHECK(r.sectors_done == 1 && r.timed_out == 0 && r.quick_retry_done == 0);
    memcpy(&led, sec, sizeof(led));
    CHECK(led.magic == STFS_LEDGER_MAGIC);

    /* 2) 写扇区 */
    memset(wbuf, 0xAB, sizeof(wbuf));
    mk_io_opts(&o, TD_SCRATCH_LBA, 1, wbuf);
    mk_io_result(&r);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_OK);
    CHECK(r.quick_retry_done == 0 && r.supplement_registered == 0);
    CHECK(td.image[TD_SCRATCH_LBA * 512u] == 0xAB);

    /* 3) 校验和验证 */
    CHECK(g_sp.verify_crc32c((const uint8_t *)"123456789", 9, 0xE3069283u) == 1);
    CHECK(g_sp.verify_crc32c((const uint8_t *)"123456789", 8, 0xE3069283u) == 0);
    CHECK(g_sp.verify_crc32c(NULL, 0, 0u) == 1);

    /* 4) 主总账解析 */
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_OK);
    CHECK(lr.from_secondary == 0 && lr.version == STFS_DISK_FORMAT_VERSION);
    CHECK(lr.cluster_size == 4096u && lr.boot_entry_count == 1u);
    CHECK(lr.txn_id == 0x1111ull && lr.root_log_cluster == 200u);
    CHECK(lr.checkpoint_cluster == 100u && lr.crossfile_start_cluster == 300u);
    CHECK(lr.crossfile_clusters == 400u && lr.journal_total_bytes == 0x10000ull);

    /* 5) 引导文件表解析 */
    memset(&bt, 0, sizeof(bt));
    bt.struct_size = (uint32_t)sizeof(bt);
    CHECK(g_sp.boot_table_parse(&ctx, &bt) == STFS_OK);
    CHECK(bt.from_secondary == 0 && bt.entry_count == 1u);
    CHECK(bt.entries[0].lba == TD_KERNEL_LBA);
    CHECK(bt.entries[0].size_bytes == TD_KERNEL_BYTES);
    CHECK(bt.entries[0].role == STFS_BOOT_ROLE_KERNEL);
    CHECK(bt.entries[1].role == STFS_BOOT_ROLE_UNUSED);

    /* 6) 内核文件读取 */
    memset(&ke, 0, sizeof(ke));
    ke.lba = TD_KERNEL_LBA;
    ke.size_bytes = TD_KERNEL_BYTES;
    ke.crc32c = stfs_sp_crc32c(td.image + TD_KERNEL_LBA * 512u, TD_KERNEL_BYTES);
    ke.role = STFS_BOOT_ROLE_KERNEL;
    mk_io_result(&r);
    CHECK(g_sp.kernel_read(&ctx, &ke, kbuf, sizeof(kbuf), &r) == STFS_OK);
    CHECK(r.sectors_done == 3u);
    CHECK(memcmp(kbuf, td.image + TD_KERNEL_LBA * 512u, TD_KERNEL_BYTES) == 0);

    /* 7) 事件追加（唯一有状态例外） */
    CHECK(append_high_pri(&ctx, 7u, &er) == STFS_OK);
    CHECK(er.borrowed_emergency == 0 && er.seq == 0);

    td_free(&td);
}

/* ------------------------------------------------------------------ */
/* AC-20.2 超时必然返回错误；读不重试、写最多两次                       */
/* ------------------------------------------------------------------ */

static void test_ac20_2_timeout(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;
    stfs_safe_sector_options_t o;
    stfs_safe_io_result_t r;
    uint8_t buf[512];
    double t0, t1;

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);

    /* 读：超时即错误返回，不重试（read_calls == 1） */
    td.read_delay_ms = 250;
    t0 = now_ms();
    mk_io_opts(&o, STFS_LAYOUT_LEDGER_PRIMARY_LBA, 1, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_read(&ctx, &o, &r) == STFS_ERR_TIMEOUT);
    t1 = now_ms();
    CHECK(r.timed_out == 1 && r.sectors_done == 0);
    CHECK(td.read_calls == 1);
    CHECK((t1 - t0) >= 90.0 && (t1 - t0) < 300.0);

    /* 写：首次失败 + 一次快速最小重试；两次皆超时 → 终局，总耗时 ≤ 2×100ms + 余量 */
    td.read_delay_ms = 0;
    td.write_delay_ms = 250;
    t0 = now_ms();
    mk_io_opts(&o, TD_SCRATCH_LBA, 1, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_ERR_TIMEOUT);
    t1 = now_ms();
    CHECK(r.quick_retry_done == 1 && r.quick_retry_succeeded == 0);
    CHECK(r.timed_out == 1);
    CHECK(td.write_calls == 2);
    CHECK((t1 - t0) >= 190.0 && (t1 - t0) < 450.0);

    td_free(&td);
}

/* ------------------------------------------------------------------ */
/* AC-20.3 / AC-20.4 首写失败声明重试；重试成功登记补充事件             */
/* ------------------------------------------------------------------ */

static void test_ac20_3_4_quick_retry(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;
    stfs_safe_sector_options_t o;
    stfs_safe_io_result_t r;
    uint8_t wbuf[4 * 512];
    stfs_disk_event_record_t rec;
    uint32_t i;

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);

    for (i = 0; i < 4u * 512u; i++) {
        wbuf[i] = (uint8_t)(i * 13u + 5u);
    }
    td.fail_next_writes = 1; /* 注入：首次失败（超时模式），二次成功 */

    mk_io_opts(&o, TD_SCRATCH_LBA, 4, wbuf);
    mk_io_result(&r);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_ERR_SAFEPATH_QUICK_RETRY_DONE);
    CHECK(r.quick_retry_done == 1);
    CHECK(r.quick_retry_succeeded == 1);
    CHECK(r.supplement_registered == 1);
    CHECK(r.sectors_done == 4u && r.timed_out == 0);

    /* 恰好两次扇区写调用（首次 + 一次快速重试），事件写另计 */
    CHECK(td.data_write_calls == 2);
    CHECK(memcmp(td.image + TD_SCRATCH_LBA * 512u, wbuf, sizeof(wbuf)) == 0);

    /* 事件区确有对应记录（AC-20.4 验证方式） */
    CHECK(td.event_write_calls >= 1);
    memcpy(&rec, td.image + td.last_event_lba * 512u, sizeof(rec));
    CHECK(rec.kind == (uint32_t)STFS_EVENT_QUICK_RETRY_SUPPLEMENT_PENDING);
    CHECK(STFS_EVENT_IS_HIGH_PRIORITY(rec.kind));
    CHECK(rec.subject.kind == (uint32_t)STFS_SUBJECT_DEFERRED_EVENT);
    CHECK(rec.subject.a == TD_SCRATCH_LBA && rec.subject.b == 4u);
    CHECK(rec.subject.gen == 1u);
    CHECK(rec.offset == (uint64_t)TD_SCRATCH_LBA * 512u);
    CHECK(rec.length == 4u * 512u);
    CHECK(rec.crc32c == stfs_sp_crc32c((const uint8_t *)&rec,
                                       offsetof(stfs_disk_event_record_t, crc32c)));

    td_free(&td);
}

/* ------------------------------------------------------------------ */
/* AC-20.4（补）事件区满 ⇒ 写成功了也**不许**谎报"补充已登记"          */
/* ------------------------------------------------------------------ */

/*
 * 为什么要有这条：quick-retry 成功后的 `supplement_registered` 是**唯一**告诉上层
 * "存在一条已登记的完整性缺口"的字段。若事件区已满（`SAFEPATH_EVENT_LOG_EXHAUSTED`），
 * 写本身是成功的、但补充**没登记**——此时若仍置 1，上层就会以为"缺口已入队"，
 * 崩溃后那条事实永久丢失。原来的用例只覆盖了"重试失败 ⇒ registered=0"，
 * **没有**覆盖"重试成功但登记失败"这条更隐蔽的路径。
 *
 * 判据（外部事实）：事件区确实满（再追加一次返回 EXHAUSTED）⇒ 写入返回**登记错误**
 * （不是 QUICK_RETRY_DONE）⇒ `supplement_registered == 0`，而 `quick_retry_succeeded == 1`
 * 与盘上数据正确，三者同时成立才说明"写成功、登记失败、且没谎报"。
 */
static void test_ac20_4b_event_log_full_not_registered(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;
    stfs_safe_event_append_result_t er;
    stfs_safe_sector_options_t o;
    stfs_safe_io_result_t r;
    uint32_t i;
    uint32_t total = STFS_LAYOUT_EVENT_LOG_SECTORS + STFS_LAYOUT_EVENT_BORROW_SECTORS;
    stfs_status_t rc;
    uint8_t buf[4u * 512u];

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);

    /* 主区 + 借用区全部填满 */
    for (i = 0; i < total; i++) {
        rc = append_high_pri(&ctx, (uint64_t)i, &er);
        if (rc != STFS_OK) {
            break;
        }
    }
    CHECK(i == total);
    /* 确认真的满了（否则下面那段等于在测空气） */
    CHECK(append_high_pri(&ctx, 9999u, &er) == STFS_ERR_SAFEPATH_EVENT_LOG_EXHAUSTED);

    /* 数据写：首次失败 → 重试成功；但补充事件登记不进去 */
    for (i = 0; i < (uint32_t)sizeof(buf); i++) {
        buf[i] = (uint8_t)(i * 7u + 3u);
    }
    td.fail_next_writes = 1;
    mk_io_opts(&o, TD_SCRATCH_LBA, 4, buf);
    mk_io_result(&r);
    rc = g_sp.sector_write(&ctx, &o, &r);

    /* ① 返回的是**登记错误**，不是 QUICK_RETRY_DONE（不谎报"缺口已入队"） */
    CHECK(rc == STFS_ERR_SAFEPATH_EVENT_LOG_EXHAUSTED);
    CHECK(rc != STFS_ERR_SAFEPATH_QUICK_RETRY_DONE);
    /* ② 写本身确实成功了（重试生效） */
    CHECK(r.quick_retry_succeeded == 1);
    CHECK(r.sectors_done == 4u && r.timed_out == 0);
    CHECK(memcmp(td.image + TD_SCRATCH_LBA * 512u, buf, sizeof(buf)) == 0);
    /* ③ 关键：登记没成功 ⇒ 必须为 0 */
    CHECK(r.supplement_registered == 0);

    td_free(&td);
}

/* ------------------------------------------------------------------ */
/* AC-20.14 盘上事件日志的读 / 消费 / 容量（J2 / J3 / J4）              */
/* ------------------------------------------------------------------ */

/*
 * 为什么要有这条：L4 的高优先事件是**盘上事实**（掉电后仍在），但此前本层**只写不读** ——
 * 全仓没有任何包读该区（只有 30 的几何避让与 D0 的格式化初始化）。Lead 2026-11-11 裁定
 * 加三个**加性**入口（scan / consume / capacity）+ 掉电语义 O1（清槽 = 至少一次）。
 * 判据（对应报告 ⑧ 的 J2/J3/J4）：
 *   J2 scan 返回的记录**逐字段等于盘上扇区**；撕裂记录（kind 合法但 CRC 不符）**不被返回**、
 *      但要计入 `corrupted`（否则"看起来还有空位"与"会覆盖一条撕裂记录"分不清）；
 *   J3 consume **只改该槽**，其余槽盘上 512 B **逐字节不变**；重复 consume 幂等；
 *   J4 consume 后 append **复用最小空槽**（否则 O1 的"清槽即空位"不成立）。
 */
static void test_ac20_14_event_scan_consume(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;
    stfs_safe_event_append_result_t er;
    stfs_sp_event_view_t views[8];
    stfs_sp_event_capacity_t cap;
    uint8_t before[512];
    uint32_t n, i;
    stfs_status_t rc;

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);

    /* ---- 容量：空区 ---- */
    memset(&cap, 0, sizeof(cap));
    cap.struct_size = (uint32_t)sizeof(cap);
    CHECK(stfs_sp_event_capacity(&ctx, &cap) == STFS_OK);
    CHECK(cap.total == STFS_SP_EVENT_SLOT_TOTAL);
    CHECK(cap.used == 0u && cap.corrupted == 0u && cap.borrowed_used == 0u);

    /* ---- J2 正半边：追加 3 条 ⇒ scan 逐字段等于盘上扇区 ---- */
    for (i = 0u; i < 3u; i++) {
        CHECK(append_high_pri(&ctx, 100u + i, &er) == STFS_OK);
    }
    memset(views, 0, sizeof(views));
    n = 0u;
    CHECK(stfs_sp_event_scan(&ctx, 0u, 8u, views, &n) == STFS_OK);
    CHECK(n == 3u);
    for (i = 0u; i < n; i++) {
        const uint8_t *sec = td.image +
            ((uint64_t)STFS_LAYOUT_EVENT_LOG_LBA + (uint64_t)views[i].slot) * 512u;
        CHECK(views[i].slot == i);
        CHECK(views[i].borrowed == 0u);
        CHECK(memcmp(&views[i].record, sec, sizeof(views[i].record)) == 0);
        CHECK(views[i].record.kind ==
              (uint32_t)STFS_EVENT_QUICK_RETRY_SUPPLEMENT_PENDING);
        CHECK(views[i].record.subject.a == 100u + i);
    }

    /* ---- J2 负半边：撕裂记录（kind 合法、CRC 不符）⇒ 不被 scan 返回，但计入 corrupted ---- */
    {
        uint8_t *sec = td.image +
            ((uint64_t)STFS_LAYOUT_EVENT_LOG_LBA + 3u) * 512u;
        memcpy(sec, &views[0].record, sizeof(views[0].record));
        /* kind 保持合法（仍非 0），只破坏 CRC 覆盖范围内的一个字节 ⇒ "撕裂记录" */
        sec[offsetof(stfs_disk_event_record_t, offset)] ^= 0x01u;
    }
    memset(&cap, 0, sizeof(cap));
    cap.struct_size = (uint32_t)sizeof(cap);
    CHECK(stfs_sp_event_capacity(&ctx, &cap) == STFS_OK);
    CHECK(cap.used == 3u);
    CHECK(cap.corrupted == 1u);
    n = 0u;
    CHECK(stfs_sp_event_scan(&ctx, 0u, 8u, views, &n) == STFS_OK);
    CHECK(n == 3u); /* 撕裂那条没有被返回 */

    /* ---- J3：consume 只改该槽；邻槽 512 B 逐字节不变；重复 consume 幂等 ---- */
    memcpy(before, td.image + ((uint64_t)STFS_LAYOUT_EVENT_LOG_LBA + 1u) * 512u, sizeof(before));
    CHECK(stfs_sp_event_consume(&ctx, 0u) == STFS_OK);
    CHECK(td.image[(uint64_t)STFS_LAYOUT_EVENT_LOG_LBA * 512u] == 0u); /* 0 号槽 kind 已清 */
    CHECK(memcmp(before,
                 td.image + ((uint64_t)STFS_LAYOUT_EVENT_LOG_LBA + 1u) * 512u,
                 sizeof(before)) == 0);                                /* 1 号槽不动 */
    CHECK(stfs_sp_event_consume(&ctx, 0u) == STFS_OK);                 /* 幂等 */
    memset(&cap, 0, sizeof(cap));
    cap.struct_size = (uint32_t)sizeof(cap);
    CHECK(stfs_sp_event_capacity(&ctx, &cap) == STFS_OK);
    CHECK(cap.used == 2u);

    /* ---- J4：consume 后 append 复用**最小空槽**（= 刚清掉的 0 号） ---- */
    CHECK(append_high_pri(&ctx, 777u, &er) == STFS_OK);
    CHECK(er.seq == 0u);
    n = 0u;
    CHECK(stfs_sp_event_scan(&ctx, 0u, 1u, views, &n) == STFS_OK);
    CHECK(n == 1u);
    CHECK(views[0].slot == 0u);
    CHECK(views[0].record.subject.a == 777u);

    /* ---- 入参纪律：越界槽 / 空出参必须如实拒绝 ---- */
    CHECK(stfs_sp_event_consume(&ctx, STFS_SP_EVENT_SLOT_TOTAL) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_sp_event_scan(&ctx, STFS_SP_EVENT_SLOT_TOTAL, 1u, views, &n) ==
          STFS_ERR_INVALID_ARG);
    rc = stfs_sp_event_scan(&ctx, 0u, 1u, NULL, &n);
    CHECK(rc == STFS_ERR_INVALID_ARG);

    td_free(&td);
}

/* ------------------------------------------------------------------ */
/* AC-20.5 快速重试失败即终局，不再重试（写调用恰好 2 次）              */
/* ------------------------------------------------------------------ */

static void test_ac20_5_terminal_no_second_retry(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;
    stfs_safe_sector_options_t o;
    stfs_safe_io_result_t r;
    uint8_t buf[512];

    /* 情形一：写保护 → DEVICE_WRITE_PROTECTED */
    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);
    td.fail_next_writes = 2;
    td.inject_write_protect = 1;
    mk_io_opts(&o, TD_SCRATCH_LBA, 1, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_ERR_DEVICE_WRITE_PROTECTED);
    CHECK(r.quick_retry_done == 1 && r.quick_retry_succeeded == 0);
    CHECK(r.supplement_registered == 0);
    CHECK(td.write_calls == 2); /* 无第三次 */
    td_free(&td);

    /* 情形二：一般错误 → 保守映射 INTEGRITY_UNCERTAIN（数据可能已落盘） */
    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);
    td.fail_next_writes = 2;
    td.inject_generic_error = 1;
    mk_io_opts(&o, TD_SCRATCH_LBA, 1, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_ERR_INTEGRITY_UNCERTAIN);
    CHECK(r.quick_retry_done == 1 && r.quick_retry_succeeded == 0);
    CHECK(td.write_calls == 2);
    td_free(&td);
}

/* ------------------------------------------------------------------ */
/* AC-20.6 深度超限返回 DEPTH_EXCEEDED，且实现全为迭代                  */
/* ------------------------------------------------------------------ */

static void test_ac20_6_depth(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_mk_ctx(&td, &ctx);

    CHECK(stfs_sp_check_depth(&ctx, 1u) == STFS_OK);
    CHECK(stfs_sp_check_depth(&ctx, STFS_SAFEPATH_MAX_DEPTH) == STFS_OK);
    CHECK(stfs_sp_check_depth(&ctx, STFS_SAFEPATH_MAX_DEPTH + 1u) ==
          STFS_ERR_SAFEPATH_DEPTH_EXCEEDED);
    CHECK(stfs_sp_check_depth(&ctx, 17u) == STFS_ERR_SAFEPATH_DEPTH_EXCEEDED);
    CHECK(stfs_sp_check_depth(&ctx, 0u) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_sp_check_depth(NULL, 1u) == STFS_ERR_INVALID_ARG);
    td_free(&td);
}

/* ------------------------------------------------------------------ */
/* AC-20.7 主总账校验和不过 → 自动降级副总账，from_secondary == 1       */
/* ------------------------------------------------------------------ */

static void test_ac20_7_secondary_ledger(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;
    stfs_safe_ledger_result_t lr;
    stfs_safe_boot_table_result_t bt;

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);

    /* 主总账健康：不降级 */
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_OK);
    CHECK(lr.from_secondary == 0 && lr.txn_id == 0x1111ull);

    /* 篡改主总账一个字节 → 降级到副总账（txn_id 0x2222 可区分来源）
     *
     * 篡改点取**偏移 24（`txn_id` 首字节）**：它在 CRC 覆盖的 `[0,100)` 内、又不属于
     * 任何自述字段 ⇒ 语义正是本条 AC 要考的"**内容/校验和**不符 ⇒ 降级"（CRC 不过）。 */
    td.image[STFS_LAYOUT_LEDGER_PRIMARY_LBA * 512u + 24u] ^= 0xFFu;
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_OK);
    CHECK(lr.from_secondary == 1);
    CHECK(lr.txn_id == 0x2222ull);
    CHECK(lr.cluster_size == 4096u && lr.root_log_cluster == 200u);

    /* 两本都坏 → 终局 LEDGER_SECONDARY_CORRUPT
     * （同样避开宽度自述字段偏移 8..12，理由见上） */
    td.image[TD_SECONDARY_LBA * 512u + 24u] ^= 0xFFu;
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_ERR_LEDGER_SECONDARY_CORRUPT);
    td_free(&td);

    /* 引导文件表副本同样可降级（附加覆盖） */
    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);
    td.image[STFS_LAYOUT_BOOT_TABLE_LBA * 512u + 8u] ^= 0xFFu;
    memset(&bt, 0, sizeof(bt));
    bt.struct_size = (uint32_t)sizeof(bt);
    CHECK(g_sp.boot_table_parse(&ctx, &bt) == STFS_OK);
    CHECK(bt.from_secondary == 1 && bt.entry_count == 1u);
    CHECK(bt.entries[0].lba == TD_KERNEL_LBA);
    td_free(&td);
}


/* ------------------------------------------------------------------ */
/* AC-20.8 事件区满 → 借用紧急空间（borrowed_emergency == 1）；再满终局 */
/* ------------------------------------------------------------------ */

static void test_ac20_8_event_borrow(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;
    stfs_safe_event_append_result_t er;
    uint32_t i;
    int ok_main = 1;
    int ok_borrow = 1;
    stfs_status_t rc;

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);

    /* 主事件区恰好容量：全部不借用 */
    for (i = 0; i < STFS_LAYOUT_EVENT_LOG_SECTORS; i++) {
        rc = append_high_pri(&ctx, (uint64_t)i, &er);
        if (rc != STFS_OK || er.borrowed_emergency != 0 || er.seq != (stfs_seq_t)i) {
            ok_main = 0;
            break;
        }
    }
    CHECK(ok_main);

    /* 第 257 条：借用紧急保留空间 */
    rc = append_high_pri(&ctx, 1000u, &er);
    CHECK(rc == STFS_OK);
    CHECK(er.borrowed_emergency == 1);
    CHECK(er.seq == (stfs_seq_t)STFS_LAYOUT_EVENT_LOG_SECTORS);

    /* 借用区填满 */
    for (i = 1; i < STFS_LAYOUT_EVENT_BORROW_SECTORS; i++) {
        rc = append_high_pri(&ctx, 2000u + i, &er);
        if (rc != STFS_OK || er.borrowed_emergency != 1) {
            ok_borrow = 0;
            break;
        }
    }
    CHECK(ok_borrow);

    /* 含借用区在内全满 → 终局 EVENT_LOG_EXHAUSTED */
    rc = append_high_pri(&ctx, 3000u, &er);
    CHECK(rc == STFS_ERR_SAFEPATH_EVENT_LOG_EXHAUSTED);

    td_free(&td);
}

/* ------------------------------------------------------------------ */
/* AC-20.9 追加失败 → APPEND_UNCERTAIN 终局，且不重试                   */
/* ------------------------------------------------------------------ */

static void test_ac20_9_append_uncertain(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;
    stfs_safe_event_append_result_t er;
    uint32_t calls_before;

    /* 情形一：事件区写超时 */
    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);
    td.fail_appends = 1;
    calls_before = td.event_write_calls;
    CHECK(append_high_pri(&ctx, 1u, &er) == STFS_ERR_SAFEPATH_APPEND_UNCERTAIN);
    CHECK(td.event_write_calls == calls_before + 1u); /* 恰好一次，不重试 */
    td_free(&td);

    /* 情形二：事件区写被写保护 */
    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);
    td.fail_appends = 1;
    td.inject_write_protect = 1;
    CHECK(append_high_pri(&ctx, 1u, &er) == STFS_ERR_SAFEPATH_APPEND_UNCERTAIN);
    td_free(&td);

    /* 情形三：扫描读失败 → 传播原错误（尚未写入任何数据，可重试整个追加） */
    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);
    td.fail_next_reads = 1;
    CHECK(append_high_pri(&ctx, 1u, &er) == STFS_ERR_TIMEOUT);
    td_free(&td);
}

/* ------------------------------------------------------------------ */
/* AC-20.13 CRC32C 与参考向量逐位一致（含空缓冲、非 4 字节对齐长度）    */
/* ------------------------------------------------------------------ */

static void chk_crc(const uint8_t *d, size_t n, uint32_t expect)
{
    uint32_t sw = stfs_sp_crc32c_sw(d, n);
    uint32_t auto_v = stfs_sp_crc32c(d, n);

    CHECK(sw == expect);                 /* 软件参考路径 */
    CHECK(auto_v == expect);             /* 硬件路径（若可用）必须与之一致 */
    CHECK(g_sp.verify_crc32c(d, n, expect) == 1);
    CHECK(g_sp.verify_crc32c(d, n, expect ^ 1u) == 0);
}

static void test_ac20_13_crc_vectors(void)
{
    uint8_t zeros32[32];
    uint8_t ff32[32];
    uint8_t ramp32[32];
    uint8_t lcg1000[1000];
    uint8_t pat[256];
    uint32_t x = 0x53544653u;
    size_t i;

    memset(zeros32, 0x00, sizeof(zeros32));
    memset(ff32, 0xFF, sizeof(ff32));
    for (i = 0; i < sizeof(ramp32); i++) {
        ramp32[i] = (uint8_t)i;
    }
    for (i = 0; i < sizeof(lcg1000); i++) {
        x = x * 1664525u + 1013904223u;  /* 与生成黄金向量的脚本同一定义 */
        lcg1000[i] = (uint8_t)(x >> 24);
    }
    for (i = 0; i < sizeof(pat); i++) {
        pat[i] = (uint8_t)(0xA5u + i * 0x5Bu);
    }

    chk_crc(NULL, 0, 0x00000000u);                 /* 空缓冲 */
    chk_crc((const uint8_t *)"123456789", 9, 0xE3069283u);
    chk_crc(zeros32, 32, 0x8A9136AAu);
    chk_crc(ff32, 32, 0x62A8AB43u);
    chk_crc(ramp32, 32, 0x46DD794Eu);
    /* 长缓冲。★ 2026-10-04 深层改名把上面 LCG 种子由旧名改为新名（种子值随之改变）
     * ⇒ 本黄金值按新种子**重生成**，不是"为过而改断言"：输入与期望值同源同改，
     *   且旧种子重算结果与原仓内值逐位一致（反证复刻正确）。两代数值见下方保护区。 */
/*!stfs-rename:preserve*/
    /* 旧种子 0x4E584653（按写出顺序即 "NXFS"） ⇒ 0x547F46C4 == 重生成前的仓内值；
     * 新种子 0x53544653（按写出顺序即 "STFS"） ⇒ 0x51089878 == 现行值。
     * 生成法：x = x*1664525u + 1013904223u（u32 回绕）；lcg[i] = (uint8_t)(x>>24)；再取 CRC-32C（Castagnoli，反射）。 */
/*!stfs-rename:end*/
    chk_crc(lcg1000, 1000, 0x51089878u);
    chk_crc(pat, 1, 0xC5C7F2EBu);                  /* 非 4 字节对齐长度 */
    chk_crc(pat, 3, 0xF93468A1u);
    chk_crc(pat, 5, 0xBDE339E3u);
    chk_crc(pat, 7, 0xB2CDEA67u);
    chk_crc(pat, 63, 0x18B604DEu);
    chk_crc(pat, 255, 0xD6760859u);
}

/* ------------------------------------------------------------------ */
/* 边界与入参校验                                                      */
/* ------------------------------------------------------------------ */

static void test_boundary_validation(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;
    stfs_safe_context_t bad;
    stfs_safe_sector_options_t o;
    stfs_safe_io_result_t r;
    stfs_safe_event_append_options_t e;
    stfs_safe_event_append_result_t er;
    stfs_safepath_v1_t v;
    uint8_t buf[4096];

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);

    /* ctx 校验：固定字段必须等于规范常量 */
    bad = ctx;
    bad.struct_size = 8u;
    CHECK(g_sp.ledger_parse(&bad, NULL) == STFS_ERR_STRUCT_SIZE_INVALID);
    bad = ctx;
    bad.io_timeout_ms = 50u;
    mk_io_opts(&o, TD_SCRATCH_LBA, 1, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_read(&bad, &o, &r) == STFS_ERR_INVALID_ARG);
    bad = ctx;
    bad.max_depth = 15u;
    CHECK(g_sp.sector_read(&bad, &o, &r) == STFS_ERR_INVALID_ARG);
    bad = ctx;
    bad.cluster_size = 8192u;
    CHECK(g_sp.sector_read(&bad, &o, &r) == STFS_ERR_INVALID_ARG);
    bad = ctx;
    bad.device = STFS_HANDLE_INVALID;
    CHECK(g_sp.sector_read(&bad, &o, &r) == STFS_ERR_INVALID_ARG);

    /* opts 校验 */
    mk_io_opts(&o, TD_SCRATCH_LBA, 0, buf);
    CHECK(g_sp.sector_read(&ctx, &o, &r) == STFS_ERR_INVALID_ARG);
    mk_io_opts(&o, TD_SCRATCH_LBA, 1, NULL);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_ERR_INVALID_ARG);
    mk_io_opts(&o, TD_SCRATCH_LBA, 65537u, buf);
    CHECK(g_sp.sector_read(&ctx, &o, &r) == STFS_ERR_INVALID_ARG);
    mk_io_opts(&o, TD_SCRATCH_LBA, 1, buf);
    o.struct_size = 4u;
    CHECK(g_sp.sector_read(&ctx, &o, &r) == STFS_ERR_STRUCT_SIZE_INVALID);

    /* out 校验（预填 struct_size 过小） */
    mk_io_opts(&o, TD_SCRATCH_LBA, 1, buf);
    mk_io_result(&r);
    r.struct_size = 8u;
    CHECK(g_sp.sector_read(&ctx, &o, &r) == STFS_ERR_STRUCT_SIZE_INVALID);

    /* 越界范围校验 */
    mk_io_opts(&o, TD_VOLUME_SECTORS, 1, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_read(&ctx, &o, &r) == STFS_ERR_INVALID_ARG);
    mk_io_opts(&o, TD_VOLUME_SECTORS - 1u, 2, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_ERR_INVALID_ARG);

    /* 事件追加：低优先/非法 kind 一律 FORBIDDEN（L4 不做低优先排队策略） */
    mk_event_opts(&e, (uint32_t)STFS_EVENT_RESERVE_RECLAIM_PENDING, 1, 1, 0, 0);
    mk_event_result(&er);
    CHECK(g_sp.event_append(&ctx, &e, &er) == STFS_ERR_SAFEPATH_FORBIDDEN);
    mk_event_opts(&e, 0u, 1, 1, 0, 0);
    CHECK(g_sp.event_append(&ctx, &e, &er) == STFS_ERR_SAFEPATH_FORBIDDEN);
    mk_event_opts(&e, (uint32_t)STFS_EVENT_APPEND_UNCERTAIN_PENDING, 1, 1, 0,
                  0x100000000ull); /* length 超 u32 上限 */
    CHECK(g_sp.event_append(&ctx, &e, &er) == STFS_ERR_INVALID_ARG);

    /* vtable 构造与 struct_size 协商 */
    memset(&v, 0, sizeof(v));
    CHECK(stfs_sp_get_safepath_v1(&v) == STFS_OK);
    CHECK(v.struct_size == (uint32_t)sizeof(v));
    CHECK(v.sector_read != NULL && v.sector_write != NULL && v.verify_crc32c != NULL);
    CHECK(v.ledger_parse != NULL && v.boot_table_parse != NULL);
    CHECK(v.kernel_read != NULL && v.event_append != NULL);
    v.struct_size = 4u;
    CHECK(stfs_sp_get_safepath_v1(&v) == STFS_ERR_STRUCT_SIZE_INVALID);
    CHECK(stfs_sp_get_safepath_v1(NULL) == STFS_ERR_INVALID_ARG);

    /* 空卷（无总账/引导表）→ 明确错误而非静默成功 */
    td_free(&td);
    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_mk_ctx(&td, &ctx);
    {
        stfs_safe_ledger_result_t lr;
        stfs_safe_boot_table_result_t bt2;
        memset(&lr, 0, sizeof(lr));
        lr.struct_size = (uint32_t)sizeof(lr);
        CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_ERR_LEDGER_SECONDARY_CORRUPT);
        memset(&bt2, 0, sizeof(bt2));
        bt2.struct_size = (uint32_t)sizeof(bt2);
        CHECK(g_sp.boot_table_parse(&ctx, &bt2) == STFS_ERR_CORRUPT);
    }
    td_free(&td);
}

/* ------------------------------------------------------------------ */
/* 内核读取三条非正常路径：缓冲不足、内容损坏、中途超时                 */
/* ------------------------------------------------------------------ */

static void test_kernel_read_paths(void)
{
    test_device_t td;
    stfs_safe_context_t ctx;
    stfs_safe_boot_entry_t ke;
    stfs_safe_io_result_t r;
    uint8_t kbuf[200 * 512];
    uint32_t big_bytes = 200u * 512u;
    uint32_t i;

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);

    memset(&ke, 0, sizeof(ke));
    ke.lba = TD_KERNEL_LBA;
    ke.size_bytes = TD_KERNEL_BYTES;
    ke.crc32c = stfs_sp_crc32c(td.image + TD_KERNEL_LBA * 512u, TD_KERNEL_BYTES);
    ke.role = STFS_BOOT_ROLE_KERNEL;

    /* 缓冲不足 → BUFFER_TOO_SMALL，不截断 */
    mk_io_result(&r);
    CHECK(g_sp.kernel_read(&ctx, &ke, kbuf, TD_KERNEL_BYTES - 1u, &r) ==
          STFS_ERR_BUFFER_TOO_SMALL);

    /* 内容损坏 → CORRUPT（靠 CRC32C 识别） */
    td.image[TD_KERNEL_LBA * 512u + 5u] ^= 0xFFu;
    mk_io_result(&r);
    CHECK(g_sp.kernel_read(&ctx, &ke, kbuf, sizeof(kbuf), &r) == STFS_ERR_CORRUPT);
    CHECK(r.sectors_done == 3u);
    td.image[TD_KERNEL_LBA * 512u + 5u] ^= 0xFFu;

    /* UNUSED 角色与超限大小 → 入参错误，不发生 I/O */
    ke.role = STFS_BOOT_ROLE_UNUSED;
    CHECK(g_sp.kernel_read(&ctx, &ke, kbuf, sizeof(kbuf), &r) == STFS_ERR_INVALID_ARG);
    ke.role = STFS_BOOT_ROLE_KERNEL;
    ke.size_bytes = (uint64_t)STFS_LAYOUT_KERNEL_MAX_BYTES + 1u;
    CHECK(g_sp.kernel_read(&ctx, &ke, kbuf, sizeof(kbuf), &r) == STFS_ERR_INVALID_ARG);

    /* 中途超时 → TIMEOUT + 部分扇区（先放一个 200 扇区的"大内核"） */
    for (i = 0; i < big_bytes; i++) {
        td.image[TD_KERNEL_LBA * 512u + i] = (uint8_t)(i * 3u + 11u);
    }
    ke.size_bytes = big_bytes;
    ke.crc32c = stfs_sp_crc32c(td.image + TD_KERNEL_LBA * 512u, big_bytes);
    memset(kbuf, 0, sizeof(kbuf));
    /* 第一块（128 扇区）成功，其后超时：基准按已发生的读调用数取 */
    td.read_fail_after = td.read_calls + 1u;
    mk_io_result(&r);
    CHECK(g_sp.kernel_read(&ctx, &ke, kbuf, sizeof(kbuf), &r) == STFS_ERR_TIMEOUT);
    CHECK(r.sectors_done == 128u);
    CHECK(r.timed_out == 1);

    td_free(&td);
}

/* ------------------------------------------------------------------ */
/* UEFI 包装后端：假 EFI_BLOCK_IO（512B 块 / 4Kn 块 / 只读 / 事后超时） */
/* ------------------------------------------------------------------ */

typedef struct fake_efi {
    stfs_efi_block_io_media_t media;
    stfs_efi_block_io_t       bio;
    uint8_t                  *image;
    uint64_t                  bytes;
    uint32_t                  read_calls;
    uint32_t                  write_calls;
    int                       timer_signaled;
    int                       timer_signal_on_arm;
    uint32_t                  timer_arms;
    stfs_sp_uefi_timer_fns_t  tfn;
} fake_efi_t;

static fake_efi_t *g_fake = NULL;

static stfs_efi_status_t fe_read(void *this_, uint32_t media_id, uint64_t lba,
                                 uint64_t size, void *buf)
{
    fake_efi_t *f = g_fake;
    (void)this_;
    (void)media_id;
    if (f == NULL || buf == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    if (lba > (UINT64_MAX / 4096u) ||
        lba * (uint64_t)f->media.block_size + size > f->bytes) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    memcpy(buf, f->image + lba * (uint64_t)f->media.block_size, (size_t)size);
    f->read_calls++;
    return STFS_EFI_SUCCESS;
}

static stfs_efi_status_t fe_write(void *this_, uint32_t media_id, uint64_t lba,
                                  uint64_t size, void *buf)
{
    fake_efi_t *f = g_fake;
    (void)this_;
    (void)media_id;
    if (f == NULL || buf == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    if (f->media.read_only) {
        return STFS_EFI_WRITE_PROTECTED;
    }
    if (lba > (UINT64_MAX / 4096u) ||
        lba * (uint64_t)f->media.block_size + size > f->bytes) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    memcpy(f->image + lba * (uint64_t)f->media.block_size, buf, (size_t)size);
    f->write_calls++;
    return STFS_EFI_SUCCESS;
}

static stfs_efi_status_t fe_create_event(uint32_t type, uint64_t notify_tpl,
                                        void *notify_fn, void *notify_ctx,
                                        stfs_efi_event_t *out_event)
{
    (void)type;
    (void)notify_tpl;
    (void)notify_fn;
    (void)notify_ctx;
    if (out_event == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    *out_event = (stfs_efi_event_t)(uintptr_t)0x5A5A5A5Au; /* 哑句柄，非空即可 */
    return STFS_EFI_SUCCESS;
}

static stfs_efi_status_t fe_set_timer(stfs_efi_event_t event, uint32_t type,
                                     uint64_t trigger_time)
{
    (void)event;
    (void)type;
    (void)trigger_time;
    if (g_fake != NULL) {
        g_fake->timer_arms++;
        g_fake->timer_signaled = g_fake->timer_signal_on_arm;
    }
    return STFS_EFI_SUCCESS;
}

static stfs_efi_status_t fe_check_event(stfs_efi_event_t event)
{
    (void)event;
    if (g_fake != NULL && g_fake->timer_signaled) {
        return STFS_EFI_SUCCESS; /* 已触发 = 超过 timeout_ms（事后检测） */
    }
    return STFS_EFI_NOT_READY;
}

static stfs_efi_status_t fe_close_event(stfs_efi_event_t event)
{
    (void)event;
    return STFS_EFI_SUCCESS;
}

static int fake_efi_init(fake_efi_t *f, uint64_t bytes, uint32_t block_size,
                         int read_only)
{
    uint64_t i;
    memset(f, 0, sizeof(*f));
    f->image = (uint8_t *)calloc(1, (size_t)bytes);
    if (f->image == NULL) {
        return 0;
    }
    f->bytes = bytes;
    f->media.media_id = 1u;
    f->media.block_size = block_size;
    f->media.io_align = 1u;
    f->media.last_block = (uint32_t)(bytes / block_size) - 1u;
    f->media.read_only = read_only ? 1u : 0u;
    f->bio.revision = 0x00020000u;
    f->bio.media = &f->media;
    f->bio.read_blocks = fe_read;
    f->bio.write_blocks = fe_write;
    f->tfn.struct_size = (uint32_t)sizeof(f->tfn);
    f->tfn.create_event = fe_create_event;
    f->tfn.set_timer = fe_set_timer;
    f->tfn.check_event = fe_check_event;
    f->tfn.close_event = fe_close_event;
    for (i = 0; i < bytes; i++) {
        f->image[i] = (uint8_t)(i * 31u + 7u);
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* UEFI media 布局：用**规范布局的金标准字节镜像**验证容量推导           */
/* ------------------------------------------------------------------ */
/*
 * 为什么不能用上面那个 `fake_efi_t` 测这件事：它的 media 是**本结构体**的实例，
 * 结构体错了它就跟着错——测试与缺陷同源，永远不会红。本包历史上正是如此：
 * `last_block` 曾是 `uint32_t`（偏移 20），断言 `== 20` 又从同一个结构体推出，
 * 再加上假 media 一起，把这个偏差"证明"成了正确（L2 真固件冒烟才发现）。
 *
 * 这里改为**手写规范布局的字节序列**（x64 / UEFI 2.x）：
 *   [0] MediaId(u32)；[4] RemovableMedia；[5] MediaPresent；[6] LogicalPartition；
 *   [7] ReadOnly；[8] WriteCaching；[9..11] 填充；[12] BlockSize(u32)；
 *   [16] IoAlign(u32)；[20..23] 填充；**[24] LastBlock(EFI_LBA=u64)**
 * 取值：128 MiB / 512 B ⇒ LastBlock = 262143 ⇒ 容量必须是 262144 扇区。
 * 字节镜像与本结构体的成员序**无关**，所以它能证伪结构体。
 */

static stfs_efi_status_t fe_read_stub(void *this_, uint32_t media_id, uint64_t lba,
                                      uint64_t buffer_size, void *buffer)
{
    (void)this_;
    (void)media_id;
    (void)lba;
    (void)buffer_size;
    (void)buffer;
    return STFS_EFI_SUCCESS;
}

static void test_uefi_media_spec_layout(void)
{
    static const uint8_t k_spec_media[32] = {
        0x0Bu, 0x00u, 0x00u, 0x00u,   /* MediaId = 11 */
        0x00u, 0x01u, 0x00u, 0x00u,   /* Removable / Present=1 / LogicalPart / ReadOnly */
        0x00u, 0x00u, 0x00u, 0x00u,   /* WriteCaching + 3 字节填充 */
        0x00u, 0x02u, 0x00u, 0x00u,   /* BlockSize = 512 */
        0x01u, 0x00u, 0x00u, 0x00u,   /* IoAlign = 1 */
        0x00u, 0x00u, 0x00u, 0x00u,   /* 4 字节填充 */
        0xFFu, 0xFFu, 0x03u, 0x00u,   /* LastBlock 低 32 位 = 262143 */
        0x00u, 0x00u, 0x00u, 0x00u    /* LastBlock 高 32 位 = 0 */
    };
    stfs_efi_block_io_t bio;
    stfs_sp_uefi_ctx_t uc;
    stfs_sp_device_t dev;
    stfs_handle_t h;

    memset(&bio, 0, sizeof(bio));
    bio.revision = 0x00020000u;
    bio.media = (stfs_efi_block_io_media_t *)(void *)k_spec_media; /* 按规范布局解释 */
    bio.read_blocks = fe_read_stub;
    bio.write_blocks = fe_read_stub;

    CHECK(stfs_sp_uefi_attach(&bio, NULL, &uc, &dev, &h) == STFS_OK);
    CHECK(uc.media_id == 11u);                 /* 前缀偏移无误 */
    CHECK(uc.sectors_per_block == 1u);
    /* 关键一条：旧定义（u32@20）在这里读到 0 ⇒ 容量 1 ⇒ 本条变红 */
    CHECK(uc.capacity_sectors == 262144u);
    CHECK(sizeof(stfs_efi_block_io_media_t) >= 32u);

    /* EFI 状态码必须是**规范值**（B0 流真固件验收发现的第二个"字面量不取自规范"缺陷：
     * `TIMEOUT` 曾写 15、`MEDIA_CHANGED` 曾写 11 ⇒ 真超时(18)永不命中，且与
     * `ACCESS_DENIED(15)` / `VOLUME_FULL(11)` 撞号会被误判）。编译期已在
     * `safepath_platform_uefi.c` 用规范字面量锁定，这里再做一次运行期可读的核对。 */
    CHECK((uint64_t)STFS_EFI_TIMEOUT == 0x8000000000000012ULL);        /* 18 */
    CHECK((uint64_t)STFS_EFI_MEDIA_CHANGED == 0x800000000000000DULL);  /* 13 */
    CHECK((uint64_t)STFS_EFI_ACCESS_DENIED == 0x800000000000000FULL);  /* 15 */
    CHECK((uint64_t)STFS_EFI_VOLUME_FULL == 0x800000000000000BULL);    /* 11 */
}

static void test_uefi_backend(void)
{
    fake_efi_t fake;
    stfs_sp_uefi_ctx_t uc;
    stfs_sp_device_t dev;
    stfs_handle_t h;
    stfs_safe_context_t ctx;
    stfs_safe_sector_options_t o;
    stfs_safe_io_result_t r;
    uint8_t buf[4096];

    g_fake = &fake;

    /* --- 512B 块 + 定时服务 --- */
    CHECK(fake_efi_init(&fake, 1u << 20, 512u, 0));
    CHECK(stfs_sp_uefi_attach(&fake.bio, &fake.tfn, &uc, &dev, &h) == STFS_OK);
    CHECK(uc.sectors_per_block == 1u && uc.have_timer == 1u);
    CHECK(uc.capacity_sectors == (1u << 20) / 512u);
    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    ctx.cluster_size = 4096u;
    ctx.device = h;
    ctx.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    ctx.max_depth = STFS_SAFEPATH_MAX_DEPTH;

    mk_io_opts(&o, 1u, 2u, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_read(&ctx, &o, &r) == STFS_OK);
    CHECK(memcmp(buf, fake.image + 512u, 1024u) == 0);
    CHECK(r.timed_out == 0);

    /* 事后超时：定时事件在 arm 时即已触发（固件同步 BlockIo 的边界） */
    fake.timer_signal_on_arm = 1;
    mk_io_opts(&o, 1u, 1u, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_read(&ctx, &o, &r) == STFS_ERR_TIMEOUT);
    CHECK(r.timed_out == 1 && r.sectors_done == 1u);
    CHECK(fake.timer_arms >= 1u);
    fake.timer_signal_on_arm = 0;

    /* 畸形卷（容不下固定偏移事件区）：确定性入参错误，不掩盖成 CORRUPT */
    {
        stfs_safe_event_append_result_t er;
        CHECK(append_high_pri(&ctx, 1u, &er) == STFS_ERR_INVALID_ARG);
    }
    CHECK(stfs_sp_uefi_detach(h) == STFS_OK);
    free(fake.image);

    /* --- 4Kn 块：跨块读可任意扇区，写要求块对齐 --- */
    CHECK(fake_efi_init(&fake, 1u << 20, 4096u, 0));
    CHECK(stfs_sp_uefi_attach(&fake.bio, NULL, &uc, &dev, &h) == STFS_OK);
    CHECK(uc.sectors_per_block == 8u && uc.have_timer == 0u);
    ctx.device = h;

    memset(buf, 0, sizeof(buf));
    mk_io_opts(&o, 1u, 1u, buf); /* 未对齐起点：走单块中转 */
    mk_io_result(&r);
    CHECK(g_sp.sector_read(&ctx, &o, &r) == STFS_OK);
    CHECK(memcmp(buf, fake.image + 512u, 512u) == 0);

    memset(buf, 0xCD, 512u);
    mk_io_opts(&o, 1u, 1u, buf); /* 未对齐写：确定性入参错误，原样透传 */
    mk_io_result(&r);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_ERR_INVALID_ARG);
    CHECK(fake.write_calls == 0u);

    memset(buf, 0xAB, 4096u);
    mk_io_opts(&o, 8u, 8u, buf); /* 块对齐写：直达 */
    mk_io_result(&r);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_OK);
    CHECK(memcmp(fake.image + 8u * 512u, buf, 4096u) == 0);
    CHECK(fake.write_calls >= 1u);
    CHECK(stfs_sp_uefi_detach(h) == STFS_OK);
    free(fake.image);

    /* --- 只读介质：写路径映射为 DEVICE_WRITE_PROTECTED --- */
    CHECK(fake_efi_init(&fake, 1u << 20, 512u, 1));
    CHECK(stfs_sp_uefi_attach(&fake.bio, NULL, &uc, &dev, &h) == STFS_OK);
    ctx.device = h;
    mk_io_opts(&o, 8u, 1u, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_ERR_DEVICE_WRITE_PROTECTED);
    CHECK(r.quick_retry_done == 1 && r.quick_retry_succeeded == 0);
    CHECK(fake.write_calls == 0u); /* 只读在包装层已挡，固件未被请求 */
    CHECK(stfs_sp_uefi_detach(h) == STFS_OK);
    free(fake.image);

    /* --- 非 512 倍数的块大小：明确不支持 --- */
    CHECK(fake_efi_init(&fake, 1u << 20, 512u, 0));
    fake.media.block_size = 100u;
    CHECK(stfs_sp_uefi_attach(&fake.bio, NULL, &uc, &dev, &h) == STFS_ERR_NOT_SUPPORTED);
    free(fake.image);

    g_fake = NULL;
}

/* ------------------------------------------------------------------ */
/* 用户态平台包装：真实临时文件端到端                                   */
/* ------------------------------------------------------------------ */

static void test_user_platform_file(void)
{
    test_device_t td;
    char path_utf8[4096];
    FILE *fp;
    stfs_sp_user_ctx_t uc;
    stfs_sp_device_t dev;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    stfs_safe_context_t ctx;
    stfs_safe_ledger_result_t lr;
    stfs_safe_sector_options_t o;
    stfs_safe_io_result_t r;
    stfs_safe_boot_entry_t ke;
    stfs_status_t rc_open;
    uint8_t buf[512];
    uint8_t kbuf[TD_KERNEL_BYTES];
#ifdef _WIN32
    wchar_t wtmp[MAX_PATH];
    wchar_t wpath[MAX_PATH];
#endif

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);

    /*
     * 路径编码纪律：OS 侧用各自的本地 API，传给 stfs_sp_user_open 的一律是 UTF-8。
     * 绝不能用 GetTempPathA 的 ANSI 结果直接当 UTF-8 传（会损坏含非 ASCII 字符
     * 的路径——本测试的临时目录就在中文路径下）。
     */
#ifdef _WIN32
    CHECK(GetTempPathW(MAX_PATH, wtmp) != 0);
    /* ★2026-12-16（task-189 记账项）：文件名**必须带进程号**。
     *   原名固定 `stfs_sp_test_vol.img` ⇒ 两个 20 的测试二进制同时跑（多 worktree / 并发门禁）
     *   会写同一个文件：一个在写、另一个在 truncate/remove ⇒ 读回校验随机失败，实测连跑
     *   418/0、417/1、416/2。随机红会训练人忽略门禁 ⇒ 这是**判据自身的竞态**，必须修。 */
    CHECK(_snwprintf(wpath, MAX_PATH, L"%sstfs_sp_test_vol_%lu.img", wtmp,
                     (unsigned long)GetCurrentProcessId()) > 0);
    CHECK(WideCharToMultiByte(CP_UTF8, 0, wpath, -1, path_utf8,
                              (int)sizeof(path_utf8), NULL, NULL) > 0);
    fp = _wfopen(wpath, L"wb");
#else
    {
        const char *tmp = getenv("TMPDIR");
        if (tmp == NULL || tmp[0] == '\0') {
            tmp = "/tmp";
        }
        /* 同上：文件名带 pid，避免并发跑同一份临时文件（POSIX 侧同理） */
        (void)snprintf(path_utf8, sizeof(path_utf8), "%s/stfs_sp_test_vol_%ld.img", tmp,
                       (long)getpid());
    }
    fp = fopen(path_utf8, "wb");
#endif
    CHECK(fp != NULL);
    if (fp != NULL) {
        CHECK(fwrite(td.image, 1, (size_t)(td.sectors * 512u), fp) ==
              (size_t)(td.sectors * 512u));
        fclose(fp);
    }

    /*
     * 负对照（B9 隐患①）：**不存在的设备名/路径** ⇒ 必须失败且**出参清零**。
     * 修复前本函数只 return、不写 handle_out：调用方忽略返回值时，会把栈上未初始化的
     * 垃圾当设备句柄交给上层；上层的容量探询会直接解引用它 ⇒ 进程崩溃。
     * 断言点就是"垃圾值必须被抹掉"，而不是"返回了错误码"。
     */
    {
        stfs_sp_user_ctx_t nuc;
        stfs_sp_device_t ndev;
        stfs_handle_t nh = (stfs_handle_t)0xABCDEFu; /* 故意先投毒 */

        memset(&nuc, 0xAB, sizeof(nuc));
        memset(&ndev, 0xAB, sizeof(ndev));
        CHECK(stfs_sp_user_open("", &nuc, &ndev, &nh) != STFS_OK);
        CHECK(nh == STFS_HANDLE_INVALID);
        CHECK(ndev.struct_size == 0u);
        CHECK(ndev.read_sectors == NULL);
        CHECK(ndev.capacity_sectors == NULL);
    }

    rc_open = stfs_sp_user_open(path_utf8, &uc, &dev, &h);
    CHECK(rc_open == STFS_OK);
    if (rc_open != STFS_OK) {
#ifdef _WIN32
        _wremove(wpath);
#else
        remove(path_utf8);
#endif
        td_free(&td); /* 打开失败即收尾，绝不使用未初始化句柄 */
        return;
    }
    CHECK(uc.read_only == 0u);
    CHECK(uc.capacity_sectors == td.sectors);

    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    ctx.cluster_size = 4096u;
    ctx.device = h;
    ctx.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    ctx.max_depth = STFS_SAFEPATH_MAX_DEPTH;

    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_OK);
    CHECK(lr.from_secondary == 0 && lr.txn_id == 0x1111ull);

    memset(&ke, 0, sizeof(ke));
    ke.lba = TD_KERNEL_LBA;
    ke.size_bytes = TD_KERNEL_BYTES;
    ke.crc32c = stfs_sp_crc32c(td.image + TD_KERNEL_LBA * 512u, TD_KERNEL_BYTES);
    ke.role = STFS_BOOT_ROLE_KERNEL;
    mk_io_result(&r);
    CHECK(g_sp.kernel_read(&ctx, &ke, kbuf, sizeof(kbuf), &r) == STFS_OK);

    /* 真实文件写入 → 读回校验 */
    memset(buf, 0x5A, sizeof(buf));
    mk_io_opts(&o, TD_SCRATCH_LBA, 1u, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_OK);
    memset(buf, 0, sizeof(buf));
    mk_io_result(&r);
    CHECK(g_sp.sector_read(&ctx, &o, &r) == STFS_OK);
    CHECK(buf[0] == 0x5A && buf[511] == 0x5A);

    /* 越界写：容量来自文件大小 */
    mk_io_opts(&o, td.sectors, 1u, buf);
    mk_io_result(&r);
    CHECK(g_sp.sector_write(&ctx, &o, &r) == STFS_ERR_INVALID_ARG);

    CHECK(stfs_sp_user_close(h) == STFS_OK);
#ifdef _WIN32
    CHECK(_wremove(wpath) == 0);
#else
    CHECK(remove(path_utf8) == 0);
#endif
    td_free(&td);
}

/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* 卷定位（加性扩展 S2）：按分区起始偏移打开 + 按设备自述块大小对齐       */
/*                                                                    */
/* 这一节的全部意义：`D0` 把卷建在**分区**里，而本包原来只能从偏移 0 打开。 */
/* 判据三条：① 偏移/块大小的对齐判定**有牙**（不对齐必红、绝不取整）；     */
/* ② 偏移打开与偏移 0 打开得到**同一份事实**；③ 不对齐时**零读**。         */
/* ------------------------------------------------------------------ */

static void mk_placement(stfs_sp_placement_t *p, uint32_t block, uint64_t offset,
                         uint32_t cluster)
{
    memset(p, 0, sizeof(*p));
    p->struct_size = (uint32_t)sizeof(*p);
    p->device_block_size = block;
    p->start_byte_offset = offset;
    p->cluster_size = cluster;
}

static void test_ac20_offset_placement(void)
{
    test_device_t td;
    stfs_sp_placement_t pl;
    stfs_sp_offset_ctx_t oc;
    stfs_sp_device_t odev;
    stfs_handle_t oh = 0;
    stfs_safe_context_t ctx0, ctx1;
    stfs_safe_ledger_result_t lr0, lr1;
    stfs_safe_boot_table_result_t bt0, bt1;
    stfs_safe_io_result_t io;
    STFS_ALIGN8 uint8_t kbuf[4096];
    const uint64_t start_lba = 4096u;               /* 2 MiB：对 512/2048/4096/16384 全对齐 */
    const uint64_t start_bytes = start_lba * 512u;
    const uint64_t sectors = TD_VOLUME_SECTORS + start_lba + 2048u;
    uint64_t cap = 0;
    uint32_t done = 0, timed_out = 0;

    /* —— ① 对齐判定：设备块大小与簇大小**两条同时**成立才放行 —— */
    mk_placement(&pl, 512u, start_bytes, 4096u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_OK);
    mk_placement(&pl, 2048u, start_bytes, 4096u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_OK);
    mk_placement(&pl, 4096u, start_bytes, 4096u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_OK);
    mk_placement(&pl, 512u, start_bytes, 16384u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_OK);
    mk_placement(&pl, 512u, start_bytes, 4096u);
    CHECK(stfs_sp_placement_start_lba(&pl) == start_lba);
    mk_placement(&pl, 512u, 0u, 4096u);             /* 偏移 0：既有行为 */
    CHECK(stfs_sp_placement_check(&pl) == STFS_OK);
    CHECK(stfs_sp_placement_start_lba(&pl) == 0u);

    /* 负例：不对齐 ⇒ 明确报错（**绝不自动取整**） */
    mk_placement(&pl, 512u, start_bytes + 1u, 4096u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_ERR_INVALID_ARG);
    mk_placement(&pl, 4096u, start_bytes + 1u, 4096u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_ERR_INVALID_ARG);
    /* 设备块对齐、**簇不对齐**：若实现偷偷向下取整就会"成功"，故这条必须红 */
    mk_placement(&pl, 512u, start_bytes + 512u, 4096u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_ERR_INVALID_ARG);
    /* 簇对齐、设备块不对齐（8 KiB 块设备 + 4 KiB 偏移） */
    mk_placement(&pl, 8192u, start_bytes, 4096u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_OK);
    mk_placement(&pl, 8192u, start_bytes + 4096u, 4096u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_ERR_INVALID_ARG);
    /* 块大小/簇大小本身不合法 */
    mk_placement(&pl, 0u, start_bytes, 4096u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_ERR_INVALID_ARG);
    mk_placement(&pl, 768u, start_bytes, 4096u);    /* 非 512 整数倍 */
    CHECK(stfs_sp_placement_check(&pl) == STFS_ERR_INVALID_ARG);
    mk_placement(&pl, 512u, start_bytes, 0u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_ERR_INVALID_ARG);
    mk_placement(&pl, 512u, start_bytes, 100u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_ERR_INVALID_ARG);
    mk_placement(&pl, 512u, start_bytes, 4096u);
    pl.reserved0 = 1u;
    CHECK(stfs_sp_placement_check(&pl) == STFS_ERR_INVALID_ARG);
    mk_placement(&pl, 512u, start_bytes, 4096u);
    pl.struct_size = (uint32_t)sizeof(pl) - 1u;
    CHECK(stfs_sp_placement_check(&pl) == STFS_ERR_STRUCT_SIZE_INVALID);
    CHECK(stfs_sp_placement_check(NULL) == STFS_ERR_INVALID_ARG);

    /* —— ② 卷躺在偏移里：按偏移打开读到**卷体**，偏移 0 处无卷 —— */
    CHECK(td_init(&td, sectors) == STFS_OK);
    td_build_volume_at(&td, start_lba);
    td_mk_ctx(&td, &ctx0);
    memset(&lr0, 0, sizeof(lr0));
    lr0.struct_size = (uint32_t)sizeof(lr0);
    CHECK(g_sp.ledger_parse(&ctx0, &lr0) != STFS_OK);   /* 整镜像偏移 0 不是卷 */

    mk_placement(&pl, 512u, start_bytes, 4096u);
    CHECK(stfs_sp_offset_attach(&td.dev, &pl, &oc, &odev, &oh) == STFS_OK);
    CHECK(oc.start_lba == start_lba);
    CHECK(oc.device_block_size == 512u);
    CHECK(oc.capacity_sectors == sectors - start_lba);
    CHECK(odev.struct_size == (uint32_t)sizeof(stfs_sp_device_t));
    CHECK(odev.capacity_sectors(&odev, &cap) == STFS_OK && cap == sectors - start_lba);

    ctx1 = ctx0;
    ctx1.device = oh;
    memset(&lr1, 0, sizeof(lr1));
    lr1.struct_size = (uint32_t)sizeof(lr1);
    CHECK(g_sp.ledger_parse(&ctx1, &lr1) == STFS_OK);
    CHECK(lr1.version == STFS_DISK_FORMAT_VERSION && lr1.cluster_size == 4096u);
    CHECK(lr1.txn_id == 0x1111ull && lr1.from_secondary == 0u);
    CHECK(lr1.checkpoint_cluster == 100u && lr1.root_log_cluster == 200u);
    CHECK(lr1.boot_entry_count == 1u);
    CHECK(lr1.boot_table_lba == STFS_LAYOUT_BOOT_TABLE_LBA);
    CHECK(lr1.secondary_lba == TD_SECONDARY_LBA);

    /* 引导表 + 内核：证明读到的是**卷体**（不是一片零） */
    memset(&bt1, 0, sizeof(bt1));
    bt1.struct_size = (uint32_t)sizeof(bt1);
    CHECK(g_sp.boot_table_parse(&ctx1, &bt1) == STFS_OK);
    CHECK(bt1.entry_count == 1u && bt1.entries[0].lba == TD_KERNEL_LBA);
    CHECK(bt1.entries[0].size_bytes == TD_KERNEL_BYTES);
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    CHECK(g_sp.kernel_read(&ctx1, &bt1.entries[0], kbuf, sizeof(kbuf), &io) == STFS_OK);
    CHECK(stfs_sp_crc32c(kbuf, (size_t)bt1.entries[0].size_bytes) == bt1.entries[0].crc32c);

    /* —— ③ 卷内越界：不发到底层（否则会读到相邻分区/分区表）—— */
    {
        uint32_t before = td.read_calls;
        CHECK(odev.read_sectors(&odev, cap, 1u, kbuf, 100u, &done, &timed_out)
              == STFS_ERR_INVALID_ARG);
        CHECK(td.read_calls == before);
    }

    /* —— ④ 负对照（必须能红）：不对齐 ⇒ 报错且**零读**（不得读到任何卷数据）—— */
    td.read_calls = 0;
    td.write_calls = 0;
    mk_placement(&pl, 512u, start_bytes + 1u, 4096u);
    CHECK(stfs_sp_offset_attach(&td.dev, &pl, &oc, &odev, &oh) == STFS_ERR_INVALID_ARG);
    mk_placement(&pl, 512u, start_bytes + 512u, 4096u);  /* 块对齐、簇不对齐 */
    CHECK(stfs_sp_offset_attach(&td.dev, &pl, &oc, &odev, &oh) == STFS_ERR_INVALID_ARG);
    CHECK(td.read_calls == 0u && td.write_calls == 0u);

    /* —— ⑤ "取整就会静默读错位置"的机器判据 ——
     * 把簇大小放宽到 512，于是 +512 的偏移**合法**；它指向错误位置，
     * 读总账必须**失败**。（若实现偷偷取整回卷起点，这条会变成 OK ⇒ 判据有牙。） */
    mk_placement(&pl, 512u, start_bytes + 512u, 512u);
    CHECK(stfs_sp_placement_check(&pl) == STFS_OK);
    CHECK(stfs_sp_offset_attach(&td.dev, &pl, &oc, &odev, &oh) == STFS_OK);
    ctx1.device = oh;
    memset(&lr1, 0, sizeof(lr1));
    lr1.struct_size = (uint32_t)sizeof(lr1);
    CHECK(g_sp.ledger_parse(&ctx1, &lr1) != STFS_OK);
    CHECK(stfs_sp_offset_detach(oh) == STFS_OK);
    CHECK(stfs_sp_offset_detach(0) == STFS_ERR_INVALID_ARG);

    /* 偏移落在设备之外 ⇒ 报错（不是"读到零"） */
    mk_placement(&pl, 512u, sectors * 512u, 4096u);
    CHECK(stfs_sp_offset_attach(&td.dev, &pl, &oc, &odev, &oh) == STFS_ERR_INVALID_ARG);
    td_free(&td);

    /* —— ⑥ 偏移 0 + 块大小 512：与"直接打开"逐字段一致（既有行为不变）—— */
    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);                        /* 卷在偏移 0 */
    td_mk_ctx(&td, &ctx0);
    memset(&lr0, 0, sizeof(lr0));
    lr0.struct_size = (uint32_t)sizeof(lr0);
    CHECK(g_sp.ledger_parse(&ctx0, &lr0) == STFS_OK);
    memset(&bt0, 0, sizeof(bt0));
    bt0.struct_size = (uint32_t)sizeof(bt0);
    CHECK(g_sp.boot_table_parse(&ctx0, &bt0) == STFS_OK);

    mk_placement(&pl, 512u, 0u, 4096u);
    CHECK(stfs_sp_offset_attach(&td.dev, &pl, &oc, &odev, &oh) == STFS_OK);
    CHECK(oc.start_lba == 0u && oc.capacity_sectors == TD_VOLUME_SECTORS);
    ctx1 = ctx0;
    ctx1.device = oh;
    memset(&lr1, 0, sizeof(lr1));
    lr1.struct_size = (uint32_t)sizeof(lr1);
    CHECK(g_sp.ledger_parse(&ctx1, &lr1) == STFS_OK);
    CHECK(lr1.txn_id == lr0.txn_id && lr1.cluster_size == lr0.cluster_size);
    CHECK(lr1.boot_table_lba == lr0.boot_table_lba && lr1.secondary_lba == lr0.secondary_lba);
    CHECK(lr1.root_log_cluster == lr0.root_log_cluster);
    CHECK(lr1.from_secondary == lr0.from_secondary);
    memset(&bt1, 0, sizeof(bt1));
    bt1.struct_size = (uint32_t)sizeof(bt1);
    CHECK(g_sp.boot_table_parse(&ctx1, &bt1) == STFS_OK);
    CHECK(bt1.entry_count == bt0.entry_count && bt1.entries[0].lba == bt0.entries[0].lba);
    CHECK(bt1.entries[0].crc32c == bt0.entries[0].crc32c);

    /* 卸载包装后底层设备仍可用（底层所有权不在本层） */
    {
        uint32_t before = td.read_calls;
        CHECK(g_sp.ledger_parse(&ctx0, &lr0) == STFS_OK);
        CHECK(td.read_calls > before);
    }
    td_free(&td);
}

/*
 * task-200：卷头 v3（卷首 512 B）—— 7 格判定 / 写读回环 / 有牙 / 主副比较。
 * 用例体在 `test/test_volhead.c`（独立 TU：卷头是本卡新增的交付面，单独一个文件便于人
 * 直接读它就知道「7 格读数是怎么来的」）。这里同样只回填统计口径，不改既有用例。
 */
static void test_volhead_v3(void)
{
    extern int stfs_test_volhead_run(int *out_checks);
    int checks = 0;
    int fails = stfs_test_volhead_run(&checks);

    g_pass += checks;
    g_fail += fails;
}

/*
 * S5：CRC32C 硬件路径的**等价性**与**加速比**。
 *
 * 用例体与计数在 `test/test_crc32c_hw.c`（独立 TU，S5 改动只落到那一个文件里，
 * 便于人单独读它就能核出"数字是怎么来的"）。这里只把它接进本包既有的
 * `run_test()` 统计口径：检查数/失败数回填 `g_pass`/`g_fail`，
 * 于是退出码与既有用例共用同一条出口，且**不改动任何既有用例**。
 */
static void test_s5_crc32c_hw(void)
{
    extern int stfs_test_crc32c_hw_run(int *out_checks);
    int checks = 0;
    int fails = stfs_test_crc32c_hw_run(&checks);

    g_pass += checks;
    g_fail += fails;
}

/*
 * B9 隐患④：设备绑定闸门（魔数 + 自述布局）—— **垃圾句柄 ⇒ 如实拒绝、不崩**。
 *
 * 为什么必须有这条用例：`ctx.device` 只是一个地址值。修复前本层只能判"指针为 0"
 * 与"read/write 为 NULL"两类；"一块**已初始化过但其实不是描述符**的内存"
 * （未初始化栈、复用堆块、memset 过的半成品）会被当成真设备，随后 `read_sectors()`
 * 直接跳到非法地址（崩，且看不出原因）。本用例把这几类**真的构造出来**，逐类断言：
 *   ① 合法描述符 ⇒ 过闸；② 魔数被抹/被改 ⇒ 拒；③ `reserved2` 非 0 ⇒ 拒；
 *   ④ 旧尺寸自述（56 B）⇒ **准确的错**（STRUCT_SIZE_INVALID，且不越界读 magic）；
 *   ⑤ 0xAB 毒化的句柄过 20 层真实入口 ⇒ INVALID_ARG 且**零设备 I/O**；
 *   ⑥ 同一 ctx 换回真句柄 ⇒ 立刻正常（证明 ⑤ 的拒绝来自句柄本身，不是环境）。
 */
static void test_b9_device_bind_gate(void)
{
    test_device_t td;
    stfs_sp_device_t dev;
    stfs_safe_context_t ctx;
    stfs_safe_ledger_result_t lr;
    uint32_t reads_before, writes_before;

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);

    /* ① 合法描述符（平台产出的样子：自述布局 + 魔数）⇒ 过闸 */
    CHECK(stfs_sp_device_validate(&td.dev) == STFS_OK);

    /* ② 魔数不符 ⇒ 拒（"这块内存不是本层描述符"） */
    dev = td.dev;
    dev.magic = 0u;
    CHECK(stfs_sp_device_validate(&dev) == STFS_ERR_INVALID_ARG);
    dev.magic = td.dev.magic ^ 0x1u;
    CHECK(stfs_sp_device_validate(&dev) == STFS_ERR_INVALID_ARG);

    /* ③ reserved2 非 0 ⇒ 拒（保留位必须为 0，不许顺手塞私货） */
    dev = td.dev;
    dev.reserved2 = 1u;
    CHECK(stfs_sp_device_validate(&dev) == STFS_ERR_INVALID_ARG);

    /* ④ 旧尺寸自述（56 B = 当前布局 - 8）⇒ 准确的错，且**不越界读** magic */
    dev = td.dev;
    dev.struct_size = (uint32_t)sizeof(stfs_sp_device_t) - 8u;
    CHECK(stfs_sp_device_validate(&dev) == STFS_ERR_STRUCT_SIZE_INVALID);

    /* ④b 未声明尺寸的半成品 / NULL：仍然是 INVALID_ARG（既有语义，一字未改） */
    memset(&dev, 0, sizeof(dev));
    CHECK(stfs_sp_device_validate(&dev) == STFS_ERR_INVALID_ARG);
    CHECK(stfs_sp_device_validate(NULL) == STFS_ERR_INVALID_ARG);
    /* ④c 未过闸的描述符**不得**被当作"有 discard 能力"（否则回调会跳非法地址） */
    CHECK(stfs_sp_device_can_discard(&dev) == 0);

    /* ⑤ 垃圾句柄过 20 层真实入口：如实拒绝 + 零设备 I/O */
    reads_before = td.read_calls;
    writes_before = td.write_calls;
    {
        stfs_sp_device_t poison;
        memset(&poison, 0xAB, sizeof(poison));   /* 未初始化栈 / 复用堆块的典型样子 */
        CHECK(stfs_sp_device_validate(&poison) == STFS_ERR_INVALID_ARG);
        td_mk_ctx(&td, &ctx);
        ctx.device = (stfs_handle_t)(uintptr_t)&poison;
        memset(&lr, 0, sizeof(lr));
        lr.struct_size = (uint32_t)sizeof(lr);
        CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_ERR_INVALID_ARG);
        CHECK(td.read_calls == reads_before);    /* 一次 I/O 都没发 */
        CHECK(td.write_calls == writes_before);
    }
    /* ⑤b 句柄为 0：既有闸门保持 */
    td_mk_ctx(&td, &ctx);
    ctx.device = STFS_HANDLE_INVALID;
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_ERR_INVALID_ARG);
    CHECK(td.read_calls == reads_before);

    /* ⑥ 对照：同一 ctx 换回真句柄 ⇒ 立刻正常 */
    td_mk_ctx(&td, &ctx);
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_OK);
    CHECK(td.read_calls > reads_before);

    td_free(&td);
}

/* ==========================================================================
 * B7 负向字节 fixture：**旧宽度总账的字节**必须判腐败，不得「认识」
 *
 * 裁定（人类，2026-10-25）：「旧格式不存在」⇒ 读到旧格式字节就是读到坏数据，
 * 唯一正确结论是 `STFS_ERR_CORRUPT`（及其双副本降级族码），**不是**
 * `STFS_ERR_NOT_SUPPORTED`（后者等于承认「存在一个我们认识的旧格式」，会把
 * 兼容层分支引回来）。本用例就是这条裁定的**字节级负对照**。
 *
 * 做法：直接改盘上镜像的宽度自述字段（88 B 旧值）而不修 CRC——旧 88 B 记录落在
 * 新 CRC 覆盖面 [0,100) 上的**真实形态**就是「多出来的 12 字节」参与校验 ⇒ 必然不符。
 *
 * 三条断言：
 *   ① 只坏主账 ⇒ 降级到副账（既有语义不变：旧字节不是「整条读路径一概拒绝」）；
 *   ② 主副都旧宽度 ⇒ 终局 `STFS_ERR_LEDGER_SECONDARY_CORRUPT`（腐败族码），且**不是**
 *      `NOT_SUPPORTED`、**不是** `STFS_OK`；
 *   ③ 正对照：只坏 `txn_id`（非自述字段）⇒ 仍是「主坏降副账」的既有降级语义。
 * ========================================================================== */
/* ==========================================================================
 * task-189 P1（二次裁定）：**前向兼容契约的字节级挡板** ——
 * 「宽度更大 / 版本更高 / 次版本更高」**不许**被判死；只有「写侧垃圾」才拒。
 *
 * 为什么必须有这条用例：第一版把 `struct_size`/`version`/`format_minor` 的等值检查
 * 搬进了 `stfs_sp_ledger_from_sector`，20 自己的用例全绿，**40 立刻红三条**——
 *   · `40/test_main.c:923`  包 20 的 L4 不按宽度分叉（宽度改 88、CRC 重算 ⇒ 必须 OK）
 *   · `40/test_main.c:942`  整卷装载的定性（要 `LEDGER_PRIMARY_CORRUPT`，不是被 20 吞成别的）
 *   · `40/test_main.c:17643` DEGRADE-3：版本更高的卷必须**照样挂上**（只读 + 原因=版本不认识）
 * 教训：20 的判据是**其他包脚下**的地基，改它必须先在 40 的用例集上过一遍。
 *
 * 本用例钉死的口径（改回任何一条都会立刻红）：
 *   ① 前向：宽度更大 / 宽度更小 / 版本更高 / 次版本更高（主副同坏、CRC 自洽）⇒ **OK**
 *      （宽度不是版本号：单一格式下「这条记录不是本版」已由魔数+CRC 判定完毕）
 *   ② 如实记录：版本更高时 `out->version` 必须**逐字回填**盘上值（40 据此判 `degrade_reason`）
 *   ③ 唯一拒绝：`reserved0 != 0`（布局要求恒 0 且在 CRC 覆盖内 ⇒ 写侧垃圾）
 *      只坏主副本 ⇒ 降级（`OK` + `from_secondary=1`）；主副同坏 ⇒ `LEDGER_SECONDARY_CORRUPT`
 * ========================================================================== */
static void put_bad_ledger_field(test_device_t *td, uint64_t lba, int which)
{
    stfs_disk_ledger_t led;

    if (which == 0) { return; }   /* 正对照：一个字段都不改 */
    memcpy(&led, td->image + lba * 512u, sizeof(led));
    switch (which) {
    case 1: led.struct_size = (uint32_t)sizeof(led) + 8u; break;   /* 更宽的**将来**格式 */
    case 2: led.struct_size = (uint32_t)sizeof(led) - 16u; break;  /* 更窄（40 的 B7 用 88） */
    case 3: led.version = (uint32_t)STFS_DISK_FORMAT_VERSION + 1u; break;
    case 4: led.format_minor = (uint32_t)STFS_DISK_FORMAT_MINOR_REVERSE_PTR + 1u; break;
    default: led.reserved0 = 7u; break;                            /* 写侧垃圾 */
    }
    /* 重算 CRC：本用例要盯的是「CRC 自洽、只有这一格不是本版写下的值」 */
    led.crc32c = stfs_sp_crc32c((const uint8_t *)&led, offsetof(stfs_disk_ledger_t, crc32c));
    memcpy(td->image + lba * 512u, &led, sizeof(led));
}

static stfs_status_t ledger_parse_with_bad_field(test_device_t *td, stfs_safe_ledger_result_t *lr,
                                                 int which, int both)
{
    stfs_safe_context_t ctx;

    td_build_volume(td);   /* 每次从干净卷重来 */
    put_bad_ledger_field(td, (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA, which);
    if (both != 0) { put_bad_ledger_field(td, (uint64_t)TD_SECONDARY_LBA, which); }
    td_mk_ctx(td, &ctx);
    memset(lr, 0, sizeof(*lr));
    lr->struct_size = (uint32_t)sizeof(*lr);
    return g_sp.ledger_parse(&ctx, lr);
}

static void test_ledger_forward_compat_contract(void)
{
    test_device_t td;
    stfs_safe_ledger_result_t lr;

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);

    /* 0) 正对照 */
    CHECK(ledger_parse_with_bad_field(&td, &lr, 0, 0) == STFS_OK);
    CHECK(lr.from_secondary == 0u);

    /* ① 宽度**更大**（将来的格式，CRC 自洽）⇒ 不判死、不降级 */
    CHECK(ledger_parse_with_bad_field(&td, &lr, 1, 1) == STFS_OK);
    CHECK(lr.from_secondary == 0u);

    /* ① 宽度**更小**（40 的 B7 同款：88，CRC 重算）⇒ 20 的 L4 也必须 OK（不按宽度分叉） */
    CHECK(ledger_parse_with_bad_field(&td, &lr, 2, 1) == STFS_OK);
    CHECK(lr.from_secondary == 0u);

    /* ① 版本更高 ⇒ 照样挂上；② 且**如实记录**盘上版本（40 的 DEGRADE-3 据此判只读+原因） */
    CHECK(ledger_parse_with_bad_field(&td, &lr, 3, 1) == STFS_OK);
    CHECK(lr.version == (uint32_t)STFS_DISK_FORMAT_VERSION + 1u);

    /* ① 次版本更高 ⇒ 同样不许判死（40 只把**更旧**的次版本当拒的理由） */
    CHECK(ledger_parse_with_bad_field(&td, &lr, 4, 1) == STFS_OK);

    /* ③ 唯一拒绝：保留位非 0（写侧垃圾）。本副本不可信 ⇒ 可降级；主副同坏 ⇒ 腐败族终局 */
    CHECK(ledger_parse_with_bad_field(&td, &lr, 5, 0) == STFS_OK);
    CHECK(lr.from_secondary == 1u);
    CHECK(ledger_parse_with_bad_field(&td, &lr, 5, 1) == STFS_ERR_LEDGER_SECONDARY_CORRUPT);

    td_free(&td);
}

static void test_b7_old_width_bytes_are_corrupt(void)
{
    test_device_t td;   /* 见下方断言：本用例只用 20 的 CHECK(cond) 口径 */
    stfs_safe_context_t ctx;
    stfs_safe_ledger_result_t lr;
    uint8_t sec[512];
    const uint32_t old_size = 88u;
    stfs_status_t rc;

    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);

    /* 基线：新宽度卷读得出来（防负对照被「本来就读不出」污染） */
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_OK);
    CHECK(lr.from_secondary == 0u);

    /* ① 只坏主账：旧宽度字节 ⇒ CRC 不符 ⇒ 降级副账（既有语义） */
    memcpy(sec, td.image + (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA * 512u, sizeof(sec));
    CHECK(sec[8] == (uint8_t)(sizeof(stfs_disk_ledger_t) & 0xFFu));
    sec[8] = (uint8_t)(old_size & 0xFFu);
    sec[9] = 0u;
    sec[10] = 0u;
    sec[11] = 0u;
    memcpy(td.image + (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA * 512u, sec, sizeof(sec));
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_OK);
    CHECK(lr.from_secondary == 1u);

    /* ② 主副都旧宽度 ⇒ 终局：腐败族码；不许 NOT_SUPPORTED / OK */
    memcpy(sec, td.image + (uint64_t)TD_SECONDARY_LBA * 512u, sizeof(sec));
    sec[8] = (uint8_t)(old_size & 0xFFu);
    sec[9] = 0u;
    sec[10] = 0u;
    sec[11] = 0u;
    memcpy(td.image + (uint64_t)TD_SECONDARY_LBA * 512u, sec, sizeof(sec));
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    rc = g_sp.ledger_parse(&ctx, &lr);
    CHECK(rc != STFS_OK);                          /* 绝不静默接受旧字节 */
    CHECK(rc != STFS_ERR_NOT_SUPPORTED);           /* 不承认「旧格式」存在 */
    CHECK(rc == STFS_ERR_LEDGER_SECONDARY_CORRUPT);/* 腐败族终局码 */
    td_free(&td);

    /* ③ 正对照：只坏 txn_id（非自述字段）⇒ 仍是「主坏降副账」 */
    CHECK(td_init(&td, TD_VOLUME_SECTORS) == STFS_OK);
    td_build_volume(&td);
    td_mk_ctx(&td, &ctx);
    td.image[(uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA * 512u + 24u] ^= 0xFFu;
    memset(&lr, 0, sizeof(lr));
    lr.struct_size = (uint32_t)sizeof(lr);
    CHECK(g_sp.ledger_parse(&ctx, &lr) == STFS_OK);   /* 判据只咬宽度字节 */
    CHECK(lr.from_secondary == 1u);
    td_free(&td);
}

int main(void)
{
    if (stfs_sp_get_safepath_v1(&g_sp) != STFS_OK) {
        printf("vtable 构造失败\n");
        return 1;
    }

    run_test("AC-20.1  七个入口各自可独立调用", test_ac20_1_independent_ops);
    run_test("AC-20.2  超时必然返回错误、读不重试写最多两次", test_ac20_2_timeout);
    run_test("AC-20.3/4 首写失败声明重试并登记补充事件", test_ac20_3_4_quick_retry);
    run_test("AC-20.4 补：事件区满 ⇒ 写成功也不许谎报补充已登记",
             test_ac20_4b_event_log_full_not_registered);
    run_test("AC-20.14 盘上事件日志：scan 逐字段 / consume 只改该槽 / 复用最小空槽",
             test_ac20_14_event_scan_consume);
    run_test("AC-20.5  重试失败即终局（写调用恰好 2 次）", test_ac20_5_terminal_no_second_retry);
    run_test("AC-20.6  深度超限返回 DEPTH_EXCEEDED", test_ac20_6_depth);
    run_test("AC-20.7  主总账损坏自动降级副总账", test_ac20_7_secondary_ledger);
    run_test("AC-20.8  事件区满借用紧急空间", test_ac20_8_event_borrow);
    run_test("AC-20.9  追加失败终局且不重试", test_ac20_9_append_uncertain);
    run_test("AC-20.13 CRC32C 与参考向量逐位一致", test_ac20_13_crc_vectors);
    run_test("task-189 前向兼容契约：更宽/更高版本/更高次版本不判死；只拒写侧垃圾",
             test_ledger_forward_compat_contract);
    run_test("B7 旧宽度总账字节 ⇒ CORRUPT（不是 NOT_SUPPORTED）",
             test_b7_old_width_bytes_are_corrupt);
    run_test("S5       CRC32C 硬件路径：等价性 + 加速比（SSE4.2 / ARM CRC）",
             test_s5_crc32c_hw);
    run_test("task-200 卷头 v3：7 格判定 / 写读回环 / reserved 有牙 / 主副比较",
             test_volhead_v3);
    run_test("边界与入参校验", test_boundary_validation);
    run_test("内核读取三条非正常路径", test_kernel_read_paths);
    run_test("UEFI 包装后端（4Kn/只读/事后超时）", test_uefi_backend);
    run_test("UEFI media 规范布局（金标准字节镜像）", test_uefi_media_spec_layout);
    run_test("用户态平台包装真实文件端到端", test_user_platform_file);
    run_test("卷定位：按分区起始偏移打开 + 设备块大小对齐（S2 加性）",
             test_ac20_offset_placement);
    run_test("B9 隐患④ 设备绑定闸门（魔数+自述布局；垃圾句柄如实拒绝、零 I/O）",
             test_b9_device_bind_gate);

    printf("\n==== 检查通过 %d 项，失败 %d 项 ====\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}