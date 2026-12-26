#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_trim.py -- task-100 TRIM: pending-trim / DSM batching / ordering gate.

Production code under test (mechanically sliced from windows-driver/stfs_win.c):
  WinTrimClear / WinTrimDrain / WinTrimResolveForWrite / WinDeallocate
plus the file-scope trim counters and STFS_WIN_TRIM_* macros (copied verbatim from source).

Judges (each is a number, not prose):
  1. TrimEnabled==FALSE (g_cooling_trim_cap==0): WinDeallocate returns NOT_SUPPORTED,
     queues nothing, issues ZERO IOCTL (TrimSkipCap++).
  2. Batching: <1 MiB stays in the queue with zero IOCTL; reaching 2048 sectors (1 MiB)
     emits exactly ONE DSM (Action=DeviceDsmAction_Trim, 1 range for merged contiguous
     ranges) with partition-relative offset (base+lba)*512 and LengthInBytes*sectors*512.
  3. Ordering invariant: a pending range is cancelled (never trimmed) before a write
     overlaps it -- WinTrimResolveForWrite drops only overlapping entries; non-overlapping
     pending stay; cancelled sectors no longer count toward the 1 MiB threshold.
  4. Failure: DSM NOT_SUPPORTED/INVALID_PARAMETER => g_cooling_trim_off=1 permanently;
     next deallocate issues no IOCTL; never returns an error into the write path.
  5. --self-test: mutations (remove cap gate / threshold=1 / no-op overlap drop /
     drop permanent-off / change Action) must each turn the run red.
  6. Static gates (also in --self-test):
     * WinWrite body calls WinTrimResolveForWrite(d, lba, count) BEFORE WinRawIo(TRUE, ...);
     * cow.c calls stfs_st_deallocate_clusters exactly once, inside stfs_meta_object_free
       AFTER host.free_clusters, and NOT inside stfs_meta_object_release_deleted (cooling).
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
COW = ROOT / "40-元数据引擎" / "cow.c"
STFS_H = ROOT / "fs-api-design"

GLOBALS = re.compile(
    r"(?m)^static volatile (?:LONG|LONG64)\s+(?:g_trim_\w+|g_cooling_trim_(?:off|cap))\s*=\s*0;[^\n]*$")

MACROS = re.compile(r"(?m)^#define STFS_WIN_TRIM_\w+\s+.*$")

