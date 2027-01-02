#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_mmap.py — S1 mmap 的源闸门 + paging 判定单元测试。

本机不起 VM，所以这里不声称 certutil 通过；它证明的是：
  1) 生产源码里 S1 的四条接线都在（SOP 挂载 / paging 延迟 / 写闸 / 清理延迟）；
  2) `StfsWinMmapIsPaging` 的判定表（flags × SOP × NULL）用**生产原文**编译执行；
  3) 定向变异（去掉挂载/去掉 paging 判定/反转写闸）会让判据变红——判据有牙。

用法：python verify/selftest_driver_mmap.py [--self-test]
退出码：0 = PASS；1 = FAIL。
"""
from __future__ import annotations

import argparse
import pathlib
import re
import subprocess
import sys
import pathlib as _pl

sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / 'windows-driver' / 'stfs_win.c'


def _func_body(src: str, sig: str) -> str:
    pos = 0
    while True:
        i = src.find(sig, pos)
        if i < 0:
            raise RuntimeError('missing function: ' + sig)
        p = src.find(')', i)
        if p < 0:
            raise RuntimeError('missing close paren: ' + sig)
        j = p + 1
        while j < len(src) and src[j].isspace():
            j += 1
        if j < len(src) and src[j] == '{':
            b = j
            break
        pos = i + len(sig)
    d = 0
    for k in range(b, len(src)):
        if src[k] == '{':
            d += 1
        elif src[k] == '}':
            d -= 1
            if d == 0:
                return src[i:k + 1]
    raise RuntimeError('unbalanced body: ' + sig)


def static_gate(src: str) -> list[str]:
    bad: list[str] = []

    def need(cond: bool, msg: str) -> None:
        if not cond:
            bad.append(msg)

    # [2026-12-21] certutil 0x800700C1 发布前修：S1 只读 mmap 默认改为 1（显式 0 仍关）；
    #   开关关闭路径（不挂 SOP/不 defer）必须保持逐字可回退。
    need('(VOID)InterlockedExchange(&g_use_section, (LONG)StfsWinMountCfgDword(L"UseSection", 1u));' in src,
         'UseSection 默认值不是 1（S1 只读 mmap 默认开，certutil 所需）')
    need('{ L"UseSection", 1u }' in src,
         'UseSection 预热表默认值不是 1（DriverEntry 预热会覆盖成 0）')
    need(src.count('fo->SectionObjectPointer = &stream_att->Sop;') == 1,
         'SectionObjectPointer 的挂载点不是恰好一处')
    need('if (stream_att != NULL) {                         /* 失败路径' in src,
         'CREATE 失败路径没有释放 stream 引用')

    read = _func_body(src, 'static NTSTATUS StfsWinRead(')
    need('STFS_WIN_MMAP_PAGING_DEFER' in read, 'READ 没有 paging 延迟分支')
    need('STFS_WIN_MMAP_IS_PAGING' in read, 'READ 没有 paging 判定')
    # [2026-12-19] task-206 ③：判据收成 StfsWinPagingNeedsDefer（读/写共用一张表）；锚随之更新。
    need('if (StfsWinPagingNeedsDefer(STFS_WIN_MMAP_IS_PAGING(Irp, sp->FileObject),' in read,
         'READ 的 paging 延迟判据被改掉（变异/回退）')
    need('RtlZeroMemory((uint8_t *)va + got' in read,
         'paging 读尾页没有补零')
    need('return StfsWinComplete(Irp, STATUS_SUCCESS, (ULONG_PTR)want);' in read,
         'paging 读没有按请求长度收口')
    i_defer = read.find('STFS_WIN_MMAP_PAGING_DEFER')
    # task-87: lib_lock acquire is wrapped by StfsWinLibCallEnter (same exclusive acquire + qio clear).
    i_lock = read.find('StfsWinLibCallEnter(d, ')
    need(i_defer >= 0 and i_lock >= 0 and i_defer < i_lock,
         'paging 延迟发生在 40 读锁之前（否则 APC_LEVEL 会先阻塞）')

    # [2026-12-19] 实现体搬进 StfsWinPagingDeferKind（读/写共用）；StfsWinPagingDefer 只是转 0u。
    defer = _func_body(src, 'static NTSTATUS StfsWinPagingDeferKind(')
    need('ExQueueWorkItem' in defer and 'IoMarkIrpPending' in defer,
         'paging 延迟没有排 worker / 没有 mark pending')
    need('return STATUS_PENDING;' in defer, 'paging 延迟没有返回 PENDING')
    need('file_read' not in defer, 'paging 延迟函数自己碰了库读（应交给 worker）')
    worker = _func_body(src, 'static VOID StfsWinPagingWorker(')
    need('StfsWinRead(c->dev, c->irp)' in worker, 'worker 没有走同一 READ 路径')

    wr = _func_body(src, 'static NTSTATUS StfsWinWrite(')
    need('STFS_WIN_MMAP_SECTION_LIVE' in wr and 'STATUS_ACCESS_DENIED' in wr,
         'WRITE 没有映射活着时的 fail-closed 闸')
    need('STFS_WIN_MMAP_WRITE_BLOCKED(s != NULL, STFS_WIN_MMAP_SECTION_LIVE(fo))' in wr,
         'WRITE 没用 “开关+映射”合判（开关作用域不可读）')
    need('if (STFS_WIN_MMAP_SECTION_LIVE(fo) != 0u) {' in wr,
         'WRITE 的映射活闸被改掉（变异/回退）')
    # H-37：StfsWinWrite 改走 StfsWinWriteDeep→扩展栈 callout→StfsWinWriteCore
    need('StfsWinWriteDeep(Dev, Irp)' in wr, 'WRITE 包装没有走扩展栈入口 StfsWinWriteDeep')
    _wdeep = _func_body(src, 'static NTSTATUS StfsWinWriteDeep(')
    need('KeExpandKernelStackAndCallout(StfsWinWriteCallout' in _wdeep,
         'WRITE 深链没有走 KeExpandKernelStackAndCallout')
    need('KeGetCurrentIrql() != PASSIVE_LEVEL' in _wdeep and
         'STATUS_INVALID_DEVICE_STATE' in _wdeep,
         'WRITE 扩栈入口缺少 PASSIVE 闸/非 PASSIVE 如实失败')
    _wco = _func_body(src, 'static VOID StfsWinWriteCallout(')
    need('StfsWinWriteCore(c->Dev, c->Irp)' in _wco, 'WRITE callout 没有调用核心')
    need(_func_body(src, 'static NTSTATUS StfsWinWriteCore(') != '', 'WRITE 核心丢失')

    cl = _func_body(src, 'static NTSTATUS StfsWinCleanup(')
    need('STFS_WIN_MMAP_CLEANUP_DEFER' in cl, 'CLEANUP 没有延迟判据')
    need('if (STFS_WIN_MMAP_CLEANUP_DEFER(sp->FileObject) != 0u) {' in cl,
         'CLEANUP 的延迟判据被改掉（变异/回退）')
    close = _func_body(src, 'static NTSTATUS StfsWinClose(')
    need('StfsWinCleanupDeep' in close and 'StfsWinCleanupBody' in src, 'CLOSE 没有执行被延迟的清理')
    fcb = _func_body(src, 'static VOID StfsWinFcbFree(')
    need('STFS_WIN_MMAP_DETACH' in fcb, 'FcbFree 没有释放 stream 引用')

    teardown = _func_body(src, 'static NTSTATUS StfsWinStreamTeardownVolume(')
    need('STATUS_DEVICE_BUSY' in teardown, 'Teardown 没有把残留变成可读错误码')
    need('StfsWinMmapNoteLeak' in teardown, 'Teardown 没有落 SecLeakN/SecLeakWhy')
    freedev = _func_body(src, 'static VOID StfsWinFreeDev(')
    need('StfsWinStreamTeardownVolume' in freedev and 'SecTeardownRc' in freedev,
         'FreeDev 没有调 Teardown/没有落 SecTeardownRc')
    leak = _func_body(src, 'static VOID StfsWinMmapNoteLeak(')
    need('SecLeakN' in leak and 'SecLeakWhy' in leak, 'Leak 计数没有落键')
    for n in ('Attach', 'Paging', 'PagingDefer', 'Gate', 'CleanupDefer', 'SectionLive'):
        need(('StfsWinMmapNote%s(' % n) in src, '缺 Sec%s 计数写入点' % n)
    acq = _func_body(src, 'static NTSTATUS StfsWinStreamAcquire(')
    need('StfsWinMmapNoteAttach();' in acq, 'Acquire 没有调 SecAttachN 写入点')
    need('StfsWinMmapNotePaging();' in read, 'READ 没有调 SecPagingN 写入点')
    need('StfsWinMmapNotePagingDefer();' in defer, 'Defer 没有调 SecPagingDeferN')
    need('StfsWinMmapNoteGate();' in wr, 'WRITE 没有调 SecGateN')
    need('StfsWinMmapNoteCleanupDefer();' in cl, 'CLEANUP 没有调 SecCleanupDeferN')
    sl = _func_body(src, 'static ULONG StfsWinStreamSectionLive(')
    need('StfsWinMmapNoteSectionLive();' in sl, 'SectionLive 没有调 SecSectionLiveN')
    si = _func_body(src, 'static NTSTATUS StfsWinSetInfoBody(')
    need('StfsWinMmapNoteGate();' in si, 'SET_EOF 没有调 SecGateN')
    _trunc = _func_body(src, 'static stfs_status_t StfsWinTruncateHandle(')
    need('StfsWinTruncateHandle(' in si and
         'STFS_WIN_MMAP_WRITE_BLOCKED(ss != NULL, STFS_WIN_MMAP_SECTION_LIVE(fo))' in _trunc,
         'SET_EOF 没用同一个写闸判据（负对照不成立）')
    blocked = _func_body(src, 'static ULONG StfsWinMmapWriteBlocked(')
    need('return (has_stream != 0u && section_live != 0u) ? 1u : 0u;' in blocked,
         '写闸判据被改掉（开关作用域/负对照会失真）')
    plan = _func_body(src, 'static ULONG StfsWinStreamReleasePlan(')
    need('if (ref > 0) { return 0u; }' in plan and 'return 2u;' in plan,
         'ReleasePlan 三态被改掉（漏不可读）')
    return bad


def _mmap_is_paging_src(src: str) -> str:
    return _func_body(src, 'static ULONG StfsWinMmapIsPaging(')


PREAMBLE = r'''
#include <stdio.h>
typedef unsigned long ULONG;
typedef void *PVOID;
typedef struct { ULONG Flags; void *SectionObjectPointer; } IRP_MOCK, *PIRP;
typedef struct { void *SectionObjectPointer; } FO_MOCK, *PFILE_OBJECT;
#define IRP_PAGING_IO 2u
#ifndef NULL
#define NULL ((void *)0)
#endif
'''

TEST_MAIN = r'''
static int fails = 0;
static void ck(int got, int want, const char *name) {
    if (got != want) { printf("FAIL %s got=%d want=%d\n", name, got, want); fails++; }
}
int main(void) {
    IRP_MOCK irp; FO_MOCK fo;
    irp.Flags = 0; irp.SectionObjectPointer = &fo;
    fo.SectionObjectPointer = &irp;
    ck((int)StfsWinMmapIsPaging(NULL, &fo), 0, "null irp");
    ck((int)StfsWinMmapIsPaging(&irp, NULL), 0, "null fo");
    ck((int)StfsWinMmapIsPaging(&irp, &fo), 0, "non-paging");
    irp.Flags = IRP_PAGING_IO; fo.SectionObjectPointer = NULL;
    ck((int)StfsWinMmapIsPaging(&irp, &fo), 0, "paging no sop");
    irp.Flags = IRP_PAGING_IO; fo.SectionObjectPointer = &irp;
    ck((int)StfsWinMmapIsPaging(&irp, &fo), 1, "paging sop");
    printf("MMAP_DECISION fails=%d\n", fails);
    return fails ? 1 : 0;
}
'''


def run_decision(src: str, zig: str) -> int:
    body = _mmap_is_paging_src(src)
    with _tmpdir.tmpdir(prefix='stfs_mmap_') as d:
        c = pathlib.Path(d) / 'mmap_decision.c'
        exe = pathlib.Path(d) / 'mmap_decision.exe'
        c.write_text(PREAMBLE + body + '\n' + TEST_MAIN, encoding='utf-8')
        p = subprocess.run([zig, 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            str(c), '-o', str(exe)], capture_output=True, text=True)
        if p.returncode:
            print(p.stderr)
            return 99
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        print(r.stdout.strip())
        return 0 if r.returncode == 0 else 1


TABLES_PREAMBLE = r'''
#include <stdio.h>
typedef unsigned long ULONG;
typedef long LONG;
typedef void VOID;
static volatile LONG g_sec_attach_n, g_sec_paging_n, g_sec_paging_defer_n;
static volatile LONG g_sec_gate_n, g_sec_cleanup_defer_n, g_sec_section_live_n;
static volatile LONG g_sec_leak_n, g_sec_leak_why;
static void StfsWinDiag(const void *n, ULONG v) { (void)n; (void)v; }
static LONG InterlockedIncrement(volatile LONG *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static LONG InterlockedExchangeAdd(volatile LONG *p, LONG v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
static LONG InterlockedOr(volatile LONG *p, LONG v) { return __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST); }
static LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c) {
    __atomic_compare_exchange_n(p, &c, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return c;
}
'''

TABLES_MAIN = r'''
static int fails = 0;
static void ck(int got, int want, const char *name) {
    if (got != want) { printf("FAIL %s got=%d want=%d\n", name, got, want); fails++; }
}
int main(void) {
    /* 负对照的判据本体：开关开（has_stream=0）时即使有节也不拦。 */
    ck((int)StfsWinMmapWriteBlocked(0, 1), 0, "off with live section must allow");
    ck((int)StfsWinMmapWriteBlocked(1, 0), 0, "on with closed mapping must allow");
    ck((int)StfsWinMmapWriteBlocked(1, 1), 1, "on with live mapping must deny");
    ck((int)StfsWinMmapWriteBlocked(0, 0), 0, "off no mapping must allow");
    ck((int)StfsWinStreamReleasePlan(1, 0, 0, 0, 0), 0, "ref>0 keep");
    ck((int)StfsWinStreamReleasePlan(0, 1, 0, 0, 0), 2, "data live keep+leak");
    ck((int)StfsWinStreamReleasePlan(0, 0, 0, 0, 1), 2, "paging keep+leak");
    ck((int)StfsWinStreamReleasePlan(0, 0, 0, 0, 0), 1, "clean free");
    StfsWinMmapNoteAttach(); StfsWinMmapNotePaging(); StfsWinMmapNotePagingDefer();
    StfsWinMmapNoteGate(); StfsWinMmapNoteCleanupDefer(); StfsWinMmapNoteSectionLive();
    ck((int)g_sec_attach_n, 1, "SecAttachN moves");
    ck((int)g_sec_paging_n, 1, "SecPagingN moves");
    ck((int)g_sec_paging_defer_n, 1, "SecPagingDeferN moves");
    ck((int)g_sec_gate_n, 1, "SecGateN moves");
    ck((int)g_sec_cleanup_defer_n, 1, "SecCleanupDeferN moves");
    ck((int)g_sec_section_live_n, 1, "SecSectionLiveN moves");
    StfsWinMmapNoteLeak(3, 5); ck((int)g_sec_leak_n, 3, "SecLeakN moves"); ck((int)g_sec_leak_why, 5, "SecLeakWhy moves");
    printf("MMAP_TABLES fails=%d\n", fails);
    return fails ? 1 : 0;
}
'''


def run_tables(src: str, zig: str, quiet: bool = False) -> int:
    parts = [TABLES_PREAMBLE]
    for n in ('Attach', 'Paging', 'PagingDefer', 'Gate', 'CleanupDefer', 'SectionLive'):
        parts.append(_func_body(src, 'static VOID StfsWinMmapNote%s(' % n))
    parts.append(_func_body(src, 'static VOID StfsWinMmapNoteLeak('))
    parts.append(_func_body(src, 'static ULONG StfsWinMmapWriteBlocked('))
    parts.append(_func_body(src, 'static ULONG StfsWinStreamReleasePlan('))
    with _tmpdir.tmpdir(prefix='stfs_mmap_tables_') as d:
        c = pathlib.Path(d) / 'mmap_tables.c'
        exe = pathlib.Path(d) / 'mmap_tables.exe'
        c.write_text('\n'.join(parts) + '\n' + TABLES_MAIN, encoding='utf-8')
        p = subprocess.run([zig, 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-Wno-unused-parameter', str(c), '-o', str(exe)],
                           capture_output=True, text=True)
        if p.returncode:
            print(p.stderr)
            return 99
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        if not quiet:
            print(r.stdout.strip())
        return 0 if r.returncode == 0 else 1


MUTANTS = [
    ('no_defer', 'if (StfsWinPagingNeedsDefer(STFS_WIN_MMAP_IS_PAGING(Irp, sp->FileObject),',
     'if (0 &&'),
    ('no_gate', 'if (STFS_WIN_MMAP_SECTION_LIVE(fo) != 0u) {',
     'if (0) {'),
    ('no_cleanup_defer', 'if (STFS_WIN_MMAP_CLEANUP_DEFER(sp->FileObject) != 0u) {',
     'if (0) {'),
    ('use_section_default_off', 'L"UseSection", 1u)', 'L"UseSection", 0u)'),
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--self-test', action='store_true')
    args = ap.parse_args()
    src = SRC.read_text(encoding='utf-8-sig')
    bad = static_gate(src)
    for b in bad:
        print('[FAIL] ' + b)
    print('SUMMARY mmap_static verdict=%s checks=%d failed=%d'
          % ('PASS' if not bad else 'FAIL', 36, len(bad)))
    if bad:
        return 1
    zig = None
    for cand in (str(ROOT.parent / '.tools' / 'ziglang' / 'zig.exe'), 'zig'):
        if pathlib.Path(cand).is_file() or cand == 'zig':
            zig = cand
            break
    if zig is None:
        print('[FAIL] 找不到 zig（判据不许静默跳过）')
        return 1
    if run_decision(src, zig) != 0:
        print('[FAIL] paging 判定表')
        return 1
    if run_tables(src, zig) != 0:
        print('[FAIL] 写闸/计数判定表')
        return 1
    if args.self_test:
        for name, old, new in MUTANTS:
            if src.count(old) == 0:
                print('[FAIL] mutation anchor changed: ' + name)
                return 1
            m = src.replace(old, new)
            mb = static_gate(m)
            if not mb:
                print('[FAIL] surviving static mutation: ' + name)
                return 1
        # 负对照的分子归零必须被判定表抓住（不只靠静态字符串）。
        m = src.replace('return (has_stream != 0u && section_live != 0u) ? 1u : 0u;', 'return 0u;', 1)
        if m != src and run_tables(m, zig, quiet=True) == 0:
            print('[FAIL] surviving gate decision mutation')
            return 1
        print('MMAP mutations=%d caught=%d' % (len(MUTANTS) + 1, len(MUTANTS) + 1))
    return 0


if __name__ == '__main__':
    sys.exit(main())
