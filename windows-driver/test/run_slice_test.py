#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""run_slice_test.py — create-core 切片的机械 mock 回归（跑生产原文）。

判据来源：windows-driver/stfs_win.c 里 @slice:begin/end create-core 之间的**生产代码原文**，
由 gen_slice.py 机械抽取后与 mock 一起编译执行 —— 不做静态正则判定。

接口约定（供 gate 接入，**稳定**）：
  exit code : 0 = PASS ｜ 1 = FAIL（含缺工具链 / 编译失败 / --self-test 的变异未被抓住）｜ 2 = 用法错误
  stdout    : 每条判据一行 `  [OK] ...` / `  [FAIL] ...`；**最后一行**固定
              `SUMMARY slice_create verdict=PASS|FAIL checks=<n> failed=<m> selftest=<p>/<t>`
  --json-out: 写 {"suite":"slice_create","verdict":...,"checks":n,"failed":m,
              "selftest":"p/t","rc":0|1} 供闸门直接读

工具链解析顺序（不硬编码任何机器路径）：
  --zig <path> → $STFS_ZIG → $ZIG → verify/stfs_pkg.py 的 find_zig(仓库根) → PATH 上的 zig
  全部失败 ⇒ **硬红**（rc=1），绝不静默跳过。

用法：
  python windows-driver/test/run_slice_test.py                  # 普通回归（95 项）
  python windows-driver/test/run_slice_test.py --self-test      # 附加变异自证（默认也跑）
  python windows-driver/test/run_slice_test.py --keep           # 保留临时产物目录
  python windows-driver/test/run_slice_test.py --json-out <p>   # 给闸门读的 JSON
