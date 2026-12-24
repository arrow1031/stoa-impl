/*
 * ledger_verdict_fixture.c — 认领闸门第三段「改前 / 改后」判定的宿主对照夹具
 * ============================================================================
 * 归属：windows-driver/test/（**判据夹具**，不是交付面；驱动本体零依赖它）。
 *
 * 为什么要它：task-189 把驱动里手解总账的 `StfsWinLayoutResolve`（b64c302 的
 * `stfs_win.c:18413`）换成 20 的 `ledger_parse`。换判据必须能给出「同一块盘，
 * 改前 / 改后各判什么」的表，否则"更对了"只是说法。
 *
 * 两条腿都是**真代码**，没有第三份复写：
 *   改前腿 = `old_layout_resolve.inc`：由 `ledger_verdict_fixture.py` 从
 *            `git show <rev>:windows-driver/stfs_win.c` **机械抽出**的原函数
 *            （一字不改，只给宿主垫片 WinRawIo / Rtl* / Interlocked* / StfsWinCrc32c）；
 *   改后腿 = 20 的真实入口 `stfs_sp_get_safepath_v1()->ledger_parse()`。
 *            05 的 `ea_kernel_ledger_parse()`（驱动经内核表调的就是它）只是把这个
 *            出参逐字段搬进内核镜像，**不加任何判据** ⇒ 本夹具的改后腿与驱动同语义。
 *
 * 样本 = 20 的合法卷夹具（verify/fixtures/stfs_fixture.h，128 MiB）+ 16 种破坏。
 * 破坏分两类，别混：
 *   ① 只坏主副本 ⇒ 检验**降级**那条路（副副本还在，库会自愈式改用副副本）；
 *   ② 主副同坏   ⇒ 检验**字段判据本身**（库没有降级余地，判的就是这条记录）。
 * 只坏主副本的样本上"改后放行"不等于判据变松：那是库的降级语义，旧码没有这条路。
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_device.h"   /* 20 的合法卷镜像/设备；连带 safepath.h stfs_disk_layout.h stfs_fixture.h */

/* ── 改前代码的宿主垫片：只补类型与内核运行时，**不改那 63 行** ───────────── */
typedef unsigned char      UCHAR;
typedef unsigned int       ULONG;
typedef unsigned long long ULONG64;
typedef long long          LONG64;
typedef int                LONG;
typedef unsigned char      BOOLEAN;
typedef int                NTSTATUS;
#define TRUE  1
#define FALSE 0
#define VOID void
#define NT_SUCCESS(s) ((s) >= 0)
#define RtlZeroMemory(p, n)   memset((p), 0, (size_t)(n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (size_t)(n))
#define STFS_WIN_DISK_FORMAT_VERSION 2u

/* 物理设备句柄：改前代码只把它原样传给 WinRawIo，故取不透明指针。 */
typedef struct fixture_phys { int opaque; } fixture_phys_t;
typedef fixture_phys_t *PDEVICE_OBJECT;

static const uint8_t *g_fx_img;     /* 当前样本的 RAM 镜像 */
static uint64_t       g_fx_sectors; /* 当前样本的"介质"扇区数（读越界按介质说话） */

static NTSTATUS WinRawIo(BOOLEAN write, PDEVICE_OBJECT phys, void *buf, ULONG64 lba,
                         ULONG count, ULONG secsz, ULONG64 maxSec, ULONG timeoutMs,
                         uint32_t *sd, uint32_t *to, void *irp)
{
    (void)write; (void)phys; (void)secsz; (void)maxSec; (void)timeoutMs; (void)irp;
    if (sd != NULL) { *sd = 0u; }
    if (to != NULL) { *to = 0u; }
    if (buf == NULL || count == 0u || g_fx_img == NULL) { return -1; }
    if (lba >= g_fx_sectors || (uint64_t)count > g_fx_sectors - lba) { return -1; }
    memcpy(buf, g_fx_img + (size_t)(lba * 512ull), (size_t)count * 512u);
    if (sd != NULL) { *sd = count; }
    return 0;
}

/* 与驱动同形：只做类型收窄的薄包装（唯一实现仍在 20 的 stfs_sp_crc32c）。 */
static ULONG StfsWinCrc32c(const UCHAR *p, ULONG n)
{
    return (ULONG)stfs_sp_crc32c((const uint8_t *)p, (size_t)n);
}

static void StfsWinDiagFlushKey(const wchar_t *key, ULONG value)
{
    (void)key; (void)value;   /* 诊断通道在宿主不存在：改前腿只判，不落键 */
}

static LONG InterlockedExchange(volatile LONG *p, LONG v)
{
    LONG old = *p;
    *p = v;
    return old;
}

static LONG64 InterlockedCompareExchange64(volatile LONG64 *p, LONG64 exchange, LONG64 comparand)
{
    LONG64 old = *p;
    if (old == comparand) { *p = exchange; }
    return old;
}

