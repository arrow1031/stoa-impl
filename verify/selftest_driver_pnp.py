#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_pnp.py —— dispatch / PnP / VPB 生命周期的**真编译 + 真运行**切片回归。

被测代码是 windows-driver/stfs_win.c 里**按函数名 + 花括号配平机械抽取**的生产切片
（走 #line 指回源码行号），仓库里不存在第二份实现 ⇒ 生产代码一改，测试跟着变。

覆盖（每条都对应一条契约，不是"跑通即可"）：
  S1 QUERY_REMOVE 遇到 live FCB ⇒ 必须拒（返回 BUSY），且拒绝后 state 回 0、不转发、不碰 core；
  S2 QUERY 成功 ⇒ 冻结后才转发；CANCEL ⇒ **无论下层返回什么**都恢复（解冻先于转发）；
  S3 SURPRISE ⇒ state=2 且转发；此后普通 I/O 立即 VOLUME_DISMOUNTED；late CLOSE 只走私有 FCB；
  S4 REMOVE ⇒ 先 IoReleaseRemoveLockAndWait 排空、再转发，然后 FreeDev → 释放引用 → IoDeleteDevice；
  S5 VPB 协议 ⇒ 设备仍持有时不 free / 脱手且零引用才 free（锁外）/ PERSISTENT 不 free /
     别人的 DeviceObject 不改 / 计数 0 不下溢 / 二次调用幂等；
  S6 REMOVE 之后（remove lock delete_pending）late CLOSE 仍成功且不取 lib_lock、不碰 core；
  S7 target 引用 +1/−1 配对：从未引用过的回滚路径不得清 target，引用过一次则恰好释放一次。

用法：
  python verify/selftest_driver_pnp.py              # 只跑正例
  python verify/selftest_driver_pnp.py --self-test  # 再加反向变异（判据必须有牙）
产物写系统 temp，默认结束即删；--keep 保留。
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir
import _drvslice

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

REPO = Path(__file__).resolve().parent.parent
SRC = REPO / "windows-driver" / "stfs_win.c"
MOCK = REPO / "verify" / "mock_win_driver_pnp.h"
TEST_INC = REPO / "verify" / "test_driver_pnp.inc.c"

# 抽取顺序 = 编译顺序：被调者在前（生产代码内部前后关系保持不变）。
FN_ORDER = [
    "StfsWinComplete",
    "StfsWinPnpDone",
    "StfsWinPnpForward",
    "StfsWinReleaseVolumeRefs",
    "StfsWinLateClose",
    "StfsWinPnp",
    "StfsWinDispatch",
]


class ExtractError(Exception):
    pass


def find_zig() -> Path | None:
    for env in ("STFS_ZIG", "ZIG"):
        v = os.environ.get(env)
        if v and Path(v).exists():
            return Path(v)
    try:
        sys.path.insert(0, str(REPO / "verify"))
        import stfs_pkg  # noqa: E402
        z = stfs_pkg.find_zig(REPO)
        if z:
            return Path(z)
    except Exception:
        pass
    for cand in (REPO / ".tools" / "ziglang" / "zig.exe",
                 REPO / ".tools" / "ziglang" / "zig"):
        if cand.exists():
            return cand
    w = shutil.which("zig")
    return Path(w) if w else None


def extract(src_text: str):
    """按函数名抽生产切片；区域外的依赖交给**编译器**点名补片（verify/_drvslice.py）。

    ★为什么不再手写「按名字 + 花括号配平」：那样只知道要哪几个函数，不知道它们引用了
    谁。#25 现场就是 StfsWinDispatch 写了 g_errb_cur_major（定义在 :1458）⇒ 生成物报
    use of undeclared identifier。前置声明现在由 _drvslice 的候选解析跳过（一行声明解析
    不出定义就换下一个候选）；缺失的变量/类型/宏原样纳入，缺失的函数打桩并逐条打印。
    """
    if not MOCK.is_file():
        raise ExtractError("缺 mock 头：" + str(MOCK))
    if not TEST_INC.is_file():
        raise ExtractError("缺场景文件：" + str(TEST_INC))
    try:
        index = _drvslice.SourceIndex(src_text)
        sl = _drvslice.Slice(index)
        for name in FN_ORDER:
            sl.add_seed_name(name)
    except _drvslice.SliceError as e:
        raise ExtractError(str(e))
    return sl


