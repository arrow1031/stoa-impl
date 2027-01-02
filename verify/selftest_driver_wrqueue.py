#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_wrqueue.py -- task-85（判据② P2b）满簇写的深层队列。

被测生产代码（从 windows-driver/stfs_win.c **机械切片**，不是重写）：
  StfsWinIoNote / StfsWinIoInflightAdd / StfsWinQueueNoteXfer /
  StfsWinIoQueuePoolFree / StfsWinIoQueuePoolSetup /
  StfsWinWrQueueFree / StfsWinWrQueueSetup / StfsWinWrQueueReap / StfsWinWrQueueXfer
另加 STFS_WIN_RDQ_* 宏与 STFS_WIN_RDQ_SLOT / STFS_WIN_RDQ 两个类型。

判据（三层）：
  1. 运行时（真引擎 + 模拟下层设备）：
     - WriteDepth=1（无池）⇒ handled=0、一个 IRP 都不建（= 逐字旧串行路）；
     - depth=4 / 4 块 ⇒ **先全提交再逐个等**：max_outstanding=4、WrQueueDepthMax=4、
       WrQueueBatchN=1、耗时 = max(40ms) 而不是 sum(160ms)、**盘上字节与源字节逐字节相同**、
       返回后 io_inflight=0；
     - depth=2 / 6 块 ⇒ 3 波、水面 2、120ms（串行 240ms）；
     - 偏移不落在设备块上 ⇒ handled=0（不是满簇写，交回串行路）；
     - 只有一块（PhysLen == cap）⇒ handled=0（库侧绝大多数 64 KiB 笔不排队）；
     - 短写（Information < len 且 Status 成功）⇒ 判错 + 只报前缀（不许把半块当成功）；
     - 共享 deadline：到点对每个未完成槽 IoCancelIrp → 无超时等其完成 → 返回超时；
     - 第 2 块建 IRP 失败 ⇒ 已提交的仍然等完，out_bytes_done = 连续成功前缀；
     - 读写两池互不干扰：建写池不动读池，拆写池不动读池。
  2. 静态门禁：写队列只在 QOk（= 直通分支/满簇/非 RMW）放行、偏移必须块对齐、
     下发前必须把数据拷进槽 bounce（不许借调用方缓冲）、按 IRP 记在途、超时必须取消+无超时等、
     短写必须判错、**不得**做读方向的哨兵校验、WriteDepth 默认 1、FreeDev 释放写池、读数键齐。
  3. --self-test：每个变异都必须让运行变红（把队列退回深度 1 / 拆掉一条纪律）。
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

MACROS = re.compile(r"(?m)^#define STFS_WIN_RDQ_\w+\s+.*$")
SLOT_T = re.compile(r"typedef struct STFS_WIN_RDQ_SLOT \{.*?\} STFS_WIN_RDQ_SLOT;", re.S)
RDQ_T = re.compile(r"typedef struct STFS_WIN_RDQ \{.*?\} STFS_WIN_RDQ;", re.S)

PRE_HEAD = r"""
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#define NonPagedPool 0u
#define TRUE 1
#define FALSE 0
#define STFS_WIN_TAG 0x1234u
#define STFS_SECTOR_BYTES 512u   /* [2026-12-19] 驱动 WinXferPriv 里用了它（SectorSize==0 ⇒ 缺省 512） */
#define STFS_WIN_TAG_BOUNCE 0x5678u
#define STFS_FS_SECTOR 512ull
#define STFS_WIN_IO_CHUNK (64u * 1024u)
#define StfsWinSynIrpNote(len, wr) ((void)0)   /* b230: S0 stub for sliced engine */
#define IRP_MJ_READ 3u
#define IRP_MJ_WRITE 4u
#define Executive 0
#define KernelMode 0
#define NotificationEvent 0
typedef uint8_t UCHAR; typedef uint8_t *PUCHAR;
typedef void VOID; typedef void *PVOID;
typedef uint16_t WCHAR;
typedef uint32_t ULONG; typedef int32_t LONG; typedef int64_t LONGLONG;
typedef uint64_t ULONG64; typedef uint64_t ULONGLONG; typedef int64_t LONG64;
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
"""

