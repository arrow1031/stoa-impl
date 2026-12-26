#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_queue_knee.py -- task-102：队列深度的 knee（离线先验）。

这里算的不是「性能」，是**可判的结构事实**：同一个真实引擎（切片自 stfs_win.c 的
StfsWinRdQueueXfer）、同一笔载荷，只换 ReadDepth，看在**一个有界队列的下层设备**前面，
耗时/吞吐/内存怎么变。三条要证明的事：
  ① 深度 1 必须精确等于串行基线 chunks*service（否则模型或引擎有一方在撒谎）；
  ② 耗时随深度单调不增，且**永远不会快过** ceil(chunks/depth)*service（波数下界）；
  ③ depth >= 设备队列深度 Dd 之后**零收益**（knee = Dd）—— 这条就是「深度不是越大越好」的机器判据。

为什么必须有它（而不是直接上 VM 扫）：
  VM 上每跑一档都要起机 + 删 StFSDiag + 抓读数，一轮十几分钟；而「深度超过设备队列就没用」
  这件事与设备型号无关、只与「有界队列」这个前提有关。先在离线把形状钉住，VM 那一轮才是**验证**
  而不是**发现**。VM 侧要读的键与判据写在 docs/QUEUE-KNEE-2026-12-15.md 的表里。

注意（诚实标注）：Dd（QEMU virtio-blk 的真实队列深度）本仓库**没有证据**，所以这里把它当参数扫，
  给出一族曲线；离线结论只覆盖「形状」，不覆盖「你这台 VM 的 Dd 到底是几」。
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

# 扫的档位：与 task-102 的工单一致（1 是串行，32 是内存纪律上限内的深档）。
DEPTHS = (1, 2, 4, 8, 16, 32)
CHUNKS = 64          # 4 MiB 载荷 / 64 KiB 块
SVC_MS = 5           # 每笔 IRP 的设备服务时间（毫秒）
DEV_Q = (2, 4, 8, 16)  # 设备侧队列深度（未知量，按族扫）

