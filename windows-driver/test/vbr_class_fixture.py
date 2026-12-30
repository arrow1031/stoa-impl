#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""vbr_class_fixture.py —— 首扇区归类「改前 / 改后」判定对照（驱动薄层化 ① 的取证夹具）。

做什么：把 `vbr_class_fixture.c` 编成宿主可执行文件并跑一遍，在 14 个首扇区样本上逐行对照：
    改前 = 旧驱动 `StfsWinOemHint`（4 字节弱）/ `StfsWinOemHintStrict`（8 字节 + 55 AA 强）；
    改后 = D0 的 `d0_selfdesc_vbr_class`（三态）+ 驱动从工作树抽出的三条谓词。

为什么不把改前那段抄进夹具：抄一遍就是第三份实现，而这次改动要消灭的正是「第二份」。
所以两条腿都在运行时**机械抽出**：
    改前腿 ← `git show <rev>:windows-driver/stfs_win.c`（默认 rev = 本次改动前的 `0f90d58`）
    改后腿 ← **工作树**的 `windows-driver/stfs_win.c`（谓词 + 值域宏）
夹具里因此没有第三份实现。

用法：
    python windows-driver/test/vbr_class_fixture.py             # 默认 --old-rev 0f90d58
    python windows-driver/test/vbr_class_fixture.py --keep      # 保留临时目录（排查用）

退出码：0 = 所有样本「改后」判定与改前逐行一致，且归类与期望一致；1 = 有样本不一致（打印 DIFF 行）。

依赖：zig（同 20 的 build.py：ZIG 环境变量 / PATH / <仓根>/.tools/ziglang/），见 verify/stfs_pkg.find_zig。
"""

import argparse
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
_root = HERE.parent.parent          # 仓根（本文件在 <root>/windows-driver/test/）
sys.path.insert(0, str(_root / "verify"))
import _tmpdir          # noqa: E402  （全仓统一的临时目录实现）
import stfs_pkg         # noqa: E402

PKG20 = _root / "20-兼容层与安全路径"
PKG30 = _root / "30-存储抽象层"
D0 = _root / "D0-卷与分区管理"
API = _root / "fs-api-design"
SRC_REL = "windows-driver/stfs_win.c"
DEFAULT_OLD_REV = "0f90d58"     # 本次改动前的主树 HEAD


def _fn_span(lines, sig):
    """按函数签名找 [start, end]（end = 紧随其后第一行首列 `}`）。行号会漂，签名不会。"""
    try:
        start = next(i for i, l in enumerate(lines) if l.startswith(sig))
    except StopIteration:
        raise SystemExit(f"抽不出改前代码：找不到 `{sig}`（这个 rev 里没有它？）")
    try:
        end = next(i for i in range(start + 1, len(lines)) if lines[i].rstrip() == "}")
    except StopIteration:
        raise SystemExit(f"抽不出改前代码：`{sig}` 之后找不到首列 `}}`")
    return start, end


def extract_old(src_text: str) -> str:
    """改前腿：旧驱动的值宏 + 两个提示函数（一句不改）。"""
    lines = src_text.split("\n")
    out = []
    for i, l in enumerate(lines):
        if l.startswith("#define STFS_WIN_VBR_OEM_OFFSET"):
            out.append(l)
            break
    else:
        raise SystemExit("抽不出改前代码：找不到 STFS_WIN_VBR_OEM_OFFSET")
    for sig in ("static BOOLEAN StfsWinOemHint(const uint8_t *sec, uint32_t bytes)",
                "static BOOLEAN StfsWinOemHintStrict(const uint8_t *sec, uint32_t bytes)"):
        a, b = _fn_span(lines, sig)
        out.extend(lines[a:b + 1])
        out.append("")
    return "\n".join(out) + "\n"


def extract_new(src_text: str) -> str:
    """改后腿：工作树里的值域宏 + 三条谓词（DefinitelyNot / DefinitelyMine / RejectHint）。"""
    lines = src_text.split("\n")
    out = []
    i = 0
    got_macros = 0
    while i < len(lines):
        if lines[i].startswith("#define STFS_WIN_VBR_"):
            out.append(lines[i])
            got_macros += 1
        i += 1
    if got_macros < 4:
        raise SystemExit(f"抽不出改后代码：值域宏只找到 {got_macros} 条（应 >= 4）")
    for sig in ("static BOOLEAN StfsWinVbrDefinitelyNot(uint32_t cls)",
                "static BOOLEAN StfsWinVbrDefinitelyMine(uint32_t cls)",
                "static BOOLEAN StfsWinVbrRejectHint(uint32_t cls)"):
        a, b = _fn_span(lines, sig)
        out.extend(lines[a:b + 1])
        out.append("")
    return "\n".join(out) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description="首扇区归类 改前/改后 判定对照")
    ap.add_argument("--old-rev", default=DEFAULT_OLD_REV, help=f"改前代码取自哪个 rev（默认 {DEFAULT_OLD_REV}）")
    ap.add_argument("--keep", action="store_true", help="保留临时目录（默认删）")
    a = ap.parse_args()

    zig = stfs_pkg.find_zig(_root)
    if not zig:
        print("FAIL 找不到 zig（设 ZIG、放进 PATH，或放到 <仓根>/.tools/ziglang/）")
        return 2

    src = subprocess.run(["git", "-C", str(_root), "show", f"{a.old_rev}:{SRC_REL}"],
                         capture_output=True, text=True, encoding="utf-8", errors="replace")
    if src.returncode != 0:
        print(f"FAIL git show {a.old_rev}:{SRC_REL} 失败：{src.stderr.strip()}")
        return 2
    new_src = (_root / SRC_REL).read_text(encoding="utf-8", errors="replace")

    tmp, why = _tmpdir.try_mk_tmpdir("stfs-vbrclsfx-")
    if tmp is None:
        print(f"FAIL 临时目录不可用：{why}")
        return 2
    os.environ.setdefault("ZIG_GLOBAL_CACHE_DIR", str(tmp / "zig-cache"))

    old_inc = tmp / "old_hints.inc"
    old_inc.write_text(extract_old(src.stdout), encoding="utf-8", newline="\n")
    new_inc = tmp / "driver_preds.inc"
    new_inc.write_text(extract_new(new_src), encoding="utf-8", newline="\n")
    print(f"改前代码来源 : {a.old_rev}:{SRC_REL}  →  {old_inc.name}（{len(old_inc.read_text(encoding='utf-8').splitlines())} 行）")
    print(f"改后谓词来源 : 工作树 {SRC_REL}    →  {new_inc.name}（{len(new_inc.read_text(encoding='utf-8').splitlines())} 行）")

    exe = tmp / "vbr_class_fixture.exe"
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Wno-unused-parameter",
           "-I", str(API), "-I", str(PKG20), "-I", str(PKG30), "-I", str(D0), "-I", str(tmp),
           str(D0 / "d0_selfdesc.c"), str(PKG20 / "safepath_crc32c.c"),
           str(HERE / "vbr_class_fixture.c"),
           "-o", str(exe)]
    cc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if cc.returncode != 0:
        print("FAIL 夹具编译失败：")
        print(cc.stdout)
        print(cc.stderr)
        return 2

    run = subprocess.run([str(exe)], capture_output=True, text=True,
                         encoding="utf-8", errors="replace")
    print(run.stdout, end="")
    rc = run.returncode
    if rc != 0:
        print(run.stderr, end="")

    if not a.keep:
        import shutil

        shutil.rmtree(tmp, ignore_errors=True)
    else:
        print(f"（保留临时目录：{tmp}）")
    return rc


if __name__ == "__main__":
    sys.exit(main())