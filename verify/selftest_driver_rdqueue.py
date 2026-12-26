#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_rdqueue.py -- task-88 S1c contiguous-block read concurrency.

Production code under test (mechanically sliced from windows-driver/stfs_win.c):
  StfsWinAllPoison / StfsWinIoNote / StfsWinIoInflightAdd / StfsWinRdQueueFree /
  StfsWinRdQueueSetup / StfsWinRdQueueReap / StfsWinRdQueueXfer
plus STFS_WIN_RDQ_* macros and the STFS_WIN_RDQ_SLOT / STFS_WIN_RDQ typedefs.

Judges:
  1. Runtime (sliced production engine against a simulated-time lower device):
     - ReadDepth=1 (pool off / no slots) => handled=0, no IRPs built (verbatim old path).
     - depth=4, 4x64KiB chunks => all 4 IRPs submitted before any wait:
       max outstanding=4, RdQueueDepthMax=4, RdQueueBatchN=1, elapsed=max(40ms) not sum(160ms),
       output bytes hash == mock disk (sha unchanged), io_inflight 0 after return.
     - depth=2, 6 chunks => 3 waves; max depth=2; elapsed=3*40ms vs serial 6*40ms.
     - shared deadline: depth=2, 2 waves x 1200ms, budget=2000ms => second wave times out
       (abandoned=1, out_bytes_done=first wave), cancel per unfinished slot, unbounded wait,
       no in-flight IRP left, hang counters >0, g_sio_ton untouched (0).
     - per-IRP io_inflight: mock records d->io_inflight at every IoCallDriver => 1,2,3,4.
     - poison / short-read guard still rejects all-0x5A bogus completion.
     - Setup clamp: 0/1 => off; 4 => 4 aligned slots; 65 => downgraded to 8 + RdDepthClampN;
       Free releases every allocation.
  2. Static gates: ReadDepth default 1, hard bound depth<=64/4MiB, KeWaitForSingleObject per slot
     (no KeWaitForMultipleObjects), shared deadline max(2000,lib), cancel+unbounded wait,
     per-IRP io_inflight increment/decrement, QueryRemove consumer, diag keys, FreeDev free.
  3. --self-test: mutations each turn the run red.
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
SRC = ROOT / 'windows-driver' / 'stfs_win.c'
STFS_H = ROOT / 'fs-api-design'

MACROS = re.compile(r'(?m)^#define STFS_WIN_RDQ_\w+\s+.*$')
SLOT_T = re.compile(r'typedef struct STFS_WIN_RDQ_SLOT \{.*?\} STFS_WIN_RDQ_SLOT;', re.S)
RDQ_T = re.compile(r'typedef struct STFS_WIN_RDQ \{.*?\} STFS_WIN_RDQ;', re.S)

PRE_HEAD = r'''
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#define NonPagedPool 0u
#define TRUE 1
#define FALSE 0
#define STFS_WIN_TAG 0x1234u
#define STFS_SECTOR_BYTES 512u   /* [2026-12-19] 驱动后来在 WinXferPriv 里用了它（SectorSize==0 ⇒ 缺省 512） */
#define STFS_WIN_TAG_BOUNCE 0x5678u
#define STFS_FS_SECTOR 512ull
#define STFS_WIN_IO_CHUNK (64u * 1024u)
#define StfsWinSynIrpNote(len, wr) ((void)0)   /* b230: S0 stub for sliced engine */
#define IRP_MJ_READ 3u
#define Executive 0
#define KernelMode 0
#define NotificationEvent 0
typedef uint8_t UCHAR; typedef uint8_t *PUCHAR;
typedef void VOID; typedef void *PVOID;
typedef uint16_t WCHAR;
typedef uint32_t ULONG; typedef int32_t LONG; typedef int64_t LONGLONG;
typedef uint64_t ULONG64; typedef uint64_t ULONGLONG;
typedef int64_t LONG64;   /* ★task-85：吞吐记账的累计量（InterlockedExchangeAdd64 的对象） */
typedef uint64_t SIZE_T; typedef uint64_t ULONG_PTR; typedef uint8_t BOOLEAN;
typedef int32_t NTSTATUS;
typedef int KWAIT_REASON; typedef int MODE;
#define STATUS_SUCCESS ((NTSTATUS)0L)
#define STATUS_PENDING ((NTSTATUS)0x103L)
#define STATUS_TIMEOUT ((NTSTATUS)0x102L)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xC0000001L)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009AL)
#define STATUS_DEVICE_DATA_ERROR ((NTSTATUS)0xC000009CL)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xC00000B5L)
#define STATUS_CANCELLED ((NTSTATUS)0xC0000120L)
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
typedef union { LONGLONG QuadPart; } LARGE_INTEGER;
typedef struct { int signaled; } KEVENT, *PKEVENT, *PRKEVENT;
typedef struct { NTSTATUS Status; ULONG_PTR Information; } IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;
static inline LONG InterlockedIncrement(volatile LONG *p) { return ++*p; }
static inline LONG InterlockedDecrement(volatile LONG *p) { return --*p; }
static inline LONG InterlockedExchange(volatile LONG *p, LONG v) { LONG o = *p; *p = v; return o; }
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{ LONG o = *p; if (o == c) { *p = v; } return o; }
/* ★task-85：引擎吞吐记账用（累计字节/毫秒）。 */
static inline LONG64 InterlockedExchangeAdd64(volatile LONG64 *p, LONG64 v)
{ LONG64 o = *p; *p = o + v; return o; }
static inline void RtlZeroMemory(void *p, size_t n) { memset(p, 0, n); }
static inline void RtlFillMemory(void *p, size_t n, UCHAR v) { memset(p, v, n); }
static inline void RtlCopyMemory(void *d, const void *s, size_t n) { memcpy(d, s, n); }
static int g_alloc_live = 0;
static void *ExAllocatePoolWithTag(ULONG type, SIZE_T n, ULONG tag)
{ (void)type; (void)tag; g_alloc_live++; return malloc(n ? (size_t)n : 1u); }
static void ExFreePoolWithTag(void *p, ULONG tag) { (void)tag; if (p) { g_alloc_live--; free(p); } }
static void StfsWinDiag(const WCHAR *n, ULONG v) { (void)n; (void)v; }
static void StfsWinDiagDeep(const WCHAR *n, ULONG v) { (void)n; (void)v; }
static void StfsWinDiagFlush(const WCHAR *n, ULONG v) { (void)n; (void)v; }
typedef struct MOCK_DEV MOCK_DEV, *PDEVICE_OBJECT;
typedef struct MOCK_IRP MOCK_IRP;
typedef MOCK_IRP *PIRP;
'''

