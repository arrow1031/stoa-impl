#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_rddedup.py -- task-87 S1b read dedup (same (dev_off,len) once per library call).

Production code under test (mechanically sliced from windows-driver/stfs_win.c):
  StfsWinQioDedupClear / StfsWinLibCallEnter / StfsWinQioDedupLookup /
  StfsWinQioDedupStore / StfsWinQioDedupInvalidate / WinRead / WinWrite
plus the STFS_WIN_QIO / STFS_WIN_QIO_DEDUP typedefs and STFS_WIN_RD_DEDUP_* macros (copied verbatim).

Judges:
  1. Runtime (sliced production WinRead with a mock device):
     - one library call with the real r4k device-read sequence (captured from tools/build/stfs_io_trace.exe):
       dedup off => 6 device reads / 0 hits; dedup on => 4 device reads / 2 hits; returned bytes sha equal.
     - same (lba,len) twice inside one call => 1 device read + 1 hit; different len => distinct entry.
     - bind: 4 slots; 5th distinct key evicts the oldest; key > slot bytes is never cached.
     - switch off (dedup_on=0) => byte-identical old behavior (6 reads, 0 hits).
     - library-call boundary: StfsWinLibCallEnter clears; the same key read in the next call re-reads.
     - write invalidation: WinRead -> WinWrite (new bytes) -> WinRead must re-read and return new bytes.
       fresh bytes).
  2. Static gates: WinRead lookup before RdN/WinRawIo(FALSE), store only on success, WinWrite invalidate
     before WinRawIo(TRUE), every lib_lock acquire goes through StfsWinLibCallEnter, ReadDedup default 0,
     RdDedupHitN published (worker memory key), qio.dedup_buf allocated/freed, no Zw in helper bodies.
  3. --self-test: 6 mutations (drop hit reuse / drop entry clear / drop write invalidate / ignore len /
     drop worker key / drop WinWrite static gate) each turn the run red.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

import pathlib as _pl
sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir
from selftest_driver_io import find_zig, slice_function

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "windows-driver" / "stfs_win.c"
STFS_H = ROOT / "fs-api-design"

MACROS = re.compile(r"(?m)^#define STFS_WIN_RD_DEDUP_\w+\s+.*$")
QIO_TYPEDEF = re.compile(r"typedef struct STFS_WIN_QIO_DEDUP \{.*?\} STFS_WIN_QIO;", re.S)