PRELUDE = r"""
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include "stfs.h"
typedef uint8_t UCHAR;
typedef void VOID;
typedef void *PVOID;
typedef void *PDEVICE_OBJECT;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef int64_t LONG64;
typedef uint64_t ULONG64;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;
typedef uint8_t BOOLEAN;
typedef int32_t NTSTATUS;
#define TRUE 1
#define FALSE 0
#define NonPagedPool 0u
#define STFS_WIN_TAG 0x1234u
#define STFS_WIN_SIO_IOBUF 4096u
#define STATUS_SUCCESS ((NTSTATUS)0L)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BBL)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000DL)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xC0000010L)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xC00000B5L)
#define STATUS_DEVICE_NOT_CONNECTED ((NTSTATUS)0xC000000EL)
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define DeviceDsmAction_Trim 1u
#define IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES 0x002D1406u
typedef struct {
    ULONG Size; ULONG Action; ULONG Flags;
    ULONG ParameterBlockOffset; ULONG ParameterBlockLength;
    ULONG DataSetRangesOffset; ULONG DataSetRangesLength;
} DEVICE_MANAGE_DATA_SET_ATTRIBUTES;
typedef struct { LONGLONG StartingOffset; ULONGLONG LengthInBytes; } DEVICE_DSM_RANGE;
static inline LONG InterlockedIncrement(volatile LONG *p) { return ++*p; }
static inline LONG InterlockedExchange(volatile LONG *p, LONG v) { LONG o = *p; *p = v; return o; }
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{ LONG o = *p; if (o == c) *p = v; return o; }
static inline LONG64 InterlockedExchangeAdd64(volatile LONG64 *p, LONG64 v)
{ LONG64 o = *p; *p += v; return o; }
static inline LONG64 InterlockedIncrement64(volatile LONG64 *p) { return ++*p; }
static PVOID ExAllocatePoolWithTag(unsigned type, size_t n, ULONG tag)
{ (void)type; (void)tag; return malloc(n); }
static void ExFreePoolWithTag(PVOID p, ULONG tag) { (void)tag; free(p); }

/* [2026-12-20] 驱动把扇区换算/分区偏移改问 geo 薄包装（StfsWinDiskLba / StfsWinBytesOfSectors，
   真身经 g_geo_ops；stfs_win.c:184/:217）—— 摘出来的 WinTrimDrain(:6241) 直接调它们。
   这里是 stub：512 B/扇区 + 分区基址加偏移，与 selftest_driver_rddedup.py 的 stub 同口径。
   没有它们时 slice 编译报 undeclared（task-2）。 */
static int StfsWinBytesOfSectors(uint64_t sectors, uint64_t *out_bytes)
{ if (out_bytes == NULL) { return 0; } *out_bytes = sectors * 512ull; return 1; }
static int StfsWinDiskLba(uint64_t part_base_lba, uint64_t lba, uint64_t *out_disk_lba)
{ if (out_disk_lba == NULL) { return 0; } *out_disk_lba = part_base_lba + lba; return 1; }

typedef struct STFS_WIN_DEV {
    uint64_t trim_lba[64];
    uint32_t trim_sectors[64];
    uint32_t trim_cnt;
    uint32_t trim_pad0;
    uint64_t trim_pending_sectors;
} STFS_WIN_DEV;

static int g_mock_io_calls;
static NTSTATUS g_mock_io_ret;
static ULONG g_mock_io_action, g_mock_io_nranges, g_mock_io_flags, g_mock_io_bad;
static ULONGLONG g_mock_io_start[8], g_mock_io_len[8];
static PDEVICE_OBJECT mock_pick_dev = (PDEVICE_OBJECT)0x1;

static PDEVICE_OBJECT StfsWinPickPhys(STFS_WIN_DEV *d, ULONG64 lba, ULONG64 *out_lba, ULONG *out_pick)
{
    (void)d;
    if (out_lba != NULL) { *out_lba = lba + 1000ull; }
    if (out_pick != NULL) { *out_pick = 1u; }
    return mock_pick_dev;
}

static NTSTATUS WinIoctlSyncIn(PDEVICE_OBJECT Target, ULONG Code, PVOID InBuf, ULONG InLen,
                               PVOID OutBuf, ULONG OutLen, ULONG BudgetMs,
                               ULONG *out_info, BOOLEAN *out_abandoned)
{
    const DEVICE_MANAGE_DATA_SET_ATTRIBUTES *in;
    const UCHAR *raw;
    ULONG i, n;

    (void)BudgetMs;
    if (out_info) { *out_info = 0u; }
    if (out_abandoned) { *out_abandoned = FALSE; }
    (void)OutBuf; (void)OutLen;
    if (Target != mock_pick_dev || Code != IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES ||
        InBuf == NULL || InLen < 32u) {
        g_mock_io_bad = 1u;
        return STATUS_INVALID_PARAMETER;
    }
    raw = (const UCHAR *)InBuf;
    in = (const DEVICE_MANAGE_DATA_SET_ATTRIBUTES *)(const void *)raw;
    if (in->Size != 28u || in->DataSetRangesOffset != 32u ||
        (in->DataSetRangesLength % 16u) != 0u ||
        InLen < 32u + in->DataSetRangesLength || (in->DataSetRangesLength / 16u) > 8u) {
        g_mock_io_bad = 1u;
        return STATUS_INVALID_PARAMETER;
    }
    g_mock_io_action = in->Action;
    g_mock_io_flags = in->Flags;
    n = in->DataSetRangesLength / 16u;
    g_mock_io_nranges = n;
    for (i = 0u; i < n; i++) {
        const DEVICE_DSM_RANGE *r = (const DEVICE_DSM_RANGE *)(const void *)(raw + 32u + i * 16u);
        g_mock_io_start[i] = (ULONGLONG)r->StartingOffset;
        g_mock_io_len[i] = (ULONGLONG)r->LengthInBytes;
    }
    g_mock_io_calls++;
    return g_mock_io_ret;
}
"""