PRE_MID = r"""
/* ---- test-visible state（与驱动里的同名全局一一对应；引擎只认这些名字） ---- */
static volatile LONG g_wr_queue_batch_n = 0;
static volatile LONG g_wr_queue_depth_max = 0;
static volatile LONG g_wr_queue_inflight = 0;
static volatile LONG g_wr_depth_cfg = 1;
static volatile LONG g_wr_depth_clamp_n = 0;
static volatile LONG g_wr_hang_n = 0;
static volatile LONG g_rd_depth_cfg = 1;
static volatile LONG g_rd_depth_clamp_n = 0;
static volatile LONG64 g_wrq_bytes = 0;
static volatile LONG64 g_wrq_ms = 0;
static volatile LONG g_wrq_wait_max_ms = 0;
static volatile LONG g_io_ok_n = 0;
static volatile LONG g_io_err_n = 0;
static volatile LONG g_io_to_n = 0;
static volatile LONG g_io_done_set = 0;
static volatile LONG g_fsd_cancel_n = 0;
static volatile LONG g_fsd_ctmo_n = 0;
#define STFS_WIN_SYN_SITE_DATA 0u
#define STFS_WIN_SYN_SITE_BARRIER 1u
#define STFS_WIN_SYN_SITE_QUEUE 2u
static VOID StfsWinSynWaitRecord(ULONG site, ULONG ms) { (void)site; (void)ms; }
static VOID StfsWinSynWaitTimeout(ULONG site) { (void)site; }

static volatile LONG g_fsd_wait_bad_n = 0;
static ULONG g_now = 0;   /* 模拟时钟（生产里是 StfsWinBootMs） */
static ULONG StfsWinBootMs(void) { return g_now; }

struct MOCK_DEV { ULONG AlignmentRequirement; };
typedef struct STFS_WIN_DEV {
    volatile LONG io_inflight;
    STFS_WIN_RDQ rdq;
    STFS_WIN_RDQ wrq;
} STFS_WIN_DEV;

/* 盘：8 MiB 直写模型。写完成时把 IRP 的缓冲拷进来 —— 这样「下发前有没有把数据搬进槽」
 * 会直接体现在盘上内容里，而不是只体现在「有没有报错」上。 */
#define DISK_BYTES (8u * 1024u * 1024u)
static UCHAR g_disk[DISK_BYTES];
static UCHAR g_src[8u * 64u * 1024u];

struct MOCK_IRP {
    ULONG major; ULONG len; ULONG64 off;
    PUCHAR buf; KEVENT *ev; IO_STATUS_BLOCK *iosb;
    ULONG ready_at; ULONG cancel_at;
    BOOLEAN never; BOOLEAN cancelled; BOOLEAN done; BOOLEAN shorten;
};
#define MOCK_MAX_IRP 4096
static MOCK_IRP g_irp_store[MOCK_MAX_IRP];
static int g_irp_n = 0;
static ULONG g_plan_delay[256];
static BOOLEAN g_plan_never[256];
static ULONG g_plan_short[256];
static int g_fail_build_at = -1;
static int g_cancel_delay = 1;
static int g_outstanding = 0;
static int g_max_outstanding = 0;
static int g_calls = 0;
static int g_cancel_calls = 0;
static int g_unbounded_bad = 0;
static int g_bad_major = 0;
static STFS_WIN_DEV *g_dev = NULL;
static LONG g_seen_inflight[64];
static int g_seen_n = 0;
static LONG g_seen_inflight_max = 0;

static UCHAR src_byte(ULONG64 off) { return (UCHAR)((off * 37ull + (off >> 9) * 11ull + 7ull) & 0xFFu); }

static void mock_complete(MOCK_IRP *r, NTSTATUS st, ULONG info, int copy)
{
    ULONG i;
    if (r == NULL || r->done) { return; }
    if (copy && r->major == IRP_MJ_WRITE && r->off + (ULONG64)info <= (ULONG64)DISK_BYTES) {
        for (i = 0u; i < info; i++) { g_disk[(size_t)r->off + i] = r->buf[i]; }
    }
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
    r->major = major; r->len = len; r->off = (ULONG64)off->QuadPart;
    r->buf = (PUCHAR)buf; r->ev = ev; r->iosb = iosb;
    r->never = g_plan_never[seq % 256u];
    r->shorten = (g_plan_short[seq % 256u] != 0u) ? TRUE : FALSE;
    r->ready_at = g_now + g_plan_delay[seq % 256u];
    g_irp_n++;
    return r;
}

static NTSTATUS IoCallDriver(PDEVICE_OBJECT dev, PIRP irp)
{
    LONG cur;
    (void)dev;
    g_calls++;
    g_outstanding++;
    if (g_outstanding > g_max_outstanding) { g_max_outstanding = g_outstanding; }
    if (irp->major != IRP_MJ_WRITE) { g_bad_major++; }
    cur = (g_dev != NULL) ? g_dev->io_inflight : -1;
    if (g_seen_n < 64) { g_seen_inflight[g_seen_n++] = cur; }
    if (cur > g_seen_inflight_max) { g_seen_inflight_max = cur; }
    return STATUS_PENDING;
}

static BOOLEAN IoCancelIrp(PIRP irp)
{
    if (irp == NULL || irp->done) { return FALSE; }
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
    ULONG dur = 0u, target, ct, info;
    (void)reason; (void)mode; (void)alertable;
    r = mock_find(ev);
    if (r == NULL) { return ev->signaled ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL; }
    if (timeout == NULL) {
        if (r->cancelled) {
            if (r->cancel_at > g_now) { g_now = r->cancel_at; }
            mock_complete(r, STATUS_CANCELLED, 0u, 0);
            return STATUS_SUCCESS;
        }
        if (!r->never) {
            if (r->ready_at > g_now) { g_now = r->ready_at; }
            info = r->shorten ? (r->len / 2u) : r->len;
            mock_complete(r, STATUS_SUCCESS, info, 1);
            return STATUS_SUCCESS;
        }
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
        else {
            info = r->shorten ? (r->len / 2u) : r->len;
            mock_complete(r, STATUS_SUCCESS, info, 1);
        }
        return STATUS_SUCCESS;
    }
    g_now = target;
    return STATUS_TIMEOUT;
}
"""

