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
# **自举**（统一写法，2026-11-13 任务安排）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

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


def extract_fn(src: str, name: str) -> tuple[str, int]:
    """按函数名 + 花括号配平抽出一段生产代码；返回 (文本, 起始行号)。

    ★必须跳过**前置声明**：源码里可能存在 static VOID Foo(...);（先声明、后定义）。
    旧实现只看第一个匹配，随后从下一个 { 起配平 —— 声明后面紧跟的是**另一个函数**的花括号，
    于是把整段无关代码抽进来（现场：stfs_win.c:1815 的前置声明把 1821 起的 worker 抽进了 PnP 切片）。
    现在：若 { 之前先遇到 ;，说明是声明，换下一个匹配。
    """
    pat = re.compile(r"(?m)^static\s+[^\n;{}]*?\b" + re.escape(name) + r"\s*\(")
    pos = 0
    m = None
    while True:
        cand = pat.search(src, pos)
        if not cand:
            raise ExtractError("找不到函数 " + name)
        brace = src.find("{", cand.end() - 1)
        semi = src.find(";", cand.end() - 1)
        if brace >= 0 and (semi < 0 or brace < semi):
            m = cand
            break
        pos = cand.end()
    line = src[: m.start()].count("\n") + 1
    brace = src.find("{", m.end() - 1)
    if brace < 0:
        raise ExtractError("找不到函数体 " + name)
    depth = 0
    for i in range(brace, len(src)):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[m.start(): i + 1], line
    raise ExtractError("花括号不配平 " + name)


def extract(src_text: str) -> list[tuple[str, int]]:
    if not MOCK.is_file():
        raise ExtractError("缺 mock 头：" + str(MOCK))
    if not TEST_INC.is_file():
        raise ExtractError("缺场景文件：" + str(TEST_INC))
    out = []
    for name in FN_ORDER:
        text, line = extract_fn(src_text, name)
        out.append((text, line))
    return out


def build_tu(parts: list[tuple[str, int]], tu: Path) -> None:
    buf = ['#include "mock_win_driver_pnp.h"', '#define STFS_PNP_SLICE 1', ""]
    for text, line in parts:
        buf.append('#line %d "%s"' % (line, "windows-driver/stfs_win.c"))
        buf.append(text)
        buf.append("")
    buf.append('#include "test_driver_pnp.inc.c"')
    buf.append("int main(void) { return mock_pnp_run(); }")
    buf.append("")
    tu.write_text("\n".join(buf), encoding="utf-8")


def compile_and_run(zig: Path, workdir: Path, tu: Path, tag: str) -> tuple[int, str]:
    exe = workdir / ("pnp_" + tag + (".exe" if sys.platform == "win32" else ""))
    cmd = [str(zig), "cc", "-std=c11", "-w",
           "-I", str(workdir), "-I", str(REPO / "verify"),
           str(tu), "-o", str(exe)]
    print("[compile] " + " ".join(cmd))
    c = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if c.returncode != 0:
        raise ExtractError("compile failed rc=%d\n%s" % (c.returncode, (c.stdout or "") + (c.stderr or "")))
    print("[run] %s" % exe)
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace", timeout=120)
    return r.returncode, (r.stdout or "") + (r.stderr or "")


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
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--workdir", default="")
    a = ap.parse_args()

    src_text = SRC.read_text(encoding="utf-8", errors="replace")
    try:
        parts = extract(src_text)
    except ExtractError as e:
        print("[extract] FAIL   %s" % e)
        return 2
    print("[extract] %d functions: %s" % (len(parts), ", ".join(FN_ORDER)))

    zig = find_zig()
    if zig is None:
        print("[toolchain] FAIL zig not found (set STFS_ZIG)")
        return 2
    print("[toolchain] zig=%s" % zig)

    workdir = Path(a.workdir) if a.workdir else Path(_tmpdir.mk_tmpdir(prefix="stfs_driver_pnp_"))
    workdir.mkdir(parents=True, exist_ok=True)
    tu = workdir / "gen_driver_pnp.c"
    build_tu(parts, tu)
    print("[gen] %s (%d bytes)" % (tu, tu.stat().st_size))

    try:
        rc, out = compile_and_run(zig, workdir, tu, "base")
    except (ExtractError, subprocess.TimeoutExpired) as e:
        print("[build/run] FAIL %s" % e)
        return 2
    print(out, end="" if out.endswith("\n") else "\n")
    fails, checks = parse(out)
    print("[result] checks=%d fails=%d run_rc=%d" % (checks, fails, rc))
    verdict = 0 if (fails == 0 and checks > 0 and rc == 0) else 1

    selftest_ok, selftest_total = 0, 0
    selftest_failed_anchor = []   # ★件171：锚点漂移的 mutation（必须让门禁红）
    if a.self_test:
        print("---- self-test: mutations must be detected ----")
        for label, old, new, why in MUTATIONS:
            mutated = []
            hit = False
            for text, line in parts:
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
            build_tu(mutated, mtu)
            try:
                mrc, mout = compile_and_run(zig, workdir, mtu, label)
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