TEST = r"""
static int g_checks;
static int g_fails;
#define TCHECK(c) do { g_checks++; if (!(c)) { g_fails++; printf("  FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static void reset_all(STFS_WIN_DEV *d)
{
    memset(d, 0, sizeof(*d));
    g_mock_io_calls = 0; g_mock_io_ret = STATUS_SUCCESS; g_mock_io_action = 0;
    g_mock_io_nranges = 0; g_mock_io_flags = 0; g_mock_io_bad = 0;
    g_trim_req_calls = 0; g_trim_req_sectors = 0; g_trim_skip_cap = 0;
    g_trim_dsm_n = 0; g_trim_dsm_sectors = 0; g_trim_cancel_n = 0;
    g_trim_cancel_sectors = 0; g_trim_drop_n = 0; g_trim_fail_n = 0;
    g_trim_fail_rc = 0; g_cooling_trim_off = 0; g_cooling_trim_cap = 0;
}

int main(void)
{
    STFS_WIN_DEV d;

    /* 1. TrimEnabled == FALSE (cap==0): no IOCTL, nothing queued, visible skip */
    reset_all(&d);
    TCHECK(WinDeallocate(&d, 10ull, 100ull) == STFS_ERR_NOT_SUPPORTED);
    TCHECK(d.trim_cnt == 0u);
    TCHECK(d.trim_pending_sectors == 0ull);
    TCHECK(g_mock_io_calls == 0);
    TCHECK(g_trim_skip_cap == 1);

    /* 2. Batching threshold = 1 MiB (2048 sectors): below -> queue only; at -> ONE DSM */
    reset_all(&d);
    g_cooling_trim_cap = 1;
    TCHECK(WinDeallocate(&d, 100ull, 512ull) == STFS_OK);
    TCHECK(d.trim_cnt == 1u && d.trim_pending_sectors == 512ull);
    TCHECK(g_mock_io_calls == 0);
    TCHECK(WinDeallocate(&d, 612ull, 1535ull) == STFS_OK);   /* contiguous merge: 2047 */
    TCHECK(d.trim_cnt == 1u && d.trim_pending_sectors == 2047ull);
    TCHECK(g_mock_io_calls == 0);                             /* still < 1 MiB */
    TCHECK(WinDeallocate(&d, 2147ull, 1ull) == STFS_OK);     /* now 2048 */
    TCHECK(g_mock_io_calls == 1);
    TCHECK(g_mock_io_bad == 0u);
    TCHECK(g_mock_io_action == DeviceDsmAction_Trim);
    TCHECK(g_mock_io_flags == 0u);
    TCHECK(g_mock_io_nranges == 1u);
    TCHECK(g_trim_dsm_n == 1 && g_trim_dsm_sectors == 2048);
    TCHECK(g_mock_io_start[0] == (ULONGLONG)(1000ull + 100ull) * 512ull);
    TCHECK(g_mock_io_len[0] == 2048ull * 512ull);
    TCHECK(d.trim_cnt == 0u && d.trim_pending_sectors == 0ull);

    /* 3. Ordering invariant: overlap write cancels pending range; others stay; no DSM */
    reset_all(&d);
    g_cooling_trim_cap = 1;
    TCHECK(WinDeallocate(&d, 200ull, 100ull) == STFS_OK);
    TCHECK(WinDeallocate(&d, 400ull, 100ull) == STFS_OK);    /* non-contiguous -> 2 entries */
    TCHECK(d.trim_cnt == 2u && d.trim_pending_sectors == 200ull);
    WinTrimResolveForWrite(&d, 250ull, 100ull);              /* overlaps 200..300 only */
    TCHECK(d.trim_cnt == 1u && d.trim_pending_sectors == 100ull);
    TCHECK(d.trim_lba[0] == 400ull && d.trim_sectors[0] == 100u);
    TCHECK(g_trim_cancel_n == 1 && g_trim_cancel_sectors == 100);
    TCHECK(g_mock_io_calls == 0);
    WinTrimResolveForWrite(&d, 0ull, 10ull);                 /* no overlap */
    TCHECK(d.trim_cnt == 1u);
    /* contiguous push to >=2048 after cancel: 100 + 2048 = 2148 -> one range at 400 */
    TCHECK(WinDeallocate(&d, 500ull, 2048ull) == STFS_OK);
    TCHECK(g_mock_io_calls == 1 && g_mock_io_nranges == 1u);
    TCHECK(g_mock_io_start[0] == (ULONGLONG)(1000ull + 400ull) * 512ull);
    TCHECK(g_mock_io_len[0] == 2148ull * 512ull);

    /* 4. Failure: NOT_SUPPORTED => permanent off; next deallocate sends nothing */
    reset_all(&d);
    g_cooling_trim_cap = 1;
    g_mock_io_ret = STATUS_NOT_SUPPORTED;
    TCHECK(WinDeallocate(&d, 0ull, 2048ull) == STFS_OK);     /* write path never fails */
    TCHECK(g_mock_io_calls == 1);
    TCHECK(g_cooling_trim_off == 1);
    TCHECK(g_trim_fail_n == 1 && g_trim_fail_rc == (LONG)STATUS_NOT_SUPPORTED);
    TCHECK(g_trim_dsm_n == 0);
    TCHECK(d.trim_cnt == 0u && d.trim_pending_sectors == 0ull);
    TCHECK(WinDeallocate(&d, 4096ull, 4096ull) == STFS_ERR_NOT_SUPPORTED);
    TCHECK(g_mock_io_calls == 1);                            /* permanently no more IOCTL */
    TCHECK(g_trim_skip_cap == 1);

    /* 4b. INVALID_PARAMETER also permanently off; generic IO error is not */
    reset_all(&d);
    g_cooling_trim_cap = 1;
    g_mock_io_ret = STATUS_INVALID_PARAMETER;
    (void)WinDeallocate(&d, 0ull, 2048ull);
    TCHECK(g_cooling_trim_off == 1);
    reset_all(&d);
    g_cooling_trim_cap = 1;
    g_mock_io_ret = STATUS_IO_TIMEOUT;
    (void)WinDeallocate(&d, 0ull, 2048ull);
    TCHECK(g_cooling_trim_off == 0);                         /* only named codes are permanent */
    TCHECK(g_trim_fail_n == 1);
    TCHECK(d.trim_cnt == 0u);

    /* 5. Invalid args: zero sectors rejected with no side effects */
    reset_all(&d);
    g_cooling_trim_cap = 1;
    TCHECK(WinDeallocate(&d, 0ull, 0ull) == STFS_ERR_INVALID_ARG);
    TCHECK(g_mock_io_calls == 0 && d.trim_cnt == 0u);

    printf("TRIM checks=%d fails=%d\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
"""