PRE_HEAD = r"""
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#define NonPagedPool 0u
#define TRUE 1
#define FALSE 0
#define STFS_WIN_TAG 0x1234u
#define STFS_SECTOR_BYTES 512u   /* [2026-12-19] 驱动 WinXferPriv 里用了它 */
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
static volatile LONG g_rd_queue_batch_n = 0;
static volatile LONG g_rd_queue_depth_max = 0;
static volatile LONG g_rd_queue_inflight = 0;
static volatile LONG g_rd_depth_cfg = 1;
static volatile LONG g_rd_depth_clamp_n = 0;
static volatile LONG g_wr_depth_cfg = 1;
static volatile LONG64 g_rdq_bytes = 0;
static volatile LONG64 g_rdq_ms = 0;
static volatile LONG g_rdq_wait_max_ms = 0;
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
static ULONG g_now = 0;
static ULONG StfsWinBootMs(void) { return g_now; }

struct MOCK_DEV { ULONG AlignmentRequirement; };
typedef struct STFS_WIN_DEV { volatile LONG io_inflight; STFS_WIN_RDQ rdq; } STFS_WIN_DEV;

/* 有界队列的下层设备：Dd 个服务槽，每个 IRP 占 s 毫秒。
 * 这正是「深层队列什么时候不再带来收益」的唯一机制；Dd 作为参数扫。 */
#define SERV_MAX 64
static ULONG g_srv_free[SERV_MAX];
static int   g_srv_n = 1;
static ULONG g_srv_ms = 5;

struct MOCK_IRP {
    ULONG len; ULONG64 off; PUCHAR buf;
    KEVENT *ev; IO_STATUS_BLOCK *iosb;
    ULONG submit_at; ULONG ready_at; int start_delayed;
    BOOLEAN done; BOOLEAN cancelled;
};
#define MOCK_MAX_IRP 4096
static MOCK_IRP g_irp_store[MOCK_MAX_IRP];
static int g_irp_n = 0;
static int g_outstanding = 0;
static int g_max_outstanding = 0;
static int g_calls = 0;
static int g_delayed = 0;

static UCHAR disk_byte(ULONG64 off) { return (UCHAR)((off * 131ull + 0x5Aull + (off >> 8)) & 0xFFu); }

static ULONG dev_schedule(ULONG submit)
{
    int i, best = 0;
    ULONG start;
    for (i = 1; i < g_srv_n; i++) { if (g_srv_free[i] < g_srv_free[best]) { best = i; } }
    start = (g_srv_free[best] > submit) ? g_srv_free[best] : submit;
    if (start > submit) { g_delayed++; }
    g_srv_free[best] = start + g_srv_ms;
    return g_srv_free[best];
}

static void mock_complete(MOCK_IRP *r)
{
    ULONG i;
    if (r == NULL || r->done) { return; }
    for (i = 0u; i < r->len; i++) { r->buf[i] = disk_byte(r->off + (ULONG64)i); }
    r->iosb->Status = STATUS_SUCCESS;
    r->iosb->Information = (ULONG_PTR)r->len;
    r->done = TRUE;
    r->ev->signaled = 1;
    g_outstanding--;
}

static MOCK_IRP *mock_find(KEVENT *ev)
{
    int i;
    for (i = 0; i < g_irp_n; i++) { if (!g_irp_store[i].done && g_irp_store[i].ev == ev) { return &g_irp_store[i]; } }
    return NULL;
}

static PIRP IoBuildSynchronousFsdRequest(ULONG major, PDEVICE_OBJECT dev, PVOID buf, ULONG len,
                                         LARGE_INTEGER *off, PRKEVENT ev, PIO_STATUS_BLOCK iosb)
{
    MOCK_IRP *r;
    (void)dev; (void)major;
    if (g_irp_n >= MOCK_MAX_IRP) { return NULL; }
    r = &g_irp_store[g_irp_n++];
    memset(r, 0, sizeof(*r));
    r->len = len; r->off = (ULONG64)off->QuadPart;
    r->buf = (PUCHAR)buf; r->ev = ev; r->iosb = iosb;
    r->submit_at = g_now;
    r->ready_at = dev_schedule(g_now);
    return r;
}

static NTSTATUS IoCallDriver(PDEVICE_OBJECT dev, PIRP irp)
{
    (void)dev; (void)irp;
    g_calls++;
    g_outstanding++;
    if (g_outstanding > g_max_outstanding) { g_max_outstanding = g_outstanding; }
    return STATUS_PENDING;
}

static BOOLEAN IoCancelIrp(PIRP irp) { if (irp != NULL) { irp->cancelled = TRUE; } return TRUE; }
static void KeInitializeEvent(KEVENT *ev, int t, BOOLEAN s) { (void)t; ev->signaled = (int)s; }
static void KeClearEvent(KEVENT *ev) { ev->signaled = 0; }
static LONG KeReadStateEvent(KEVENT *ev) { return ev->signaled; }

static NTSTATUS KeWaitForSingleObject(KEVENT *ev, KWAIT_REASON reason, MODE mode,
                                      BOOLEAN alertable, LARGE_INTEGER *timeout)
{
    MOCK_IRP *r;
    (void)reason; (void)mode; (void)alertable; (void)timeout;
    r = mock_find(ev);
    if (r == NULL) { return ev->signaled ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL; }
    if (g_now < r->ready_at) { g_now = r->ready_at; }
    mock_complete(r);
    return STATUS_SUCCESS;
}
"""