PRE_MID = r'''
/* ---- test-visible state ---- */
static volatile LONG g_rd_queue_batch_n = 0;
static volatile LONG g_rd_queue_depth_max = 0;
static volatile LONG g_rd_queue_inflight = 0;
static volatile LONG g_rd_depth_cfg = 1;
static volatile LONG g_rd_depth_clamp_n = 0;
static volatile LONG g_wr_depth_cfg = 1;
/* ★task-85（P2b）新增读数（引擎侧）：吞吐累计 + 两侧询问/跳过 + 单槽首等最大。 */
static volatile LONG64 g_rdq_bytes = 0;
static volatile LONG64 g_rdq_ms = 0;
static volatile LONG64 g_wrq_bytes = 0;
static volatile LONG64 g_wrq_ms = 0;
static volatile LONG g_rdq_wait_max_ms = 0;
static volatile LONG g_wrq_wait_max_ms = 0;
static volatile LONG g_rd_queue_call_n = 0;
static volatile LONG g_rd_queue_skip_n = 0;
static volatile LONG g_wr_queue_call_n = 0;
static volatile LONG g_wr_queue_skip_n = 0;
static volatile LONG g_io_ok_n = 0;
static volatile LONG g_io_err_n = 0;
static volatile LONG g_io_to_n = 0;
static volatile LONG g_io_done_set = 0;
static volatile LONG g_io_nodata_n = 0;
static volatile LONG g_rd_hang_n = 0;
static volatile LONG g_fsd_cancel_n = 0;
static volatile LONG g_fsd_ctmo_n = 0;
#define STFS_WIN_SYN_SITE_DATA 0u
#define STFS_WIN_SYN_SITE_BARRIER 1u
#define STFS_WIN_SYN_SITE_QUEUE 2u
static VOID StfsWinSynWaitRecord(ULONG site, ULONG ms) { (void)site; (void)ms; }
static VOID StfsWinSynWaitTimeout(ULONG site) { (void)site; }

static volatile LONG g_fsd_wait_bad_n = 0;
static volatile LONG g_sio_ton = 0;
/* Engine uses StfsWinBootMs from the production file; here it is the simulated clock. */
static ULONG g_now = 0;
static ULONG StfsWinBootMs(void) { return g_now; }

struct MOCK_DEV { ULONG AlignmentRequirement; };
typedef struct STFS_WIN_DEV {
    volatile LONG io_inflight;
    STFS_WIN_RDQ rdq;
} STFS_WIN_DEV;

struct MOCK_IRP {
    ULONG len; ULONG off; ULONG seq;
    PUCHAR buf;
    KEVENT *ev; IO_STATUS_BLOCK *iosb;
    ULONG ready_at; ULONG cancel_at;
    BOOLEAN never; BOOLEAN cancelled; BOOLEAN done;
};
#define MOCK_MAX_IRP 4096
static MOCK_IRP g_irp_store[MOCK_MAX_IRP];
static int g_irp_n = 0;
static ULONG g_plan_delay[256];
static BOOLEAN g_plan_never[256];
static int g_fail_build_at = -1;
static int g_cancel_delay = 1;
static int g_outstanding = 0;
static int g_max_outstanding = 0;
static int g_calls = 0;
static int g_cancel_calls = 0;
static int g_unbounded_bad = 0;
static STFS_WIN_DEV *g_dev = NULL;
static LONG g_seen_inflight[64];
static int g_seen_n = 0;
static LONG g_seen_inflight_max = 0;

static UCHAR mock_disk_byte(ULONG64 off)
{
    ULONG64 v = off * 131ull + (off >> 8) * 7ull + 0x5Aull;
    return (UCHAR)(v & 0xFFu);
}
static void mock_complete(MOCK_IRP *r, NTSTATUS st, ULONG info, int fill)
{
    ULONG i;
    if (r == NULL || r->done) { return; }
    if (fill) { for (i = 0u; i < r->len; i++) { r->buf[i] = mock_disk_byte((ULONG64)r->off + (ULONG64)i); } }
    r->iosb->Status = st;
    r->iosb->Information = (ULONG_PTR)info;
    r->done = TRUE;
    r->ev->signaled = 1;
    g_outstanding--;
}
static MOCK_IRP *mock_find(KEVENT *ev)
{
    int i;
    for (i = 0; i < g_irp_n; i++) {
        if (!g_irp_store[i].done && g_irp_store[i].ev == ev) { return &g_irp_store[i]; }
    }
    return NULL;
}
static PIRP IoBuildSynchronousFsdRequest(ULONG major, PDEVICE_OBJECT dev, PVOID buf, ULONG len,
                                         LARGE_INTEGER *off, PRKEVENT ev, PIO_STATUS_BLOCK iosb)
{
    MOCK_IRP *r;
    int seq;
    (void)dev;
    if (g_fail_build_at >= 0 && g_irp_n == g_fail_build_at) { return NULL; }
    if (g_irp_n >= MOCK_MAX_IRP) { return NULL; }
    r = &g_irp_store[g_irp_n];
    seq = g_irp_n;
    memset(r, 0, sizeof(*r));
    r->len = len; r->off = (ULONG)off->QuadPart; r->seq = (ULONG)seq;
    r->buf = (PUCHAR)buf; r->ev = ev; r->iosb = iosb;
    r->never = g_plan_never[seq % 256u];
    r->ready_at = g_now + g_plan_delay[seq % 256u];
    r->done = FALSE; r->cancelled = FALSE;
    g_irp_n++;
    (void)major;
    return r;
}
static NTSTATUS IoCallDriver(PDEVICE_OBJECT dev, PIRP irp)
{
    LONG cur;
    (void)dev;
    g_calls++;
    g_outstanding++;
    if (g_outstanding > g_max_outstanding) { g_max_outstanding = g_outstanding; }
    cur = (g_dev != NULL) ? g_dev->io_inflight : -1;
    if (g_seen_n < 64) { g_seen_inflight[g_seen_n++] = cur; }
    if (cur > g_seen_inflight_max) { g_seen_inflight_max = cur; }
    (void)irp;
    return STATUS_PENDING;
}
static BOOLEAN IoCancelIrp(PIRP irp)
{
    if (irp == NULL) { return FALSE; }
    if (irp->done) { return FALSE; }
    g_cancel_calls++;
    irp->cancelled = TRUE;
    irp->cancel_at = g_now + (ULONG)g_cancel_delay;
    return TRUE;
}
static void KeInitializeEvent(KEVENT *ev, int type, BOOLEAN state) { (void)type; ev->signaled = (int)state; }
static void KeClearEvent(KEVENT *ev) { ev->signaled = 0; }
static LONG KeReadStateEvent(KEVENT *ev) { return ev->signaled; }
static NTSTATUS KeWaitForSingleObject(KEVENT *ev, KWAIT_REASON reason, MODE mode,
                                      BOOLEAN alertable, LARGE_INTEGER *timeout)
{
    MOCK_IRP *r;
    ULONG dur = 0u, target, ct;
    (void)reason; (void)mode; (void)alertable;
    r = mock_find(ev);
    if (r == NULL) { return ev->signaled ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL; }
    if (timeout == NULL) {
        if (r->cancelled) { if (r->cancel_at > g_now) { g_now = r->cancel_at; } mock_complete(r, STATUS_CANCELLED, 0u, 0); return STATUS_SUCCESS; }
        if (!r->never) { if (r->ready_at > g_now) { g_now = r->ready_at; } mock_complete(r, STATUS_SUCCESS, r->len, 1); return STATUS_SUCCESS; }
        g_unbounded_bad++;
        return STATUS_UNSUCCESSFUL;
    }
    if (timeout->QuadPart < 0) { dur = (ULONG)((-timeout->QuadPart) / 10000LL); }
    target = g_now + dur;
    if (r->cancelled) { ct = r->cancel_at; }
    else if (r->never) { ct = 0xFFFFFFFFu; }
    else { ct = r->ready_at; }
    if (ct <= target) {
        if (g_now < ct) { g_now = ct; }
        if (r->cancelled) { mock_complete(r, STATUS_CANCELLED, 0u, 0); }
        else { mock_complete(r, STATUS_SUCCESS, r->len, 1); }
        return STATUS_SUCCESS;
    }
    g_now = target;
    return STATUS_TIMEOUT;
}
'''