def product_bits(source: str) -> list[str]:
    g = GLOBALS.findall(source)
    m = MACROS.findall(source)
    if len(g) < 12:
        raise RuntimeError("TRIM globals missing in source: found %d" % len(g))
    if len(m) < 4:
        raise RuntimeError("TRIM macros missing in source: found %d" % len(m))
    return g + m


def build_and_run(source: str, tmp: Path, name: str, zig: Path) -> int:
    parts = [PRELUDE]
    parts += product_bits(source)
    for fn in ("WinTrimClear", "WinTrimDrain", "WinTrimResolveForWrite", "WinDeallocate"):
        sl = slice_function(source, fn)
        if sl is None:
            raise RuntimeError("missing production function " + fn)
        parts += ['\n#line %d "production-stfs_win.c"\n' % sl.line, sl.text]
    parts += [TEST]
    cpath = tmp / (name + ".c")
    exe = tmp / (name + ".exe")
    cpath.write_text("\n".join(parts), encoding="utf-8")
    c = subprocess.run([str(zig), "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-I", str(STFS_H), str(cpath), "-o", str(exe)],
                       capture_output=True, text=True)
    if c.returncode:
        raise RuntimeError("compile failure:\n" + c.stderr)
    p = subprocess.run([str(exe)], capture_output=True, text=True)
    sys.stdout.write(name + ": " + p.stdout.strip() + "\n")
    return p.returncode