PRELUDE = r"""
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include "stfs.h"
#include "stfs_kernel_types.h"
typedef uint8_t UCHAR;
typedef void VOID;
typedef void *PVOID;
typedef void *PDEVICE_OBJECT;
typedef uint16_t WCHAR;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef int64_t LONG64;
typedef uint64_t ULONG64;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;
typedef uint8_t BOOLEAN;
typedef int32_t NTSTATUS;
typedef uint64_t SIZE_T;
#define TRUE 1
#define FALSE 0
#define NonPagedPool 0u
#define STFS_WIN_TAG 0x1234u
#define STATUS_SUCCESS ((NTSTATUS)0L)
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))

typedef struct { int held; int acquires; } ERESOURCE;
static int mock_lock_ok = 1;
static inline LONG InterlockedIncrement(volatile LONG *p) { return ++*p; }
static inline LONG InterlockedDecrement(volatile LONG *p) { return --*p; }
static inline LONG InterlockedExchange(volatile LONG *p, LONG v) { LONG o = *p; *p = v; return o; }
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{ LONG o = *p; if (o == c) { *p = v; } return o; }
static inline LONG64 InterlockedExchangeAdd64(volatile LONG64 *p, LONG64 v)
{ LONG64 o = *p; *p += v; return o; }
static inline LONG64 InterlockedIncrement64(volatile LONG64 *p) { return ++*p; }
static inline LONG64 InterlockedCompareExchange64(volatile LONG64 *p, LONG64 v, LONG64 c)
{ LONG64 o = *p; if (o == c) { *p = v; } return o; }
static inline LONG InterlockedExchangeAdd(volatile LONG *p, LONG v) { LONG o = *p; *p += v; return o; }
static BOOLEAN ExAcquireResourceExclusiveLite(ERESOURCE *r, BOOLEAN wait)
{ (void)wait; r->acquires++; if (!mock_lock_ok) { return FALSE; } r->held = 1; return TRUE; }
static VOID ExReleaseResourceLite(ERESOURCE *r) { r->held = 0; }

/* ---- globals referenced by the sliced production functions ---- */
static volatile LONG g_io_ok_n = 0, g_io_err_n = 0;
static volatile LONG g_stfs_diag_mount = 0;
static volatile LONG g_rdr_n = 0;
static LONG g_rdr_lba[8], g_rdr_cnt[8], g_rdr_rc[8], g_rdr_w4[8];
static volatile LONG g_stfs_rd_seq = 0;
static volatile LONG g_rd_dedup_hits = 0;
static volatile LONG g_rd_hang_n = 0, g_devptr_stale = 0, g_raw_no_dev = 0;
static volatile LONG g_via_disk_n = 0;
static volatile LONG g_via_disk_abs = 0, g_ledger_via_disk = 0, g_via_disk_first4 = 0;
static volatile LONG g_led0 = 0, g_led1 = 0;
static volatile LONG64 g_io_rbytes = 0, g_io_wbytes = 0, g_io_wait_ns = 0;
static volatile LONG64 g_io_rops = 0, g_io_wops = 0, g_io_wait_ops = 0;
static volatile LONG64 g_io_wsz[5] = {0, 0, 0, 0, 0};
static volatile LONG64 g_io_wszb[5] = {0, 0, 0, 0, 0};
static ULONG64 g_io_t0_ns = 0ull;
static volatile LONG g_claim_active = 0, g_claim_byte_wrote = 0, g_raw_io_skipped = 0;
static volatile LONG64 g_real_sectors = 0;

static ULONG64 StfsWinNowNs(void) { static ULONG64 t = 0; t += 1000ull; return t; }
static void StfsWinDiagFlush(const WCHAR *name, ULONG value) { (void)name; (void)value; }
static void StfsWinDiag(const WCHAR *name, ULONG value) { (void)name; (void)value; }
static void StfsWinFmtIoNote(BOOLEAN wr, uint64_t lba, uint32_t count, NTSTATUS st, uint32_t sd, uint32_t to)
{ (void)wr; (void)lba; (void)count; (void)st; (void)sd; (void)to; }
static void StfsWinRawOobMark(uint64_t lba, uint64_t count, uint64_t sectors)
{ (void)lba; (void)count; (void)sectors; }

typedef struct STFS_WIN_DEV STFS_WIN_DEV;
struct STFS_WIN_DEV {
    PDEVICE_OBJECT disk_dev;
    ULONG64 sectors;
    ULONG64 disk_sectors;
    ULONG sector_size;
    uint32_t via_disk;
    volatile LONG pnp_state;
    volatile LONG raw_io_blocked;
    uint64_t io_reads, io_writes;
    ERESOURCE lib_lock;
    STFS_WIN_QIO qio;
    /* [2026-12-19] 补：FUA/commit-LBA 判据用到的字段（驱动后来有了这些） */
    uint64_t ledger_sec_lba;
    int fua_commit;
    int fua_cap_ok;
    ULONG fua_bus_type;
};
static PDEVICE_OBJECT mock_pick_dev = (PDEVICE_OBJECT)0x1;
static PDEVICE_OBJECT StfsWinPickPhys(STFS_WIN_DEV *d, ULONG64 lba, ULONG64 *out_lba, ULONG *out_pick)
{ (void)d; if (out_lba) { *out_lba = lba; } if (out_pick) { *out_pick = 1u; } return mock_pick_dev; }
static void WinTrimResolveForWrite(STFS_WIN_DEV *d, uint64_t lba, uint32_t count)
{ (void)d; (void)lba; (void)count; }

/* ---- mock physical disk ---- */
#define MOCK_DISK_SECTORS 140000u
static uint8_t *g_disk;
static uint32_t g_io_reads_dev, g_io_writes_dev, g_io_calls_dev;
static void mock_disk_reset(void)
{
    uint64_t i;
    if (g_disk == NULL) { g_disk = (uint8_t *)malloc((size_t)MOCK_DISK_SECTORS * 512u); }
    for (i = 0; i < (uint64_t)MOCK_DISK_SECTORS * 512u; i++) {
        g_disk[i] = (uint8_t)((i * 131u + (i >> 8) * 7u + 0x5Au) & 0xFFu);
    }
    g_io_reads_dev = 0; g_io_writes_dev = 0; g_io_calls_dev = 0;
}
static NTSTATUS WinRawIo(BOOLEAN Write, PDEVICE_OBJECT Target, PVOID Buffer, ULONG64 lba,
                         uint32_t count, ULONG SectorSize, uint64_t sectors,
                         uint32_t BudgetMs, uint32_t *sectors_done, uint32_t *timed_out,
                         STFS_WIN_DEV *vol, BOOLEAN Durable)
{
    (void)Target; (void)SectorSize; (void)BudgetMs; (void)vol; (void)Durable;
    if (lba + count > sectors || count == 0u) { return (NTSTATUS)0xC0000001L; }
    if (Write) { memcpy(g_disk + (size_t)lba * 512u, Buffer, (size_t)count * 512u); g_io_writes_dev++; }
    else { memcpy(Buffer, g_disk + (size_t)lba * 512u, (size_t)count * 512u); g_io_reads_dev++; }
    g_io_calls_dev++;
    if (sectors_done) { *sectors_done = count; }
    if (timed_out) { *timed_out = 0u; }
    return STATUS_SUCCESS;
}

/* [2026-12-19] 驱动后来引用的 helper / 全局（补进 prelude，否则摘出的函数编译不过）：
 *   StfsWinBytesOfSectors / StfsWinSectorsFit / StfsWinSectorsToBytes —— 扇区换算的薄包装
 *   （真身经 g_geo_ops）；这里是 stub：512 B/扇区 + 上界判。
 *   StfsWinIsCommitLba / StfsWinFuaGate / g_fua_skip_n —— FUA/commit-LBA 判据。 */
static volatile LONG g_fua_skip_n = 0;
static int StfsWinBytesOfSectors(uint64_t sectors, uint64_t *out_bytes)
{ if (out_bytes == NULL) { return 0; } *out_bytes = sectors * 512ull; return 1; }
static int StfsWinSectorsFit(uint64_t lba, uint64_t count, uint64_t capacity)
{ return (lba + count <= capacity) ? 1 : 0; }
static uint64_t StfsWinSectorsToBytes(uint64_t sectors) { return sectors * 512ull; }
static BOOLEAN StfsWinIsCommitLba(const STFS_WIN_DEV *d, uint64_t lba, uint32_t count)
{
    if (count != 1u) { return FALSE; }
    if (lba == 65536ull) { return TRUE; }
    if (d != NULL && d->ledger_sec_lba != 0ull && lba == d->ledger_sec_lba) { return TRUE; }
    return FALSE;
}
static BOOLEAN StfsWinFuaGate(const STFS_WIN_DEV *d)
{
    if (d == NULL) { return FALSE; }
    if (d->fua_commit == 0) { return FALSE; }
    if (d->fua_cap_ok == 0) { return FALSE; }
    if (!(d->fua_bus_type == 3u || d->fua_bus_type == 11u || d->fua_bus_type == 17u)) { return FALSE; }
    return TRUE;
}
"""

