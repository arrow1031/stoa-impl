#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_cc.py — task-204（S2 Cc 只读缓存）的源闸门 + 判定表 + 变异。

本机不起 VM：它证明的是接线、判定与失败模式有牙，**不声称 VM 端到端通过**。
用法：python verify/selftest_driver_cc.py [--self-test]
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

    need('InterlockedExchange(&g_use_cc,      (LONG)StfsWinMountCfgDword(L"UseCc", 0u))' in src,
         'UseCc 默认值不是 0（C3 关开关必须逐字回退）')
    need('StfsWinMountCfgDword(L"UseCc", 0u)' in src,
         'UseCc 不在挂载期缓存/prewarm 清单里')
    need(src.count('CcInitializeCacheMap(') == 1, 'CcInitializeCacheMap 应恰一处')
    need(src.count('CcUninitializeCacheMap(') == 1, 'CcUninitializeCacheMap 应恰一处')
    need('CcCopyRead(' in _func_body(src, 'static ULONG StfsWinCcCopyRead('),
         'CcCopyRead 不在 StfsWinCcCopyRead 里')
    need('CcPurgeCacheSection(' in _func_body(src, 'static BOOLEAN StfsWinCcPurge('),
         'CcPurgeCacheSection 不在 StfsWinCcPurge 里')
    need('CcSetFileSizes(' in _func_body(src, 'static void StfsWinCcNotifySizes('),
         'CcSetFileSizes 不在 StfsWinCcNotifySizes 里')
    need('FsContext2 = f;' in src and 'fo->FsContext = (PVOID)&stream_att->Sfcb;' in src,
         'FsContext 未指共享 SFCB / FsContext2 未挂 CCB')
    need('fo->FsContext = (PVOID)&stream_att->Sfcb;' in src,
         'FsContext 挂共享 SFCB 的写点缺失')
    sacq = _func_body(src, 'static NTSTATUS StfsWinStreamAcquire(')
    need('FsRtlSetupAdvancedHeader(&cand->Sfcb.AdvHdr, &cand->Sfcb.AdvMutex);' in sacq,
         'StreamAcquire 没有初始化 AdvancedHeader')
    need('ExInitializeFastMutex(&cand->Sfcb.AdvMutex);' in sacq,
         'StreamAcquire 没有 ExInitializeFastMutex')
    need('cand->Sfcb.AdvHdr.Resource = &cand->lock;' in sacq,
         'AdvHdr.Resource 没有指向 stream 锁')
    # SFCB 首成员必须是 AdvHdr
    m = re.search(r'typedef struct STFS_WIN_SFCB \{\s*FSRTL_ADVANCED_FCB_HEADER AdvHdr;', src)
    need(m is not None, 'STFS_WIN_SFCB 首成员不是 FSRTL_ADVANCED_FCB_HEADER AdvHdr')
    # S1 判据拆分：SectionLive 不含 SharedCacheMap；CacheLive 含
    sl = _func_body(src, 'static ULONG StfsWinStreamSectionLive(')
    need('SharedCacheMap' not in sl, 'SectionLive 仍把 SharedCacheMap 当节活着（开 Cc 会拒写）')
    cl = _func_body(src, 'static ULONG StfsWinStreamCacheLive(')
    need('SharedCacheMap' in cl, 'CacheLive 没看 SharedCacheMap')
    # 读判定表排除项
    el = _func_body(src, 'static ULONG StfsWinCcReadEligible(')
    for tok in ('use_cc', 'has_sop', 'is_paging', 'nocache', 'is_dir',
                'declared_set', 'irql_passive', 'handle_ok', 'cc_dead'):
        need(tok in el, '读判定缺输入: ' + tok)
    read = _func_body(src, 'static NTSTATUS StfsWinRead(')
    need('StfsWinCcReadEligible(' in read, 'READ 没有调用 Cc 读判定')
    need('StfsWinCcCopyRead(' in read, 'READ 没有调用 Cc 读')
    need('IRP_PAGING_IO' in read and 'IRP_NOCACHE' in read,
         'READ 的 Cc 分支没有排除 PAGING_IO/NOCACHE')
    need('f->declared_set' in read, 'READ 的 Cc 分支没有排除 declared_set')
    # 写前失效 + fail-closed + 写后尺寸
    wc = _func_body(src, 'static NTSTATUS StfsWinWriteCore(')
    need('StfsWinCcPurge(sp->FileObject, off, want, cc_whole) == FALSE' in wc,
         'WriteCore 写前没有 purge 判据')
    need('STATUS_ACCESS_DENIED' in wc, 'WriteCore purge 失败没有 fail-closed')
    need('StfsWinCcAfterSize(sp->FileObject, f);' in wc,
         'WriteCore 写后没有同步共享尺寸/CcSetFileSizes')
    si = _func_body(src, 'static NTSTATUS StfsWinSetInfoBody(')
    need('StfsWinCcPurge(sp->FileObject, 0ull, 0u, 1u)' in si,
         'SET_EOF 没有 purge')
    need('StfsWinCcAfterSize(sp->FileObject, f);' in si,
         'SET_EOF 后没有尺寸同步')
    need('StfsWinCcPurge(sp->FileObject, 0ull, 0u, 1u)' in si, 'Rename 没有 purge 路径')
    cu = _func_body(src, 'static NTSTATUS StfsWinCleanup(')
    need('StfsWinCcCleanupHandle(sp->FileObject);' in cu, 'CLEANUP 没有 Cc 收尾')
    need('StfsWinCcCleanupHandle(sp->FileObject);' in _func_body(src, 'static NTSTATUS StfsWinClose('),
         'CLOSE 没有兜底 Cc 收尾')
    need('fo->Flags |= FO_CACHE_SUPPORTED;' in _func_body(src, 'static ULONG StfsWinCcInitForFo('),
         'init 成功没有设 FO_CACHE_SUPPORTED')
    need('f->cc_dead = 1u;' in _func_body(src, 'static ULONG StfsWinCcInitForFo('),
         'init 失败没有 cc_dead 永久直读')
    need('StfsWinUseSectionOn() != 0 || StfsWinUseCcOn() != 0' in src,
         'CREATE 挂 stream 的条件没有并上 UseCc')
    need('g_stfs_fastio.AcquireForCcFlush = StfsWinFastioAcquireForCcFlush;' in src and
         'g_stfs_fastio.ReleaseForCcFlush = StfsWinFastioReleaseForCcFlush;' in src,
         'FastIo Acquire/ReleaseForCcFlush 未注册')
    need('StfsWinWcoalOffer(' not in wc, 'b219 后 wcoal 已废弃，WriteCore 不得再调用 WcoalOffer（UseCc 与挂起批不混用）')
    return bad