TEST = r"""
static int g_checks = 0, g_fails = 0;
#define TCHECK(c) do { g_checks++; if (!(c)) { g_fails++; printf("  FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static void src_fill(ULONG64 off, ULONG len)
{
    ULONG i;
    for (i = 0u; i < len; i++) { g_src[i] = src_byte(off + (ULONG64)i); }
}
static int disk_matches(ULONG64 off, ULONG len)
{
    ULONG i;
    for (i = 0u; i < len; i++) { if (g_disk[(size_t)off + i] != src_byte(off + (ULONG64)i)) { return 0; } }
    return 1;
}

static void mock_reset(void)
{
    int i;
    g_now = 0u; g_irp_n = 0; g_outstanding = 0; g_max_outstanding = 0; g_calls = 0;
    g_cancel_calls = 0; g_unbounded_bad = 0; g_bad_major = 0;
    g_seen_n = 0; g_seen_inflight_max = 0; g_fail_build_at = -1; g_cancel_delay = 1;
    for (i = 0; i < 256; i++) { g_plan_delay[i] = 0u; g_plan_never[i] = FALSE; g_plan_short[i] = 0u; }
    g_wr_queue_batch_n = 0; g_wr_queue_depth_max = 0; g_wr_queue_inflight = 0;
    g_wr_hang_n = 0; g_wrq_wait_max_ms = 0; g_wrq_bytes = 0; g_wrq_ms = 0;
    g_io_ok_n = 0; g_io_err_n = 0; g_io_to_n = 0; g_io_done_set = 0;
    g_fsd_cancel_n = 0; g_fsd_ctmo_n = 0; g_fsd_wait_bad_n = 0;
    memset(g_disk, 0, sizeof(g_disk));
}

int main(void)
{
    STFS_WIN_DEV d;
    MOCK_DEV dev;
    uint32_t done = 0u;
    BOOLEAN ab = FALSE, handled = FALSE;
    NTSTATUS st;
    const ULONG CH = 64u * 1024u;

    memset(&d, 0, sizeof(d)); memset(&dev, 0, sizeof(dev)); g_dev = &d;

    /* 1. WriteDepth 关（无池）：handled=0、一个 IRP 都不建 —— 逐字旧串行路。 */
    mock_reset();
    d.wrq.slots = NULL; d.wrq.depth = 0u;
    src_fill(0x100000ull, 4u * CH);
    st = StfsWinWrQueueXfer(&d, &dev, g_src, 0x100000ull, 4u * CH, 512u, 2000u, &done, &ab, &handled);
    TCHECK(st == STATUS_SUCCESS && handled == FALSE && g_calls == 0 && done == 0u);
    printf("  depth-off: handled=%d calls=%d\n", (int)handled, g_calls);

    /* 2. depth=4 / 4 块：先全提交再逐个等；耗时为 max 不是 sum；盘上字节 == 源字节。 */
    mock_reset();
    StfsWinWrQueueSetup(&d, 4u);
    TCHECK(d.wrq.depth == 4u && d.wrq.slots != NULL && g_wr_depth_cfg == 4 && g_wr_depth_clamp_n == 0);
    { int i; for (i = 0; i < 4; i++) { g_plan_delay[i] = 40u; } }
    src_fill(0x100000ull, 4u * CH);
    st = StfsWinWrQueueXfer(&d, &dev, g_src, 0x100000ull, 4u * CH, 512u, 2000u, &done, &ab, &handled);
    TCHECK(handled == TRUE && st == STATUS_SUCCESS && ab == FALSE);
    TCHECK(done == 4u * CH);
    TCHECK(g_max_outstanding == 4 && g_wr_queue_depth_max == 4 && g_wr_queue_batch_n == 1);
    TCHECK(g_now == 40u);   /* sum 会到 160ms */
    TCHECK(g_bad_major == 0);   /* 必须是 IRP_MJ_WRITE，不能是读 */
    TCHECK(disk_matches(0x100000ull, 4u * CH));
    TCHECK(d.io_inflight == 0 && g_wr_queue_inflight == 0 && g_outstanding == 0);
    TCHECK(g_seen_n == 4 && g_seen_inflight[0] == 1 && g_seen_inflight[1] == 2 &&
           g_seen_inflight[2] == 3 && g_seen_inflight[3] == 4 && g_seen_inflight_max == 4);
    TCHECK(g_wrq_bytes == 4u * CH && g_wrq_ms == 40u && g_wrq_wait_max_ms > 0);
    TCHECK(g_wr_hang_n == 0 && g_fsd_cancel_n == 0);
    printf("  depth=4/4chunks: ms=%u (serial 160) max_outstanding=%d WrQueueDepthMax=%ld batch=%ld disk_ok=%d\n",
           g_now, g_max_outstanding, (long)g_wr_queue_depth_max, (long)g_wr_queue_batch_n,
           disk_matches(0x100000ull, 4u * CH));
    StfsWinWrQueueFree(&d);
    TCHECK(d.wrq.slots == NULL && d.wrq.depth == 0u && g_alloc_live == 0);

    /* 3. depth=2 / 6 块：3 波，水面 2，120ms（串行 240ms），盘上内容仍逐字节相同。 */
    mock_reset(); StfsWinWrQueueSetup(&d, 2u);
    { int i; for (i = 0; i < 6; i++) { g_plan_delay[i] = 40u; } }
    src_fill(0x200000ull, 6u * CH); done = 0u; ab = FALSE; handled = FALSE;
    st = StfsWinWrQueueXfer(&d, &dev, g_src, 0x200000ull, 6u * CH, 512u, 2000u, &done, &ab, &handled);
    TCHECK(handled == TRUE && st == STATUS_SUCCESS && done == 6u * CH);
    TCHECK(g_max_outstanding == 2 && g_wr_queue_depth_max == 2 && g_wr_queue_batch_n == 3);
    TCHECK(g_now == 120u);
    TCHECK(disk_matches(0x200000ull, 6u * CH));
    TCHECK(d.io_inflight == 0 && g_wr_queue_inflight == 0);
    printf("  depth=2/6chunks: ms=%u (serial 240) waves=%ld max_outstanding=%d\n",
           g_now, (long)g_wr_queue_batch_n, g_max_outstanding);
    StfsWinWrQueueFree(&d);

    /* 4. 偏移不落在设备块上 ⇒ handled=0（不是满簇写，交回串行路）。 */
    mock_reset(); StfsWinWrQueueSetup(&d, 4u);
    src_fill(0x300000ull, 4u * CH); done = 0u; ab = FALSE; handled = FALSE;
    st = StfsWinWrQueueXfer(&d, &dev, g_src, 0x300800ull, 4u * CH, 4096u, 2000u, &done, &ab, &handled);
    TCHECK(st == STATUS_SUCCESS && handled == FALSE && g_calls == 0);
    StfsWinWrQueueFree(&d);

    /* 5. 只有一块（PhysLen == cap）⇒ 不排队：库侧绝大多数 64 KiB 笔就该走旧串行路。 */
    mock_reset(); StfsWinWrQueueSetup(&d, 4u);
    src_fill(0x400000ull, CH); done = 0u; ab = FALSE; handled = FALSE;
    st = StfsWinWrQueueXfer(&d, &dev, g_src, 0x400000ull, CH, 512u, 2000u, &done, &ab, &handled);
    TCHECK(st == STATUS_SUCCESS && handled == FALSE && g_calls == 0);
    StfsWinWrQueueFree(&d);

    /* 6. 短写（Information < len 且 Status=成功）⇒ 判错，只报前缀（半块绝不当成功）。 */
    mock_reset(); StfsWinWrQueueSetup(&d, 2u);
    g_plan_short[0] = 1u;
    src_fill(0x500000ull, 4u * CH); done = 0u; ab = FALSE; handled = FALSE;
    st = StfsWinWrQueueXfer(&d, &dev, g_src, 0x500000ull, 2u * CH, 512u, 2000u, &done, &ab, &handled);
    TCHECK(handled == TRUE && st == STATUS_DEVICE_DATA_ERROR);
    TCHECK(done == CH / 2u);   /* 前缀 = 真的落地的那半块，不报满 */
    TCHECK(g_io_err_n == 1);
    printf("  short-write: st=%lx done=%u err_n=%ld\n", (unsigned long)st, (unsigned)done, (long)g_io_err_n);
    StfsWinWrQueueFree(&d);

    /* 7. 共享 deadline：2 波 x 1200ms、预算 2000ms ⇒ 第二波超时；取消每个未完成槽后无超时等完成。 */
    mock_reset(); StfsWinWrQueueSetup(&d, 2u);
    { int i; for (i = 0; i < 4; i++) { g_plan_delay[i] = 1200u; } }
    src_fill(0x600000ull, 4u * CH); done = 0u; ab = FALSE; handled = FALSE;
    st = StfsWinWrQueueXfer(&d, &dev, g_src, 0x600000ull, 4u * CH, 512u, 2000u, &done, &ab, &handled);
    TCHECK(handled == TRUE && st == STATUS_IO_TIMEOUT && ab == TRUE);
    TCHECK(done == 2u * CH);
    TCHECK(g_cancel_calls == 2 && g_wr_hang_n == 2 && g_fsd_wait_bad_n == 0 && g_unbounded_bad == 0);
    TCHECK(g_now >= 2000u && g_now <= 2010u);
    TCHECK(g_outstanding == 0 && d.io_inflight == 0 && g_wr_queue_inflight == 0);
    printf("  shared-deadline: st=%lx ab=%d done=%u cancels=%d now=%u inflight=%ld\n",
           (unsigned long)st, (int)ab, (unsigned)done, g_cancel_calls, g_now, (long)d.io_inflight);
    StfsWinWrQueueFree(&d);

    /* 8. 第 2 块建 IRP 失败：已提交的仍等完，out_bytes_done = 连续成功前缀。 */
    mock_reset(); StfsWinWrQueueSetup(&d, 4u);
    g_fail_build_at = 1; g_plan_delay[0] = 20u;
    src_fill(0x700000ull, 3u * CH); done = 0u; ab = FALSE; handled = FALSE;
    st = StfsWinWrQueueXfer(&d, &dev, g_src, 0x700000ull, 3u * CH, 512u, 2000u, &done, &ab, &handled);
    TCHECK(st == STATUS_INSUFFICIENT_RESOURCES && ab == FALSE && done == CH);
    TCHECK(disk_matches(0x700000ull, CH));
    TCHECK(d.io_inflight == 0 && g_wr_queue_inflight == 0 && g_outstanding == 0);
    StfsWinWrQueueFree(&d);

    /* 9. 读写两池互不干扰 + 深度夹取。 */
    mock_reset();
    StfsWinRdQueueSetup(&d, 4u);
    StfsWinWrQueueSetup(&d, 65u);
    TCHECK(d.rdq.depth == 4u && d.wrq.depth == 8u);   /* 65 > 64 ⇒ 降到 8 并计数 */
    TCHECK(g_wr_depth_cfg == 8 && g_wr_depth_clamp_n == 1 && g_rd_depth_cfg == 4);
    TCHECK(d.rdq.slots != NULL && d.wrq.slots != NULL);
    StfsWinWrQueueFree(&d);
    TCHECK(d.wrq.slots == NULL && d.wrq.depth == 0u && d.rdq.slots != NULL && d.rdq.depth == 4u);
    StfsWinRdQueueFree(&d);
    TCHECK(g_alloc_live == 0);
    printf("  pools: bilateral independent; clamp 65->8 (clampN=%ld) live_allocs=%d\n",
           (long)g_wr_depth_clamp_n, g_alloc_live);

    printf("WRQUEUE checks=%d fails=%d\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
"""


