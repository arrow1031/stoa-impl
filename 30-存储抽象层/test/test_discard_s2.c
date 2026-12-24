/*
 * test_discard_s2.c — SSD 小优化 S2（TRIM / UNMAP）的取证用例
 * ============================================================================
 * 归属：开发包 `30-存储抽象层` test/（对应交付物 storage.c 的 §8b）。
 *
 * 本文件要证明的**七件事**（每件都有对应的 CHECK，缺一件即视为未完成）：
 *   ① 能力判定：`caps` 与回调**同时**成立才算支持（半成品描述符不算）；
 *   ② 支持者：段/簇对齐下发，整卷 discard 按单次上限分块，越界**拒绝**不夹取；
 *   ③ **不支持者 ⇒ 空操作**：`STFS_OK` + `supported==0` + `sectors_discarded==0`
 *      + **设备一次都没被调用**（用"回调装着但能力位不置"的可观测装置证明）；
 *   ④ **HDD 行为不变**：同一串既有操作在两个设备（有能力/无能力）上跑完，
 *      两侧镜像**逐字节相同** ⇒ "接上 discard 这件事本身"不改变任何既有行为；
 *   ⑤ 簇级合并：连续簇合 1 段、非连续各自成段、**跨几何段不误合**、越界簇计入
 *      `skipped` 且不中断；每段的 LBA 与扇区数都**簇对齐**；
 *   ⑥ 闸门：`STFS_ST_OPEN_NO_DISCARD` 与只读卷 ⇒ 空操作/写类错误且零设备调用；
 *      **范围闸门**：数据区之外的 LBA（元数据区所在）一律拒绝 ⇒ 擦不到元数据；
 *   ⑦ **提交后丢弃**：批内写入全部落盘、`commit_seq` 推进**之后**才下发 discard
 *      ——用"discard 发生时累计读写次数 == 本批结束后的累计读写次数"钉死顺序。
 *
 * 观测装置：本文件的 discard 回调**记流水**（LBA/扇区数/调用时机的累计读写次数），
 * 并可选择像真 SSD 那样把被丢弃范围**涂成 0xFF**（模式 3）——于是"到底丢了哪一段"
 * 变成可逐字节对拍的事实，而不是"相信实现"。
 *
 * 计数接口：本文件**不**自带 main；由 `test/test_main.c` 的 `run_test()` 调用
 * `stfs_test_discard_s2_run()`，把（检查数, 失败数）回填进它自己的统计。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_device.h"
#include "storage_internal.h"   /* 包内 SPI：按簇丢弃（表面收窄后不在公开头） */

#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 微型计数（与本包既有 CHECK 语义一致）                               */
/* ------------------------------------------------------------------ */

static int g_checks;
static int g_fails;

static void dcheck(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        g_fails++;
        printf("    FAIL %s\n", what);
    }
}

/* ------------------------------------------------------------------ */
/* 观测装置：test_device_t（RAM 镜像 + LBA 轨迹）+ discard 流水        */
/* ------------------------------------------------------------------ */

#define DD_TRACE 64u

/* discard 回调的行为模式 */
#define DD_MODE_OK      0u /* 正常丢弃（不改镜像） */
#define DD_MODE_NOSUPP  1u /* 回调返回 NOT_SUPPORTED（能力位在、设备实际不做） */
#define DD_MODE_SCRIBBLE 2u /* 像真 SSD 一样把被丢弃范围涂成 0xFF */
#define DD_MODE_PARTIAL 3u /* 前 dok 次成功，之后返回 NOT_SUPPORTED（部分降级） */
/* 前 dok 次成功，之后返回**真错误**（TIMEOUT）。与 PARTIAL 的区别是"错误 vs 自述不支持"：
 * PARTIAL 会被 20/30 按"设备自述不支持 ⇒ 空操作"收尾（返回 OK），而真错误必须**上浮**。
 * 用它才能造出"中途某一段失败"的场景，验 `clusters` 的如实计数。 */
#define DD_MODE_ERR_AFTER 4u

typedef struct ddev {
    test_device_t td;              /* **必须首成员**：设备 cookie 指回本结构 */
    uint32_t dcalls;               /* 回调被调用的次数（含"自述不支持"的那些） */
    uint64_t dlba[DD_TRACE];
    uint32_t dcount[DD_TRACE];
    uint32_t dio_before[DD_TRACE]; /* 收到本次 discard 时累计的读+写次数（定序用） */
    uint32_t dmode;
    uint32_t dok;                  /* DD_MODE_PARTIAL：前 dok 次成功 */
} ddev_t;

