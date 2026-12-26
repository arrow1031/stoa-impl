#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_wcoal.py -- task-101b 跨 IRP 写合并：判据本体（真编译 + 真跑）+ 变异自证。

Production code under test (mechanically sliced from windows-driver/stfs_win.c, verbatim):
  StfsWinWcoalWindow / StfsWinWcoalArm / StfsWinWcoalFlush / StfsWinWcoalDrainAll /
  StfsWinWcoalDrainOverlap / StfsWinWcoalOffer / StfsWinWcoalWorker / StfsWinWcoalDpc /
  StfsWinWcoalInit / StfsWinWcoalTeardown / StfsWinWcoalFree
  + StfsWinComplete / StfsWinSetIoPosition（完成与文件指针口径 = 与逐 IRP 路径同一份实现）
  + 三个类型（STFS_WIN_WCOAL_ENT / _BATCH / _WCOAL）与 10 条 STFS_WIN_WCOAL_* 常量

判据（每条都是数；CHECK 表在 verify/test_driver_wcoal.inc.c）：
  1. 窗口 = clamp(max(4 KiB, NPWG), 4 KiB, 128 KiB)；NPWG 读不到 ⇒ 今天的 128 KiB。
  2. 默认关：零分配、零布防、每写一次 file_write（逐字今天）。
  3. 窗口 = 4 KiB ⇒ **不启用**：下发次数与尺寸序列与"关"逐字相同。
  4. 256 x 4 KiB 顺序写 ⇒ file_write **8** 次（今天 256 次），落盘内容逐字节一致。
  5. 不满一批 ⇒ 计时器（DPC -> work item）落盘，不许永远挂着。
  6. 随机写一次都不挂起；7. 批内取消只影响那一条；8. 批失败/部分写整批失败；
  9. 拆除 / FlushBuffers / 重叠读必须冲批（不丢完成、remove lock 配平）；10. 五道入口闸门直通。

用法：
  python verify/selftest_driver_wcoal.py             # 跑判据
  python verify/selftest_driver_wcoal.py --self-test # 追加 7 条运行期变异 + 3 条静态面变异
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import pathlib as _pl

sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir
from selftest_driver_io import find_zig, slice_function, slice_struct

ROOT = _pl.Path(__file__).resolve().parent.parent
SRC = ROOT / "windows-driver" / "stfs_win.c"

CONST_RE = re.compile(r"(?m)^#define (?:STFS_WIN_WCOAL_\w+|STFS_WIN_IO_BATCH_BYTES)\s+.*$")
GLOBAL_RE = re.compile(r"(?m)^static volatile LONG g_wc_\w+\s*=\s*0;[^\n]*$")
TYPES = ("STFS_WIN_WCOAL_ENT", "STFS_WIN_WCOAL_BATCH", "STFS_WIN_WCOAL")
FUNCS = (
    "StfsWinWcoalNoteSkip", "StfsWinWcoalWindow", "StfsWinWcoalArm", "StfsWinWcoalFlush", "StfsWinWcoalDrainAll",
    "StfsWinWcoalDrainOverlap", "StfsWinWcoalOffer", "StfsWinWcoalWorker", "StfsWinWcoalDpc",
    "StfsWinWcoalInit", "StfsWinWcoalTeardown", "StfsWinWcoalFree",
    "StfsWinComplete", "StfsWinSetIoPosition",
)

TEST = (ROOT / "verify" / "test_driver_wcoal.inc.c").read_text(encoding="utf-8")


def product_parts(source: str):
    consts = CONST_RE.findall(source)
    if len(consts) < 10:
        raise RuntimeError("STFS_WIN_WCOAL_* / STFS_WIN_IO_BATCH_BYTES 常量缺失（找到 %d 条）" % len(consts))
    types = []
    for t in TYPES:
        sl = slice_struct(source, t)
        if sl is None:
            raise RuntimeError("missing production type " + t)
        types.append(sl)
    globals_ = GLOBAL_RE.findall(source)
    if len(globals_) < 10:
        raise RuntimeError("g_wc_* 计数器缺失（找到 %d 条）" % len(globals_))
    funcs = []
    for fn in FUNCS:
        sl = slice_function(source, fn)
        if sl is None:
            raise RuntimeError("missing production function " + fn)
        funcs.append(sl)
    return consts, globals_, types, funcs