def product_bits(source: str) -> list[str]:
    macros = MACROS.findall(source)
    if len(macros) < 3:
        raise RuntimeError("RDQ macros missing in source: found %d" % len(macros))
    a = SLOT_T.search(source)
    b = RDQ_T.search(source)
    if not a or not b:
        raise RuntimeError("STFS_WIN_RDQ typedefs missing in source")
    return macros + [a.group(0), b.group(0)]


WR_FUNCS = ("StfsWinIoNote", "StfsWinIoInflightAdd", "StfsWinQueueNoteXfer",
            "StfsWinIoQueuePoolFree", "StfsWinIoQueuePoolSetup",
            "StfsWinWrQueueFree", "StfsWinWrQueueSetup",
            # 读侧两个包装也切进来：判据 9 要证「读写两池互不干扰」——只说不动手不算证据。
            "StfsWinRdQueueFree", "StfsWinRdQueueSetup",
            "StfsWinQueueXferPrepare", "StfsWinWrQueueReap", "StfsWinWrQueueXfer")


def build_and_run(source: str, tmp: Path, name: str, zig: Path, repls=None) -> int:
    src = source
    if repls:
        for old, new in repls:
            # 同一个纪律在读写两个引擎里各出现一次（刻意同构）⇒ 变异允许命中多处；0 次仍判红。
            if src.count(old) < 1:
                raise RuntimeError("mutation anchor missing for %s: %s" % (name, old[:60]))
            src = src.replace(old, new)
    parts = [PRE_HEAD]
    parts += product_bits(src)
    parts += [PRE_MID]
    for fn in WR_FUNCS:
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
    """门禁盯的是「写侧可队列化的边界」与「写方向的物理纪律」，不是风格。"""
    bad: list[str] = []
    xf = _body(source, "WinXferPriv")
    qx = _body(source, "StfsWinWrQueueXfer")
    prep = _body(source, "StfsWinQueueXferPrepare")   # ★2026-12-20：准入前导已收进共享 helper
    reap = _body(source, "StfsWinWrQueueReap")
    pool = _body(source, "StfsWinIoQueuePoolSetup")
    if "Write != FALSE && Vol != NULL && QOk != FALSE" not in xf:
        bad.append("write hook must require QOk (full-cluster/non-RMW only)")
    if "StfsWinWrQueueXfer(Vol" not in xf:
        bad.append("WinXferPriv must call StfsWinWrQueueXfer with the volume context")
    if ("StfsWinQueueXferPrepare((d != NULL) ? &d->wrq : NULL" not in qx or
            "SectorSize, TRUE, out_bytes_done, out_abandoned, out_handled," not in qx):
        bad.append("write engine must route its admission gates through the shared StfsWinQueueXferPrepare(is_write=TRUE)")
    if "q->slots == NULL || q->depth < 2u" not in prep:
        bad.append("engine must be gated on the write pool being ready AND depth>=2")
    if "d->rdq" in qx:
        bad.append("write engine must never touch the read pool (they must stay independent)")
    if "is_write != FALSE && (PhysOff % (ULONG64)SectorSize) != 0ull" not in prep:
        bad.append("unaligned offset is not a full-cluster write: must stay on the serial path")
    if "IRP_MJ_WRITE" not in qx:
        bad.append("write engine must build IRP_MJ_WRITE requests")
    if "RtlCopyMemory(s->buf, (PUCHAR)PrivBuf + (ULONG_PTR)chunk_off, (SIZE_T)len);" not in qx:
        bad.append("data must be copied into the slot bounce BEFORE submit (never lend the caller buffer)")
    if qx.find("RtlCopyMemory(s->buf") > qx.find("IoCallDriver(Target, irp)"):
        bad.append("copy-in must happen before IoCallDriver")
    if "StfsWinAllPoison" in reap:
        bad.append("write direction has nothing to self-verify: no sentinel check allowed here")
    if "if (NT_SUCCESS(st) && got != s->len)" not in reap:
        bad.append("short write must be an error, not a silent success")
    if "KeWaitForMultipleObjects" in qx:
        bad.append("must NOT use KeWaitForMultipleObjects (64 limit)")
    if "budget < 2000u" not in qx or "elapsed >= budget" not in qx:
        bad.append("shared deadline: max(2000, library-given), per-wait budget = deadline - now")
    if "IoCancelIrp(t->irp)" not in qx:
        bad.append("timeout must IoCancelIrp each unfinished slot")
    if "KeWaitForSingleObject(&t->ev, Executive, KernelMode, FALSE, NULL)" not in qx:
        bad.append("after cancel must wait unbounded for the real completion")
    if 'StfsWinDiagFlush(L"WrCancelN"' not in qx:
        bad.append("write-side cancels must be visible (WrCancelN)")
    if "StfsWinIoInflightAdd(d, 1);   /* ★按 IRP 记账" not in qx:
        bad.append("io_inflight must be per submitted IRP")
    if qx.find("StfsWinIoInflightAdd(d, 1)") > qx.find("IoCallDriver(Target, irp)"):
        bad.append("io_inflight must increment BEFORE IoCallDriver")
    if qx.count("StfsWinIoInflightAdd(d, -1)") < 2:
        bad.append("io_inflight must decrement per completed IRP (normal + timeout paths)")
    if "eff > STFS_WIN_RDQ_MAX_DEPTH" not in pool:
        bad.append("shared pool builder must clamp at the 4 MiB hard bound")
    if '{ L"WriteDepth", 1u }' not in source:   # [2026-12-19] 默认 1 的真源 = 挂载期预热表项（task-192）
        bad.append("WriteDepth must default to 1 (Parameters\\WriteDepth)")
    if "StfsWinWrQueueSetup(d, wdp)" not in source:
        bad.append("mount must call StfsWinWrQueueSetup with the WriteDepth value")
    free_dev = slice_function(source, "StfsWinFreeDev")
    if free_dev is None or "StfsWinWrQueueFree(d);" not in free_dev.text:
        bad.append("StfsWinFreeDev must free the write pool")
    for k in ("WrQueueDepthMax", "WrQueueBatchN", "WrDepthCfg", "WrDepthClampN", "WrHangN", "WrQBps"):
        if ('StfsWinDiag(L"' + k + '"') not in source:
            bad.append("diag key not published: " + k)
    return bad