static stfs_status_t dd_discard(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                uint32_t timeout_ms)
{
    /* dev->cookie 是 test_device_t*，而它是 ddev_t 的首成员 ⇒ 直接回指本结构。 */
    ddev_t *d = (ddev_t *)(void *)dev->cookie;

    (void)timeout_ms;
    if (d == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (d->dcalls < DD_TRACE) {
        d->dlba[d->dcalls] = lba;
        d->dcount[d->dcalls] = count;
        d->dio_before[d->dcalls] = d->td.read_calls + d->td.write_calls;
    }
    d->dcalls++;

    if (d->dmode == DD_MODE_NOSUPP) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (d->dmode == DD_MODE_PARTIAL && d->dcalls > d->dok) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (d->dmode == DD_MODE_ERR_AFTER && d->dcalls > d->dok) {
        return STFS_ERR_TIMEOUT;   /* 真错误：必须上浮，不许被当成"设备不支持" */
    }
    if (d->dmode == DD_MODE_SCRIBBLE) {
        /* 真设备在 IMAGE 上表现为"内容变未定义"；测试里用 0xFF 表示它，
           于是"丢的范围"可以被逐字节对拍（越界丢弃会立刻现形）。 */
        if (lba >= d->td.sectors || (uint64_t)count > d->td.sectors - lba) {
            return STFS_ERR_INVALID_ARG;
        }
        memset(d->td.image + lba * 512u, 0xFF, (size_t)count * 512u);
    }
    return STFS_OK;
}

static void dd_trace_clear(ddev_t *d)
{
    d->dcalls = 0;
    memset(d->dlba, 0, sizeof(d->dlba));
    memset(d->dcount, 0, sizeof(d->dcount));
    memset(d->dio_before, 0, sizeof(d->dio_before));
}

/* ------------------------------------------------------------------ */
/* 夹具：观测设备 + 显式两段几何（段间 LBA 不连续，便于验"不误合"）     */
/* ------------------------------------------------------------------ */

#define S2_VOLUME_SECTORS 32768u  /* 16 MiB：够放下两段数据区，内存占用小 */
#define S2_CLUSTER        4096u
#define S2_CLUSTER_SECTORS (S2_CLUSTER / STFS_ST_SECTOR_BYTES) /* 8 */
#define S2_PAYLOAD        (S2_CLUSTER - STFS_STORAGE_CLUSTER_HEAD_BYTES)
#define S2_SEG0_LBA       1000u
#define S2_SEG0_SECTORS   8000u
#define S2_SEG1_LBA       16000u
#define S2_SEG1_SECTORS   8000u
#define S2_SEG_CLUSTERS   (S2_SEG0_SECTORS / S2_CLUSTER_SECTORS) /* 1000 */

typedef struct s2fx {
    ddev_t d;
    stfs_st_context_t ctx;
    stfs_handle_t h;
    uint8_t scratch[S2_CLUSTER];
    uint8_t buf[S2_PAYLOAD];
} s2fx_t;

/**
 * 建夹具。
 * @param caps_bit 1 = 置 STFS_SP_DEV_CAP_DISCARD
 * @param install  1 = 装 discard 回调（用来证明"没能力 ⇒ 回调一次都不会被调到"）
 */
static int s2_open(s2fx_t *fx, uint32_t caps_bit, uint32_t install, uint32_t mode,
                   uint32_t flags)
{
    memset(fx, 0, sizeof(*fx));
    if (td_init(&fx->d.td, S2_VOLUME_SECTORS) != STFS_OK) {
        return 0;
    }
    fx->d.dmode = mode;
    fx->d.dok = (mode == DD_MODE_PARTIAL || mode == DD_MODE_ERR_AFTER) ? 1u : 0u;
    fx->d.td.dev.caps = (caps_bit != 0u) ? STFS_SP_DEV_CAP_DISCARD : 0u;
    fx->d.td.dev.discard_sectors = (install != 0u) ? dd_discard : NULL;

    td_mk_safe_ctx(&fx->d.td, &fx->ctx.safe);
    fx->ctx.struct_size = (uint32_t)sizeof(fx->ctx);
    fx->ctx.flags = flags;
    fx->ctx.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    fx->ctx.geometry.cluster_size = S2_CLUSTER;
    fx->ctx.geometry.segment_count = 2u;
    fx->ctx.geometry.segments[0].start_lba = S2_SEG0_LBA;
    fx->ctx.geometry.segments[0].sectors = S2_SEG0_SECTORS;
    fx->ctx.geometry.segments[1].start_lba = S2_SEG1_LBA;
    fx->ctx.geometry.segments[1].sectors = S2_SEG1_SECTORS;
    fx->ctx.geometry.partition_sectors = S2_VOLUME_SECTORS;
    fx->ctx.geometry.bitmap_lba = 0u;     /* 位图区不给 ⇒ 位图不启用（本用例不涉及） */
    fx->ctx.geometry.bitmap_sectors = 0u;
    fx->ctx.partition_sectors = S2_VOLUME_SECTORS;
    fx->ctx.cluster_scratch = fx->scratch;
    fx->ctx.cluster_scratch_bytes = (uint32_t)sizeof(fx->scratch);
    fx->ctx.cache_memory = NULL;
    fx->ctx.cache_slots = 0u;

    return stfs_st_open(&fx->ctx, &fx->h) == STFS_OK ? 1 : 0;
}

static void s2_close(s2fx_t *fx)
{
    (void)stfs_st_close(fx->h);
    fx->h = STFS_HANDLE_INVALID;
    td_free(&fx->d.td);
}

/* 独立的簇 → LBA 复算（与实现互为交叉验证；实现算错时对齐断言会先红） */
static uint64_t s2_cluster_lba(const s2fx_t *fx, uint32_t cluster)
{
    uint32_t i;

    for (i = 0; i < fx->ctx.segment_count; i++) {
        uint64_t base = fx->ctx.segment_cluster_base[i];
        uint64_t n = fx->ctx.segment_cluster_count[i];

        if ((uint64_t)cluster >= base && (uint64_t)cluster < base + n) {
            return fx->ctx.geometry.segments[i].start_lba +
                   ((uint64_t)cluster - base) * S2_CLUSTER_SECTORS;
        }
    }
    return UINT64_MAX; /* 越界（不可达的哨兵） */
}

static void s2_fill(uint8_t *p, uint32_t n, uint8_t seed)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        p[i] = (uint8_t)(seed + (uint8_t)(i * 29u) + (uint8_t)(i >> 2));
    }
}

static void s2_init_out(stfs_sp_discard_result_t *r)
{
    memset(r, 0, sizeof(*r));
    r->struct_size = (uint32_t)sizeof(*r);
}

static void s2_init_dout(stfs_st_discard_result_t *r)
{
    memset(r, 0, sizeof(*r));
    r->struct_size = (uint32_t)sizeof(*r);
}