TEST = r"""
static int g_checks, g_fails;
#define TCHECK(c) do { g_checks++; if (!(c)) { g_fails++; printf("  FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static uint64_t fnv1a(const uint8_t *p, size_t n)
{
    uint64_t h = 1469598103934665603ull; size_t i;
    for (i = 0; i < n; i++) { h ^= (uint64_t)p[i]; h *= 1099511628211ull; }
    return h;
}

/* the real r4k device-read sequence from tools/build/stfs_io_trace.exe r4k -S (6 ops, one library call) */
typedef struct { uint64_t lba; uint32_t cnt; } RDOP;
static const RDOP k_r4k[6] = {
    { 69545ull, 16u }, { 69545ull, 16u }, { 69561ull, 8u },
    { 69537ull, 8u }, { 69537ull, 8u }, { 67473ull, 128u }
};

static void setup_dev(STFS_WIN_DEV *d, uint8_t *pool, uint32_t slot_bytes, uint32_t on)
{
    memset(d, 0, sizeof(*d));
    d->sectors = (uint64_t)MOCK_DISK_SECTORS;
    d->disk_sectors = (uint64_t)MOCK_DISK_SECTORS;
    d->sector_size = 512u;
    d->via_disk = 1u;
    d->disk_dev = (PDEVICE_OBJECT)0x1;
    d->pnp_state = 0;
    d->qio.dedup_buf = pool;
    d->qio.dedup_slot_bytes = slot_bytes;
    d->qio.dedup_on = on;
    StfsWinQioDedupClear(&d->qio);
    g_rd_dedup_hits = 0;
}

static stfs_status_t do_read(STFS_WIN_DEV *d, uint64_t lba, uint32_t cnt, uint8_t *buf)
{
    stfs_kernel_device_t dev;
    uint32_t sd = 0u, to = 0u;
    memset(&dev, 0, sizeof(dev));
    dev.cookie = d;
    return WinRead(&dev, lba, cnt, buf, 100u, &sd, &to);
}

static stfs_status_t do_write(STFS_WIN_DEV *d, uint64_t lba, uint32_t cnt, const uint8_t *buf)
{
    stfs_kernel_device_t dev;
    uint32_t sd = 0u, to = 0u;
    memset(&dev, 0, sizeof(dev));
    dev.cookie = d;
    return WinWrite(&dev, lba, cnt, buf, 100u, &sd, &to);
}

static int run_r4k(STFS_WIN_DEV *d, uint64_t *out_hash, uint32_t *out_reads, uint32_t *out_hits)
{
    uint8_t buf[128u * 512u];
    uint64_t h = 1469598103934665603ull;
    int i, rc_ok = 1;
    g_io_reads_dev = 0; g_io_writes_dev = 0; g_io_calls_dev = 0; g_rd_dedup_hits = 0;
    StfsWinLibCallEnter(d, TRUE);
    for (i = 0; i < 6; i++) {
        uint32_t n = k_r4k[i].cnt * 512u;
        stfs_status_t rc;
        memset(buf, 0, sizeof(buf));
        rc = do_read(d, k_r4k[i].lba, k_r4k[i].cnt, buf);
        if (rc != STFS_OK) { rc_ok = 0; break; }
        {
            uint64_t hi = fnv1a(buf, (size_t)n);
            h = h ^ (hi + (uint64_t)i * 0x9E3779B97F4A7C15ull) + (h << 6) + (h >> 2);
        }
    }
    *out_hash = h; *out_reads = g_io_reads_dev; *out_hits = (uint32_t)g_rd_dedup_hits;
    return rc_ok;
}

int main(void)
{
    STFS_WIN_DEV d;
    static uint8_t pool[4u * 8192u];
    static uint8_t a[65536], b[65536], w[65536];
    uint64_t h_off = 0, h_on = 0;
    uint32_t r_off = 0, r_on = 0, hits_off = 0, hits_on = 0;
    int i;

    mock_disk_reset();

    /* 1. real r4k sequence, one library call: off vs on, same bytes (sha), reads drop, hits=2 */
    setup_dev(&d, pool, 8192u, 0u);
    TCHECK(run_r4k(&d, &h_off, &r_off, &hits_off) == 1);
    setup_dev(&d, pool, 8192u, 1u);
    TCHECK(run_r4k(&d, &h_on, &r_on, &hits_on) == 1);
    printf("  r4k replay: off dev_reads=%u hits=%u | on dev_reads=%u hits=%u\n",
           r_off, hits_off, r_on, hits_on);
    TCHECK(r_off == 6u && hits_off == 0u);
    TCHECK(r_on == 4u && hits_on == 2u);
    TCHECK(h_on == h_off);                       /* returned bytes identical (sha unchanged) */

    /* 2. same key twice in one call => 1 device read + 1 hit; bytes match device */
    setup_dev(&d, pool, 8192u, 1u);
    mock_disk_reset();
    StfsWinLibCallEnter(&d, TRUE);
    memset(a, 0, sizeof(a)); memset(b, 0, sizeof(b));
    TCHECK(do_read(&d, 100ull, 8u, a) == STFS_OK);
    TCHECK(do_read(&d, 100ull, 8u, b) == STFS_OK);
    TCHECK(g_io_reads_dev == 1u && g_rd_dedup_hits == 1);
    TCHECK(memcmp(a, b, 4096u) == 0);
    TCHECK(memcmp(a, g_disk + 100ull * 512u, 4096u) == 0);
    /* different len at same lba => must NOT hit (len is part of the key) */
    TCHECK(do_read(&d, 100ull, 4u, b) == STFS_OK);
    TCHECK(g_io_reads_dev == 2u && g_rd_dedup_hits == 1);

    /* 3. bound: 4 slots, 5th distinct key evicts the oldest; >slot bytes never cached */
    setup_dev(&d, pool, 8192u, 1u);
    mock_disk_reset();
    StfsWinLibCallEnter(&d, TRUE);
    for (i = 0; i < 4; i++) { TCHECK(do_read(&d, 200ull + (uint64_t)i, 8u, a) == STFS_OK); }
    TCHECK(g_io_reads_dev == 4u);
    TCHECK(do_read(&d, 204ull, 8u, a) == STFS_OK);          /* 5th evicts slot of 200 */
    TCHECK(g_io_reads_dev == 5u);
    TCHECK(do_read(&d, 200ull, 8u, a) == STFS_OK);          /* evicted => miss */
    TCHECK(g_io_reads_dev == 6u);
    TCHECK(do_read(&d, 204ull, 8u, a) == STFS_OK);          /* still cached => hit */
    TCHECK(g_io_reads_dev == 6u && g_rd_dedup_hits == 1);
    TCHECK(do_read(&d, 300ull, 128u, a) == STFS_OK);        /* 64 KiB > slot => not cached */
    TCHECK(do_read(&d, 300ull, 128u, a) == STFS_OK);
    TCHECK(g_io_reads_dev == 8u && g_rd_dedup_hits == 1);

    /* 4. switch off: dedup_on=0 => zero hits, every read goes to device */
    setup_dev(&d, pool, 8192u, 0u);
    mock_disk_reset();
    StfsWinLibCallEnter(&d, TRUE);
    TCHECK(do_read(&d, 500ull, 8u, a) == STFS_OK);
    TCHECK(do_read(&d, 500ull, 8u, b) == STFS_OK);
    TCHECK(g_io_reads_dev == 2u && g_rd_dedup_hits == 0);
    TCHECK(memcmp(a, b, 4096u) == 0);

    /* 5. library-call boundary: entering a new call clears the table */
    setup_dev(&d, pool, 8192u, 1u);
    mock_disk_reset();
    StfsWinLibCallEnter(&d, TRUE);
    TCHECK(do_read(&d, 600ull, 8u, a) == STFS_OK);
    TCHECK(do_read(&d, 600ull, 8u, b) == STFS_OK);
    TCHECK(g_io_reads_dev == 1u && g_rd_dedup_hits == 1);
    StfsWinLibCallEnter(&d, TRUE);                          /* next library call */
    TCHECK(do_read(&d, 600ull, 8u, a) == STFS_OK);
    TCHECK(g_io_reads_dev == 2u && g_rd_dedup_hits == 1);    /* boundary cleared => miss */

    /* 6. write invalidates: read -> write new bytes -> read must re-read and see new bytes */
    setup_dev(&d, pool, 8192u, 1u);
    mock_disk_reset();
    StfsWinLibCallEnter(&d, TRUE);
    TCHECK(do_read(&d, 700ull, 8u, a) == STFS_OK);
    TCHECK(do_read(&d, 700ull, 8u, b) == STFS_OK);
    TCHECK(g_io_reads_dev == 1u && g_rd_dedup_hits == 1);
    memset(w, 0xA5, sizeof(w));
    TCHECK(do_write(&d, 700ull, 8u, w) == STFS_OK);
    TCHECK(do_read(&d, 700ull, 8u, a) == STFS_OK);
    TCHECK(g_io_reads_dev == 2u && g_rd_dedup_hits == 1);    /* invalidated => user read */
    TCHECK(memcmp(a, w, 4096u) == 0);                        /* fresh bytes, not stale cache */

    printf("RDDEDUP checks=%d fails=%d\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
"""