static void InterlockedExchange64(volatile LONG64 *p, LONG64 v)
{
    *p = v;
}

/* ★ 改前腿：抽出来的 b64c302 原文（STFS_WIN_LAYOUT + g_layout_* + StfsWinLayoutResolve）。 */
#include "old_layout_resolve.inc"

/* ── 镜像里的两处总账 ────────────────────────────────────────────────── */
static uint8_t *prim(uint8_t *img) { return img + (size_t)((uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA * 512ull); }
static uint8_t *sec(uint8_t *img)  { return img + (size_t)((uint64_t)TD_SECONDARY_LBA * 512ull); }

static stfs_disk_ledger_t ld_get(const uint8_t *p)
{
    stfs_disk_ledger_t l;

    memcpy(&l, p, sizeof(l));
    return l;
}

static void ld_put(uint8_t *p, stfs_disk_ledger_t l) { memcpy(p, &l, sizeof(l)); }

/* 按**库的结构定义**重算 CRC（模拟"记录自洽，只是内容不是本版写下的"）。 */
static void ld_fix_crc(uint8_t *p)
{
    stfs_disk_ledger_t l = ld_get(p);

    l.crc32c = stfs_sp_crc32c(p, offsetof(stfs_disk_ledger_t, crc32c));
    ld_put(p, l);
}

/* ── 破坏动作：作用在一份 512 B 总账扇区上 ─────────────────────────────── */
typedef void (*ld_mut_fn)(stfs_disk_ledger_t *l);

static void f_noop(stfs_disk_ledger_t *l)     { (void)l; }
static void f_txn(stfs_disk_ledger_t *l)      { l->txn_id ^= 1ull; }
static void f_zero(stfs_disk_ledger_t *l)     { memset(l, 0, sizeof(*l)); }
static void f_ssz112(stfs_disk_ledger_t *l)   { l->struct_size = 112u; }
static void f_ver3(stfs_disk_ledger_t *l)     { l->version = 3u; }
static void f_res0(stfs_disk_ledger_t *l)     { l->reserved0 = 7u; }
static void f_fminor2(stfs_disk_ledger_t *l)  { l->format_minor = 2u; }
static void f_btlba(stfs_disk_ledger_t *l)    { l->boot_table_lba = 999ull; }
static void f_seclba(stfs_disk_ledger_t *l)   { l->secondary_lba = (uint64_t)TD_SECONDARY_LBA + 1ull; }
static void f_btbackup(stfs_disk_ledger_t *l) { l->boot_table_backup_lba = (uint64_t)TD_BT_BACKUP_LBA + 2ull; }
static void f_clus(stfs_disk_ledger_t *l)     { l->cluster_size = 8192u; }
static void f_bec(stfs_disk_ledger_t *l)      { l->boot_entry_count = 5u; }

static void mut_prim(uint8_t *img, ld_mut_fn f)
{
    stfs_disk_ledger_t l = ld_get(prim(img));

    f(&l);
    ld_put(prim(img), l);
}

static void mut_sec(uint8_t *img, ld_mut_fn f)
{
    stfs_disk_ledger_t l = ld_get(sec(img));

    f(&l);
    ld_put(sec(img), l);
}

static void mut_both(uint8_t *img, ld_mut_fn f)
{
    mut_prim(img, f);
    mut_sec(img, f);
}

typedef struct {
    const char *name;
    void      (*where)(uint8_t *img, ld_mut_fn f);
    ld_mut_fn   f;
    int         fix_crc;      /* 1 = 破坏后重算 CRC ⇒ 记录自洽，判据只能看字段本身 */
    uint64_t    part_override;/* 0 = 128 MiB；否则冒充"分区这么小" */
    const char *why;
} fx_sample_t;

static const fx_sample_t g_samples[] = {
    /* ① 降级路径：只坏主副本 / 只坏副副本 / 主副同坏 */
    { "healthy",            mut_prim, f_noop, 0, 0,      "合法卷（对照组）" },
    { "prim_bad",           mut_prim, f_txn,  0, 0,      "主副本 CRC 不过，副副本完好" },
    { "both_bad",           mut_both, f_txn,  0, 0,      "主+副皆不可信" },
    { "both_zero",          mut_both, f_zero, 0, 0,      "未格式化（主副都无魔数）" },
    { "sec_bad_only",       mut_sec,  f_txn,  0, 0,      "只有副副本坏，主副本可用" },
    { "prim_bad_smallpart", mut_prim, f_txn,  0, 100000, "主副本坏 + 分区过小（副总账无立足区）" },
    /* ② 字段判据：主副同坏且 CRC 自洽 ⇒ 判的就是这条记录本身 */
    { "ssz112",             mut_both, f_ssz112,   1, 0,  "自述 112 B（未来格式）" },
    { "ver3",               mut_both, f_ver3,     1, 0,  "version=3（未知版本）" },
    { "reserved0_7",        mut_both, f_res0,     1, 0,  "reserved0≠0（布局要求 0）" },
    { "format_minor_2",     mut_both, f_fminor2,  1, 0,  "format_minor=2（未知次版本）" },
    { "btlba_999",          mut_both, f_btlba,    1, 0,  "引导表 LBA ≠ 布局常量" },
    { "seclba_odd",         mut_both, f_seclba,   1, 0,  "副总账 LBA 不在 1024 对齐格点" },
    { "btbackup_wrong",     mut_both, f_btbackup, 1, 0,  "副引导表 ≠ 副总账 + 总账区" },
    { "clus8192",           mut_both, f_clus,     1, 0,  "簇大小不在 {4096,16384,65536}" },
    { "bec5",               mut_both, f_bec,      1, 0,  "引导表项数 > 4" },
    /* ③ 同一条"收紧"判据，只在主副本上 ⇒ 两腿都过，但**理由不同** */
    { "seclba_odd_primovn", mut_prim, f_seclba,   1, 0,  "副总账 LBA 错位（只有主副本）" },
};

static const char *rc_name(stfs_status_t rc)
{
    switch ((int)rc) {
    case 0:   return "OK";
    case -4:  return "NOT_SUPPORTED";
    case -5:  return "VERSION_MISMATCH";
    case -6:  return "CORRUPT";
    case -11: return "STRUCT_SIZE_INVALID";
    case -100: return "LEDGER_PRIMARY_CORRUPT";
    case -101: return "LEDGER_SECONDARY_CORRUPT";
    default:  return "other";
    }
}

int main(void)
{
    stfs_safepath_v1_t sp;
    size_t i;
    int mismatch = 0;

    memset(&sp, 0, sizeof(sp));
    sp.struct_size = (uint32_t)sizeof(sp);
    if (stfs_sp_get_safepath_v1(&sp) != STFS_OK || sp.ledger_parse == NULL) {
        printf("FATAL: 20 的 safepath 表取不到（ledger_parse=NULL）\n");
        return 2;
    }
    printf("%-18s %3s %3s %-24s %4s  %-28s %s\n",
           "sample", "old", "new", "lib_rc", "fsec", "ledger-on-disk", "old-diag");
    for (i = 0u; i < sizeof(g_samples) / sizeof(g_samples[0]); i++) {
        const fx_sample_t *s = &g_samples[i];
        test_device_t td;
        stfs_safe_context_t ctx;
        stfs_safe_ledger_result_t lr;
        STFS_WIN_LAYOUT lay;
        stfs_disk_ledger_t disk;
        uint64_t part;
        stfs_status_t rc;
        fixture_phys_t tag;
        int old_ok;

        if (td_init(&td, (uint64_t)TD_VOLUME_SECTORS) != STFS_OK) {
            printf("FATAL: td_init 失败\n");
            return 2;
        }
        td_build_volume(&td);
        s->where(td.image, s->f);
        if (s->fix_crc) { ld_fix_crc(prim(td.image)); ld_fix_crc(sec(td.image)); }
        part = (s->part_override != 0ull) ? s->part_override : (uint64_t)TD_VOLUME_SECTORS;
        if (s->part_override != 0ull) { td.sectors = s->part_override; }
        disk = ld_get(prim(td.image));

        /* 改前腿：b64c302 的 StfsWinLayoutResolve 原文 */
        g_fx_img = td.image;
        g_fx_sectors = (uint64_t)TD_VOLUME_SECTORS;
        memset(&lay, 0, sizeof(lay));
        (void)StfsWinLayoutResolve(&tag, 0ull, part, (uint64_t)TD_VOLUME_SECTORS, &lay);
        old_ok = (lay.valid != 0u) ? 1 : 0;

        /* 改后腿：20 的 ledger_parse（驱动经内核表调的就是它） */
        td_mk_ctx(&td, &ctx);
        memset(&lr, 0, sizeof(lr));
        lr.struct_size = (uint32_t)sizeof(lr);
        rc = sp.ledger_parse(&ctx, &lr);

        printf("%-18s %3d %3d %-24s %4d  ssz=%u ver=%u clus=%u bec=%u r0=%u fm=%u  "
               "formula_ok=%u in_bounds=%u delta=%llu\n",
               s->name, old_ok, (rc == STFS_OK) ? 1 : 0, rc_name(rc), (int)lr.from_secondary,
               disk.struct_size, disk.version, disk.cluster_size, disk.boot_entry_count,
               disk.reserved0, disk.format_minor,
               lay.formula_ok, lay.in_bounds, (unsigned long long)lay.delta_sectors);
        if (old_ok != ((rc == STFS_OK) ? 1 : 0)) { mismatch++; }
        td_free(&td);
    }
    printf("\n%d / %d 个样本改前/改后结论不同（逐条理由见 docs/LEDGER-SINGLE-AUTHORITY-2026-12-16.md）\n",
           mismatch, (int)(sizeof(g_samples) / sizeof(g_samples[0])));
    return 0;
}
