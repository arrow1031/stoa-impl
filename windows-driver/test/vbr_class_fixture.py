#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""vbr_class_fixture.py —— 首扇区归类（R-05 v3-only）夹具运行器。

编译并运行 windows-driver/test/vbr_class_fixture.c，验证：
  - d0_selfdesc_vbr_class() 只认偏移 0 的 v3 卷头魔数 STFSHEAD（MINE）；旧 v2 BPB/OEM/55AA、
    外来引导扇区、全零/随机、短缓冲、错位/大小写不符均 NOT_MINE；
  - 驱动侧谓词从**工作树** windows-driver/stfs_win.c 机械抽出到 driver_preds.inc（不抄第二份）：
    StfsWinVbrDefinitelyNot / DefinitelyMine 与 STFS_WIN_VBR_* 宏；逐样本断言归类 → 谓词一致，
    且 STFS_WIN_VBR_UNKNOWN(3) 两条谓词都为 FALSE（不早拒：只有 DefinitelyNot 才早拒）。

用法：python windows-driver/test/vbr_class_fixture.py [--keep]
"""
import argparse
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
_root = HERE.parent.parent
sys.path.insert(0, str(_root / "verify"))
import _tmpdir          # noqa: E402
import stfs_pkg         # noqa: E402

PKG20 = _root / "20-兼容层与安全路径"
PKG30 = _root / "30-存储抽象层"
D0 = _root / "D0-卷与分区管理"
API = _root / "fs-api-design"
SRC_REL = "windows-driver/stfs_win.c"


def _fn_span(lines, sig):
    """按函数签名找 [start, end]（end = 紧随其后第一行首列 `}`）。行号会漂，签名不会。"""
    try:
        start = next(i for i, l in enumerate(lines) if l.startswith(sig))
    except StopIteration:
        raise SystemExit(f"抽不出驱动谓词：找不到 `{sig}`")
    try:
        end = next(i for i in range(start + 1, len(lines)) if lines[i].rstrip() == "}")
    except StopIteration:
        raise SystemExit(f"抽不出驱动谓词：`{sig}` 之后找不到首列 `}}`")
    return start, end


def extract_preds(src_text: str) -> str:
    """工作树里的值域宏（NOT_MINE/MINE/UNKNOWN）+ 两条谓词（DefinitelyNot / DefinitelyMine）。"""
    lines = src_text.split("\n")
    out = []
    need = ("STFS_WIN_VBR_NOT_MINE", "STFS_WIN_VBR_MINE", "STFS_WIN_VBR_UNKNOWN")
    got = []
    for l in lines:
        if l.startswith("#define STFS_WIN_VBR_"):
            out.append(l)
            got.append(l.split()[1])
    missing = [m for m in need if m not in got]
    if missing:
        raise SystemExit("抽不出驱动值域宏：" + ", ".join(missing))
    for sig in ("static BOOLEAN StfsWinVbrDefinitelyNot(uint32_t cls)",
                "static BOOLEAN StfsWinVbrDefinitelyMine(uint32_t cls)"):
        a, b = _fn_span(lines, sig)
        out.extend(lines[a:b + 1])
        out.append("")
    return "\n".join(out) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description="首扇区归类（v3-only）夹具")
    ap.add_argument("--keep", action="store_true", help="保留临时目录（默认删）")
    a = ap.parse_args()

    zig = stfs_pkg.find_zig(_root)
    if not zig:
        print("FAIL 找不到 zig（设 ZIG、放进 PATH，或放到 <仓根>/.tools/ziglang/）")
        return 2

    new_src = (_root / SRC_REL).read_text(encoding="utf-8", errors="replace")
    tmp, why = _tmpdir.try_mk_tmpdir("stfs-vbrclsfx-")
    if tmp is None:
        print(f"FAIL 临时目录不可用：{why}")
        return 2
    os.environ.setdefault("ZIG_GLOBAL_CACHE_DIR", str(tmp / "zig-cache"))

    inc = tmp / "driver_preds.inc"
    inc.write_text(extract_preds(new_src), encoding="utf-8", newline="\n")
    print(f"驱动谓词来源 : 工作树 {SRC_REL}  →  {inc.name}（{len(inc.read_text(encoding='utf-8').splitlines())} 行）")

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