def product_bits(source: str) -> list[str]:
    macros = MACROS.findall(source)
    if len(macros) < 3:
        raise RuntimeError("RDDEDUP macros missing in source: found %d" % len(macros))
    m = QIO_TYPEDEF.search(source)
    if not m:
        raise RuntimeError("STFS_WIN_QIO typedefs missing in source")
    return macros + [m.group(0)]


def build_and_run(source: str, tmp: Path, name: str, zig: Path, mutate_name=None, mutate=None) -> int:
    src = source
    if mutate is not None:
        old, new = mutate
        if src.count(old) != 1:
            raise RuntimeError("mutation anchor not unique: " + mutate_name)
        src = src.replace(old, new)
    pre_head, pre_tail = PRELUDE.split("/* ---- globals referenced", 1)
    pre_tail = "/* ---- globals referenced" + pre_tail
    parts = [pre_head]
    parts += product_bits(src)
    parts += [pre_tail]
    for fn in ("StfsWinQioDedupClear", "StfsWinLibCallEnter", "StfsWinQioDedupLookup",
               "StfsWinQioDedupStore", "StfsWinQioDedupInvalidate", "WinRead", "WinWrite"):
        sl = slice_function(src, fn)
        if sl is None:
            raise RuntimeError("missing production function " + fn)
        parts += ['\n#line %d "production-stfs_win.c"\n' % sl.line, sl.text]
    parts += [TEST]
    cpath = tmp / (name + ".c")
    exe = tmp / (name + ".exe")
    cpath.write_text("\n".join(parts), encoding="utf-8")
    c = subprocess.run([str(zig), "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-unused-variable", "-Wno-unused-but-set-variable",
                        "-I", str(STFS_H), str(cpath), "-o", str(exe)],
                       capture_output=True, text=True)
    if c.returncode:
        raise RuntimeError("compile failure (" + name + "):\n" + c.stderr)
    p = subprocess.run([str(exe)], capture_output=True, text=True)
    sys.stdout.write(name + ": " + p.stdout.strip().replace("\n", " | ") +
                     (" [stderr=" + p.stderr.strip() + "]" if p.stderr.strip() else "") +
                     " rc=" + str(p.returncode) + "\n")
    return p.returncode