def build_tu(source: str) -> str:
    consts, globals_, types, funcs = product_parts(source)
    parts = [PRELUDE_A, "\n".join(consts), "\n", "\n".join(globals_), "\n"]
    for sl in types:
        parts.append('\n#line %d "production-stfs_win.c"\n' % sl.line)
        parts.append(sl.text + "\n")
    parts.append(PRELUDE_B)
    for sl in funcs:
        parts.append('\n#line %d "production-stfs_win.c"\n' % sl.line)
        parts.append(sl.text + "\n")
    parts.append(TEST)
    return "\n".join(parts)

PRELUDE_A = r'''/* ---- 内核/库的替身面：只编出本切片真正用到的那一块（不存在的东西一个都不假装） ---- */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <wchar.h>
#include <stddef.h>

typedef uint8_t  UCHAR;
typedef uint8_t  BOOLEAN;
typedef void     VOID;
typedef void    *PVOID;
typedef uint32_t ULONG;
typedef int32_t  LONG;
typedef int64_t  LONG64;
typedef uint64_t ULONG64;
typedef uintptr_t ULONG_PTR;
typedef int32_t  NTSTATUS;
typedef uint8_t  KIRQL;
typedef uintptr_t KSPIN_LOCK;
typedef int32_t  stfs_status_t;
typedef uint32_t stfs_handle_t;
typedef wchar_t  WCHAR;
typedef const wchar_t *PCWSTR;
typedef struct { LONG64 QuadPart; } LARGE_INTEGER;
typedef int64_t  LONGLONG;
typedef uint64_t SIZE_T;
typedef struct { LONG n; } ERESOURCE;
#define DelayedWorkQueue 0
#define IO_NO_INCREMENT  0u

#define TRUE  1
#define FALSE 0
#define PASSIVE_LEVEL  0u
#define APC_LEVEL      1u
#define DISPATCH_LEVEL 2u
#define KernelMode 0
#define NonPagedPool 1u
#define NonPagedPoolNx 1u
#define STFS_WIN_TAG 0x5773436Cu
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define IRP_PAGING_IO 0x00000020u
#define FO_SYNCHRONOUS_IO 0x00000002u

#define STATUS_SUCCESS                ((NTSTATUS)0x00000000)
#define STATUS_PENDING                ((NTSTATUS)0x00000103)
#define STATUS_CANCELLED              ((NTSTATUS)0xC0000120)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009A)
#define STATUS_IO_DEVICE_ERROR        ((NTSTATUS)0xC0000185)
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)

#define STFS_OK                ((stfs_status_t)0)
#define STFS_ERR_IO            ((stfs_status_t)-5)
#define STFS_ERR_JOURNAL_FULL  ((stfs_status_t)-90)
#define STFS_ERR_NOT_SUPPORTED ((stfs_status_t)-6)

/* 库面：只给 stfs_write_options_t / stfs_write_result_t / stfs_buffer_segment_t 里被用到的字段。 */
typedef struct { uint64_t offset; uint64_t length; } stfs_buffer_segment_t;
typedef struct {
    uint32_t struct_size;
    stfs_handle_t handle;
    uint64_t offset;
    const uint8_t *base;
    uint32_t segment_count;
    uint32_t mode;
    uint64_t preallocate_bytes;
    uint32_t sparse;
    const stfs_buffer_segment_t *segments;
} stfs_write_options_t;
typedef struct { uint32_t struct_size; uint64_t bytes_written; } stfs_write_result_t;
typedef struct {
    stfs_status_t (*file_write)(const stfs_write_options_t *, stfs_write_result_t *);
} MOCK_API;

typedef struct _KDPC_T { void (*routine)(struct _KDPC_T *, void *, void *, void *); void *ctx; } KDPC;
typedef KDPC *PKDPC;
typedef struct { void (*fn)(void *); void *ctx; } WORK_QUEUE_ITEM;
typedef struct { LONG64 due; } KTIMER;
typedef struct { LONG n; } IO_REMOVE_LOCK;
typedef void *PDEVICE_OBJECT;

typedef struct { UCHAR Flags; LARGE_INTEGER CurrentByteOffset; } FILE_OBJECT, *PFILE_OBJECT;
typedef struct { PFILE_OBJECT FileObject; } IO_STACK_LOCATION, *PIO_STACK_LOCATION;

typedef struct MOCK_IRP {
    UCHAR   Flags;
    BOOLEAN Cancel;
    UCHAR   PendingReturned;
    struct { NTSTATUS Status; ULONG_PTR Information; } IoStatus;
    struct { struct { PVOID DriverContext[2]; } Overlay; } Tail;
    IO_STACK_LOCATION sp;
    int       id;
    int       pending;
    int       completed_n;
    NTSTATUS  done_status;
    ULONG_PTR done_info;
} MOCK_IRP, *PIRP;

/* 原子：真内核是 intrinsic，这里给同语义函数（判据只依赖语义）。 */
static LONG InterlockedIncrement(volatile LONG *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static LONG InterlockedExchange(volatile LONG *p, LONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{ LONG o = c; (void)__atomic_compare_exchange_n(p, &o, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return o; }

/* ---- 诊断闸门：把 (键, 值) 记在表里（= 注册表里最终会看到的值） ---- */
#define DIAG_MAX 96
static const WCHAR *g_diag_name[DIAG_MAX];
static ULONG g_diag_val[DIAG_MAX];
static int g_diag_n;
static void StfsWinDiag(const WCHAR *name, ULONG value)
{
    int i;
    for (i = 0; i < g_diag_n; i++) { if (wcscmp(g_diag_name[i], name) == 0) { g_diag_val[i] = value; return; } }
    if (g_diag_n < DIAG_MAX) { g_diag_name[g_diag_n] = name; g_diag_val[g_diag_n] = value; g_diag_n++; }
}
static void StfsWinDiagFlushKey(const WCHAR *name, ULONG value) { StfsWinDiag(name, value); }
static void StfsWinDiagFlush(const WCHAR *name, ULONG value) { StfsWinDiag(name, value); }
static ULONG diag_get(const WCHAR *name)
{
    int i;
    for (i = 0; i < g_diag_n; i++) { if (wcscmp(g_diag_name[i], name) == 0) { return g_diag_val[i]; } }
    return 0xDEADBEEFu;   /* 缺键与 0 必须分开：缺键是另一件事 */
}

/* ---- 局面账 ---- */
static struct { int n; uint64_t off[600]; uint32_t len[600]; stfs_status_t rc; int partial; } g_fw;
static struct { int set_n; int cancel_n; LONG64 due; } g_timer;
static struct { int runs; } g_work;
static struct { int n; int free_n; int fail; } g_alloc;
static struct { int acq; int rel; int fail; } g_rml;
static struct { int refs; } g_obj_refs;
static UCHAR   g_irql = PASSIVE_LEVEL;
static KDPC   *g_dpc_reg;
static uint8_t g_src[1024 * 1024];
static uint8_t g_img[1024 * 1024];
static MOCK_IRP g_irp_pool[800];
static int      g_irp_n;
static LONG g_tr_pending, g_tr_rc[8];
static LONG g_disp_n, g_disp_max_ms, g_disp_slow_n, g_disp_emit;
static ULONG g_stfs_rw_autocp = 0u;

static NTSTATUS StfsWinStatus(stfs_status_t rc)
{
    if (rc == STFS_OK) { return STATUS_SUCCESS; }
    return (NTSTATUS)(0xC0000000u | ((uint32_t)rc & 0x7FFu));
}
static void StfsWinUmDone(PIRP Irp, NTSTATUS st) { (void)Irp; (void)st; }
static LARGE_INTEGER KeQueryPerformanceCounter(LARGE_INTEGER *fq)
{
    static LONG64 t = 1000;
    LARGE_INTEGER r;
    t += 10;
    fq->QuadPart = 1000;
    r.QuadPart = t;
    return r;
}
static void IoCompleteRequest(PIRP irp, UCHAR prio)
{
    (void)prio;
    irp->completed_n++;
    irp->done_status = irp->IoStatus.Status;
    irp->done_info = irp->IoStatus.Information;
}
static void IoMarkIrpPending(PIRP irp) { irp->PendingReturned = TRUE; irp->pending = 1; }
static PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP irp) { return &irp->sp; }
static void ObReferenceObject(PVOID o) { (void)o; g_obj_refs.refs++; }
static void ObDereferenceObject(PVOID o) { (void)o; g_obj_refs.refs--; }
static NTSTATUS IoAcquireRemoveLock(IO_REMOVE_LOCK *l, PVOID tag)
{
    (void)l; (void)tag;
    if (g_rml.fail) { return STATUS_INSUFFICIENT_RESOURCES; }
    g_rml.acq++;
    return STATUS_SUCCESS;
}
static void IoReleaseRemoveLock(IO_REMOVE_LOCK *l, PVOID tag) { (void)l; (void)tag; g_rml.rel++; }
static void KeInitializeSpinLock(KSPIN_LOCK *p) { *p = 0; }
static void KeAcquireSpinLock(KSPIN_LOCK *p, KIRQL *old) { (void)p; *old = PASSIVE_LEVEL; }
static void KeReleaseSpinLock(KSPIN_LOCK *p, KIRQL old) { (void)p; (void)old; }
static void KeInitializeTimer(KTIMER *t) { t->due = 0; }
static void KeInitializeDpc(KDPC *d, void (*fn)(KDPC *, void *, void *, void *), void *ctx)
{
    d->routine = fn;
    d->ctx = ctx;
    g_dpc_reg = d;
}
static BOOLEAN KeSetTimer(KTIMER *t, LARGE_INTEGER due, KDPC *d)
{
    (void)t; (void)d;
    g_timer.set_n++;
    g_timer.due = due.QuadPart;
    return TRUE;
}
static BOOLEAN KeCancelTimer(KTIMER *t) { (void)t; g_timer.cancel_n++; return TRUE; }
static void ExInitializeWorkItem(PVOID item, void (*fn)(void *), PVOID ctx)
{
    WORK_QUEUE_ITEM *w = (WORK_QUEUE_ITEM *)item;
    w->fn = fn;
    w->ctx = ctx;
}
static void ExQueueWorkItem(PVOID item, int q)
{
    WORK_QUEUE_ITEM *w = (WORK_QUEUE_ITEM *)item;
    (void)q;
    g_work.runs++;
    w->fn(w->ctx);          /* 夹具里同步执行：worker 的内容一段不少地跑到 */
}
static PVOID ExAllocatePoolWithTag(uint32_t type, size_t n, uint32_t tag)
{
    (void)type; (void)tag;
    if (g_alloc.fail > 0) { g_alloc.fail--; return NULL; }
    g_alloc.n++;
    return calloc(1, n);
}
static void ExFreePoolWithTag(PVOID p, uint32_t tag) { (void)tag; if (p != NULL) { g_alloc.free_n++; free(p); } }
static NTSTATUS KeDelayExecutionThread(int mode, BOOLEAN alertable, LARGE_INTEGER *iv)
{ (void)mode; (void)alertable; (void)iv; return STATUS_SUCCESS; }
static KIRQL KeGetCurrentIrql(void) { return g_irql; }
'''