MUTANTS = [
    ("w1_serial_wave", "submit only one chunk per wave (queue collapses to depth 1)", [
        ("while (k < depth && chunk_off < (ULONG64)PhysLen) {",
         "while (k < 1u && chunk_off < (ULONG64)PhysLen) {"),
    ]),
    ("w2_deadline_per_wait", "each wait gets a fresh full budget (deadline not shared)", [
        ("ULONG elapsed = StfsWinBootMs() - start_ms;", "ULONG elapsed = 0u;"),
    ]),
    ("w3_no_cancel", "timeout does not IoCancelIrp unfinished slots", [
        ("(VOID)IoCancelIrp(t->irp);", "/* mutant: no cancel */"),
    ]),
    ("w4_per_call_inflight", "io_inflight incremented once per call (not per IRP)", [
        ("StfsWinIoInflightAdd(d, 1);   /* ★按 IRP 记账：每下发一笔 +1 */",
         "if (k == 0u) { StfsWinIoInflightAdd(d, 1); }"),
    ]),
    ("w5_no_copy_in", "submit the caller buffer content indirectly (no copy into the slot)", [
        ("RtlCopyMemory(s->buf, (PUCHAR)PrivBuf + (ULONG_PTR)chunk_off, (SIZE_T)len);",
         "RtlZeroMemory(s->buf, (SIZE_T)len);"),
    ]),
    ("w6_short_write_ok", "short write treated as success (half block reported as done)", [
        ("if (NT_SUCCESS(st) && got != s->len) {", "if (0) {"),
    ]),
    ("w7_no_unbounded_wait", "timeout returns without waiting for the cancelled IRP", [
        ("cst = KeWaitForSingleObject(&t->ev, Executive, KernelMode, FALSE, NULL);",
         "cst = STATUS_SUCCESS;"),
    ]),
    ("w8_no_align_gate", "queue unaligned offsets too (not a full-cluster write)", [
        ("if (is_write != FALSE && (PhysOff % (ULONG64)SectorSize) != 0ull) { return FALSE; }",
         "if (0) { return FALSE; }"),
    ]),
]