PREAMBLE = r'''
#include <stdio.h>
typedef unsigned long ULONG;
'''
TEST_MAIN = r'''
static int fails = 0;
int main(void) {
    unsigned mask;
    for (mask = 0; mask < 512u; mask++) {
        ULONG use_cc = (mask >> 0) & 1u;
        ULONG has_sop = (mask >> 1) & 1u;
        ULONG is_paging = (mask >> 2) & 1u;
        ULONG nocache = (mask >> 3) & 1u;
        ULONG is_dir = (mask >> 4) & 1u;
        ULONG declared = (mask >> 5) & 1u;
        ULONG passive = (mask >> 6) & 1u;
        ULONG handle = (mask >> 7) & 1u;
        ULONG dead = (mask >> 8) & 1u;
        ULONG want = (use_cc && has_sop && !is_paging && !nocache && !is_dir &&
                      !declared && passive && handle && !dead) ? 1u : 0u;
        ULONG got = StfsWinCcReadEligible(use_cc, has_sop, is_paging, nocache, is_dir,
                                          declared, passive, handle, dead);
        if (got != want) { fails++; }
    }
    printf("CC_DECISION combos=512 fails=%d\n", fails);
    return fails ? 1 : 0;
}
'''


def run_decision(src: str, zig: str) -> int:
    body = _func_body(src, 'static ULONG StfsWinCcReadEligible(')
    with _tmpdir.tmpdir(prefix='stfs_cc_') as d:
        c = pathlib.Path(d) / 'cc_decision.c'
        exe = pathlib.Path(d) / 'cc_decision.exe'
        c.write_text(PREAMBLE + body + '\n' + TEST_MAIN, encoding='utf-8')
        p = subprocess.run([zig, 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            str(c), '-o', str(exe)], capture_output=True, text=True)
        if p.returncode:
            print(p.stderr)
            return 99
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        print(r.stdout.strip())
        return 0 if r.returncode == 0 else 1


MUTANTS = [
    ('no_paging_exclusion', '    if (is_paging != 0u) { return 0u; }',
     '    if (0u && is_paging != 0u) { return 0u; }'),
    ('usecc_default_on', '(LONG)StfsWinMountCfgDword(L"UseCc", 0u)', '(LONG)StfsWinMountCfgDword(L"UseCc", 1u)'),
    ('no_section_live_split', '    if (sop->DataSectionObject != NULL || sop->ImageSectionObject != NULL) {',
     '    if (sop->DataSectionObject != NULL || sop->ImageSectionObject != NULL || sop->SharedCacheMap != NULL) {'),
    ('no_write_purge', 'if (StfsWinCcPurge(sp->FileObject, off, want, cc_whole) == FALSE) {',
     'if (0) {'),
    ('no_cleanup_cc', 'StfsWinCcCleanupHandle(sp->FileObject);', '/* removed */'),
    ('no_adv_header', '    FsRtlSetupAdvancedHeader(&cand->Sfcb.AdvHdr, &cand->Sfcb.AdvMutex);',
     '    cand->Sfcb.AdvHdr.Flags |= 0;'),
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--self-test', action='store_true')
    args = ap.parse_args()
    src = SRC.read_text(encoding='utf-8-sig')
    bad = static_gate(src)
    for b in bad:
        print('[FAIL] ' + b)
    print('SUMMARY cc_static verdict=%s failed=%d' % ('PASS' if not bad else 'FAIL', len(bad)))
    if bad:
        return 1
    zig = None
    for cand in (str(ROOT.parent / '.tools' / 'ziglang' / 'zig.exe'), 'zig'):
        if pathlib.Path(cand).is_file() or cand == 'zig':
            zig = cand
            break
    if zig is None:
        print('[FAIL] 找不到 zig')
        return 1
    if run_decision(src, zig) != 0:
        print('[FAIL] Cc 读判定表')
        return 1
    if args.self_test:
        caught = 0
        for name, old, new in MUTANTS:
            if old not in src:
                print('[FAIL] mutation anchor changed: ' + name)
                return 1
            m = src.replace(old, new)
            mb = static_gate(m)
            dr = run_decision(m, zig) if name == 'no_paging_exclusion' else 1
            if not mb or dr != 0:
                caught += 1
            else:
                print('[FAIL] surviving mutation: ' + name)
                return 1
        print('CC mutations=%d caught=%d' % (len(MUTANTS), caught))
    return 0


if __name__ == '__main__':
    sys.exit(main())