def _func_body(text: str, name: str):
    m = re.search(r"(?m)^(?:static\s+)?[^\n]*\b" + re.escape(name) + r"\s*\([^;{]*\)\s*\{", text)
    if not m:
        return None
    i = text.find("{", m.start())
    depth = 0
    j = i
    while j < len(text):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[i:j + 1]
        j += 1
    return None


def static_gates(source: str, cow: str) -> list[str]:
    bad: list[str] = []
    ww = _func_body(source, "WinWrite")
    if ww is None:
        bad.append("WinWrite not found")
    else:
        gate = ww.find("WinTrimResolveForWrite(d, lba, count);")
        io = ww.find("WinRawIo(TRUE, phys")
        if gate < 0:
            bad.append("WinWrite missing WinTrimResolveForWrite gate (TRIM/write ordering hazard)")
        if io < 0:
            bad.append("WinWrite missing WinRawIo(TRUE, phys")
        if gate >= 0 and io >= 0 and gate > io:
            bad.append("WinTrimResolveForWrite must run BEFORE WinRawIo(TRUE, ...)")
    occ = cow.count("stfs_st_deallocate_clusters(")
    if occ != 1:
        bad.append("cow.c must call stfs_st_deallocate_clusters exactly once (found %d)" % occ)
    of = _func_body(cow, "stfs_meta_object_free")
    rd = _func_body(cow, "stfs_meta_object_release_deleted")
    if of is None or "stfs_st_deallocate_clusters(" not in of:
        bad.append("cow.c call not inside stfs_meta_object_free")
    else:
        fc = of.find("rc = ctx->host.free_clusters(")
        dc = of.find("stfs_st_deallocate_clusters(")
        if fc < 0 or dc < fc:
            bad.append("stfs_st_deallocate_clusters must be AFTER host.free_clusters success")
    if rd is not None and "stfs_st_deallocate_clusters(" in rd:
        bad.append("cooling path (release_deleted) must NOT call deallocate (cow.c:479 channel gate)")
    return bad


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ns = ap.parse_args()
    zig = find_zig()
    if not zig:
        raise RuntimeError("Zig required")
    source = SRC.read_text(encoding="utf-8-sig")
    cow = COW.read_text(encoding="utf-8-sig")
    with _tmpdir.tmpdir(prefix="stfs_trim_") as d:
        tmp = Path(d)
        if build_and_run(source, tmp, "real", zig) != 0:
            return 1
        bad = static_gates(source, cow)
        if bad:
            print("STATIC GATE FAIL: " + "; ".join(bad))
            return 1
        print("TRIM static gates: OK (WinWrite gate before IO; cow.c single call after free; cooling path clean)")
        if ns.self_test:
            muts = (
                ("cap_gate_removed",
                 "if (InterlockedCompareExchange(&g_cooling_trim_off, 0, 0) != 0 ||\n"
                 "        InterlockedCompareExchange(&g_cooling_trim_cap, 0, 0) == 0) {\n"
                 "        (VOID)InterlockedIncrement64(&g_trim_skip_cap);",
                 "if (InterlockedCompareExchange(&g_cooling_trim_off, 0, 0) != 0) {\n"
                 "        (VOID)InterlockedIncrement64(&g_trim_skip_cap);"),
                ("threshold_always_drain",
                 "#define STFS_WIN_TRIM_BATCH_MIN_SECTORS   2048u",
                 "#define STFS_WIN_TRIM_BATCH_MIN_SECTORS   1u"),
                ("overlap_drop_noop",
                 "if (lba < eend && elba < wend) {",
                 "if (0) { (void)eend; (void)wend;"),
                ("permanent_off_dropped",
                 "(VOID)InterlockedExchange(&g_cooling_trim_off, 1);   /* 永久关闭：不再重试 */",
                 "(VOID)0;"),
                ("wrong_dsm_action",
                 "in->Action = DeviceDsmAction_Trim;",
                 "in->Action = 0u;"),
            )
            for name, old, new in muts:
                if source.count(old) != 1:
                    raise RuntimeError("mutation anchor changed: " + name)
                if build_and_run(source.replace(old, new, 1), tmp, name, zig) == 0:
                    raise RuntimeError("surviving mutation: " + name)
            # static-gate mutations
            if not static_gates(source.replace("    WinTrimResolveForWrite(d, lba, count);\n", "", 1), cow):
                raise RuntimeError("surviving static mutation: removed WinWrite gate")
            cow_m = cow.replace("stfs_meta_object_release_deleted(stfs_meta_context_t *ctx,",
                                "stfs_meta_object_release_deleted(stfs_meta_context_t *ctx,", 1)
            # inject a deallocate call into the cooling path body (after its opening brace)
            rd = _func_body(cow, "stfs_meta_object_release_deleted")
            if rd is None or "{" not in rd:
                raise RuntimeError("cannot locate release_deleted body for mutation")
            injected = cow.replace(rd, rd.replace("{", "{\n    (void)stfs_st_deallocate_clusters(ctx->storage_handle, cluster, clusters);", 1), 1)
            if not static_gates(source, injected):
                raise RuntimeError("surviving static mutation: cooling-path deallocate")
            # swap order in object_free: deallocate before free_clusters
            of = _func_body(cow, "stfs_meta_object_free")
            if of is None:
                raise RuntimeError("cannot locate object_free body")
            # ★2026-12-20（task-2）：原在这段前面还有一段 `swapped = of.replace(...ctx->stats.clusters_freed...)`
            #   的锚点检查，但 swapped 算完从未被使用（真正的顺序变异是下面按块搬移构造的 mut_of）。
            #   codeopt S2 把 `ctx->stats.clusters_freed` 改成 `stfs_meta_ctx_i(ctx)->stats.clusters_freed`
            #   后那段死锚点先炸（RuntimeError: cannot build order-swap mutation）⇒ 删死代码，锚点由下面
            #   block_start/block_end 的检查如实报错。
            for _anchor in ("    rc = ctx->host.free_clusters(", "    /*\n     * ★task-100（TRIM）"):
                if _anchor not in of:
                    raise RuntimeError("cannot locate order-swap anchor in object_free: %r" % _anchor)
            # move the whole deallocate block before free_clusters
            block_start = of.find("    /*\n     * ★task-100（TRIM）")
            block_end = of.find("    return STFS_OK;", block_start)
            if block_start < 0 or block_end < 0:
                raise RuntimeError("cannot locate deallocate block for order-swap mutation")
            block = of[block_start:block_end]
            mut_of = of.replace(block, "", 1)
            mut_of = mut_of.replace("    rc = ctx->host.free_clusters(", block + "    rc = ctx->host.free_clusters(", 1)
            cow_swap = cow.replace(of, mut_of, 1)
            if not static_gates(source, cow_swap):
                raise RuntimeError("surviving static mutation: deallocate before free_clusters")
            print("TRIM mutations=8 caught=8")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        print("FAIL: %s" % e)
        sys.exit(1)