def _body(text: str, name: str) -> str:
    sl = slice_function(text, name)
    if sl is None:
        raise RuntimeError("missing " + name)
    return sl.text


def static_gates(source: str) -> list[str]:
    bad: list[str] = []
    rd = _body(source, "WinRead")
    wr = _body(source, "WinWrite")
    ent = _body(source, "StfsWinLibCallEnter")
    helpers = "\n".join([_body(source, "StfsWinQioDedupClear"), _body(source, "StfsWinQioDedupLookup"),
                         _body(source, "StfsWinQioDedupStore"), _body(source, "StfsWinQioDedupInvalidate"),
                         ent])
    i_lookup = rd.find("StfsWinQioDedupLookup(&d->qio")
    i_store = rd.find("StfsWinQioDedupStore(&d->qio")
    i_rdsink = rd.find('StfsWinDiagFlush(L"RdN"')
    i_raw = rd.find("WinRawIo(FALSE")
    i_succ = rd.find("d->io_reads +=")
    if i_lookup < 0:
        bad.append("WinRead missing StfsWinQioDedupLookup")
    if i_raw < 0:
        bad.append("WinRead missing WinRawIo(FALSE")
    if i_lookup >= 0 and i_raw >= 0 and not (i_lookup < i_raw):
        bad.append("WinRead lookup must run BEFORE WinRawIo(FALSE (dedup before device I/O)")
    if i_rdsink >= 0 and i_lookup >= 0 and not (i_lookup < i_rdsink):
        bad.append("WinRead RdN(device read counter) must be after the dedup hit return")
    if i_store < 0 or i_succ < 0 or not (i_store > i_succ):
        bad.append("WinRead must store only on the success path (after d->io_reads +=)")
    if "g_rd_dedup_hits" not in rd:
        bad.append("WinRead hit branch must increment g_rd_dedup_hits")
    if "dedup_on != 0u" not in rd:
        bad.append("WinRead dedup path must be gated by dedup_on (switch off = old behavior)")
    if "StfsWinQioDedupInvalidate(&d->qio)" not in wr:
        bad.append("WinWrite missing StfsWinQioDedupInvalidate")
    elif wr.find("StfsWinQioDedupInvalidate(&d->qio)") > wr.find("WinRawIo(TRUE"):
        bad.append("WinWrite must invalidate BEFORE WinRawIo(TRUE")
    if "ExAcquireResourceExclusiveLite(&d->lib_lock" not in ent:
        bad.append("StfsWinLibCallEnter must acquire lib_lock")
    if "StfsWinQioDedupClear(&d->qio)" not in ent:
        bad.append("StfsWinLibCallEnter must clear qio.dedup on entry")
    if source.count("ExAcquireResourceExclusiveLite(&d->lib_lock") != 1:
        bad.append("all lib_lock acquires must go through StfsWinLibCallEnter (found extra direct acquire)")
    if 'L"ReadDedup", 0u' not in source:
        bad.append('ReadDedup switch must default to 0 (Parameters\\ReadDedup)')
    if 'StfsWinDiag(L"RdDedupHitN"' not in source:
        bad.append("RdDedupHitN must be published (worker memory key)")
    if "d->qio.dedup_buf = (uint8_t *)ExAllocatePoolWithTag" not in source:
        bad.append("qio.dedup_buf must be allocated")
    if "ExFreePoolWithTag(d->qio.dedup_buf" not in source:
        bad.append("qio.dedup_buf must be freed")
    if "Zw" in helpers:
        bad.append("dedup helpers must not introduce any Zw call")
    return bad