TEST = r'''
static int g_checks, g_fails;
#define TCHECK(c) do { g_checks++; if (!(c)) { g_fails++; printf("  FAIL line %d: %s\n", __LINE__, #c); } } while (0)
static uint64_t fnv1a(const UCHAR *p, size_t n)
{ uint64_t h = 1469598103934665603ull; size_t i; for (i = 0; i < n; i++) { h ^= (uint64_t)p[i]; h *= 1099511628211ull; } return h; }
static uint64_t expect_hash(ULONG64 off, ULONG len)
{ uint64_t h = 1469598103934665603ull; ULONG i; for (i = 0; i < len; i++) { h ^= (uint64_t)mock_disk_byte(off + (ULONG64)i); h *= 1099511628211ull; } return h; }

static void mock_reset(void)
{
    int i;
    g_now = 0u; g_irp_n = 0; g_outstanding = 0; g_max_outstanding = 0; g_calls = 0;
    g_cancel_calls = 0; g_unbounded_bad = 0; g_seen_n = 0; g_seen_inflight_max = 0;
    g_fail_build_at = -1; g_cancel_delay = 1;
    for (i = 0; i < 256; i++) { g_plan_delay[i] = 0u; g_plan_never[i] = FALSE; }
    g_rd_queue_batch_n = 0; g_rd_queue_depth_max = 0; g_rd_queue_inflight = 0;
    g_rd_hang_n = 0; g_fsd_cancel_n = 0; g_fsd_ctmo_n = 0; g_fsd_wait_bad_n = 0;
    g_io_ok_n = 0; g_io_err_n = 0; g_io_to_n = 0; g_io_done_set = 0; g_io_nodata_n = 0;
    g_sio_ton = 0;
}

int main(void)
{
    STFS_WIN_DEV d;
    MOCK_DEV dev;
    static UCHAR buf[6u * 64u * 1024u];
    uint32_t done = 0u;
    BOOLEAN ab = FALSE, handled = FALSE;
    NTSTATUS st;
    uint64_t hi = 0ull;
    ULONG concurrent_ms, serial_ms;

    memset(&d, 0, sizeof(d)); memset(&dev, 0, sizeof(dev)); g_dev = &d;

    /* 1. ReadDepth off (depth 1 / no slots) => handled=0, no IRP built (old verbatim path). */
    mock_reset();
    d.rdq.slots = NULL; d.rdq.depth = 0u;
    st = StfsWinRdQueueXfer(&d, &dev, buf, 0x100000ull, 4u * 64u * 1024u, 512u, 2000u, &done, &ab, &handled);
    TCHECK(st == STATUS_SUCCESS && handled == FALSE && g_calls == 0 && done == 0u);
    printf("  depth-off: handled=%d calls=%d\n", (int)handled, g_calls);

    /* 2. depth=4, 4 chunks: all submitted before wait; time = max not sum; bytes hash equal. */
    mock_reset();
    StfsWinRdQueueSetup(&d, 4u);
    TCHECK(d.rdq.depth == 4u && d.rdq.slots != NULL);
    TCHECK(g_rd_depth_cfg == 4 && g_rd_depth_clamp_n == 0);
    { int i; for (i = 0; i < 4; i++) { g_plan_delay[i] = 40u; } }
    memset(buf, 0x5A, sizeof(buf));
    st = StfsWinRdQueueXfer(&d, &dev, buf, 0x100000ull, 4u * 64u * 1024u, 512u, 2000u, &done, &ab, &handled);
    TCHECK(handled == TRUE && st == STATUS_SUCCESS && ab == FALSE);
    TCHECK(done == 4u * 64u * 1024u);
    TCHECK(g_max_outstanding == 4);
    TCHECK(g_rd_queue_depth_max == 4);
    TCHECK(g_rd_queue_batch_n == 1);
    TCHECK(g_rd_hang_n == 0 && g_fsd_cancel_n == 0 && g_sio_ton == 0);
    TCHECK(d.io_inflight == 0 && g_rd_queue_inflight == 0 && g_outstanding == 0);
    TCHECK(g_seen_n == 4 && g_seen_inflight[0] == 1 && g_seen_inflight[1] == 2 &&
           g_seen_inflight[2] == 3 && g_seen_inflight[3] == 4 && g_seen_inflight_max == 4);
    hi = fnv1a(buf, (size_t)done);
    TCHECK(hi == expect_hash(0x100000ull, 4u * 64u * 1024u));
    concurrent_ms = g_now; serial_ms = 4u * 40u;
    printf("  depth=4/4chunks: concurrent_ms=%u serial_ms=%u max_outstanding=%d RdQueueDepthMax=%ld batch_n=%ld inflight_seen=%ld hash=%016llx\n",
           concurrent_ms, serial_ms, g_max_outstanding, (long)g_rd_queue_depth_max, (long)g_rd_queue_batch_n,
           (long)g_seen_inflight_max, (unsigned long long)hi);
    TCHECK(concurrent_ms == 40u && concurrent_ms < serial_ms);
    StfsWinRdQueueFree(&d);
    TCHECK(d.rdq.slots == NULL && d.rdq.depth == 0u && g_alloc_live == 0);

    /* 3. depth=2, 6 chunks => 3 waves; max depth 2; 3*40=120ms vs serial 240ms; hash equal. */
    mock_reset(); StfsWinRdQueueSetup(&d, 2u);
    { int i; for (i = 0; i < 6; i++) { g_plan_delay[i] = 40u; } }
    memset(buf, 0x5A, sizeof(buf));
    done = 0u; ab = FALSE; handled = FALSE;
    st = StfsWinRdQueueXfer(&d, &dev, buf, 0x200000ull, 6u * 64u * 1024u, 512u, 2000u, &done, &ab, &handled);
    TCHECK(handled == TRUE && st == STATUS_SUCCESS && ab == FALSE && done == 6u * 64u * 1024u);
    TCHECK(g_max_outstanding == 2 && g_rd_queue_depth_max == 2 && g_rd_queue_batch_n == 3);
    TCHECK(g_now == 120u);
    TCHECK(fnv1a(buf, (size_t)done) == expect_hash(0x200000ull, 6u * 64u * 1024u));
    TCHECK(d.io_inflight == 0 && g_rd_queue_inflight == 0);
    printf("  depth=2/6chunks: concurrent_ms=%u serial_ms=240 waves=%ld max_outstanding=%d\n",
           g_now, (long)g_rd_queue_batch_n, g_max_outstanding);
    StfsWinRdQueueFree(&d);

    /* 4. shared deadline: 2 waves x 1200ms, budget 2000ms => 2nd wave times out, prefix = wave1. */
    mock_reset(); StfsWinRdQueueSetup(&d, 2u);
    { int i; for (i = 0; i < 4; i++) { g_plan_delay[i] = 1200u; } }
    memset(buf, 0x5A, sizeof(buf)); done = 0u; ab = FALSE; handled = FALSE;
    st = StfsWinRdQueueXfer(&d, &dev, buf, 0x300000ull, 4u * 64u * 1024u, 512u, 2000u, &done, &ab, &handled);
    TCHECK(handled == TRUE && st == STATUS_IO_TIMEOUT && ab == TRUE);
    TCHECK(done == 2u * 64u * 1024u);
    TCHECK(g_cancel_calls == 2);
    TCHECK(g_fsd_cancel_n == 2 && g_rd_hang_n == 2 && g_fsd_wait_bad_n == 0 && g_unbounded_bad == 0);
    TCHECK(d.io_inflight == 0 && g_rd_queue_inflight == 0 && g_outstanding == 0);
    TCHECK(g_now >= 2000u && g_now <= 2010u);   /* shared deadline ~2000ms (cancel completion +2ms), not 4000ms */
    printf("  shared-deadline: st=%lx ab=%d done=%u cancellations=%d now=%u inflight=%ld\n",
           (unsigned long)st, (int)ab, (unsigned)done, g_cancel_calls, g_now, (long)d.io_inflight);
    StfsWinRdQueueFree(&d);

    /* 5. one slot never completes: timeout -> IoCancelIrp -> unbounded wait -> return. */
    mock_reset(); StfsWinRdQueueSetup(&d, 2u);
    g_plan_delay[0] = 10u; g_plan_never[0] = FALSE;
    g_plan_delay[1] = 0u; g_plan_never[1] = TRUE;
    memset(buf, 0x5A, sizeof(buf)); done = 0u; ab = FALSE; handled = FALSE;
    st = StfsWinRdQueueXfer(&d, &dev, buf, 0x400000ull, 2u * 64u * 1024u, 512u, 2000u, &done, &ab, &handled);
    TCHECK(handled == TRUE && st == STATUS_IO_TIMEOUT && ab == TRUE);
    TCHECK(done == 64u * 1024u);
    TCHECK(g_cancel_calls == 1 && g_fsd_cancel_n == 1 && g_rd_hang_n == 1);
    TCHECK(g_fsd_wait_bad_n == 0 && g_unbounded_bad == 0);
    TCHECK(g_outstanding == 0 && d.io_inflight == 0 && g_rd_queue_inflight == 0);
    TCHECK(fnv1a(buf, 64u * 1024u) == expect_hash(0x400000ull, 64u * 1024u));
    printf("  timeout-cancel-unbounded: st=%lx ab=%d done=%u cancels=%d hang=%ld outstanding=%d inflight=%ld\n",
           (unsigned long)st, (int)ab, (unsigned)done, g_cancel_calls, (long)g_rd_hang_n, g_outstanding, (long)d.io_inflight);
    StfsWinRdQueueFree(&d);

    /* 6. poison guard: lower claims success but leaves 0x5A sentinel untouched => error, no copy. */
    mock_reset(); StfsWinRdQueueSetup(&d, 2u);
    g_plan_delay[0] = 0u; g_plan_delay[1] = 0u;
    memset(buf, 0x5A, sizeof(buf)); done = 0u; ab = FALSE; handled = FALSE;
    {
        /* make both completions "success" without fill by marking never=TRUE then cancelling?
         * simpler: call the engine with a hook that completes via mock but does not fill:
         * we simulate by pre-setting ready_at and then override after build is not possible;
         * instead use the production Reap directly on a fabricated slot (same validation path). */
        STFS_WIN_RDQ_SLOT s;
        memset(&s, 0, sizeof(s));
        memset(buf, 0x5A, 64u * 1024u);
        s.buf = buf; s.len = 4096u; s.rel = 0u;
        s.iosb.Status = STATUS_SUCCESS; s.iosb.Information = 4096u;
        StfsWinRdQueueReap(&s, buf + 64u * 1024u);
        TCHECK(!NT_SUCCESS(s.st) && s.got == 0u && g_io_nodata_n == 1);
    }
    StfsWinRdQueueFree(&d);

    /* 7. Setup clamp: 0/1 => off; 65 => 8 + clamp counter; 64 => 64 (4 MiB hard bound). */
    mock_reset();
    memset(&d, 0, sizeof(d));
    StfsWinRdQueueSetup(&d, 0u);
    TCHECK(d.rdq.depth == 1u && d.rdq.slots == NULL && g_rd_depth_cfg == 1 && g_rd_depth_clamp_n == 0);
    StfsWinRdQueueSetup(&d, 1u);
    TCHECK(d.rdq.depth == 1u && d.rdq.slots == NULL && g_rd_depth_cfg == 1 && g_rd_depth_clamp_n == 0);
    StfsWinRdQueueSetup(&d, 65u);
    TCHECK(d.rdq.depth == 8u && d.rdq.slots != NULL && g_rd_depth_cfg == 8 && g_rd_depth_clamp_n == 1);
    {
        int i;
        for (i = 0; i < 8; i++) {
            TCHECK(d.rdq.slots[i].buf != NULL && (((uintptr_t)d.rdq.slots[i].buf & 4095u) == 0u));
        }
    }
    StfsWinRdQueueFree(&d);
    TCHECK(d.rdq.slots == NULL && d.rdq.depth == 0u && g_alloc_live == 0);
    StfsWinRdQueueSetup(&d, 64u);
    TCHECK(d.rdq.depth == 64u && d.rdq.slots != NULL && g_rd_depth_clamp_n == 1);
    StfsWinRdQueueFree(&d);
    TCHECK(g_alloc_live == 0);
    printf("  setup-clamp: 0/1->1(off), 65->8(clampN=%ld), 64->64 (<=4MiB); live_allocs=%d\n",
           (long)g_rd_depth_clamp_n, g_alloc_live);

    /* 8. submit failure on 2nd chunk: already-submitted chunk is waited; out_bytes_done prefix. */
    mock_reset(); StfsWinRdQueueSetup(&d, 4u);
    g_fail_build_at = 1; g_plan_delay[0] = 20u;
    memset(buf, 0x5A, sizeof(buf)); done = 0u; ab = FALSE; handled = FALSE;
    st = StfsWinRdQueueXfer(&d, &dev, buf, 0x500000ull, 3u * 64u * 1024u, 512u, 2000u, &done, &ab, &handled);
    TCHECK(st == STATUS_INSUFFICIENT_RESOURCES && ab == FALSE && done == 64u * 1024u);
    TCHECK(d.io_inflight == 0 && g_rd_queue_inflight == 0 && g_outstanding == 0);
    StfsWinRdQueueFree(&d);

    printf("RDQUEUE checks=%d fails=%d\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
'''