"""
import argparse
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见该文件头与 verify/check_selftest_tmp.py）
import sys as _sys
import pathlib as _pl
_root = _pl.Path(__file__).resolve()
while not (_root / "verify" / "_tmpdir.py").exists() and _root.parent != _root:
    _root = _root.parent
_sys.path.insert(0, str(_root / "verify"))
import _tmpdir

HERE = pathlib.Path(__file__).resolve().parent
DRV = HERE.parent / 'stfs_win.c'
REPO = HERE.parent.parent
VERIFY = REPO / 'verify'
INC_NAME = 'slice_generated.inc'

#: 变异自证表：(名字, 期望被抓的判据子串, (生产原文片段, 变异后片段))
#: 每条都必须是**唯一**片段（apply_mutation 会核唯一性；不唯一 ⇒ 硬红，防止静默失效）。
MUTANTS = [
    ('create', 'm1_create_new_exists_guard',
     'CREATE 撞名',
     ('if (created == 0u && disp == FILE_CREATE) {', 'if (0) {')),
    ('create', 'm2_double_open',
     '每次成功只 open 一次',
     ('    if (created == 0u) {\n        if (e.is_dir != 0u) {',
      '    if (1) {\n        if (e.is_dir != 0u) {')),
    ('create', 'm3_no_truncate',
     '截断次数',
     ('            if (plan.truncate_existing != 0u) {', '            if (0) {')),
    ('lifetime', 'm4_no_file_objects_decrement',
     'file_objects',
     ('        (VOID)InterlockedDecrement(&d->file_objects);', '        (VOID)0;  /* 变异：不递减 */')),
    ('create', 'm6_relookup_after_create',
     'D9',
     ('            if (at.subject.kind != 0u) {', '            if (0) {')),
    ('create', 'm8_admission_never_fails',
     'D10a',
     ('        est = StfsWinOpenEnter(&d->opens, &okey, areq, parent, &tok);',
      '        (void)StfsWinOpenEnter(&d->opens, &okey, areq, parent, &tok);\n        est = STATUS_SUCCESS;')),
    ('cleanup', 'm9_cleanup_wrong_subject',
     '库收到的 subject',
     # 2026-11-13：B5 之后这条调用走 api 表（d->api->...），实参只有三个 ⇒ 锚点按新形态写。
     # 变异意图不变：让「库收到的 subject」不是文件自己的 subject ⇒ 判据必须红。
     # 注意：**不能**用 &g_lib[0].subject —— 它就是 (kind=1,a=11,b=0)，与 f->subject 相同，
     # 变异等价于没变异（2026-11-13 实测：判据抓不到不是没牙，是变异写错了）。
     ('d->api->dir_remove_subject(d->vol, &f->subject, 0u)',
      'd->api->dir_remove_subject(d->vol, &g_wrong_subject, 0u)')),
    ('cleanup', 'm10_cleanup_notfound_as_error',
     'NOT_FOUND',
     ('} else if (rc == STFS_ERR_NOT_FOUND) {', '} else if (0) {')),
    ('lifetime', 'm5_no_owned_slot_free',
     '释放一次',
     ('    if (f->owns_slot != 0u && f->handle != STFS_HANDLE_INVALID) {', '    if (0) {')),
    # 2026-12-14（删目录 win32=6）：目录属性写判定变异成「一律拒绝」⇒ setbasic 切片 S1/S2/S3 必红
    # （那正是修前的行为：PS 删目录前那次「写回原值」也被拒）。
    ('setbasic', 'm11_dir_attr_noop_always_refuse',
     '写回原值',
     ('    return STATUS_SUCCESS;', '    return STATUS_INVALID_HANDLE;')),
    # 反向：变异成「属性位不判」（只把 cur_attrs==0 当未知拒）⇒ 真改属性也被放行 ⇒ S4/S5 必红
    # （防「为了能删而假绿」）。
    ('setbasic', 'm12_dir_attr_attrs_not_judged',
     '真改属性',
     ('    if (want_attrs != 0u && want_attrs != cur_attrs) { return STATUS_INVALID_HANDLE; }',
      '    if (want_attrs != 0u && cur_attrs == 0u) { return STATUS_INVALID_HANDLE; }')),
    # 2026-12-20（39「新建文件夹过大」）：把「分配 0 字节」判回 WRITE_PROTECTED（=修前行为）⇒ setaux 切片 A 组必红
    ('setaux', 'm13_alloc0_always_refuse',
     '分配 0 字节',
     ('        if (value == 0ll) { return STATUS_SUCCESS; }',
      '        if (value == 0ll) { return STATUS_MEDIA_WRITE_PROTECTED; }')),

    # 2026-12-20（QueryDirectory CreationTime/LastAccessTime 恒 1601）：把 CreationTime 改回硬编码 0 ⇒ dirrow A 组必红
    ('dirrow', 'm14_dirrow_creation_zero',
     'CreationTime 取 row.created_time',
     ('        o->CreationTime.QuadPart   = r->created_time.QuadPart;',
      '        o->CreationTime.QuadPart   = 0ll;')),

]


def find_zig(explicit: str | None) -> str | None:
    """按约定顺序找 zig；找不到返回 None（调用方硬红）。"""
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
    # 仓库自带的解析器（它自己也会查 PATH 与 <repo>/.tools）
    try:
        sys.path.insert(0, str(VERIFY))
        import stfs_pkg  # type: ignore
        z = stfs_pkg.find_zig(REPO)
        if z:
            return z
    except Exception:
        pass
    return shutil.which('zig')


def gen(drv: pathlib.Path, out: pathlib.Path, src_text: str | None = None,
        kind: str = 'create') -> str:
    """抽取（或使用给定文本）并写盘。"""
    if src_text is None:
        rc = subprocess.run([sys.executable, str(HERE / 'gen_slice.py'), kind, str(out)]).returncode
        if rc != 0:
            raise SystemExit(2)
        return out.read_text(encoding='utf-8')
    out.write_text(src_text, encoding='utf-8')
    return src_text


def apply_mutation(text: str, old: str, new: str) -> str:
    n = text.count(old)
    if n != 1:
        raise ValueError('变异锚点出现 %d 次（必须恰好 1 次）：%r' % (n, old[:60]))
    return text.replace(old, new)


def build(zig: str, out_dir: pathlib.Path, inc_name: str,
          src_name: str = 'slice_create_test.c') -> pathlib.Path:
    exe = out_dir / ('slice_test_' + inc_name.replace('.', '_') + ('.exe' if os.name == 'nt' else ''))
    # -Wno-unused-function：切片按**文本闭包**收集函数，其中少数（StfsWinMntNowMs /
    # StfsWinVolMark）只因被 mock 顶替的调用者而变"本切片内未使用"——那是切片构造的
    # 固有产物，不是生产代码缺陷。除这一条外 -Wall/-Wextra/-Werror 原样保留。
    # -I verify：mock 类型层现在是 #include "mock_win_types.h"（跨切片唯一来源）。
    cmd = [zig, 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
           '-I', str(out_dir), '-I', str(HERE), '-I', str(VERIFY),
           '-DSLICE_INC_FILE="%s"' % inc_name,
           str(HERE / src_name), '-o', str(exe)]
    print('  $ ' + ' '.join(cmd))
    rc = subprocess.run(cmd).returncode
    if rc != 0:
        return pathlib.Path()   # 空路径 = 编译失败
    return exe


def run_exe(exe: pathlib.Path) -> tuple[int, str]:
    p = subprocess.run([str(exe)], capture_output=True, text=True)
    return p.returncode, (p.stdout or '') + (p.stderr or '')


def parse_summary(out: str) -> dict:
    for line in reversed(out.strip().splitlines()):
        if line.startswith('RESULT: '):
            parts = line.split()
            d = {}
            for p in parts[1:]:
                if '=' in p:
                    k, v = p.split('=', 1)
                    d[k] = v
            d['verdict'] = parts[1] if len(parts) > 1 else 'UNKNOWN'
            return d
    return {}


def main() -> int:
    ap = argparse.ArgumentParser(description='create-core 切片 mock 回归')
    ap.add_argument('--zig', default=None, help='zig 可执行文件（默认按 STFS_ZIG/ZIG/stfs_pkg/PATH）')
    ap.add_argument('--out-dir', default=None, help='产物目录（默认为系统临时目录，不入仓库）')
    ap.add_argument('--keep', action='store_true', help='保留临时产物目录')
    ap.add_argument('--self-test', dest='self_test', action='store_true', default=True,
                    help='变异自证（默认开启）')
    ap.add_argument('--no-self-test', dest='self_test', action='store_false')
    ap.add_argument('--lifetime', dest='lifetime', action='store_true', default=True,
                    help='附加 FCB 生命周期切片回归（默认开启）')
    ap.add_argument('--no-lifetime', dest='lifetime', action='store_false')
    ap.add_argument('--json-out', default=None, help='把结论写成 JSON 供闸门读取')
    args = ap.parse_args()

    zig = find_zig(args.zig)
    if not zig:
        print('  [FAIL] 找不到 zig：--zig / $STFS_ZIG / $ZIG / verify/stfs_pkg.find_zig / PATH 全部未命中')
        print('SUMMARY slice_create verdict=FAIL checks=0 failed=1 selftest=0/0')
        return 1
    if not DRV.is_file():
        print('  [FAIL] 找不到驱动源：%s' % DRV)
        print('SUMMARY slice_create verdict=FAIL checks=0 failed=1 selftest=0/0')
        return 1

    tmp = pathlib.Path(args.out_dir) if args.out_dir else pathlib.Path(_tmpdir.mk_tmpdir(prefix='stfs-slice-'))
    tmp.mkdir(parents=True, exist_ok=True)
    print('  zig = %s' % zig)
    print('  产物 = %s' % tmp)

    base = gen(DRV, tmp / INC_NAME)
    exe = build(zig, tmp, INC_NAME)
    if not exe.name:
        print('  [FAIL] 编译失败（切片与 mock 接口不一致，见上）')
        print('SUMMARY slice_create verdict=FAIL checks=0 failed=1 selftest=0/0')
        return 1
    rc, out = run_exe(exe)
    print(out.rstrip())
    s = parse_summary(out)
    checks = int(s.get('checks', 0) or 0)
    failed = int(s.get('failed', 0) or 0)
    if rc != 0 or failed != 0 or s.get('verdict') != 'PASS':
        print('SUMMARY slice_create verdict=FAIL checks=%d failed=%d selftest=0/0' % (checks, failed or 1))
        if not args.keep:
            shutil.rmtree(tmp, ignore_errors=True)
        return 1

    st_ok = 0
    st_all = 0
    lt_base = None
    sb_base = None
    sax_base = None
    dr_base = None
    if args.self_test:
        print('== --self-test：变异生产原文，确认判据有牙 ==')
        for kind, name, expect_label, (old, new) in MUTANTS:
            st_all += 1
            if kind == 'create':
                base_of_kind, src_of_kind = base, 'slice_create_test.c'
            elif kind == 'cleanup':
                cu_base = gen(DRV, tmp / 'slice_cleanup.inc', kind='cleanup')
                base_of_kind, src_of_kind = cu_base, 'slice_cleanup_test.c'
            elif kind == 'setbasic':
                if sb_base is None:
                    sb_base = gen(DRV, tmp / 'slice_setbasic.inc', kind='setbasic')
                base_of_kind, src_of_kind = sb_base, 'slice_setbasic_test.c'
            elif kind == 'setaux':
                if sax_base is None:
                    sax_base = gen(DRV, tmp / 'slice_setaux.inc', kind='setaux')
                base_of_kind, src_of_kind = sax_base, 'slice_setaux_test.c'
            elif kind == 'dirrow':
                if dr_base is None:
                    dr_base = gen(DRV, tmp / 'slice_dirrow.inc', kind='dirrow')
                base_of_kind, src_of_kind = dr_base, 'slice_dirrow_test.c'
            else:
                if lt_base is None:
                    lt_inc0 = tmp / 'slice_lifetime.inc'
                    lt_base = gen(DRV, lt_inc0, kind='lifetime')
                base_of_kind, src_of_kind = lt_base, 'slice_lifetime_test.c'
            try:
                mut = apply_mutation(base_of_kind, old, new)
            except ValueError as e:
                print('  [FAIL] 变异 %s 无法施加：%s' % (name, e))
                continue
            inc2 = 'slice_mut_%s.inc' % name
            (tmp / inc2).write_text(mut, encoding='utf-8')
            exe2 = build(zig, tmp, inc2, src_of_kind)
            if not exe2.name:
                print('  [FAIL] 变异 %s 编译失败（变异本身不合法）' % name)
                continue
            rc2, out2 = run_exe(exe2)
            caught = (rc2 != 0) and (('[FAIL]' in out2) and (expect_label in out2))
            if caught:
                st_ok += 1
                print('  [OK]   变异 %s（%s 切片）⇒ 被判据「%s」抓住' % (name, kind, expect_label))
            else:
                print('  [FAIL] 变异 %s 未被抓住（rc=%d，期望判据「%s」）' % (name, rc2, expect_label))

    # ---- FCB 生命周期切片（Create 绑定 ↔ FcbFree 释放的对称性）----
    lt_verdict, lt_checks, lt_failed = 'SKIP', 0, 0
    # ---- CLEANUP 身份切片（机械抽取生产 StfsWinCleanup 原文）----
    cu_inc = 'slice_cleanup.inc'
    print('== CLEANUP 身份切片（按函数名机械抽取 StfsWinCleanup）==')
    gen(DRV, tmp / cu_inc, kind='cleanup')
    cu_exe = build(zig, tmp, cu_inc, 'slice_cleanup_test.c')
    if not cu_exe.name:
        cu_verdict, cu_failed, cu_checks = 'FAIL', 1, 0
    else:
        rc_cu, out_cu = run_exe(cu_exe)
        print(out_cu.rstrip())
        sc = parse_summary(out_cu)
        cu_checks = int(sc.get('checks', 0) or 0)
        cu_failed = int(sc.get('failed', 0) or 0)
        cu_verdict = 'PASS' if (rc_cu == 0 and cu_failed == 0 and sc.get('verdict') == 'PASS') else 'FAIL'
        if cu_failed == 0 and cu_verdict == 'FAIL':
            cu_failed = 1
    print('SUMMARY slice_cleanup verdict=%s checks=%d failed=%d'
          % (cu_verdict, cu_checks, cu_failed))

    # ---- 目录属性写判定切片（机械抽取生产 StfsWinDirAttrDecide 原文）----
    #   2026-12-14「同名重建出来的目录删不掉」：Remove-Item -Force 删目录前那次属性写，
    #   写回原值必须成功、真改动必须如实拒。两条都在同一份生产原文上判。
    sb_verdict, sb_checks, sb_failed = 'SKIP', 0, 0
    sax_verdict, sax_checks, sax_failed = 'SKIP', 0, 0
    dr_verdict, dr_checks, dr_failed = 'SKIP', 0, 0
    sb_inc = 'slice_setbasic.inc'
    print('== 目录属性写判定切片（按函数名机械抽取 StfsWinDirAttrDecide）==')
    gen(DRV, tmp / sb_inc, kind='setbasic')
    sb_exe = build(zig, tmp, sb_inc, 'slice_setbasic_test.c')
    if not sb_exe.name:
        sb_verdict, sb_failed = 'FAIL', 1
    else:
        rc_sb, out_sb = run_exe(sb_exe)
        print(out_sb.rstrip())
        ssb = parse_summary(out_sb)
        sb_checks = int(ssb.get('checks', 0) or 0)
        sb_failed = int(ssb.get('failed', 0) or 0)
        sb_verdict = 'PASS' if (rc_sb == 0 and sb_failed == 0 and ssb.get('verdict') == 'PASS') else 'FAIL'
        if sb_failed == 0 and sb_verdict == 'FAIL':
            sb_failed = 1
    print('SUMMARY slice_setbasic verdict=%s checks=%d failed=%d'
          % (sb_verdict, sb_checks, sb_failed))

    # ---- 辅助 SET_INFO 判定切片（机械抽取生产 StfsWinAuxSetDecide 原文）----
    #   2026-12-20（39「新建文件夹过大」）：Explorer 新建项后 FileAllocationInformation(0) 必须成功 no-op；
    #   RO 上 >0 仍写保护；其余按类如实（NOT_SUPPORTED/INVALID_PARAMETER）。判据直接跑生产原文。
    sax_inc = 'slice_setaux.inc'
    print('== 辅助 SET_INFO 判定切片（按函数名机械抽取 StfsWinAuxSetDecide）==')
    gen(DRV, tmp / sax_inc, kind='setaux')
    sax_exe = build(zig, tmp, sax_inc, 'slice_setaux_test.c')
    if not sax_exe.name:
        sax_verdict, sax_failed = 'FAIL', 1
    else:
        rc_sax, out_sax = run_exe(sax_exe)
        print(out_sax.rstrip())
        ssax = parse_summary(out_sax)
        sax_checks = int(ssax.get('checks', 0) or 0)
        sax_failed = int(ssax.get('failed', 0) or 0)
        sax_verdict = 'PASS' if (rc_sax == 0 and sax_failed == 0 and ssax.get('verdict') == 'PASS') else 'FAIL'
        if sax_failed == 0 and sax_verdict == 'FAIL':
            sax_failed = 1
    print('SUMMARY slice_setaux verdict=%s checks=%d failed=%d'
          % (sax_verdict, sax_checks, sax_failed))

    # ---- QueryDirectory 行时间切片（机械抽取生产 StfsWinDirRowFill 原文）----
    #   2026-12-20（Get-ChildItem CreationTime/LastAccessTime 恒 1601）：Fill 必须用行里的 created/access/write_time。
    dr_inc = 'slice_dirrow.inc'
    print('== QueryDirectory 行时间切片（按函数名机械抽取 StfsWinDirRowFill）==')
    gen(DRV, tmp / dr_inc, kind='dirrow')
    dr_exe = build(zig, tmp, dr_inc, 'slice_dirrow_test.c')
    if not dr_exe.name:
        dr_verdict, dr_failed = 'FAIL', 1
    else:
        rc_dr, out_dr = run_exe(dr_exe)
        print(out_dr.rstrip())
        sdr = parse_summary(out_dr)
        dr_checks = int(sdr.get('checks', 0) or 0)
        dr_failed = int(sdr.get('failed', 0) or 0)
        dr_verdict = 'PASS' if (rc_dr == 0 and dr_failed == 0 and sdr.get('verdict') == 'PASS') else 'FAIL'
        if dr_failed == 0 and dr_verdict == 'FAIL':
            dr_failed = 1
    print('SUMMARY slice_dirrow verdict=%s checks=%d failed=%d'
          % (dr_verdict, dr_checks, dr_failed))

    if args.lifetime:
        lt_inc = 'slice_lifetime.inc'
        print('== FCB 生命周期切片（按函数名机械抽取 FcbDropSlots/FcbFree）==')
        gen(DRV, tmp / lt_inc, kind='lifetime')
        lt_exe = build(zig, tmp, lt_inc, 'slice_lifetime_test.c')
        if not lt_exe.name:
            lt_verdict, lt_failed = 'FAIL', 1
        else:
            rc3, out3 = run_exe(lt_exe)
            print(out3.rstrip())
            s3 = parse_summary(out3)
            lt_checks = int(s3.get('checks', 0) or 0)
            lt_failed = int(s3.get('failed', 0) or 0)
            lt_verdict = 'PASS' if (rc3 == 0 and lt_failed == 0 and s3.get('verdict') == 'PASS') else 'FAIL'
            if lt_failed == 0 and lt_verdict == 'FAIL':
                lt_failed = 1
        print('SUMMARY slice_lifetime verdict=%s checks=%d failed=%d'
              % (lt_verdict, lt_checks, lt_failed))

    verdict = 'PASS' if (st_ok == st_all and lt_verdict in ('PASS', 'SKIP')
                         and cu_verdict in ('PASS', 'SKIP')
                         and sb_verdict in ('PASS', 'SKIP')
                         and sax_verdict in ('PASS', 'SKIP')
                         and dr_verdict in ('PASS', 'SKIP')) else 'FAIL'
    print('SUMMARY slice_create verdict=%s checks=%d failed=%d selftest=%d/%d'
          % (verdict, checks, failed, st_ok, st_all))
    if args.json_out:
        pathlib.Path(args.json_out).write_text(json.dumps(
            {'suite': 'slice_create', 'verdict': verdict, 'checks': checks,
             'failed': failed, 'selftest': '%d/%d' % (st_ok, st_all),
             'lifetime': '%s:%d/%d' % (lt_verdict, lt_checks, lt_failed),
             'setbasic': '%s:%d/%d' % (sb_verdict, sb_checks, sb_failed),
             'setaux': '%s:%d/%d' % (sax_verdict, sax_checks, sax_failed),
             'dirrow': '%s:%d/%d' % (dr_verdict, dr_checks, dr_failed),
             'rc': 0 if verdict == 'PASS' else 1}, ensure_ascii=False, indent=1), encoding='utf-8')
    if not args.keep and not args.out_dir:
        shutil.rmtree(tmp, ignore_errors=True)
    return 0 if verdict == 'PASS' else 1


if __name__ == '__main__':
    raise SystemExit(main())