PRELUDE_B = r'''/* ---- 设备扩展：切片只需要这几个字段（静态闸门核对它们与生产 STFS_WIN_DEV 同名同义） ---- */
struct STFS_WIN_DEV {
    STFS_WIN_WCOAL     wc;
    ERESOURCE          lib_lock;   /* 生产里是串行化库调用的 ERESOURCE；夹具只数进出 */
    PDEVICE_OBJECT     self;
    BOOLEAN            opened;
    IO_REMOVE_LOCK     remove_lock;
    const MOCK_API    *api;
    uint32_t           npwg_batch;
    uint32_t           npwg_trust;
    uint64_t           io_writes;
};
typedef struct STFS_WIN_DEV STFS_WIN_DEV;

/* 文件控制块：只留被切到的字段（静态闸门核对生产 FCB 里有它们）。 */
typedef struct STFS_WIN_FCB {
    stfs_handle_t handle;
    uint64_t      size;
    uint32_t      declared_set;
    uint64_t      declared_size;
    uint64_t      position;
    uint32_t      sparse_write;
} STFS_WIN_FCB;

static struct STFS_WIN_DEV g_dev;
static STFS_WIN_FCB g_fcb;
static FILE_OBJECT  g_fo;
static int          g_obj;

static stfs_status_t StfsWinReclaimJournal(STFS_WIN_DEV *d) { (void)d; return STFS_ERR_NOT_SUPPORTED; }
static NTSTATUS StfsWinComplete(PIRP Irp, NTSTATUS st, ULONG_PTR info);
/* 生产块里自带这几条前向声明（切的是函数定义）⇒ 这里补同签名的声明 */
static void StfsWinSetIoPosition(STFS_WIN_FCB *f, PFILE_OBJECT fo, ULONG flags, uint64_t next);
static ULONG StfsWinWcoalFlush(STFS_WIN_DEV *d, ULONG why);
static VOID StfsWinWcoalWorker(PVOID ctx);
static VOID StfsWinWcoalDpc(KDPC *Dpc, PVOID ctx, PVOID a1, PVOID a2);
/* 库锁：生产里 StfsWinLibCallEnter 取 lib_lock（共享暂存区串行）；夹具只记进出、不真锁 */
static BOOLEAN StfsWinLibCallEnter(STFS_WIN_DEV *d, BOOLEAN wait)
{ (void)wait; if (d != NULL) { d->lib_lock.n++; } return TRUE; }
static void ExReleaseResourceLite(ERESOURCE *r) { if (r != NULL) { r->n--; } }

/* 挂载期开关（生产里读注册表；夹具用表） */
static struct { const WCHAR *name; ULONG val; } g_cfg[8];
static int g_cfg_n;
static void wc_cfg_set(const WCHAR *name, ULONG v)
{
    int i;
    for (i = 0; i < g_cfg_n; i++) { if (wcscmp(g_cfg[i].name, name) == 0) { g_cfg[i].val = v; return; } }
    if (g_cfg_n < 8) { g_cfg[g_cfg_n].name = name; g_cfg[g_cfg_n].val = v; g_cfg_n++; }
}
static ULONG StfsWinMountCfgDword(PCWSTR name, ULONG def)
{
    int i;
    for (i = 0; i < g_cfg_n; i++) { if (wcscmp(g_cfg[i].name, name) == 0) { return g_cfg[i].val; } }
    return def;
}

/* ---- 库面替身：file_write 记账 + 真把字节搬进"设备镜像" ---- */
static stfs_status_t mock_file_write(const stfs_write_options_t *wo, stfs_write_result_t *wr)
{
    uint32_t len;
    if (g_fw.n >= 600 || wo->segment_count != 1u || wo->segments == NULL) { return STFS_ERR_IO; }
    len = (uint32_t)wo->segments[0].length;
    g_fw.off[g_fw.n] = wo->offset;
    g_fw.len[g_fw.n] = len;
    g_fw.n++;
    if (wo->offset + len <= sizeof(g_img)) { memcpy(g_img + wo->offset, wo->base, (size_t)len); }
    wr->bytes_written = (uint64_t)len;
    if (g_fw.rc != STFS_OK) { return g_fw.rc; }
    if (g_fw.partial) { wr->bytes_written /= 2u; }
    return STFS_OK;
}
static const MOCK_API g_api = { mock_file_write };

static void wc_set_irql(UCHAR v) { g_irql = v; }

static void wc_mock_reset(void)
{
    memset(&g_fw, 0, sizeof(g_fw));
    memset(&g_timer, 0, sizeof(g_timer));
    memset(&g_work, 0, sizeof(g_work));
    memset(&g_alloc, 0, sizeof(g_alloc));
    memset(&g_rml, 0, sizeof(g_rml));
    memset(&g_obj_refs, 0, sizeof(g_obj_refs));
    memset(g_img, 0, sizeof(g_img));
    memset(g_irp_pool, 0, sizeof(g_irp_pool));
    memset(g_cfg, 0, sizeof(g_cfg));
    g_cfg_n = 0;
    g_irp_n = 0;
    g_irql = PASSIVE_LEVEL;
    g_diag_n = 0;
    g_dpc_reg = NULL;
    g_fw.rc = STFS_OK;
}

static PIRP wc_irp_new(uint64_t off, uint32_t len)
{
    PIRP irp = &g_irp_pool[g_irp_n % 800];
    (void)off; (void)len;
    memset(irp, 0, sizeof(*irp));
    irp->id = g_irp_n++;
    irp->IoStatus.Status = STATUS_PENDING;
    irp->sp.FileObject = &g_fo;
    return irp;
}

/* 直通（= 今天那条路）：一次 file_write，然后当场完成。 */
static void wc_direct(PIRP irp, uint64_t off, uint32_t len)
{
    stfs_write_options_t wo;
    stfs_write_result_t wr;
    stfs_buffer_segment_t seg;

    memset(&wo, 0, sizeof(wo));
    memset(&wr, 0, sizeof(wr));
    memset(&seg, 0, sizeof(seg));
    seg.offset = 0ull;
    seg.length = (uint64_t)len;
    wo.struct_size = (uint32_t)sizeof(wo);
    wo.handle = g_fcb.handle;
    wo.offset = off;
    wo.base = g_src + off;
    wo.segment_count = 1u;
    wo.segments = &seg;
    wr.struct_size = (uint32_t)sizeof(wr);
    if (mock_file_write(&wo, &wr) != STFS_OK) {
        StfsWinComplete(irp, STATUS_IO_DEVICE_ERROR, 0);
        return;
    }
    if (off + wr.bytes_written > g_fcb.size) { g_fcb.size = off + wr.bytes_written; }
    StfsWinComplete(irp, STATUS_SUCCESS, (ULONG_PTR)wr.bytes_written);
}

/* 计时器到点：直接调 DPC（真内核由 KTIMER 触发，语义相同）。 */
static void wc_fire_timer(void)
{
    if (g_dpc_reg != NULL && g_dpc_reg->routine != NULL) {
        g_dpc_reg->routine(g_dpc_reg, g_dpc_reg->ctx, NULL, NULL);
    }
}
'''