def product_bits(source: str) -> list[str]:
    macros = MACROS.findall(source)
    if len(macros) < 3:
        raise RuntimeError("RDQ macros missing in source: found %d" % len(macros))
    a = SLOT_T.search(source); b = RDQ_T.search(source)
    if not a or not b:
        raise RuntimeError("STFS_WIN_RDQ typedefs missing in source")
    return macros + [a.group(0), b.group(0)]


def build_and_run(source: str, tmp: Path, name: str, zig: Path, repls=None) -> int:
    src = source
    if repls:
        for old, new in repls:
            # ★task-85：读写两个引擎是**刻意同构**的（同一套纪律、同一套变量名），因此有些锚点
            #   天然出现两次。变异的目的不是「只坏一处」，而是「把这条纪律拆掉」——两处一起坏
            #   才是忠实的那一刀；要求唯一反而会逼着把锚点写成偶然的上下文。
            #   0 次仍然判红：锚点失效必须吵，不许静默跳过。
            if src.count(old) < 1:
                raise RuntimeError("mutation anchor missing for %s: %s" % (name, old[:60]))
            src = src.replace(old, new)
    parts = [PRE_HEAD]
    parts += product_bits(src)
    parts += [PRE_MID]
    # ★task-85：建池/拆池改成**读写共用一份实现**（StfsWinIoQueuePoolSetup/Free），
    #   两个方向的 Setup/Free 只是薄包装 ⇒ 切片必须一起带上这两个函数，否则包装调用无处链接。
    for fn in ("StfsWinAllPoison", "StfsWinIoNote", "StfsWinIoInflightAdd",
               "StfsWinQueueNoteXfer", "StfsWinIoQueuePoolFree", "StfsWinIoQueuePoolSetup",
               "StfsWinRdQueueFree", "StfsWinRdQueueSetup", "StfsWinRdQueueReap",
               "StfsWinQueueXferPrepare", "StfsWinRdQueueXfer"):
        sl = slice_function(src, fn)
        if sl is None:
            raise RuntimeError("missing production function " + fn)
        parts += ["\n#line %d \"production-stfs_win.c\"\n" % sl.line, sl.text]
    parts += [TEST]
    cpath = tmp / (name + ".c")
    exe = tmp / (name + ".exe")
    cpath.write_text("\n".join(parts), encoding="utf-8")
    c = subprocess.run([str(zig), "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-unused-variable",
                        "-Wno-unused-but-set-variable", "-Wno-unused-value",
                        str(cpath), "-o", str(exe)], capture_output=True, text=True)
    if c.returncode:
        raise RuntimeError("compile failure (" + name + "):\n" + c.stderr)
    p = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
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
    xf = _body(source, "WinXferPriv")
    qx = _body(source, "StfsWinRdQueueXfer")
    prep = _body(source, "StfsWinQueueXferPrepare")   # ★2026-12-20：准入前导已收进共享 helper
    setup = _body(source, "StfsWinRdQueueSetup")
    qall = "\n".join([_body(source, n) for n in ("StfsWinIoInflightAdd", "StfsWinRdQueueFree",
                                                 "StfsWinRdQueueSetup", "StfsWinRdQueueReap",
                                                 "StfsWinRdQueueXfer")])
    pool_setup = _body(source, "StfsWinIoQueuePoolSetup")
    pool_free = _body(source, "StfsWinIoQueuePoolFree")
    wr_setup = _body(source, "StfsWinWrQueueSetup")
    wr_free = _body(source, "StfsWinWrQueueFree")
    if "StfsWinRdQueueXfer(Vol" not in xf:
        bad.append("WinXferPriv must call StfsWinRdQueueXfer with the volume context")
    if "Write == FALSE && Vol != NULL" not in xf:
        bad.append("concurrent path must be read-only and require Vol (writes stay serial)")
    # ★task-85（P2b）：写侧也有并发路径了，但**只**在 QOk（= WinRawIo 直通分支：满簇、非 RMW）时放行。
    #   两条都要盯：没有 QOk 闸门 ⇒ RMW 的写腿会被并进队列（定序交给运气）；
    #   RMW 的写腿传 TRUE ⇒ 同上。这两条是「写侧可队列化的边界」，不是风格问题。
    if "Write != FALSE && Vol != NULL && QOk != FALSE" not in xf:
        bad.append("write queue must be gated on QOk (only full-cluster, non-RMW writes)")
    #   调用点不在 WinXferPriv 里（在 WinXferCaller / WinRawIo），所以两条各看各的函数体。
    call_site = _body(source, "WinXferCaller") + "\n" + _body(source, "WinRawIo")
    if "Vol, FALSE," not in call_site:   # [2026-12-19] 签名加了 Durable 尾参 ⇒ 不再以 ");" 收尾
        bad.append("RMW write leg must stay serial (QOk=FALSE): its ordering IS the atomicity")
    if "Vol, TRUE," not in call_site:     # [2026-12-19] 同上（现在写 `Vol, TRUE, Durable)` / `Vol, TRUE, FALSE)`）
        bad.append("caller/direct path must pass QOk=TRUE (that is the full-cluster form)")
    if "WinFsdSync2(Write, Target" not in xf:
        bad.append("WinXferPriv must keep the verbatim serial WinFsdSync2 path")
    if "StfsWinIoInflightAdd(Vol, 1)" not in xf or "StfsWinIoInflightAdd(Vol, -1)" not in xf:
        bad.append("serial WinXferPriv must account io_inflight per IRP")
    if "KeWaitForMultipleObjects" in qall:
        bad.append("must NOT use KeWaitForMultipleObjects (64 limit)")
    if qx.count("KeWaitForSingleObject(&s->ev") != 1 or qx.count("KeWaitForSingleObject(&t->ev") < 1:
        bad.append("must wait each slot on its own event")
    if "StfsWinBootMs() - start_ms" not in qx or "elapsed >= budget" not in qx:
        bad.append("shared deadline: each wait budget = deadline - now")
    if "budget < 2000u" not in qx:
        bad.append("shared deadline floor must be max(2000, library-given)")
    if "IoCancelIrp(t->irp)" not in qx:
        bad.append("timeout must IoCancelIrp each unfinished slot")
    if "KeWaitForSingleObject(&t->ev, Executive, KernelMode, FALSE, NULL)" not in qx:
        bad.append("after cancel must wait unbounded for completion")
    if "StfsWinIoInflightAdd(d, 1);   /* ★按 IRP 记账" not in qx:
        bad.append("io_inflight increment must be per submitted IRP (inside loop before IoCallDriver)")
    if qx.find("StfsWinIoInflightAdd(d, 1)") > qx.find("IoCallDriver(Target, irp)"):
        bad.append("io_inflight must increment BEFORE IoCallDriver")
    if qx.count("StfsWinIoInflightAdd(d, -1)") < 2:
        bad.append("io_inflight must decrement per completed IRP (normal + timeout paths)")
    if ("StfsWinQueueXferPrepare((d != NULL) ? &d->rdq : NULL" not in qx or
            "SectorSize, FALSE, out_bytes_done, out_abandoned, out_handled," not in qx):
        bad.append("read engine must route its admission gates through the shared StfsWinQueueXferPrepare(is_write=FALSE)")
    if "q->slots == NULL || q->depth < 2u" not in prep:
        bad.append("engine must be gated on pool ready AND depth>=2 (ReadDepth=1 = old behavior)")
    if "is_write != FALSE && (PhysOff % (ULONG64)SectorSize) != 0ull" not in prep:
        bad.append("shared prepare must keep the write-only offset alignment gate")
    if '{ L"ReadDepth", 1u }' not in source:   # [2026-12-19] 默认 1 的真源 = 挂载期预热表项（task-192）
        bad.append("ReadDepth switch must default to 1 (Parameters\\ReadDepth)")
    if "StfsWinRdQueueSetup(d, rdp)" not in source:
        bad.append("OpenVolumeBody must call StfsWinRdQueueSetup")
    if "eff > STFS_WIN_RDQ_MAX_DEPTH" not in setup or "STFS_WIN_RDQ_CLAMP_TO" not in setup:
        # 允许（且只允许）两种形态：夹取逻辑在本函数里（旧形态），或本函数转调共用池实现（task-85 之后）。
        if "StfsWinIoQueuePoolSetup(&d->rdq, raw" not in setup:
            bad.append("depth must be clamped at the 4 MiB hard bound (64 slots) with visible clamp count")
    if "eff > STFS_WIN_RDQ_MAX_DEPTH" not in pool_setup or "STFS_WIN_RDQ_CLAMP_TO" not in pool_setup:
        bad.append("shared pool builder must clamp at the 4 MiB hard bound (64 slots)")
    if "StfsWinIoQueuePoolSetup(&d->wrq, raw" not in wr_setup:
        bad.append("StfsWinWrQueueSetup must delegate to the SAME pool builder (read+write cannot drift)")
    if "StfsWinIoQueuePoolFree(&d->wrq)" not in wr_free:
        bad.append("StfsWinWrQueueFree must free the write pool through the shared implementation")
    if "STFS_WIN_RDQ_MAX_DEPTH  64u" not in source:
        bad.append("STFS_WIN_RDQ_MAX_DEPTH must be 64 (64*64KiB = 4 MiB hard bound)")
    if "StfsWinRdQueueFree(d)" not in _body(source, "StfsWinFreeDev") if slice_function(source, "StfsWinFreeDev") else True:
        bad.append("StfsWinFreeDev must free the per-volume read slot pool")
    if "g_sio_ton" in qall or "SioToN" in qall:
        bad.append("engine must not touch SioToN")
    for k in ("RdQueueDepthMax", "RdQueueBatchN", "RdDepthCfg", "WrDepthCfg"):
        if ('StfsWinDiag(L"' + k + '"') not in source:
            bad.append("diag key not published: " + k)
    pnp = slice_function(source, "StfsWinPnp")
    if pnp is None or "d->io_inflight, 0, 0) != 0" not in pnp.text:
        bad.append("QueryRemove consumer must check d->io_inflight")
    return bad