def build_tu(prefix, parts, tu: Path) -> None:
    """prefix = 补片/桩（编译顺序在前），parts = 种子函数（变异只动这一半）。"""
    buf = ['#include "mock_win_driver_pnp.h"', '#define STFS_PNP_SLICE 1', ""]
    for t, line in list(prefix) + list(parts):
        buf.append('#line %d "%s"' % (line, "windows-driver/stfs_win.c"))
        buf.append(t)
        buf.append("")
    buf.append('#include "test_driver_pnp.inc.c"')
    buf.append("int main(void) { return mock_pnp_run(); }")
    buf.append("")
    tu.write_text("\n".join(buf), encoding="utf-8")


EXIT_COMPILE_FAILED = 3


def exe_path(workdir: Path, tag: str) -> Path:
    return workdir / ("pnp_" + tag + (".exe" if sys.platform == "win32" else ""))


def compile_tu(tu: Path, exe: Path, zig: Path) -> tuple[int, str]:
    """编译一个 TU；返回 (rc, 编译器输出全文)。rc=0 才算编译通过。"""
    if exe.exists():
        exe.unlink()
    cmd = [str(zig), "cc", "-std=c11", "-w",
           "-I", str(tu.parent), "-I", str(REPO / "verify"),
           str(tu), "-o", str(exe)]
    print("[compile] " + " ".join(cmd))
    c = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    return c.returncode, (c.stdout or "") + (c.stderr or "")


def run_exe(exe: Path) -> tuple[int, str]:
    print("[run] %s" % exe)
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace", timeout=120)
    return r.returncode, (r.stdout or "") + (r.stderr or "")


def compile_failure_report(rc: int, cout: str) -> tuple[int, list[str]]:
    """编译失败的**统一诊断**（#25）：必须原样带出编译器第一条错误。

    旧行为：编译失败 ⇒ rc=2、没有 [result] 行 ⇒ 门禁报「缺证据='[result] checks='
    （该模式没真执行到）」。真相是"生成物编译不过"，不是"判据没跑到"。
    """
    raw = _drvslice.first_compiler_error(cout)
    lines = [
        "[compile] FAIL 编译失败 rc=%d —— 生成物编译不过 ⇒ 判据没执行（这不是「缺证据」）" % rc,
        "[compile] FAIL 原始错误：%s" % (raw or "（编译器没有输出可识别的 error 行）"),
    ]
    return EXIT_COMPILE_FAILED, lines


def compile_and_run(tu: Path, exe: Path, zig: Path):
    crc, cout = compile_tu(tu, exe, zig)
    if crc != 0 or not exe.exists():
        sys.stderr.write(cout)
        raise ExtractError("compile failed rc=%d exe=%s raw=%s"
                           % (crc, exe.exists(), _drvslice.first_compiler_error(cout)))
    return run_exe(exe)


def parse(out: str) -> tuple[int, int]:
    fails = checks = 0
    for line in out.splitlines():
        if line.startswith("CHECK FAIL"):
            fails += 1
        elif line.startswith("CHECK PASS"):
            checks += 1
    return fails, checks


# 反向变异：把生产切片改坏一条契约；判据必须抓到，否则说明测试是恒真式。
MUTATIONS = [
    # 锚点随源码漂移：件150 把单条件 if 改成复合闸门 { busy = file_objects!=0; if(io_inflight) busy=TRUE; if(busy) }。
    # 改法：在 windows-driver/stfs_win.c 的 QUERY_REMOVE 分支里找 "BOOLEAN busy = (BOOLEAN)(InterlockedCompareExchange(&d->file_objects" 这一行。
    ("query_allows_live_fcb",
     "BOOLEAN busy = (BOOLEAN)(InterlockedCompareExchange(&d->file_objects, 0, 0) != 0);",
     "BOOLEAN busy = (BOOLEAN)(0 != 0);",   # 模拟 bug：有活 FCB 也不判忙，QUERY 不再拒
     "S1：live FCB 时不再拒"),
    ("cancel_never_unfreezes",
     "if (state == 1) { (VOID)InterlockedExchange(&d->pnp_state, 0); }",
     "if (0) { (VOID)InterlockedExchange(&d->pnp_state, 0); }",
     "S2：cancel 不再解冻"),
    ("remove_no_drain",
     "IoReleaseRemoveLockAndWait(&d->remove_lock, Irp);",
     "(void)0;",
     "S4：REMOVE 不排空 remove lock"),
    # ★2026-11-20（件 23 裁决后换锚点）：旧锚点 "vpb_free_even_held" 破坏的是
    #   「四条放行条件」，而那个 free_vpb 判断已随件 23 整块删除（VPB 非本层分配，不得释放）。
    #   新契约是「**零引用 ⇒ 只归还引用，绝不 free**」⇒ 反向变异要破坏的是这一点：
    #   在归还引用、清 d->vpb 之后**照样 ExFreePool(vpb)**。
    #   判据 S5b 断言 g_calls_free_pool == 0 ⇒ 这条变异必须被抓到，否则说明测试恒真。
    ("vpb_freed_anyway",
     "        d->vpb = NULL;\n        IoReleaseVpbSpinLock(old_irql);",
     "        d->vpb = NULL;\n        IoReleaseVpbSpinLock(old_irql);\n        ExFreePool(vpb);",
     "S5b：新契约「不释放 VPB」被破坏 —— 照样 free 别人的 VPB"),
    ("pnp_fwd_null_success",
     "        return STATUS_DEVICE_NOT_READY;\n    }\n    StfsWinDiag(L\"PnpFwdN\"",
     "        return StfsWinComplete(Irp, STATUS_SUCCESS, 0);\n    }\n    StfsWinDiag(L\"PnpFwdN\"",
     "H-36：null target 旧行为 SUCCESS+0 且自行完成（双完成）必须被 S9b/S9e 抓到"),
    ("pnp_drop_information",
     "        st = StfsWinPnpForward(d, Irp);\n        info = Irp->IoStatus.Information;\n    }\n    /* H-36 fail-closed",
     "        st = StfsWinPnpForward(d, Irp);\n        info = 0;\n    }\n    /* H-36 fail-closed",
     "H-36：FSD Pnp 清空 lower 的 IoStatus.Information 必须被 S9a/S9d 抓到"),
]