def compile_and_run(tu_text: str, tmp: _pl.Path, name: str, zig: _pl.Path):
    cpath = tmp / (name + ".c")
    exe = tmp / (name + ".exe")
    cpath.write_text(tu_text, encoding="utf-8")
    cmd = [str(zig), "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
           "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare",
           "-Wno-unused-but-set-variable",
           str(cpath), "-o", str(exe)]
    c = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if c.returncode:
        return 99, "compile failure:\n" + c.stderr
    p = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8", errors="replace")
    return p.returncode, p.stdout + p.stderr


def static_gates(source: str) -> list:
    """静态面：默认关、消费者在、钩子位置对、口径不倒退。每条都能被变异打红。"""
    bad = []
    off = source.find("StfsWinWriteCore(PDEVICE_OBJECT Dev, PIRP Irp)")
    if off < 0:
        bad.append("找不到 StfsWinWriteCore")
        write_core = ""
    else:
        end = source.find("\n}\n", source.find("StfsWinWcoalOffer", off))
        write_core = source[off:source.find("static USHORT StfsWinVolumeLabelPut", off)]
    if "StfsWinWcoalOffer(d, Irp, f, off, want, (const uint8_t *)va)" not in write_core:
        bad.append("写路径没有把 IRP 交给攒批（消费者缺失）")
    else:
        of = write_core.find("StfsWinWcoalOffer(")
        wf = write_core.find("rc = d->api->file_write(&wo, &wr);")
        if wf < 0 or of > wf:
            bad.append("攒批判定必须在 file_write **之前**（否则是事后补记）")

    if source.count('StfsWinMountCfgDword(L"WrCoalesce", 0u)') != 1:
        bad.append('WrCoalesce 开关必须默认 0（默认行为不变）')
    if source.count("StfsWinWcoalInit(d);") != 1:
        bad.append("挂载期必须且只能初始化一次攒批（StfsWinWcoalInit(d);）")
    if "StfsWinWcoalDrainOverlap(d, f->handle, off, want);" not in source:
        bad.append("读路径缺重叠冲批（重叠读会读到批之前的字节）")
    if "StfsWinWcoalDrainAll(d, STFS_WIN_WCOAL_WHY_OTHER);" not in source:
        bad.append("FlushBuffers/关机缺冲批")
    td = source.find("StfsWinWcoalTeardown(d);")
    rw = source.find("IoReleaseRemoveLockAndWait(&d->remove_lock, Irp);")
    if td < 0:
        bad.append("拆除路径缺攒批拆除")
    elif rw >= 0 and td > rw:
        bad.append("攒批拆除必须在 IoReleaseRemoveLockAndWait **之前**（否则等待卡死）")

    fn = source.find("static ULONG StfsWinWcoalOffer(")
    if fn < 0:
        bad.append("找不到 StfsWinWcoalOffer")
    else:
        body = source[fn:source.find("\n}\n", fn)]
        g0 = body.find("if (w->window == 0u || w->buf == NULL) { return 0u; }")
        g1 = body.find("Irp->Cancel")
        if g0 < 0:
            bad.append("Offer 缺\"关 ⇒ 立刻返回\"的第一行（默认关必须零成本）")
        elif g1 >= 0 and g0 > g1:
            bad.append("\"关 ⇒ 立刻返回\"必须在碰 IRp 之前")
        if "if (irp->Cancel != FALSE) {" not in source:
            bad.append("批内取消处理缺失（取消的那条会冒充成功）")
        if "wr.bytes_written == (uint64_t)bytes" not in source:
            bad.append("部分写必须整批失败（字节数校验缺失 = 允许部分成功冒充）")

    dev = source[source.find("struct STFS_WIN_DEV {"):]
    dev = dev[:dev.find("\n};")]
    for f in ("STFS_WIN_WCOAL      wc;",):
        if f not in dev:
            bad.append("STFS_WIN_DEV 缺 wc 字段")
    fcb = source[source.find("typedef struct STFS_WIN_FCB {"):]
    fcb = fcb[:fcb.find("} STFS_WIN_FCB;")]
    for f in ("handle", "size", "declared_set", "declared_size", "position", "sparse_write"):
        if not re.search(r"\b" + f + r"\b", fcb):
            bad.append("生产 FCB 里没有夹具依赖的字段: " + f)
    return bad