STATIC_MUTANTS = [
    ("s1_default_8", '{ L"WriteDepth", 1u }', '{ L"WriteDepth", 8u }'),   # [2026-12-19] 锚到挂载期预热表项（真源）
    ("s2_drop_diag_depthmax", 'StfsWinDiag(L"WrQueueDepthMax"', 'StfsWinDiag(L"WrQueueDepthWax"'),
    ("s3_drop_qok_gate", "Write != FALSE && Vol != NULL && QOk != FALSE",
     "Write != FALSE && Vol != NULL"),
    ("s4_drop_copy_in",
     "RtlCopyMemory(s->buf, (PUCHAR)PrivBuf + (ULONG_PTR)chunk_off, (SIZE_T)len);",
     "(void)PrivBuf;"),
    # 注意：读侧 reap 里有同名判断（同构），所以这条锚点必须带上写侧独有的注释，
    # 否则 replace(...,1) 会打到读侧、写侧门禁仍然绿 ⇒ 变异「存活」而判据其实没被碰到。
    ("s5_drop_short_write_gate",
     "        if (NT_SUCCESS(st) && got != s->len) {\n            /* 短写**不得**被成功掩盖",
     "        if (0) {\n            /* 短写**不得**被成功掩盖"),
    ("s6_drop_align_gate", "if (is_write != FALSE && (PhysOff % (ULONG64)SectorSize) != 0ull) { return FALSE; }",
     "if (0) { return FALSE; }"),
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
        print("SUMMARY selftest_wrqueue verdict=FAIL gates=%d" % len(gates))
        return 1
    print("WRQUEUE static gates: OK")
    with _tmpdir.tmpdir(prefix="selftest_wrqueue_") as tmp:
        rc = build_and_run(source, tmp, "real", zig)
        if rc != 0:
            print("SUMMARY selftest_wrqueue verdict=FAIL (runtime)")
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
            print("WRQUEUE mutations=%d caught=%d" % (caught, caught))
    print("SUMMARY selftest_wrqueue verdict=PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