MUTANTS = [
    ("m1_no_hit_reuse", "drop hit reuse (lookup never hit)",
     ("StfsWinQioDedupLookup(&d->qio, lba, count, buf) != 0u", "0u != 0u")),
    ("m2_no_call_clear", "drop clear on library-call entry",
     ("    if (got != FALSE && d->qio.dedup_on != 0u) {\n        StfsWinQioDedupClear(&d->qio);\n    }\n",
      "    if (got != FALSE && d->qio.dedup_on != 0u) {\n    }\n")),
    ("m3_no_wr_invalidate", "drop write invalidation",
     ("    StfsWinQioDedupInvalidate(&d->qio);\n", "    /* mutant: no invalidate */\n")),
    ("m4_ignore_len", "lookup ignores len (hit on same lba any length)",
     ("q->dedup[i].off == off && q->dedup[i].len == len", "q->dedup[i].off == off")),
]

STATIC_MUTANTS = [
    ("s1_drop_worker_key", "StfsWinDiag(L\"RdDedupHitN\"", "StfsWinDiag(L\"RdDedupHitX\""),
    ("s2_drop_wr_gate", "    StfsWinQioDedupInvalidate(&d->qio);\n", ""),
    ("s3_default_on", 'L"ReadDedup", 0u', 'L"ReadDedup", 1u'),
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    source = SRC.read_text(encoding="utf-8")
    zig = find_zig()
    if not zig:
        print("FAIL: zig not found")
        return 1
    gates = static_gates(source)
    if gates:
        for g in gates:
            print("  [FAIL] " + g)
        print("SUMMARY selftest_rddedup verdict=FAIL gates=%d" % len(gates))
        return 1
    print("RDDEDUP static gates: OK")
    with _tmpdir.tmpdir(prefix="selftest_rddedup_") as tmp:
        rc = build_and_run(source, tmp, "real", zig)
        if rc != 0:
            print("SUMMARY selftest_rddedup verdict=FAIL (runtime)")
            return 1
        if args.self_test:
            caught = 0
            for name, desc, mut in MUTANTS:
                try:
                    mrc = build_and_run(source, tmp, name, zig, name, mut)
                except RuntimeError as e:
                    print("  [FAIL] mutation %s failed to build: %s" % (name, e))
                    return 1
                if mrc == 0:
                    print("  [FAIL] surviving mutation: %s (%s)" % (name, desc))
                    return 1
                caught += 1
            for name, old, new in STATIC_MUTANTS:
                if source.count(old) < 1:
                    print("  [FAIL] static mutation anchor missing: %s" % name)
                    return 1
                if not static_gates(source.replace(old, new)):
                    print("  [FAIL] surviving static mutation: %s" % name)
                    return 1
                caught += 1
            print("RDDEDUP mutations=%d caught=%d" % (caught, caught))
    print("SUMMARY selftest_rddedup verdict=PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