MUTATIONS = (
    ("coalesce_disabled",
     "    w = &d->wc;\n    if (w->window == 0u || w->buf == NULL) { return 0u; }\n    if (len == 0u || len > w->window) {",
     "    w = &d->wc;\n    if (1) { return 0u; }   /* 变异：把攒批整个删掉（每个 IRP 立即下发） */\n    if (len == 0u || len > w->window) {"),
    ("cancel_handling_removed",
     "        if (irp->Cancel != FALSE) {",
     "        if (0) {   /* 变异：批内取消处理删掉（取消的 IRP 冒充成功） */"),
    ("batch_failure_as_success",
     "    ok = (BOOLEAN)((rc == STFS_OK && wr.bytes_written == (uint64_t)bytes) ? TRUE : FALSE);",
     "    ok = TRUE;   /* 变异：批失败也当成功 */"),
    ("partial_write_as_success",
     "    ok = (BOOLEAN)((rc == STFS_OK && wr.bytes_written == (uint64_t)bytes) ? TRUE : FALSE);",
     "    ok = (BOOLEAN)((rc == STFS_OK) ? TRUE : FALSE);   /* 变异：部分写当成功 */"),
    ("window_lower_bound_removed",
     "    if (win >= (uint32_t)STFS_WIN_WCOAL_USABLE_WINDOW) {",
     "    if (win != 0u) {   /* 变异：窗口 4 KiB 也启用（判据\"逐字回到今天\"失效） */"),
    ("timer_never_armed",
     "    (VOID)KeSetTimer(&w->timer, due, &w->dpc);",
     "    (VOID)due;   /* 变异：计时器不布防（不满一批就永远挂着） */"),
    ("sequential_evidence_removed",
     "        !((w->last_handle == f->handle && w->last_end == off) || f->size == off)) {",
     "        0) {   /* 变异：什么写都攒（随机写也要等计时器） */"),
)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--keep", action="store_true")
    ns = ap.parse_args()
    zig = find_zig()
    if not zig:
        raise RuntimeError("Zig required")
    source = SRC.read_text(encoding="utf-8-sig")

    with _tmpdir.tmpdir(prefix="stfs_wcoal_") as d:
        tmp = _pl.Path(d)
        rc, out = compile_and_run(build_tu(source), tmp, "real", zig)
        sys.stdout.write(out if out.endswith("\n") else out + "\n")
        if rc != 0:
            return 1
        bad = static_gates(source)
        if bad:
            print("STATIC GATE FAIL: " + "; ".join(bad))
            return 1
        print("WC static gates: OK (默认关 / 写路径消费者在 file_write 之前 / 读与 Flush 都冲批 / "
              "拆除在 Wait 之前 / 取消与字节数校验在)")
        if ns.self_test:
            caught = 0
            for name, old, new in MUTATIONS:
                if source.count(old) != 1:
                    raise RuntimeError("mutation anchor changed: " + name)
                mut = source.replace(old, new, 1)
                mrc, mout = compile_and_run(build_tu(mut), tmp, name, zig)
                ok = (mrc != 0)
                print("[self-test] %-32s %s" % (name, "RED (被抓)" if ok else "GREEN (漏了!)"))
                if not ok:
                    raise RuntimeError("surviving mutation: " + name)
                caught += 1
            # 静态面变异 3 条
            m1 = source.replace("StfsWinWcoalOffer(d, Irp, f, off, want, (const uint8_t *)va)",
                                "0", 1)
            m2 = source.replace('StfsWinMountCfgDword(L"WrCoalesce", 0u)',
                                'StfsWinMountCfgDword(L"WrCoalesce", 1u)', 1)
            m3 = source.replace("StfsWinWcoalDrainOverlap(d, f->handle, off, want);", ";", 1)
            for nm, m in (("hook_removed", m1), ("default_on", m2), ("read_overlap_removed", m3)):
                if not static_gates(m):
                    raise RuntimeError("surviving static mutation: " + nm)
                print("[self-test] static %-27s RED (被抓)" % nm)
                caught += 1
            print("[self-test] OK %d/%d 变异全部被判红" % (caught, len(MUTATIONS) + 3))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        print("FAIL: %s" % e)
        sys.exit(1)