def check_source_anchors(src_text: str) -> list[str]:
    """H-36：provider child PDO / FSD / RepVol 的 PnP 应答静态锚点。

    H-34 P2⑤ 覆盖说明：provider child PDO 的 QDR 应答在 StfsWinProvDispatch 里（依赖 provider
    状态多，不入运行时切片）；其运行时行为由 VM mountvol_reg/mountvol_cut 回归覆盖
    （b1330/b1336 diag 已实测），这里以源码静态锚点钉住 TargetDeviceRelation 的
    DEVICE_RELATIONS{Count=1,Objects[0]=Dev(ref)}、其它 QDR 类型 NOT_SUPPORTED，以及
    H-34 P2④ 的 alloc-fail / 非 Target 失败清 Information=0 契约。FSD 的 Pnp/PnpForward
    仍由 S9 真运行切片覆盖（含 null-target / lower 失败清 Information，见 S9b/S9f）。"""
    errs: list[str] = []

    def fn_body(name: str) -> str:
        m = re.search(r"static [^\n]*\b" + re.escape(name) + r"\([^\n]*\)\s*\n\{(.*?)\n\}", src_text, re.S)
        return m.group(1) if m is not None else ""

    prov = fn_body("StfsWinProvDispatch")
    need = (
        "if (major == IRP_MJ_PNP)",
        "sp->MinorFunction == IRP_MN_QUERY_DEVICE_RELATIONS",
        "sp->Parameters.QueryDeviceRelations.Type",
        "rtype == TargetDeviceRelation",
        "ExAllocatePoolWithTag(",
        "DEVICE_RELATIONS",
        "ObReferenceObject(Dev)",
        "rel->Objects[0] = Dev",
        "rel->Count = 1u",
        "Irp->IoStatus.Information = (ULONG_PTR)rel",
        "StfsWinProvComplete(Irp, STATUS_NOT_SUPPORTED)",
    )
    if prov == "" or not all(x in prov for x in need):
        errs.append("H-36 StfsWinProvDispatch child PDO must answer QDR TargetDeviceRelation with DEVICE_RELATIONS{1,Dev(ref)} and other types NOT_SUPPORTED")
    else:
        # H-34 P2④：provider QDR alloc-fail / 非 Target 失败必须显式清 Information=0
        _i_alloc = prov.find("if (rel == NULL)")
        if _i_alloc < 0 or "Irp->IoStatus.Information = 0;" not in prov[_i_alloc:_i_alloc + 320]:
            errs.append("H-34 P2④ provider QDR alloc-fail must clear IoStatus.Information=0")
        _i_nt = prov.find("StfsWinProvComplete(Irp, STATUS_NOT_SUPPORTED)")
        if _i_nt < 0 or "Irp->IoStatus.Information = 0;" not in prov[max(0, _i_nt - 200):_i_nt]:
            errs.append("H-34 P2④ provider QDR non-Target failure must clear IoStatus.Information=0")
        i_qdr = prov.find("sp->MinorFunction == IRP_MN_QUERY_DEVICE_RELATIONS")
        i_ok = prov.find("if (major == IRP_MJ_PNP || major == IRP_MJ_POWER || major == IRP_MJ_CREATE ||")
        if i_qdr < 0 or i_ok < 0 or i_qdr > i_ok:
            errs.append("H-36 child PDO QDR handling must precede the generic PnP SUCCESS completion")
        _qseg = prov[i_qdr:i_ok] if (i_qdr >= 0 and i_ok > i_qdr) else ""
        if "StfsWinProvComplete(Irp, STATUS_SUCCESS)" not in _qseg:
            errs.append("H-36 child PDO TargetDeviceRelation must complete SUCCESS with Information set")

    fwd = fn_body("StfsWinPnpForward")
    if ("return STATUS_DEVICE_NOT_READY;" not in fwd or
            "StfsWinComplete(" in fwd or "STATUS_SUCCESS, 0" in fwd):
        errs.append("H-36 StfsWinPnpForward null-target must return failure without completing (no double completion / SUCCESS+0)")
    # H-34 P2④：PnpForward 空 target 与 lower 失败两条路径都必须清 Information=0
    _i_null = fwd.find("return STATUS_DEVICE_NOT_READY;")
    if _i_null < 0 or "Irp->IoStatus.Information = 0;" not in fwd[max(0, _i_null - 320):_i_null]:
        errs.append("H-34 P2④ PnpForward null-target must clear IoStatus.Information=0")
    _i_fail = fwd.find("if (!NT_SUCCESS(st))")
    if _i_fail < 0 or "Irp->IoStatus.Information = 0;" not in fwd[_i_fail:_i_fail + 320]:
        errs.append("H-34 P2④ PnpForward lower-failure must clear IoStatus.Information=0")

    pnp = fn_body("StfsWinPnp")
    for x in ("info = Irp->IoStatus.Information;", "return StfsWinComplete(Irp, st, info);",
              "TargetDeviceRelation", "info == 0", "STATUS_INVALID_DEVICE_REQUEST"):
        if x not in pnp:
            errs.append("H-36 StfsWinPnp missing: " + x)
    if "StfsWinComplete(Irp, st, 0)" in pnp:
        errs.append("H-36 StfsWinPnp must not drop IoStatus.Information with StfsWinComplete(..., 0)")

    repvol = fn_body("StfsWinRepVolDispatch")
    if "IRP_MN_QUERY_DEVICE_RELATIONS" not in repvol or "STATUS_DEVICE_NOT_READY" not in repvol:
        errs.append("H-36 StfsWinRepVolDispatch must not complete QDR with SUCCESS+0 when Lower is gone")
    return errs


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--workdir", default="")
    a = ap.parse_args()

    src_text = SRC.read_text(encoding="utf-8", errors="replace")
    try:
        sl = extract(src_text)
    except ExtractError as e:
        print("[extract] FAIL   %s" % e)
        return 2
    print("[extract] %d functions: %s" % (len(sl.seeds), ", ".join(FN_ORDER)))

    zig = find_zig()
    if zig is None:
        print("[toolchain] FAIL zig not found (set STFS_ZIG)")
        return 2
    print("[toolchain] zig=%s" % zig)

    workdir = Path(a.workdir) if a.workdir else Path(_tmpdir.mk_tmpdir(prefix="stfs_driver_pnp_"))
    workdir.mkdir(parents=True, exist_ok=True)
    tu = workdir / "gen_driver_pnp.c"
    exe = exe_path(workdir, "base")

    def _build(prefix, seeds):
        build_tu(prefix, seeds, tu)

    # ★#25：切片 = 名单里的函数 + **编译器真正缺的**符号（函数打桩；变量/类型/宏原样
    #   纳入）。不预拉源码闭包：实测那样会把整条依赖链拖进来、缺的类型 mock 里没有，
    #   越补越编译不过。
    ok, crc, cout, prefix, seed_parts = _drvslice.compile_closure(
        sl, _build, lambda: compile_tu(tu, exe, zig))
    print("[gen] %s (%d bytes)" % (tu, tu.stat().st_size))
    for sl_line in sl.report():
        print(sl_line)
    if not ok:
        code, lines = compile_failure_report(crc, cout)
        for ln in lines:
            print(ln)
        print("[workdir] %s（编译失败的生成物留在这里，便于取证）" % workdir)
        sys.stderr.write(cout)
        return code
    rc, out = run_exe(exe)
    print(out, end="" if out.endswith("\n") else "\n")
    fails, checks = parse(out)
    print("[result] checks=%d fails=%d run_rc=%d" % (checks, fails, rc))
    anchor_errs = check_source_anchors(src_text)
    for e in anchor_errs:
        print("[anchor] FAIL " + e)
    if anchor_errs:
        print("[anchor] FAIL (%d)" % len(anchor_errs))
    else:
        print("[anchor] OK H-36 provider/FSD/RepVol PnP anchors")
    verdict = 0 if (fails == 0 and checks > 0 and rc == 0 and not anchor_errs) else 1

    selftest_ok, selftest_total = 0, 0
    selftest_failed_anchor = []   # ★件171：锚点漂移的 mutation（必须让门禁红）
    if a.self_test:
        # ★#25 自检：**故意注入一次编译错误** ⇒ 诊断必须报「编译失败 + 原始错误」。
        bad_tu = workdir / "inject_compile_error.c"
        bad_tu.write_text(tu.read_text(encoding="utf-8") + "\n"
                          + _drvslice.INJECT_COMPILE_ERROR + "\n", encoding="utf-8")
        brc, bout = compile_tu(bad_tu, exe_path(workdir, "inject"), zig)
        bcode, blines = compile_failure_report(brc, bout)
        braw = _drvslice.first_compiler_error(bout)
        print("[self-test] %-30s rc=%d 原始错误=%s"
              % ("injected compile error", brc, (braw or "")[:110]))
        if brc == 0 or bcode != EXIT_COMPILE_FAILED or _drvslice.INJECT_SYMBOL not in braw:
            print("[self-test] FAIL 注入编译错误后诊断不自洽：期望 rc≠0 / exit=%d / 原始错误含 %s，"
                  "实得 rc=%d exit=%d raw=%r"
                  % (EXIT_COMPILE_FAILED, _drvslice.INJECT_SYMBOL, brc, bcode, braw))
            return 2
        if "编译失败" not in blines[0] or any("缺证据" in x for x in blines[1:]):
            print("[self-test] FAIL 编译失败被报成了别的东西：%r" % (blines,))
            return 2
        print("[self-test] OK 编译失败被报成「编译失败 + 原始错误」，不是「缺证据」")
        print("---- self-test: mutations must be detected ----")
        for label, old, new, why in MUTATIONS:
            mutated = []
            hit = False
            for text, line in seed_parts:
                if not hit and old in text:
                    text = text.replace(old, new, 1)
                    hit = True
                mutated.append((text, line))
            if not hit:
                # ★件171（纪律：SKIP 不是通过）：锚点漂移必须 FAIL。
                #   「任何“锚点/夹具/键不存在就跳过”的判据，等于把保护悄悄关掉。
                #     要么 FAIL，要么删掉这条判据并说明理由。」
                #   锚点会随源码漂移：改法见本文件 MUTATIONS 上方注释。
                print("[self-test] FAIL %-28s 锚点漂移：源码已变，请更新锚点（见 MUTATIONS 注释）" % label)
                selftest_total += 1
                selftest_failed_anchor.append(label)
                continue
            mtu = workdir / ("mut_%s.c" % label)
            build_tu(prefix, mutated, mtu)
            try:
                mrc, mout = compile_and_run(mtu, exe_path(workdir, label), zig)
            except (ExtractError, subprocess.TimeoutExpired) as e:
                print("[self-test] FAIL mutation %s build/run: %s" % (label, e))
                return 2
            mfails, _mchecks = parse(mout)
            selftest_total += 1
            hit_expected = mfails > 0 or mrc != 0
            print("[self-test] %-28s fails=%d rc=%d expected_red=%s  (%s)"
                  % (label, mfails, mrc, hit_expected, why))
            if hit_expected:
                selftest_ok += 1
            else:
                print("[self-test] FAIL mutation not detected: %s" % label)
        print("[self-test] %s %d/%d mutations detected"
              % ("OK" if selftest_ok == selftest_total else "FAIL", selftest_ok, selftest_total))
        if selftest_failed_anchor:
            print("[self-test] FAIL 以下 mutation 的锚点已漂移（SKIP 不是通过）：%s"
                  % ", ".join(selftest_failed_anchor))
        if selftest_ok != selftest_total or selftest_total == 0 or selftest_failed_anchor:
            verdict = 1

    if a.keep or a.workdir:
        print("[workdir] %s" % workdir)
    else:
        shutil.rmtree(workdir, ignore_errors=True)

    print("SUMMARY slice_pnp verdict=%s checks=%d failed=%d selftest=%d/%d"
          % ("PASS" if verdict == 0 else "FAIL", checks, fails, selftest_ok, selftest_total))
    return verdict


if __name__ == "__main__":
    sys.exit(main())