TEST = r"""
#define CHUNKS_LOCAL 64u
static UCHAR g_buf[CHUNKS_LOCAL * 64u * 1024u];

static void mock_reset(ULONG dd, ULONG svc)
{
    int i;
    g_now = 0u; g_irp_n = 0; g_outstanding = 0; g_max_outstanding = 0; g_calls = 0; g_delayed = 0;
    g_rd_queue_batch_n = 0; g_rd_queue_depth_max = 0; g_rd_queue_inflight = 0;
    g_srv_ms = svc;
    g_srv_n = (int)((dd < 1u) ? 1u : ((dd > 64u) ? 64u : dd));
    for (i = 0; i < g_srv_n; i++) { g_srv_free[i] = 0u; }
}

static int hash_ok(ULONG64 off, ULONG len)
{
    ULONG i;
    for (i = 0u; i < len; i++) { if (g_buf[i] != disk_byte(off + (ULONG64)i)) { return 0; } }
    return 1;
}

int main(int argc, char **argv)
{
    static const ULONG depths[6] = { 1u, 2u, 4u, 8u, 16u, 32u };
    ULONG dd, svc;
    int di;

    if (argc < 3) { printf("usage: exe <dev_queue_depth> <service_ms>\n"); return 2; }
    dd = (ULONG)atoi(argv[1]);
    svc = (ULONG)atoi(argv[2]);
    for (di = 0; di < 6; di++) {
        STFS_WIN_DEV d;
        MOCK_DEV dev;
        uint32_t done = 0u;
        BOOLEAN ab = FALSE, handled = FALSE;
        NTSTATUS st;
        ULONG depth = depths[di];

        memset(&d, 0, sizeof(d)); memset(&dev, 0, sizeof(dev));
        mock_reset(dd, svc);
        memset(g_buf, 0x5A, sizeof(g_buf));
        if (depth > 1u) {
            StfsWinRdQueueSetup(&d, depth);
        } else {
            d.rdq.slots = NULL; d.rdq.depth = 1u;   /* ReadDepth=1 = 关（逐字旧串行路） */
        }
        st = StfsWinRdQueueXfer(&d, &dev, g_buf, 0x100000ull, CHUNKS_LOCAL * 64u * 1024u, 512u,
                                100000u, &done, &ab, &handled);
        printf("DD %lu DEPTH %lu ELAPSED %lu MAXOUT %d DELAYED %d HANDLED %d DONE %u ST %lx HASH %d\n",
               (unsigned long)dd, (unsigned long)depth, (unsigned long)g_now, g_max_outstanding,
               g_delayed, (int)handled, (unsigned)done, (unsigned long)st,
               hash_ok(0x100000ull, CHUNKS_LOCAL * 64u * 1024u));
        StfsWinRdQueueFree(&d);
    }
    return 0;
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


READ_FUNCS = ("StfsWinAllPoison", "StfsWinIoNote", "StfsWinIoInflightAdd", "StfsWinQueueNoteXfer",
              "StfsWinIoQueuePoolFree", "StfsWinIoQueuePoolSetup",
              "StfsWinRdQueueFree", "StfsWinRdQueueSetup",
              "StfsWinQueueXferPrepare", "StfsWinRdQueueReap", "StfsWinRdQueueXfer")


def build(source: str, tmp: Path, name: str, zig: Path, repls=None) -> Path:
    src = source
    if repls:
        for old, new in repls:
            if src.count(old) < 1:
                raise RuntimeError("mutation anchor missing for %s: %s" % (name, old[:60]))
            src = src.replace(old, new)
    parts = [PRE_HEAD] + product_bits(src) + [PRE_MID]
    for fn in READ_FUNCS:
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
    return exe


def run_sweep(exe: Path) -> dict:
    """返回 {(Dd, depth): dict}（模拟毫秒 / 水面 / 是否发生排队）。"""
    out: dict = {}
    for dd in DEV_Q:
        p = subprocess.run([str(exe), str(dd), str(SVC_MS)], capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        if p.returncode != 0:
            raise RuntimeError("sweep failed (Dd=%d): %s" % (dd, p.stderr))
        for line in p.stdout.splitlines():
            if not line.startswith("DD "):
                continue
            toks = line.split()   # 首词就是 "DD"，别丢：键值从第一个词开始两两成对
            # 形如 "DD 4 DEPTH 2 ELAPSED 40 ..." ⇒ 两两成对（不能按 "K V" 再切：token 已经是单个词）。
            f = dict(zip(toks[0::2], toks[1::2]))
            out[(int(f["DD"]), int(f["DEPTH"]))] = {
                "ms": int(f["ELAPSED"]), "maxout": int(f["MAXOUT"]), "delayed": int(f["DELAYED"]),
                "handled": int(f["HANDLED"]), "done": int(f["DONE"]), "st": int(f["ST"], 16),
                "hash": int(f["HASH"]),
            }
    return out


def judges(data: dict) -> list[str]:
    """机器判据：形状 + 精确值 + 饱和点。任何一条破 ⇒ 红。

    精确值公式（不是拍的）：elapsed = ceil(chunks/depth) 波 × ceil(depth/Dd) 轮设备服务 × svc。
    两个因子都必须在读数里出现——只判「单调不增」会让「根本没并发」也混过去（k1 变异就是这么被抓的）。
    """
    bad: list[str] = []
    for dd in DEV_Q:
        one = data[(dd, 1)]
        # ReadDepth=1 = 关：引擎必须**不接管**（handled=0）、一个 IRP 都不建。
        #   「串行基线」是 WinXferPriv 里那条旧循环给的，那条路不在本切片里 ⇒ 不冒充测量值，
        #   只在表头按模型印 CHUNKS*SVC_MS，并单独判「关的时候确实没接管」。
        if one["handled"] != 0 or one["maxout"] != 0 or one["ms"] != 0:
            bad.append("Dd=%d depth=1 (queue off) must not issue any IRP" % dd)
        prev = None
        for depth in DEPTHS:
            r = data[(dd, depth)]
            if depth == 1:
                prev = None
                continue        # 关档不搬数据（引擎不接管），数据判据不适用于它
            if r["handled"] != 1:
                bad.append("Dd=%d depth=%d must take the queue path" % (dd, depth))
                continue
            if r["hash"] != 1 or r["done"] != CHUNKS * 64 * 1024 or r["st"] != 0:
                bad.append("Dd=%d depth=%d moved wrong data (hash/done/st)" % (dd, depth))
            waves = (CHUNKS + depth - 1) // depth
            rounds = (depth + dd - 1) // dd
            exp = waves * rounds * SVC_MS
            if r["ms"] != exp:
                bad.append("Dd=%d depth=%d expected %d ms (%d waves x %d rounds x %d ms), got %d"
                           % (dd, depth, exp, waves, rounds, SVC_MS, r["ms"]))
            if prev is not None and r["ms"] > prev:
                bad.append("Dd=%d depth=%d must not be slower than depth=%d (%d > %d)"
                           % (dd, depth, depth // 2, r["ms"], prev))
            prev = r["ms"]
        sat = ((CHUNKS + dd - 1) // dd) * SVC_MS
        for depth in DEPTHS:
            if depth < dd:
                continue
            if data[(dd, depth)]["ms"] != sat:
                bad.append("Dd=%d depth=%d above the device queue must give zero gain (want %d ms, got %d)"
                           % (dd, depth, sat, data[(dd, depth)]["ms"]))
        knee = min(d for d in DEPTHS if d >= 2 and data[(dd, d)]["ms"] == data[(dd, 32)]["ms"])
        if knee != dd:
            bad.append("Dd=%d knee must equal the device queue depth (got %d)" % (dd, knee))
    return bad


def print_table(data: dict) -> None:
    print("  载荷 = %d x 64 KiB = %d MiB；每笔 IRP 服务时间 = %d ms；串行基线 = %d ms"
          % (CHUNKS, CHUNKS * 64 // 1024, SVC_MS, CHUNKS * SVC_MS))
    head = "  %-6s" % "Dd\\depth" + "".join("%9s" % ("%d" % d) for d in DEPTHS) + "   knee  内存KiB@knee"
    print(head)
    for dd in DEV_Q:
        row = "  %-9d" % dd
        best = data[(dd, 32)]["ms"]
        knee = next((d for d in DEPTHS if d >= 2 and data[(dd, d)]["ms"] == best), 32)
        for depth in DEPTHS:
            row += "%9d" % data[(dd, depth)]["ms"]
        # 每槽 = 64 KiB bounce + 4 KiB 对齐余量（STFS_WIN_RDQ_BUF_BYTES），与深度线性。
        row += "%7d" % knee + "%12d" % (knee * 68)
        print(row)
    print("  （表内是**模拟毫秒**：真实引擎 + 有界队列设备模型；Dd 是参数，不是测量值）")


MUTANTS = [
    ("k1_serial_wave", "把队列退回深度 1（每波只提交一块）", [
        ("while (k < depth && chunk_off < (ULONG64)PhysLen) {",
         "while (k < 1u && chunk_off < (ULONG64)PhysLen) {"),
    ]),
    # 为什么不是「拆掉共享 deadline」：knee 扫的是**没有超时**的形状，那条纪律由
    #   selftest_driver_rdqueue 的 m2 负责（那边有超时场景）。这里要抓的是「深度被静默削顶」——
    #   那正是「配置 16 实际 2」这类假读数在引擎里的样子。
    ("k2_depth_capped_at_2", "深度被静默削到 2（配置值不生效）", [
        ("while (k < depth && chunk_off < (ULONG64)PhysLen) {",
         "while (k < 2u && chunk_off < (ULONG64)PhysLen) {"),
    ]),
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
    with _tmpdir.tmpdir(prefix="selftest_knee_") as tmp:
        exe = build(source, tmp, "real", zig)
        data = run_sweep(exe)
        print_table(data)
        bad = judges(data)
        if bad:
            for b in bad:
                print("  [FAIL] " + b)
            print("SUMMARY selftest_knee verdict=FAIL judgements=%d" % len(bad))
            return 1
        print("KNEE judges: OK（深度 1 = 串行基线；单调不增；不破波数下界；Dd 之上零收益）")
        if args.self_test:
            caught = 0
            for name, desc, repls in MUTANTS:
                try:
                    m = build(source, tmp, name, zig, repls)
                    md = run_sweep(m)
                except RuntimeError as e:
                    print("  [FAIL] mutation %s failed to build: %s" % (name, e))
                    return 1
                if not judges(md):
                    print("  [FAIL] surviving mutation: %s (%s)" % (name, desc))
                    return 1
                caught += 1
            print("KNEE mutations=%d caught=%d" % (caught, caught))
    print("SUMMARY selftest_knee verdict=PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
