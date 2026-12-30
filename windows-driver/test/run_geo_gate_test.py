#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""run_geo_gate_test.py — task-255 判据：几何包装 + WinRawIo 前置参数门（跑生产原文 + 变异自证 + 静态调用序）。

判据来源：
  A. 切片 `@slice:begin geo-plan` … `@slice:end geo-plan`（gen_slice.py geo 机械抽取）+ slice_geo_test.c 的 mock：
     · g_geo_ops == NULL：StfsWinSectorsFit / StfsWinBytesOfSectors / StfsWinSectorsToBytes 如实回 0；
       StfsWinRawPlan 回非 0（可判：拒，不静默放行）—— 2026-12-16 S4 接线后认领闸门（Off0Rc=0xC000000D /
       ClaimOffRc=9 / MountVolRc=0xC000014F）静默卡死，本该在这条判据上先红；
     · g_geo_ops 就绪：plan 回 0 且给出 byte_off/want；越界/空范围 ⇒ 1 + oob=1；换算溢出 ⇒ 2（与越界族分开）；
     · 三个包装 + StfsWinSectorsToBytes 在表就绪时给出真值。
  B. 静态调用序（把取表前移这件事钉在源文上）：
     C1 StfsWinGeoOpsTryInit 定义在位；
     C2 DriverEntry 里调 StfsWinGeoOpsTryInit()（取表早于任何 IRP）；
     C3 MOUNT_VOLUME 认领闸门（StfsWinClaimBasePick(gphys）之前调 StfsWinGeoOpsTryInit()；
     C4 WinRawIo 的参数门走 StfsWinRawPlan（不再自己调 StfsWinSectorsFit）。
变异自证（--self-test，默认跑；--no-self-test 关）——每条片段必须唯一（不唯一 ⇒ 硬红）：
  m1_fit_null_ok : SectorsFit `if (g == NULL) { return 0; }` → `return 1;`（NULL 当成 OK）⇒ T1/T2 必红；
  m2_fit_polarity: `? 1 : 0` → `? 0 : 1`（fit 极性翻）⇒ T4/T6/T9 必红；
  m3_plan_swallow: plan 越界分支 `return 1;` → `return 0;`（静默放行）⇒ T4/T5/T7/T8 必红。
接口：exit 0=PASS｜1=FAIL（含缺工具链/编译失败/变异未被抓）｜2=用法错；stdout 每条 `  [OK]/  [FAIL]`，末行
  `SUMMARY slice_geo verdict=PASS|FAIL checks=<n> failed=<m> selftest=<p>/<t>`。
用法：python windows-driver/test/run_geo_gate_test.py [--no-self-test] [--keep]
"""
import argparse
import pathlib
import shutil
import subprocess
import sys

_root = pathlib.Path(__file__).resolve()
while not (_root / 'verify' / '_tmpdir.py').exists() and _root.parent != _root:
    _root = _root.parent
sys.path.insert(0, str(_root / "verify"))
import _tmpdir  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
DRV = HERE.parent / 'stfs_win.c'
REPO = HERE.parent.parent
VERIFY = REPO / 'verify'
INC_NAME = 'slice_geo.inc'

PASS = 0
FAIL = 0


def say(ok, label):
    global PASS, FAIL
    if ok:
        PASS += 1
        print('  [OK]   ' + label)
    else:
        FAIL += 1
        print('  [FAIL] ' + label)


MUTANTS = [
    ('m1_fit_null_ok',
     ('    if (g == NULL) { return 0; }\n'
      '    return (g->sectors_fit(lba, count, capacity) != 0u) ? 1 : 0;'),
     ('    if (g == NULL) { return 1; }\n'
      '    return (g->sectors_fit(lba, count, capacity) != 0u) ? 1 : 0;')),
    ('m2_fit_polarity',
     '    return (g->sectors_fit(lba, count, capacity) != 0u) ? 1 : 0;',
     '    return (g->sectors_fit(lba, count, capacity) != 0u) ? 0 : 1;'),
    ('m3_plan_swallow',
     ('        if (out_oob != NULL) { *out_oob = 1; }\n'
      '        return 1;'),
     ('        if (out_oob != NULL) { *out_oob = 1; }\n'
      '        return 0;')),
]


def static_checks():
    src = DRV.read_text(encoding='utf-8')
    say('static int StfsWinGeoOpsTryInit(void)' in src,
        'C1 StfsWinGeoOpsTryInit 定义在位')
    i = src.find('NTSTATUS DriverEntry(')
    say(i >= 0 and src.find('StfsWinGeoOpsTryInit();', i, i + 12000) > 0,
        'C2 DriverEntry 调 StfsWinGeoOpsTryInit（取表早于任何 IRP）')
    j = src.find('StfsWinClaimBasePick(gphys')
    k = src.rfind('StfsWinGeoOpsTryInit();', 0, j) if j > 0 else -1
    say(j > 0 and k > 0,
        'C3 认领闸门（StfsWinClaimBasePick(gphys）之前有 StfsWinGeoOpsTryInit() 调用')
    w = src.rfind('static NTSTATUS WinRawIo(')   # 前向声明在前；取**定义**那一处
    seg2 = src[w:w + 9000] if w >= 0 else ''
    say(w >= 0 and 'StfsWinRawPlan(StartSector, Count, MaxSectors' in seg2 and
        '!StfsWinSectorsFit(StartSector' not in seg2 and
        'StfsWinSectorsFit(StartSector' not in seg2,
        'C4 WinRawIo 的参数门走 StfsWinRawPlan（不再自己调 StfsWinSectorsFit）')


def compile_one(zig, out_dir, inc, exe):
    cmd = [zig, 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
           '-I', str(out_dir), '-I', str(HERE), '-I', str(VERIFY),
           '-DSLICE_INC_FILE="%s"' % inc, str(HERE / 'slice_geo_test.c'), '-o', str(exe)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print('  [FAIL] 编译失败：')
        sys.stdout.write((r.stderr or '')[-1800:])
        return False
    return True


def run_exe(exe):
    p = subprocess.run([str(exe)], capture_output=True, text=True)
    return p.returncode, (p.stdout or '') + (p.stderr or '')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--no-self-test', action='store_true')
    ap.add_argument('--keep', action='store_true')
    a = ap.parse_args()
    sys.path.insert(0, str(HERE))
    try:
        import run_compress_test as RCT
    except Exception as e:  # pragma: no cover
        print('  [FAIL] 取不到 find_zig 助手：%r' % (e,))
        return 1
    zig = RCT.find_zig(None)
    if not zig:
        print('  [FAIL] 找不到 zig 编译器（设 STFS_ZIG 或把 zig 放 PATH）')
        return 1
    out_dir = pathlib.Path(_tmpdir.mk_tmpdir(prefix='stfs-geo-gate-'))
    mut_done = 0
    mut_total = 0
    try:
        inc_path = out_dir / INC_NAME
        rc = subprocess.run([sys.executable, str(HERE / 'gen_slice.py'), 'geo', str(inc_path)]).returncode
        if rc != 0:
            print('  [FAIL] gen_slice.py geo 失败（rc=%d）' % rc)
            return 1
        inc_txt = inc_path.read_text(encoding='utf-8')
        say('StfsWinRawPlan' in inc_txt and 'StfsWinBytesOfSectors' in inc_txt and 'StfsWinSectorsFit' in inc_txt,
            'gen_slice geo 抽出 StfsWinBytesOfSectors/SectorsFit/…/StfsWinRawPlan 原文')
        exe = out_dir / ('slice_geo_test' + ('.exe' if sys.platform.startswith('win') else ''))
        if compile_one(zig, out_dir, INC_NAME, exe):
            rc, out = run_exe(exe)
            for ln in out.splitlines():
                if ln.strip().startswith('[OK]') or ln.strip().startswith('[FAIL]'):
                    print('  ' + ln.strip())
            if 'verdict=PASS' in out and rc == 0:
                PASS_parts = [x for x in out.splitlines() if x.strip().startswith('[OK]')]
                FAIL_parts = [x for x in out.splitlines() if x.strip().startswith('[FAIL]')]
                say(True, 'A 切片行为判据：%d 项全过（NULL 表 ⇒ plan 可判；就绪表 ⇒ 0/1/2 与换算真值）' % len(PASS_parts))
            else:
                say(False, 'A 切片行为判据：有失败（rc=%d）' % rc)
        else:
            say(False, 'A 切片编译失败')
        static_checks()
        if not a.no_self_test:
            for name, old, new in MUTANTS:
                mut_total += 1
                n = inc_txt.count(old)
                if n != 1:
                    say(False, '变异 %s 片段不唯一（count=%d）—— 判据自身漂移' % (name, n))
                    continue
                mut_txt = inc_txt.replace(old, new)
                mut_inc = 'slice_geo_%s.inc' % name
                (out_dir / mut_inc).write_text(mut_txt, encoding='utf-8')
                mut_exe = out_dir / ('slice_geo_%s%s' % (name, '.exe' if sys.platform.startswith('win') else ''))
                if not compile_one(zig, out_dir, mut_inc, mut_exe):
                    say(False, '变异 %s 编译失败' % name)
                    continue
                mrc, mout = run_exe(mut_exe)
                caught = (mrc != 0 and 'verdict=FAIL' in mout)
                if caught:
                    mut_done += 1
                    nf = len([x for x in mout.splitlines() if x.strip().startswith('[FAIL]')])
                    say(True, '变异 %s 被抓（%d 条检查变红）' % (name, nf))
                else:
                    say(False, '变异 %s 未被抓住（rc=%d）' % (name, mrc))
    finally:
        if not a.keep:
            shutil.rmtree(out_dir, ignore_errors=True)
        else:
            print('  keep: ' + str(out_dir))
    verdict = 'PASS' if FAIL == 0 else 'FAIL'
    print('SUMMARY slice_geo verdict=%s checks=%d failed=%d selftest=%d/%d'
          % (verdict, PASS, FAIL, mut_done, mut_total))
    return 0 if FAIL == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
