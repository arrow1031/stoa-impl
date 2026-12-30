#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""run_bridge_p0_test.py — task-206（驱动双向桥 P0 六条）的判据执行器。

两段判据，缺一不可：
  ① 切片段：gen_slice.py bridge ⇒ 六段生产原文 + slice_bridge_test.c ⇒ 编译执行（纯判据真值表）。
  ② 装配段：静态检查「哪个 handler 调它」—— 判据函数再对，没接进执行体也等于没修。
    （这一段的必要性：本档六条修的正是「执行体自己另有一套判断」，只测纯函数会漏掉接线。）

变异自证（--self-test，默认开）：把六段生产原文各改坏一处 ⇒ 判据必须红。

接口（与 run_slice_test.py 同约定）：
  exit 0 = PASS ｜ 1 = FAIL ｜ 2 = 用法错误
  末行固定 `SUMMARY slice_bridge verdict=PASS|FAIL checks=<n> failed=<m> selftest=<p>/<t>`
"""
import pathlib as _pl
import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
DRV = HERE.parent / 'stfs_win.c'
REPO = HERE.parent.parent
VERIFY = REPO / 'verify'
INC_NAME = 'slice_bridge.inc'
SRC_NAME = 'slice_bridge_test.c'

sys.path.insert(0, str(HERE))
import gen_slice  # noqa: E402  （只借它的花括号配对抽取；模块 main 有守卫）

sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
sys.path.insert(0, str(VERIFY))
import _tmpdir  # noqa: E402

#: 六条判据的变异自证表：(名字, 期望被抓的判据子串, (生产原文片段, 变异后片段))
#: 每条片段必须在抽取出的切片里**唯一**（apply_mutation 核唯一性；不唯一 ⇒ 硬红）。
MUTANTS = [
    ('m1_io_gate_opens_on_unmounted', '②',
     ('    return (vol_state != (LONG)STFS_VOL_UNKNOWN) ? TRUE : FALSE;',
      '    (void)vol_state; return TRUE;   /* mutant: 只看 opened（改前行为） */')),
    ('m2_paging_write_not_deferred', '③',
     ('    return (is_paging != 0u && irql != (ULONG)PASSIVE_LEVEL) ? 1u : 0u;',
      '    (void)is_paging; (void)irql; return 0u;   /* mutant: 不延后 */')),
    ('m3_section_lock_claims_acquired', '④',
     ('    return (irql_ok != 0u) ? TRUE : FALSE;',
      '    (void)irql_ok; return TRUE;   /* mutant: 谎报已获得（改前行为） */')),
    ('m4_ident_uuid_shape_back_to_raw', '①',
     ('    return tagged + STFS_WIN_IDENT_TAG_BYTES;',
      '    return tagged;   /* mutant: 旧形状（用 24 B 的头部当 16 B 身份） */')),
    ('m5_ident_guid_wrong_offset', '①',
     ('    RtlCopyMemory(out, StfsWinIdentUuid(tagged), sizeof(GUID));',
      '    RtlCopyMemory(out, tagged, sizeof(GUID));   /* mutant: 从 tag 起读 */')),
    ('m6_outbuf_accepts_unprobed_user_va', '⑤',
     ('    if (plan == STFS_WIN_OUTBUF_USER && probe_ok == 0u) { return STFS_WIN_OUTBUF_NONE; }',
      '    (void)probe_ok;   /* mutant: 探不通也认 */')),
    ('m7_dir_budget_reported_as_end', '⑥',
     ('    return STATUS_BUFFER_OVERFLOW;   /* 还有更多：续扫（一字节没写 ⇒ Information=0） */',
      '    return STATUS_NO_MORE_FILES;   /* mutant: 预算用尽谎报没有更多 */')),
    ('m8_dir_budget_information_not_zero', '⑥',
     ('    if (info_out != NULL) { *info_out = 0ul; }',
      '    if (info_out != NULL) { *info_out = 123ul; }   /* mutant: 一字节没写却填非 0 */')),
]

#: 静态段锚点自证（task-225）：把两处收场改回改前谎话 ⇒ static_checks 必须红。
#: 静态段只靠字符串锚点，锚点漂移时要么误红、要么被「改到绿」而失去牙；这里把两种回归钉住。
STATIC_MUTANTS = [
    ('s1_dir_budget_back_to_no_more_files',
     'st = StfsWinDirBudgetStop(&stop_info);',
     'STATUS_NO_MORE_FILES',
     '预算用尽收场'),
    ('s2_dir_small_reports_overflow_need',
     'STATUS_BUFFER_TOO_SMALL,',
     'STATUS_BUFFER_OVERFLOW,',
     '两处放不下'),
]

#: 装配段：这八个执行体必须走唯一闸门（body 里不许再出现 ->opened 自己做主）。
GATED_ENTRIES = (
    'static NTSTATUS StfsWinRead(',
    'static NTSTATUS StfsWinWriteCore(',
    'static NTSTATUS StfsWinWrite(PDEVICE_OBJECT Dev, PIRP Irp)\n{',
    'static NTSTATUS StfsWinQueryInfoImpl(',
    'static NTSTATUS StfsWinSetInfo(',
    'static NTSTATUS StfsWinDirControl(',
    'static NTSTATUS StfsWinQueryVolInfoImpl(',
    'static NTSTATUS StfsWinFlush(',
)
#: (执行体签名, 它自己是否持有闸门)。StfsWinWrite 是薄壳：闸门在 StfsWinWriteCore 里，
#: 它自己只管 paging 延后与节互斥，所以不要求它在 body 里调 StfsWinVolLive。
GATED_ENTRIES = (
    ('static NTSTATUS StfsWinRead(', True),
    ('static NTSTATUS StfsWinWriteCore(', True),
    ('static NTSTATUS StfsWinWrite(PDEVICE_OBJECT Dev, PIRP Irp)\n{', False),
    ('static NTSTATUS StfsWinQueryInfoImpl(', True),
    ('static NTSTATUS StfsWinSetInfo(', True),
    ('static NTSTATUS StfsWinDirControl(', True),
    ('static NTSTATUS StfsWinQueryVolInfoImpl(', True),
    ('static NTSTATUS StfsWinFlush(', True),
 )


def strip_comments(text: str) -> str:
    """去掉 C 注释（静态段只看代码，不看注释——注释里写 "STFSVOL1" 是合法的说明）。"""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == '/' and i + 1 < n and text[i + 1] == '*':
            j = text.find('*/', i + 2)
            i = (n if j < 0 else j + 2)
            out.append(' ')
        elif c == '/' and i + 1 < n and text[i + 1] == '/':
            j = text.find('\n', i + 2)
            i = (n if j < 0 else j)
            out.append(' ')
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def find_zig(explicit):
    cand = []
    if explicit:
        cand.append(explicit)
    for env in ('STFS_ZIG', 'ZIG'):
        v = os.environ.get(env)
        if v:
            cand.append(v)
    for c in cand:
        if c and pathlib.Path(c).is_file():
            return c
    try:
        import stfs_pkg  # type: ignore
        z = stfs_pkg.find_zig(REPO)
        if z:
            return z
    except Exception:
        pass
    return shutil.which('zig')


def gen_bridge(out: pathlib.Path) -> str:
    rc = subprocess.run([sys.executable, str(HERE / 'gen_slice.py'), 'bridge', str(out)]).returncode
    if rc != 0:
        raise SystemExit(2)
    return out.read_text(encoding='utf-8')


def build(zig, out_dir, inc_name, src_name=SRC_NAME):
    exe = out_dir / ('bridge_test_' + inc_name.replace('.', '_') + ('.exe' if os.name == 'nt' else ''))
    cmd = [zig, 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
           '-I', str(out_dir), '-I', str(HERE), '-I', str(VERIFY),
           '-DSLICE_INC_FILE="%s"' % inc_name,
           str(HERE / src_name), '-o', str(exe)]
    print('  $ ' + ' '.join(cmd))
    rc = subprocess.run(cmd).returncode
    if rc != 0:
        return pathlib.Path()
    return exe


def run_exe(exe):
    p = subprocess.run([str(exe)], capture_output=True, text=True)
    return p.returncode, (p.stdout or '') + (p.stderr or '')


def apply_mutation(text, old, new):
    if text.count(old) != 1:
        raise ValueError('变异锚点出现 %d 次（必须恰好 1 次）：%r' % (text.count(old), old[:70]))
    return text.replace(old, new)


def parse_summary(out):
    for line in reversed(out.strip().splitlines()):
        if line.startswith('RESULT: '):
            parts = line.split()
            d = {'verdict': parts[1] if len(parts) > 1 else 'UNKNOWN'}
            for p in parts[2:]:
                if '=' in p:
                    k, v = p.split('=', 1)
                    d[k] = v
            return d
    return {}


def static_checks(src_code: str, quiet: bool = False):
    """装配段：判据函数必须真的接在唯一入口上（注释已剥离）。quiet=True 只收结论不打印（给静态锚点自证用）。"""
    fails = []
    checks = 0

    def expect(cond, label):
        nonlocal checks
        checks += 1
        if cond:
            if not quiet:
                print('  [OK]   ' + label)
        else:
            fails.append(label)
            if not quiet:
                print('  [FAIL] ' + label)

    expect(src_code.count('"STFSVOL1"') == 1,
           '① "STFSVOL1" 字面量全仓**只有 1 处**（StfsWinIdentTagText：身份的唯一来源）')
    expect("'S', 'T', 'F', 'S'" not in src_code,
           '① 不用字节序列写 tag（与 VBR 的盘上 OEM 名形状分开）')
    expect(src_code.count('StfsWinIdentFromUuid(') >= 3,
           '① tag+uuid 的派生点都被 StfsWinIdentFromUuid 收口（>=3：子卷请求/动态 provider/卷设备面）')
    expect(src_code.count('StfsWinIdentStableGuid(') >= 2,
           '① 两个面（provider / 卷设备）都调 StfsWinIdentStableGuid')
    expect('RtlEqualMemory(StfsWinIdentUuid(c->UniqueId), StfsWinIdentUuid(uuid), 16)' in src_code,
           '① 子卷去重比较走 StfsWinIdentUuid（形状只有一处解释）')
    expect('UniqueId + 8' not in src_code and 'id + 8' not in src_code,
           '① 不再有 「+8 偏移」这种第二份偏移解释')

    for sig, owns_gate in GATED_ENTRIES:
        try:
            body = gen_slice.extract_func(src_code, sig)
        except ValueError:
            expect(False, '② 找不到执行体：%s' % sig.strip())
            continue
        name = sig.split('(')[0].split()[-1]
        expect('->opened == FALSE' not in body,
               '② %s 的闸门不再自己判 opened == FALSE（只认 StfsWinVolLive；诊断读 opened 不算）' % name)
        if owns_gate:
            expect('StfsWinVolLive(' in body, '② %s 的闸门调 StfsWinVolLive' % name)
        else:
            expect('StfsWinPagingDeferKind(' in body,
                   '②/③ %s 是薄壳：paging 延后在这里、闸门在 WriteCore' % name)

    expect('(LONG)STFS_VOL_UNKNOWN, 8, 0, 8' in src_code and '(LONG)STFS_VOL_UNKNOWN, 9, 0, 9' in src_code,
           '② dismount / RELEASE 都把访问状态打回 UNKNOWN（两个出口都在）')
    expect(src_code.count('StfsWinPagingNeedsDefer(') == 3,
           '③ paging 判据被读、写两处各调一次（写路径不再整段不判）')
    expect('StfsWinPagingDeferKind(Dev, Irp, 1u)' in src_code,
           '③ 写路径在非 PASSIVE 时转交 PASSIVE worker')
    expect(src_code.count('StfsWinSectionLockPlan(') == 2,
           '④ FastIo 的节互斥走唯一判据')
    expect(src_code.count('StfsWinMmapNoteLockBusy()') >= 3,
           '④ 拿不到锁的路径都记账（FastIo 两处 + 写/截断两处）')
    expect('if (STFS_WIN_MMAP_IRQL() > APC_LEVEL) {' in src_code,
           '④ 写路径高 IRQL 时如实失败，不再静默跳锁')
    expect(src_code.count('StfsWinOutBuf(') == 4,
           '⑤ 三处出参缓冲 + 一处定义，全部走唯一解析点')
    expect('buf = Irp->UserBuffer' not in src_code,
           '⑤ 没有「直接把 UserBuffer 当内核缓冲」的赋值')
    try:
        outbuf = gen_slice.extract_func(src_code, 'static PVOID StfsWinOutBuf(PIRP Irp, ULONG want_len)\n{')
    except ValueError:
        outbuf = ''
    expect(outbuf.count('ProbeForWrite(') == 1 and 'StfsWinOutBufUse(' in outbuf,
           '⑤ UserBuffer 那一路带 ProbeForWrite，且探针结论经 StfsWinOutBufUse 判决')
    expect(src_code.count('ProbeForWrite(') == 2,
           '⑤ 全仓 ProbeForWrite 只有两处（USN 那条原有 + 出参解析点）')
    expect('(filled != 0u) ? STATUS_BUFFER_OVERFLOW' not in src_code,
           '⑥ 目录放不下时不再有依赖 filled 的假分支（单条模型下恒不可达）')
    # ★2026-12-20（task-225 / task-230）：task-206 ⑥ 之后 P1 语义收口（72dac7d，docs/BRIDGE-SEMANTICS-2026-12-16.md
    #   §1.2 / §4 #7·#8）主动改了两处「放不下」收场：从 DirStopStatus(SMALL, Information=0) 改成直回
    #   `STATUS_BUFFER_TOO_SMALL + StfsWinTooSmallInfo(need)`（TOO_SMALL 的唯一口径 = 需要多少字节，
    #   一个字节都没写）。旧锚 `DirStopStatus( >=3` / `DirStopStatus(SMALL, &stop_info)` 因此在
    #   那次改语义后失效——不是行为回归；但判据不能删，改成盯现在的三处收场各自的真实口径。
    #   task-230 裁定：三态分类器 DirStopPlan 与 END/SMALL 两臂已删（生产无调用点），活的只有预算用尽一臂
    #   `StfsWinDirBudgetStop(&stop_info)`（⇒ BUFFER_OVERFLOW + Information=0）。
    try:
        dirc = gen_slice.extract_func(src_code, 'static NTSTATUS StfsWinDirControl(')
    except ValueError:
        dirc = ''
    expect('st = StfsWinDirBudgetStop(&stop_info);' in dirc,
           '⑥ 预算用尽收场仍经唯一判据 StfsWinDirBudgetStop（⇒ BUFFER_OVERFLOW + Information=0，不是「没有更多」）')
    expect(len(re.findall(r'STATUS_BUFFER_TOO_SMALL,\s*StfsWinTooSmallInfo\(need\)', dirc)) >= 2,
           '⑥ 两处放不下（dots / 条目）⇒ STATUS_BUFFER_TOO_SMALL + StfsWinTooSmallInfo(need)（Information=需要字节数，一个字节都没写）')
    expect(not re.search(r'STATUS_BUFFER_OVERFLOW,\s*(need|StfsWinTooSmallInfo)', dirc),
           '⑥ 放不下时不再把 need 当已写字节数（OVERFLOW 的 Information 只许是已写字节数）')
    return checks, fails


def main() -> int:
    ap = argparse.ArgumentParser(description='task-206 驱动双向桥 P0 判据执行器')
    ap.add_argument('--zig', default=None)
    ap.add_argument('--out-dir', default=None)
    ap.add_argument('--keep', action='store_true')
    ap.add_argument('--self-test', dest='self_test', action='store_true', default=True)
    ap.add_argument('--no-self-test', dest='self_test', action='store_false')
    ap.add_argument('--json-out', default=None)
    args = ap.parse_args()

    src = DRV.read_text(encoding='utf-8')
    zig = find_zig(args.zig)
    if not zig:
        print('  [FAIL] 找不到 zig：--zig / $STFS_ZIG / $ZIG / verify/stfs_pkg.find_zig / PATH 全部未命中')
        print('SUMMARY slice_bridge verdict=FAIL checks=0 failed=1 selftest=0/0')
        return 1

    tmp = pathlib.Path(args.out_dir) if args.out_dir else pathlib.Path(_tmpdir.mk_tmpdir(prefix='stfs-bridge-'))
    tmp.mkdir(parents=True, exist_ok=True)
    print('  zig = %s' % zig)
    print('  产物 = %s' % tmp)

    print('== ① 装配段：判据函数是否真的接在执行体上（静态，剥离注释）==')
    s_checks, s_fails = static_checks(strip_comments(src))

    st_ok, st_all = 0, 0
    if args.self_test:
        print('== ①b 静态锚点自证：把两处收场改回改前谎话 ⇒ 静态判据必须红 ==')
        for name, old, new, expect_label in STATIC_MUTANTS:
            st_all += 1
            if old not in src:
                print('  [FAIL] 静态变异 %s 无法施加：锚点不在源码里（%r）' % (name, old[:60]))
                continue
            _c, mf = static_checks(strip_comments(src.replace(old, new)), quiet=True)
            if any(expect_label in f for f in mf):
                st_ok += 1
                print('  [OK]   静态变异 %s ⇒ 被判据「%s」抓住' % (name, expect_label))
            else:
                print('  [FAIL] 静态变异 %s 未被抓住（期望判据「%s」）' % (name, expect_label))

    print('== ② 切片段：六段生产原文 + mock 回归 ==')
    base = gen_bridge(tmp / INC_NAME)
    exe = build(zig, tmp, INC_NAME)
    checks, failed = 0, 1
    verdict = 'FAIL'
    if not exe.name:
        print('  [FAIL] 编译失败（切片与 mock 接口不一致，见上）')
    else:
        rc, out = run_exe(exe)
        print(out.rstrip())
        s = parse_summary(out)
        checks = int(s.get('checks', 0) or 0)
        failed = int(s.get('failed', 0) or 0)
        verdict = 'PASS' if (rc == 0 and failed == 0 and s.get('verdict') == 'PASS') else 'FAIL'
        if failed == 0 and verdict == 'FAIL':
            failed = 1

    if args.self_test and exe.name:
        print('== ③ 变异自证：把六条生产原文各改坏一处 ⇒ 判据必须红 ==')
        for name, expect_label, (old, new) in MUTANTS:
            st_all += 1
            try:
                mut = apply_mutation(base, old, new)
            except ValueError as e:
                print('  [FAIL] 变异 %s 无法施加：%s' % (name, e))
                continue
            inc2 = 'slice_mut_%s.inc' % name
            (tmp / inc2).write_text(mut, encoding='utf-8')
            exe2 = build(zig, tmp, inc2)
            if not exe2.name:
                print('  [FAIL] 变异 %s 编译失败（变异本身不合法）' % name)
                continue
            rc2, out2 = run_exe(exe2)
            caught = (rc2 != 0) and ('[FAIL]' in out2) and (expect_label in out2)
            if caught:
                st_ok += 1
                print('  [OK]   变异 %s ⇒ 被判据「%s」抓住' % (name, expect_label))
            else:
                print('  [FAIL] 变异 %s 未被抓住（rc=%d，期望判据「%s」）' % (name, rc2, expect_label))

    total_failed = failed + len(s_fails) + (st_all - st_ok)
    final = 'PASS' if (verdict == 'PASS' and not s_fails and st_ok == st_all) else 'FAIL'
    print('SUMMARY slice_bridge verdict=%s checks=%d failed=%d selftest=%d/%d'
          % (final, checks + s_checks, total_failed, st_ok, st_all))
    if args.json_out:
        pathlib.Path(args.json_out).write_text(json.dumps(
            {'suite': 'bridge_p0', 'verdict': final, 'checks': checks + s_checks,
             'failed': total_failed, 'selftest': '%d/%d' % (st_ok, st_all),
             'static_failed': s_fails, 'rc': 0 if final == 'PASS' else 1},
            ensure_ascii=False, indent=1), encoding='utf-8')
    if not args.keep and not args.out_dir:
        shutil.rmtree(tmp, ignore_errors=True)
    return 0 if final == 'PASS' else 1


if __name__ == '__main__':
    raise SystemExit(main())