MUTANTS = [
    ("m1_serial_wave", "submit only one chunk per wave (no concurrency)", [
        ("while (k < depth && chunk_off < (ULONG64)PhysLen) {", "while (k < 1u && chunk_off < (ULONG64)PhysLen) {"),
    ]),
    ("m2_deadline_per_wait", "each wait gets a fresh full budget (deadline not shared)", [
        ("ULONG elapsed = StfsWinBootMs() - start_ms;", "ULONG elapsed = 0u;"),
    ]),
    ("m3_no_cancel", "timeout does not IoCancelIrp unfinished slots", [
        ("(VOID)IoCancelIrp(t->irp);", "/* mutant: no cancel */"),
    ]),
    ("m4_per_call_inflight", "io_inflight incremented once per call (not per IRP)", [
        ("            StfsWinIoInflightAdd(d, 1);   /* ★按 IRP 记账：每下发一笔 +1 */",
         "            if (k == 0u) { StfsWinIoInflightAdd(d, 1); }"),
        ("                StfsWinIoInflightAdd(d, -1);   /* 本笔 IRP 已完成 ⇒ -1 */",
         "                if (j == k - 1u) { StfsWinIoInflightAdd(d, -1); }"),
    ]),
    ("m5_no_poison_check", "reap accepts all-0x5A bogus completion", [
        ("if (NT_SUCCESS(st) && StfsWinAllPoison(s->buf, s->len)) {", "if (0) {"),
    ]),
    ("m6_drop_copy", "reap drops the copy back to caller buffer", [
        ("            RtlCopyMemory((PUCHAR)PrivBuf + (ULONG_PTR)s->rel, s->buf, (SIZE_T)got);",
         "            (void)got;"),
    ]),
    ("m7_no_unbounded_wait", "timeout returns without waiting for cancelled IRP completion", [
        ("                    cst = KeWaitForSingleObject(&t->ev, Executive, KernelMode, FALSE, NULL);",
         "                    cst = STATUS_SUCCESS;"),
    ]),
]