/* 把设备镜像从头到尾与一份快照对拍（HDD 行为不变用） */
static int s2_image_equal(const test_device_t *a, const test_device_t *b)
{
    if (a->sectors != b->sectors) {
        return 0;
    }
    return memcmp(a->image, b->image, (size_t)a->sectors * 512u) == 0 ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* ①~③ 设备层：能力判定 / 对齐下发 / 不支持即空操作                    */
/* ------------------------------------------------------------------ */

static void t_device_capability(void)
{
    s2fx_t a;
    stfs_sp_discard_result_t r;
    stfs_sp_device_t probe;

    /* 夹具 1：有能力位 + 回调 ⇒ 支持 */
    dcheck(s2_open(&a, 1u, 1u, DD_MODE_OK, 0u), "S2 夹具打开（有能力）");
    dcheck(stfs_sp_device_can_discard(&a.d.td.dev) == 1, "能力位 + 回调 ⇒ can_discard == 1");

    /* 半成品描述符一律判"无能力"（三例负对照） */
    memset(&probe, 0, sizeof(probe));
    probe.struct_size = (uint32_t)sizeof(probe);
    probe.read_sectors = a.d.td.dev.read_sectors;
    probe.write_sectors = a.d.td.dev.write_sectors;
    probe.capacity_sectors = a.d.td.dev.capacity_sectors;
    probe.cookie = &a.d.td;
    probe.discard_sectors = dd_discard;
    probe.caps = 0u;
    dcheck(stfs_sp_device_can_discard(&probe) == 0, "只有回调、能力位为 0 ⇒ 判为无能力");
    probe.caps = STFS_SP_DEV_CAP_DISCARD;
    probe.discard_sectors = NULL;
    dcheck(stfs_sp_device_can_discard(&probe) == 0, "只有能力位、回调为 NULL ⇒ 判为无能力");
    probe.discard_sectors = dd_discard;
    probe.struct_size = 0u;
    dcheck(stfs_sp_device_can_discard(&probe) == 0, "未声明 struct_size ⇒ 判为无能力");
    dcheck(stfs_sp_device_can_discard(NULL) == 0, "NULL 设备 ⇒ 判为无能力");

    /* ② 基本下发：段/簇对齐、一次一段 */
    dd_trace_clear(&a.d);
    s2_init_out(&r);
    dcheck(stfs_sp_device_discard(&a.d.td.dev, 8u, 8u, 100u, &r) == STFS_OK,
           "设备层 discard 返回 OK");
    dcheck(r.supported == 1u && r.ranges == 1u && r.sectors_discarded == 8u,
           "设备层 discard：supported=1 / ranges=1 / sectors=8");
    dcheck(a.d.dcalls == 1u && a.d.dlba[0] == 8u && a.d.dcount[0] == 8u,
           "设备层 discard：恰好 1 次调用，范围 [8,16)");

    /* ② 整卷：容量 32768 > 单次上限 65536? 不 —— 32768 < 65536。
       改用"大范围分块"用例：对区间 65536 扇区以上才能触发分块，
       为此构造一个容量更大的描述符（只探容量，不真发 I/O）。 */
    {
        stfs_sp_device_t big = a.d.td.dev;
        uint64_t cap_before = a.d.td.sectors;
        /* 临时把"自述容量"放大到 200000 扇区：capacity 回调读的是 td->sectors，
           故这里直接改 td->sectors 会让分块路径真的走满 4 次调用。 */
        a.d.td.sectors = 200000u;
        dd_trace_clear(&a.d);
        s2_init_out(&r);
        dcheck(stfs_sp_device_discard_whole(&big, 100u, &r) == STFS_OK,
               "整卷 discard 返回 OK");
        dcheck(r.ranges == 4u && r.sectors_discarded == 200000u,
               "整卷 discard 按单次上限 65536 分 4 块（65536×3 + 3392）");
        dcheck(a.d.dcalls == 4u, "整卷 discard 真的发了 4 次");
        dcheck(a.d.dlba[0] == 0u && a.d.dcount[0] == 65536u, "第 1 块 = [0,65536)");
        dcheck(a.d.dlba[3] == 196608u && a.d.dcount[3] == 3392u,
               "第 4 块 = [196608,200000)");
        a.d.td.sectors = cap_before;

        /* 越界：拒绝，且**一个字节都不发** */
        dd_trace_clear(&a.d);
        s2_init_out(&r);
        dcheck(stfs_sp_device_discard(&a.d.td.dev, cap_before - 4u, 8u, 100u, &r) ==
                   STFS_ERR_INVALID_ARG,
               "越界 range ⇒ INVALID_ARG（不夹取）");
        dcheck(a.d.dcalls == 0u, "越界 range：设备一次都没被调用");
        s2_init_out(&r);
        dcheck(stfs_sp_device_discard(&a.d.td.dev, 0u, 0u, 100u, &r) == STFS_ERR_INVALID_ARG,
               "count == 0 ⇒ INVALID_ARG");
        s2_init_out(&r);
        r.struct_size = 4u;
        dcheck(stfs_sp_device_discard(&a.d.td.dev, 0u, 8u, 100u, &r) ==
                   STFS_ERR_STRUCT_SIZE_INVALID,
               "结果结构体尺寸声明过小 ⇒ STRUCT_SIZE_INVALID");
    }

    s2_close(&a);

    /* ③ 无能力（能力位不置）+ 回调**装着** ⇒ 空操作，且回调一次都没被调到 */
    dcheck(s2_open(&a, 0u, 1u, DD_MODE_OK, 0u), "S2 夹具打开（无能力但回调在位）");
    dcheck(stfs_sp_device_can_discard(&a.d.td.dev) == 0, "无能力设备：can_discard == 0");
    dd_trace_clear(&a.d);
    s2_init_out(&r);
    dcheck(stfs_sp_device_discard(&a.d.td.dev, 8u, 8u, 100u, &r) == STFS_OK,
           "无能力设备：discard 返回 OK（**不是错误**）");
    dcheck(r.supported == 0u && r.ranges == 0u && r.sectors_discarded == 0u,
           "无能力设备：supported=0 / ranges=0 / sectors=0");
    dcheck(a.d.dcalls == 0u, "无能力设备：回调**一次都没被调用**（空操作实证）");
    s2_init_out(&r);
    dcheck(stfs_sp_device_discard_whole(&a.d.td.dev, 100u, &r) == STFS_OK,
           "无能力设备：整卷 discard 也返回 OK（空操作）");
    dcheck(r.sectors_discarded == 0u && a.d.dcalls == 0u,
           "无能力设备：整卷 discard 零扇区、零调用");
    s2_close(&a);

    /* ③b 有能力 + 回调自述"不支持" ⇒ 仍然空操作收尾（不报错中断） */
    dcheck(s2_open(&a, 1u, 1u, DD_MODE_NOSUPP, 0u), "S2 夹具打开（回调自述不支持）");
    dcheck(stfs_sp_device_can_discard(&a.d.td.dev) == 1, "能力位在 ⇒ 先判为支持");
    dd_trace_clear(&a.d);
    s2_init_out(&r);
    dcheck(stfs_sp_device_discard(&a.d.td.dev, 8u, 8u, 100u, &r) == STFS_OK,
           "回调自述不支持：不报错，降级为空操作");
    dcheck(r.supported == 0u && r.sectors_discarded == 0u,
           "回调自述不支持：supported=0 / sectors=0");
    dcheck(a.d.dcalls == 1u, "回调自述不支持：确实问过一次（可观测）");
    s2_close(&a);

    /* ③c 部分降级：第 1 块成功、第 2 块起自述不支持 ⇒ 已发的部分如实回报 */
    dcheck(s2_open(&a, 1u, 1u, DD_MODE_PARTIAL, 0u), "S2 夹具打开（部分降级）");
    a.d.td.sectors = 200000u;
    dd_trace_clear(&a.d);
    s2_init_out(&r);
    dcheck(stfs_sp_device_discard_whole(&a.d.td.dev, 100u, &r) == STFS_OK,
           "部分降级：整卷 discard 仍返回 OK");
    dcheck(r.ranges == 1u && r.sectors_discarded == 65536u,
           "部分降级：只记已成功的 1 块 65536 扇区（不谎报全丢）");
    dcheck(a.d.dcalls == 2u, "部分降级：发了 2 次（第 2 次被自述拒绝）");
    s2_close(&a);
}

/* ------------------------------------------------------------------ */
/* ④ HDD 行为不变：同串既有操作在两台设备上跑完，镜像逐字节相同         */
/* ------------------------------------------------------------------ */

static int run_legacy_ops(s2fx_t *fx)
{
    stfs_st_io_result_t io;
    uint32_t i;
    int ok = 1;

    /* 既有操作序列：整簇写、非对齐字节写（读-改-写）、整簇读、统计 */
    for (i = 0; i < 6u; i++) {
        s2_fill(fx->buf, S2_PAYLOAD, (uint8_t)(0x40u + i));
        memset(&io, 0, sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        if (stfs_st_cluster_write(fx->h, 7u + i, fx->buf, S2_PAYLOAD,
                                  STFS_ST_PURPOSE_NORMAL, &io) != STFS_OK) {
            ok = 0;
        }
    }
    {
        stfs_st_io_options_t o;
        uint8_t small[64];

        s2_fill(small, sizeof(small), 0x77u);
        memset(&o, 0, sizeof(o));
        o.struct_size = (uint32_t)sizeof(o);
        o.offset = 200u; /* 簇 0 内的非对齐偏移 */
        o.length = (uint32_t)sizeof(small);
        o.buf = small;
        o.buf_len = (uint32_t)sizeof(small);
        o.purpose = STFS_ST_PURPOSE_NORMAL;
        memset(&io, 0, sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        if (stfs_st_write(fx->h, &o, &io) != STFS_OK) {
            ok = 0;
        }
    }
    for (i = 0; i < 6u; i++) {
        uint8_t back[S2_PAYLOAD];

        memset(back, 0, sizeof(back));
        memset(&io, 0, sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        if (stfs_st_cluster_read(fx->h, 7u + i, back, (uint32_t)sizeof(back),
                                 STFS_VERIFY_CRC32C, &io) != STFS_OK) {
            ok = 0;
        }
    }
    return ok;
}

static void t_hdd_behaviour_identical(void)
{
    static s2fx_t no_cap;  /* 无 discard 能力（模拟老 HDD） */
    static s2fx_t cap;     /* 有 discard 能力（但本用例**从不**调 discard） */
    int ok_a;
    int ok_b;

    dcheck(s2_open(&no_cap, 0u, 0u, DD_MODE_OK, 0u), "HDD 对照夹具打开（无能力）");
    dcheck(s2_open(&cap, 1u, 1u, DD_MODE_OK, 0u), "HDD 对照夹具打开（有能力，但不用）");

    ok_a = run_legacy_ops(&no_cap);
    ok_b = run_legacy_ops(&cap);
    dcheck(ok_a == 1 && ok_b == 1, "既有操作序列在两侧都成功");

    dcheck(s2_image_equal(&no_cap.d.td, &cap.d.td) == 1,
           "**HDD 行为不变**：两侧设备镜像逐字节相同（接上 discard 不改变任何既有行为）");
    dcheck(no_cap.d.td.write_calls == cap.d.td.write_calls &&
               no_cap.d.td.read_calls == cap.d.td.read_calls,
           "两侧的读/写调用次数也相同（没有多出任何一次设备 I/O）");
    dcheck(no_cap.d.dcalls == 0u && cap.d.dcalls == 0u,
           "本用例两侧都没有发生任何 discard 调用");

    /* 反例（有牙）：故意让一侧多写一个字节 ⇒ 对拍必须能发现不同 */
    if (cap.d.td.image != NULL) {
        uint32_t saved = cap.d.td.image[0];
        cap.d.td.image[0] = (uint8_t)(saved ^ 0xFFu);
        dcheck(s2_image_equal(&no_cap.d.td, &cap.d.td) == 0,
               "反例：镜像被改一个字节 ⇒ 对拍必红（对拍有牙）");
        cap.d.td.image[0] = (uint8_t)saved;
        dcheck(s2_image_equal(&no_cap.d.td, &cap.d.td) == 1, "恢复后对拍重新相等");
    }

    s2_close(&no_cap);
    s2_close(&cap);
}

/* ------------------------------------------------------------------ */
/* ⑤⑥ 卷层：簇级合并 / 对齐 / 闸门 / 元数据区保护                     */
/* ------------------------------------------------------------------ */

static void t_cluster_merge_and_alignment(void)
{
    static s2fx_t fx;
    stfs_st_discard_result_t r;
    stfs_cluster_t cs[8];
    uint32_t i;

    dcheck(s2_open(&fx, 1u, 1u, DD_MODE_OK, 0u), "S2 夹具打开（簇级用例）");
    dcheck(stfs_st_discard_capable(fx.h) == 1, "卷层 capable == 1");

    /* 升序连续 5 簇 ⇒ 合并成 1 段 */
    for (i = 0; i < 5u; i++) {
        cs[i] = 20u + i;
    }
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    dcheck(stfs_st_discard_clusters(fx.h, cs, 5u, &r) == STFS_OK,
           "簇级 discard 返回 OK");
    dcheck(r.runs == 1u, "升序连续 5 簇 ⇒ 合并为 **1** 段");
    dcheck(r.clusters == 5u && r.sectors == 5u * S2_CLUSTER_SECTORS && r.skipped == 0u,
           "簇数/扇区数正确（5 簇 × 8 扇区 = 40）");
    dcheck(fx.d.dcalls == 1u && fx.d.dlba[0] == s2_cluster_lba(&fx, 20u) &&
               fx.d.dcount[0] == 5u * S2_CLUSTER_SECTORS,
           "设备侧只收到 1 次 discard，范围 = 簇 20 起 40 扇区");
    dcheck(r.noop_reason == STFS_ST_DISCARD_NOOP_NONE && r.supported == 1u,
           "正常路径：noop_reason == NONE / supported == 1");

    /* 非连续 ⇒ 各自成段 */
    cs[0] = 30u; cs[1] = 31u; cs[2] = 40u; cs[3] = 41u; cs[4] = 42u;
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    dcheck(stfs_st_discard_clusters(fx.h, cs, 5u, &r) == STFS_OK, "非连续簇组返回 OK");
    dcheck(r.runs == 2u && r.clusters == 5u, "非连续簇组 ⇒ 2 段（30-31 / 40-42）");
    dcheck(fx.d.dcalls == 2u && fx.d.dcount[0] == 2u * S2_CLUSTER_SECTORS &&
               fx.d.dcount[1] == 3u * S2_CLUSTER_SECTORS,
           "两段扇区数正确（16 / 24）");

    /* 乱序给出：结果仍然正确，只是段数变多（文档承诺） */
    cs[0] = 60u; cs[1] = 50u; cs[2] = 61u; cs[3] = 51u;
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    dcheck(stfs_st_discard_clusters(fx.h, cs, 4u, &r) == STFS_OK, "乱序簇组返回 OK");
    dcheck(r.clusters == 4u && r.skipped == 0u, "乱序簇组：4 簇全部参与、无跳过");
    dcheck(r.runs == 4u, "乱序簇组 ⇒ 4 段（不做排序；正确性不受影响）");
    dcheck(r.sectors == 4u * S2_CLUSTER_SECTORS, "乱序簇组：扇区总数仍然正确");

    /* 跨几何段：簇 999（段 0 末）与 1000（段 1 首）LBA 不连续 ⇒ 不许误合 */
    cs[0] = 999u; cs[1] = 1000u;
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    dcheck(stfs_st_discard_clusters(fx.h, cs, 2u, &r) == STFS_OK, "跨段簇组返回 OK");
    dcheck(r.runs == 2u, "跨几何段**不误合**（LBA 不连续）⇒ 2 段");
    dcheck(fx.d.dcalls == 2u && fx.d.dlba[0] == s2_cluster_lba(&fx, 999u) &&
               fx.d.dlba[1] == s2_cluster_lba(&fx, 1000u),
           "跨段两段的 LBA 各自正确（8992 / 16000）");

    /* 越界簇：计入 skipped 并继续（不中断、不静默） */
    cs[0] = 70u; cs[1] = (stfs_cluster_t)(fx.ctx.cluster_count + 5u); cs[2] = 71u;
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    dcheck(stfs_st_discard_clusters(fx.h, cs, 3u, &r) == STFS_OK, "含越界簇仍返回 OK");
    dcheck(r.skipped == 1u && r.clusters == 2u, "越界簇计入 skipped（1），其余照丢（2）");
    dcheck(r.runs == 1u,
           "被跳过的越界簇**不打断**合并：70 与 71 仍合为 1 段（只丢该丢的）");

    /* 对齐：所有已发出的段都必须簇对齐 */
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    (void)stfs_st_discard_clusters(fx.h, cs, 3u, &r);
    for (i = 0; i < fx.d.dcalls && i < DD_TRACE; i++) {
        dcheck(fx.d.dlba[i] % S2_CLUSTER_SECTORS == 0u,
               "每段起始 LBA **簇对齐**");
        dcheck(fx.d.dcount[i] % S2_CLUSTER_SECTORS == 0u,
               "每段扇区数**簇对齐**");
    }

    /* 空入参：不是错误，如实回报 EMPTY */
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    dcheck(stfs_st_discard_clusters(fx.h, NULL, 0u, &r) == STFS_OK,
           "空簇表 ⇒ OK（不是错误）");
    dcheck(r.noop_reason == STFS_ST_DISCARD_NOOP_EMPTY && r.runs == 0u,
           "空簇表 ⇒ noop_reason == EMPTY / runs == 0");
    dcheck(fx.d.dcalls == 0u, "空簇表：零设备调用");

    s2_close(&fx);
}

static void t_gates_and_metadata_protection(void)
{
    static s2fx_t fx;
    stfs_st_discard_result_t r;
    stfs_cluster_t cs[2];
    uint64_t seg_end = S2_SEG0_LBA + S2_SEG0_SECTORS;
    uint32_t io0;   /* 设备总 I/O（读+写）基线：`storage.h` 承诺的是"一次设备 I/O 都不发"，
                     * 只数 discard 回调（dcalls）**不足以**证明它（AC-30.17 的立论）。 */

    /* ⑥a 开关：STFS_ST_OPEN_NO_DISCARD ⇒ 一切空操作、零设备调用 */
    dcheck(s2_open(&fx, 1u, 1u, DD_MODE_OK, STFS_ST_OPEN_NO_DISCARD),
           "夹具打开（--no-discard 等价开关）");
    dcheck(stfs_st_discard_capable(fx.h) == 0, "开关置位 ⇒ capable == 0（只读查询）");
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    cs[0] = 3u;
    dcheck(stfs_st_discard_clusters(fx.h, cs, 1u, &r) == STFS_OK, "开关置位：簇级返回 OK");
    dcheck(r.noop_reason == STFS_ST_DISCARD_NOOP_DISABLED && r.runs == 0u &&
               r.sectors == 0u,
           "开关置位：noop_reason == DISABLED / runs == 0 / sectors == 0");
    dcheck(stfs_st_discard_capable(fx.h) == 0 && fx.d.dcalls == 0u,
           "开关置位：零 discard 回调");
    /* ★ AC-30.17：`storage.h` 的契约是"**一次设备 I/O 都不发**"。
     * 只数 dcalls 会在"不发 discard、但偷偷读一次容量/位图"的实现上**仍然全绿** ——
     * 那正是"判据看起来有、其实没牙"。这里数的是设备**总** I/O（读+写）。 */
    io0 = fx.d.td.read_calls + fx.d.td.write_calls;
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    cs[0] = 3u;
    dcheck(stfs_st_discard_clusters(fx.h, cs, 1u, &r) == STFS_OK, "开关置位：再取一次（总 I/O 基线用）");
    dcheck(fx.d.td.read_calls + fx.d.td.write_calls == io0,
           "开关置位：**零设备 I/O**（不只是零 discard 回调）");
    s2_init_dout(&r);
    dcheck(stfs_st_discard_range(fx.h, S2_SEG0_LBA, 8u, &r) == STFS_OK, "开关置位：范围式也 OK");
    dcheck(fx.d.td.read_calls + fx.d.td.write_calls == io0,
           "开关置位：范围式**零设备 I/O**");
    dcheck(stfs_st_discard_capable(fx.h) == 0 &&
               fx.d.td.read_calls + fx.d.td.write_calls == io0,
           "开关置位：capable 查询本身**零设备 I/O**（它自称只读查询）");
    s2_close(&fx);

    /* ⑥b 设备无能力 ⇒ UNSUPPORTED 空操作（老 HDD 走这条） */
    dcheck(s2_open(&fx, 0u, 1u, DD_MODE_OK, 0u), "夹具打开（无能力）");
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    cs[0] = 3u;
    dcheck(stfs_st_discard_clusters(fx.h, cs, 1u, &r) == STFS_OK, "无能力：簇级返回 OK");
    dcheck(r.noop_reason == STFS_ST_DISCARD_NOOP_UNSUPPORTED && r.supported == 0u,
           "无能力：noop_reason == UNSUPPORTED / supported == 0");
    dcheck(fx.d.dcalls == 0u, "无能力：零设备调用（空操作实证）");
    s2_init_dout(&r);
    dcheck(stfs_st_discard_range(fx.h, S2_SEG0_LBA, 8u, &r) == STFS_OK,
           "无能力：范围式也返回 OK（空操作）");
    dcheck(r.noop_reason == STFS_ST_DISCARD_NOOP_UNSUPPORTED && fx.d.dcalls == 0u,
           "无能力：范围式零扇区、零调用");
    s2_close(&fx);

    /* ⑥c 只读卷 ⇒ 写类闸门（AC-30.10 口径），零设备调用 */
    dcheck(s2_open(&fx, 1u, 1u, DD_MODE_OK, STFS_ST_OPEN_READ_ONLY), "夹具打开（只读）");
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    dcheck(stfs_st_discard_clusters(fx.h, cs, 1u, &r) == STFS_ERR_READ_ONLY,
           "只读卷：discard 返回 READ_ONLY（discard 属写类操作）");
    dcheck(fx.d.dcalls == 0u, "只读卷：零设备调用");
    dcheck(stfs_st_discard_capable(fx.h) == 0, "只读卷：capable == 0");
    s2_close(&fx);

    /* ⑥d **元数据区保护**：数据区之外（含 LBA 0）一律拒绝 */
    dcheck(s2_open(&fx, 1u, 1u, DD_MODE_OK, 0u), "夹具打开（范围闸门）");
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    dcheck(stfs_st_discard_range(fx.h, 0u, 8u, &r) == STFS_ERR_INVALID_ARG,
           "LBA 0（元数据/分区头所在）⇒ INVALID_ARG");
    dcheck(stfs_st_discard_range(fx.h, S2_SEG0_LBA - 8u, 8u, &r) == STFS_ERR_INVALID_ARG,
           "数据区前一个簇 ⇒ INVALID_ARG");
    dcheck(stfs_st_discard_range(fx.h, seg_end, 8u, &r) == STFS_ERR_INVALID_ARG,
           "数据区尾后一个簇 ⇒ INVALID_ARG");
    dcheck(stfs_st_discard_range(fx.h, (S2_SEG0_LBA + S2_SEG0_SECTORS + S2_SEG1_LBA) / 2u,
                                 8u, &r) == STFS_ERR_INVALID_ARG,
           "两段之间的空洞（副总账/隔离带语义位置）⇒ INVALID_ARG");
    dcheck(stfs_st_discard_range(fx.h, seg_end - 8u, 16u, &r) == STFS_ERR_INVALID_ARG,
           "跨越段边界的范围 ⇒ INVALID_ARG（不许悄悄夹到段内）");
    dcheck(stfs_st_discard_range(fx.h, S2_SEG0_LBA, 0u, &r) == STFS_ERR_INVALID_ARG,
           "sectors == 0 ⇒ INVALID_ARG");
    dcheck(stfs_st_discard_range(fx.h, S2_SEG0_LBA, S2_SEG0_SECTORS + 1u, &r) ==
               STFS_ERR_INVALID_ARG,
           "超出段长度的范围 ⇒ INVALID_ARG");
    dcheck(fx.d.dcalls == 0u, "全部被拒的请求：**零设备调用**（一个扇区都没丢）");

    /* 段内大范围：按单次上限分块 */
    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    dcheck(stfs_st_discard_range(fx.h, S2_SEG0_LBA, S2_SEG0_SECTORS, &r) == STFS_OK,
           "段内整段 range ⇒ OK");
    dcheck(r.sectors == S2_SEG0_SECTORS && r.runs == 1u,
           "8000 扇区 < 单次上限 65536 ⇒ 1 段、扇区数正确");
    dcheck(fx.d.dcalls == 1u && fx.d.dcount[0] == S2_SEG0_SECTORS,
           "设备侧收到 1 次、整段扇区数");

    s2_close(&fx);
}

/* ------------------------------------------------------------------ */
/* ⑦ 提交后丢弃：顺序 + 批内失败放弃 + 真的丢掉了（内容变未定义）       */
/* ------------------------------------------------------------------ */

static void t_post_commit_order(void)
{
    static s2fx_t fx;
    stfs_st_batch_op_t ops[3];
    stfs_st_batch_result_t res;
    stfs_st_discard_result_t dr;
    stfs_cluster_t freed[3];
    stfs_st_io_result_t io;
    uint8_t back[S2_PAYLOAD];
    uint32_t i;
    uint32_t io_total;

    dcheck(s2_open(&fx, 1u, 1u, DD_MODE_SCRIBBLE, 0u),
           "夹具打开（涂写模式：被丢弃范围变 0xFF，可逐字节对拍）");

    /* 先把"将被释放"的簇 20/21/22 写成有效数据（模拟它们曾持有数据） */
    for (i = 0; i < 3u; i++) {
        s2_fill(fx.buf, S2_PAYLOAD, (uint8_t)(0x10u + i));
        memset(&io, 0, sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        dcheck(stfs_st_cluster_write(fx.h, 20u + i, fx.buf, S2_PAYLOAD,
                                     STFS_ST_PURPOSE_NORMAL, &io) == STFS_OK,
               "预写待释放簇");
    }

    /* 本批：3 次整簇写（提交内容），释放簇 20/21/22 */
    memset(ops, 0, sizeof(ops));
    for (i = 0; i < 3u; i++) {
        s2_fill(fx.buf, S2_PAYLOAD, (uint8_t)(0x90u + i));
        ops[i].struct_size = (uint32_t)sizeof(ops[i]);
        ops[i].kind = STFS_ST_OP_WRITE;
        ops[i].offset = (uint64_t)(100u + i) * S2_PAYLOAD;
        ops[i].length = S2_PAYLOAD;
        ops[i].buf = fx.buf;
        ops[i].purpose = STFS_ST_PURPOSE_NORMAL;
    }
    freed[0] = 20u;
    freed[1] = 21u;
    freed[2] = 22u;

    td_trace_clear(&fx.d.td);
    dd_trace_clear(&fx.d);
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    s2_init_dout(&dr);

    dcheck(stfs_st_batch_run_and_discard(fx.h, ops, 3u, 0u, freed, 3u, &res, &dr) ==
               STFS_OK,
           "batch_run_and_discard 返回 OK");
    dcheck(res.ops_done == 3u && res.ops_failed == 0u && res.commit_seq != 0u,
           "批内 3 条全部落盘且 commit_seq 已推进");
    io_total = fx.d.td.read_calls + fx.d.td.write_calls;

    dcheck(dr.runs == 1u && dr.sectors == 3u * S2_CLUSTER_SECTORS &&
               dr.clusters == 3u,
           "释放的 3 个连续簇合并成 1 段、24 扇区");
    dcheck(fx.d.dcalls == 1u && fx.d.dlba[0] == s2_cluster_lba(&fx, 20u) &&
               fx.d.dcount[0] == 3u * S2_CLUSTER_SECTORS,
           "设备侧收到 1 次 discard，范围 = 簇 20 起 24 扇区（簇对齐）");
    /*
     * **顺序判据**：discard 发生时已经发生的读+写次数，必须等于本批结束后的总次数
     * ⇒ 所有落盘动作都已完成（提交先于丢弃）。
     * 把 discard 挪到提交之前，这一条立刻变红。
     */
    dcheck(fx.d.dio_before[0] == io_total,
           "**提交后丢弃**：discard 发生时累计读写次数 == 本批结束后的总次数");
    dcheck(fx.d.dio_before[0] >= 3u, "顺序判据非平凡（本批确实发生过设备 I/O）");

    /* 真的丢了：被丢弃的簇内容已变未定义 ⇒ 读它必须校验不过 */
    memset(back, 0, sizeof(back));
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    dcheck(stfs_st_cluster_read(fx.h, 20u, back, (uint32_t)sizeof(back),
                                STFS_VERIFY_CRC32C, &io) == STFS_ERR_CORRUPT,
           "被丢弃的簇读回 ⇒ CRC 不过（discard 真的下到了设备）");

    /* 丢弃范围**精确**：只影响了簇 20/21/22 那 24 个扇区 */
    {
        uint64_t lba0 = s2_cluster_lba(&fx, 20u);
        const uint8_t *p = fx.d.td.image + lba0 * 512u;
        uint32_t n = 3u * S2_CLUSTER_SECTORS * 512u;
        uint32_t bad = 0u;
        uint32_t j;

        for (j = 0; j < n; j++) {
            if (p[j] != 0xFFu) {
                bad++;
            }
        }
        dcheck(bad == 0u, "被丢弃范围**整体**变 0xFF（无遗漏）");

        /* 前后各一个扇区从未被写过（镜像初值 0）⇒ 必须保持全 0：
           任何一个非 0 字节都说明 discard **越了界**。 */
        bad = 0u;
        for (j = 0; j < 512u; j++) {
            if (fx.d.td.image[(lba0 - 1u) * 512u + j] != 0x00u) {
                bad++;
            }
            if (fx.d.td.image[lba0 * 512u + n + j] != 0x00u) {
                bad++;
            }
        }
        dcheck(bad == 0u, "丢弃范围前后各一个扇区保持全 0（**不越界、不误擦**）");
    }

    /* 本批写入的内容仍然可读（discard 没有碰到它们） */
    memset(back, 0, sizeof(back));
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    dcheck(stfs_st_cluster_read(fx.h, 100u, back, (uint32_t)sizeof(back),
                                STFS_VERIFY_CRC32C, &io) == STFS_OK,
           "本批写入的簇 100 仍可校验读回（discard 未越界）");

    /* 无待丢弃簇 ⇒ 等价于一次普通批提交 */
    td_trace_clear(&fx.d.td);
    dd_trace_clear(&fx.d);
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    s2_init_dout(&dr);
    s2_fill(fx.buf, S2_PAYLOAD, 0xA5u);
    ops[0].buf = fx.buf;
    dcheck(stfs_st_batch_run_and_discard(fx.h, ops, 1u, 0u, NULL, 0u, &res, &dr) ==
               STFS_OK,
           "freed == NULL 的批提交返回 OK");
    dcheck(res.commit_seq != 0u && dr.noop_reason == STFS_ST_DISCARD_NOOP_EMPTY &&
               fx.d.dcalls == 0u,
           "freed == NULL ⇒ EMPTY 空操作、零 device discard 调用");

    /* 批内有失败 ⇒ 放弃丢弃（丢错/丢早比不丢危险） */
    td_trace_clear(&fx.d.td);
    dd_trace_clear(&fx.d);
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    s2_init_dout(&dr);
    {
        stfs_st_batch_op_t bad[2];

        memset(bad, 0, sizeof(bad));
        s2_fill(fx.buf, S2_PAYLOAD, 0x5Au);
        bad[0].struct_size = (uint32_t)sizeof(bad[0]);
        bad[0].kind = STFS_ST_OP_WRITE;
        bad[0].offset = (uint64_t)300u * S2_PAYLOAD;
        bad[0].length = S2_PAYLOAD;
        bad[0].buf = fx.buf;
        bad[0].purpose = STFS_ST_PURPOSE_NORMAL;
        /* 偏移远超容量 ⇒ 该条必失败 */
        bad[1].struct_size = (uint32_t)sizeof(bad[1]);
        bad[1].kind = STFS_ST_OP_WRITE;
        bad[1].offset = (uint64_t)1000000u * S2_PAYLOAD;
        bad[1].length = S2_PAYLOAD;
        bad[1].buf = fx.buf;
        bad[1].purpose = STFS_ST_PURPOSE_NORMAL;

        (void)stfs_st_batch_run_and_discard(fx.h, bad, 2u, 0u, freed, 3u, &res, &dr);
        dcheck(res.ops_failed != 0u, "批内确有失败（前置条件）");
        dcheck(dr.noop_reason == STFS_ST_DISCARD_NOOP_BATCH_FAILED && dr.runs == 0u,
               "批内有失败 ⇒ noop_reason == BATCH_FAILED / 一次都没丢");
        dcheck(fx.d.dcalls == 0u, "批内有失败 ⇒ **零** discard 设备调用");
    }

    s2_close(&fx);
}

/* ------------------------------------------------------------------ */
/* ⑦ 失败路径的**如实计数**（Lead 2026-11-12 裁定：如实性优先）        */
/* ------------------------------------------------------------------ */

/*
 * 缺陷形态（与 Lead 在 40 抓到的"只还一部分"同族、方向相反）：
 * 原实现在**中途某一段 discard 失败**时把 `out->clusters` 报成
 * `count - skipped` —— **把失败的那一段也算成"已丢弃"**，而返回码是非 OK。
 * 调用方若只看 `clusters` 会以为"全丢完了"（进而推进"已回收"水位）。
 *
 * 判据（三段，缺一段就等于没牙）：
 *   ① 中途失败 ⇒ 返回码非 OK（真错误必须上浮，不许被当成"设备不支持"）；
 *   ② `clusters` **只等于已成功完成的那几段之和**（本用例：第一段 2 簇）；
 *   ③ `clusters + skipped **不要求**等于 `count` —— 失败的那段**既不算丢弃也不算跳过**。
 *      这条是**故意**的：硬凑守恒等于把失败藏进两个计数之一。
 */
static void t_clusters_error_accounting(void)
{
    static s2fx_t fx;
    stfs_st_discard_result_t r;
    stfs_cluster_t cs[4];
    stfs_status_t rc;

    /* 夹具：第 1 次 discard 成功，第 2 次起返回 TIMEOUT。
     * 簇表刻意排成两段（20-21 连续 / 40-41 连续，中间断开）⇒ 2 次下发。 */
    dcheck(s2_open(&fx, 1u, 1u, DD_MODE_ERR_AFTER, 0u), "S2 夹具打开（失败计数用例）");
    cs[0] = 20u; cs[1] = 21u; cs[2] = 40u; cs[3] = 41u;

    dd_trace_clear(&fx.d);
    s2_init_dout(&r);
    rc = stfs_st_discard_clusters(fx.h, cs, 4u, &r);

    dcheck(rc == STFS_ERR_TIMEOUT, "① 中途真错误必须上浮（TIMEOUT），不许当空操作");
    dcheck(fx.d.dcalls == 2u, "确实下发了 2 段（第 1 段成功、第 2 段超时）");
    dcheck(r.runs == 1u, "只有第 1 段算「已下发」（runs == 1）");
    dcheck(r.clusters == 2u,
           "② clusters 只等于成功段之和（2 簇），**不含**失败的 40-41");
    dcheck(r.sectors == 2u * S2_CLUSTER_SECTORS, "sectors 同样只含成功段（16 扇区）");
    dcheck(r.skipped == 0u, "越界跳过数为 0（本用例没有越界簇）");
    dcheck(r.clusters + r.skipped != 4u,
           "③ clusters + skipped **不**守恒于 count —— 失败段既不算丢弃也不算跳过");

    s2_close(&fx);
}

/* ------------------------------------------------------------------ */
/* 入口（由 test/test_main.c 调用）                                    */
/* ------------------------------------------------------------------ */

int stfs_test_discard_s2_run(int *out_checks)
{
    g_checks = 0;
    g_fails = 0;

    t_device_capability();
    t_hdd_behaviour_identical();
    t_cluster_merge_and_alignment();
    t_gates_and_metadata_protection();
    t_post_commit_order();
    t_clusters_error_accounting();

    if (out_checks != NULL) {
        *out_checks = g_checks;
    }
    return g_fails;
}