STATIC_MUTANTS = [
    ("s1_default_8", '{ L"ReadDepth", 1u }', '{ L"ReadDepth", 8u }'),   # [2026-12-19] 锚到挂载期预热表项的默认值（真源）
    ("s2_drop_diag_depthmax", 'StfsWinDiag(L"RdQueueDepthMax"', 'StfsWinDiag(L"RdQueueDepthWax"'),
    ("s3_drop_bound", "STFS_WIN_RDQ_MAX_DEPTH  64u", "STFS_WIN_RDQ_MAX_DEPTH  4096u"),
    ("s4_drop_cancel", "                        (VOID)IoCancelIrp(t->irp);", "                        /* mutant */"),
    ("s5_drop_inflight_inc", "            StfsWinIoInflightAdd(d, 1);   /* ★按 IRP 记账：每下发一笔 +1 */",
     "            /* mutant */"),
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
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
        print("SUMMARY selftest_rdqueue verdict=FAIL gates=%d" % len(gates))
        return 1
    print("RDQUEUE static gates: OK")
    with _tmpdir.tmpdir(prefix="selftest_rdqueue_") as tmp:
        rc = build_and_run(source, tmp, "real", zig)
        if rc != 0:
            print("SUMMARY selftest_rdqueue verdict=FAIL (runtime)")
            return 1
        if args.self_test:
            caught = 0
            for name, desc, repls in MUTANTS:
                try:
                    mrc = build_and_run(source, tmp, name, zig, repls)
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
                if not static_gates(source.replace(old, new, 1)):
                    print("  [FAIL] surviving static mutation: %s" % name)
                    return 1
                caught += 1
            print("RDQUEUE mutations=%d caught=%d" % (caught, caught))
    print("SUMMARY selftest_rdqueue verdict=PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
