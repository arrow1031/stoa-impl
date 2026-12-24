#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ledger_verdict_fixture.py —— 认领闸门第三段「改前 / 改后」判定对照（task-189 的取证夹具）。

做什么：把 `ledger_verdict_fixture.c` 编成宿主可执行文件并跑一遍，打印 15 个样本上
「改前判据（驱动手解总账的原文）」与「改后判据（20 的 ledger_parse）」各自的结论。

为什么不把改前那段代码抄进夹具：抄一遍就是第三份实现，而这次改动要消灭的正是"第二份"。
所以改前腿在运行时从 git 里**机械抽出**：
    git show <rev>:windows-driver/stfs_win.c  →  STFS_WIN_LAYOUT + StfsWinLayoutResolve 原文
一句不改地编进去（宿主垫片只在夹具里，见 .c 文件头）。rev 默认 `b64c302`（改动前的主树 HEAD）。

用法：
    python windows-driver/test/ledger_verdict_fixture.py                 # 默认 --old-rev b64c302
    python windows-driver/test/ledger_verdict_fixture.py --old-rev HEAD  # 验证抽出来的就是当前源
    python windows-driver/test/ledger_verdict_fixture.py --keep          # 保留临时目录（排查用）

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
import _tmpdir          # noqa: E402  （全仓统一的临时目录实现，见 verify/_tmpdir.py 头注释）
import stfs_pkg         # noqa: E402

PKG20 = _root / "20-兼容层与安全路径"
API = _root / "fs-api-design"
SRC_REL = "windows-driver/stfs_win.c"
DEFAULT_OLD_REV = "b64c302"


def extract_old(src_text: str) -> str:
    """从 stfs_win.c 全文里按**锚点**抽出改前那段（结构 + 三个全局 + 函数），不求行号。

    行号会随别处改动漂移，锚点不会：`} STFS_WIN_LAYOUT;` / `typedef struct {` /
    `static ULONG64 StfsWinLayoutResolve(` / 函数体结束后第一列的 `}`。
    """
    lines = src_text.split("\n")
    try:
        tail = next(i for i, l in enumerate(lines) if l.strip() == "} STFS_WIN_LAYOUT;")
        head = max(i for i in range(tail) if lines[i].strip() == "typedef struct {")
        fn = next(i for i, l in enumerate(lines)
                  if l.startswith("static ULONG64 StfsWinLayoutResolve("))
        fn_end = next(i for i in range(fn + 1, len(lines)) if lines[i].rstrip() == "}")
    except StopIteration:
        raise SystemExit("抽不出改前代码：锚点缺失（这个 rev 里没有 StfsWinLayoutResolve？）")
    if head > fn or fn_end <= fn:
        raise SystemExit("抽不出改前代码：锚点次序异常")
    return "\n".join(lines[head:fn_end + 1]) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description="认领闸门第三段改前/改后判定对照")
    ap.add_argument("--old-rev", default=DEFAULT_OLD_REV, help="改前代码取自哪个 rev（默认 b64c302）")
    ap.add_argument("--keep", action="store_true", help="保留临时目录（默认删）")
    ap.add_argument("--old-lib-rev", default=None,
                    help="改前腿的 20 库源码取自哪个 rev（默认用工作树）：用来给出「加这四条检查之前」的库读数")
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

    tmp, why = _tmpdir.try_mk_tmpdir("stfs-ledger-fx-")
    if tmp is None:
        print(f"FAIL 临时目录不可用：{why}")
        return 2
    os.environ.setdefault("ZIG_GLOBAL_CACHE_DIR", str(tmp / "zig-cache"))

    inc = tmp / "old_layout_resolve.inc"
    inc.write_text(extract_old(src.stdout), encoding="utf-8", newline="\n")
    print(f"改前代码来源 : {a.old_rev}:{SRC_REL}  →  {inc.name}（{len(inc.read_text(encoding='utf-8').splitlines())} 行）")

    # 库源码：默认用工作树；给了 --old-lib-rev 就把 20 的 .c 从那个 rev 物化到临时目录。
    # 只物化 .c（头文件不受影响：本次改动没碰 safepath.h / stfs_disk_layout.h）。
    lib_dir = PKG20
    if a.old_lib_rev:
        lib_dir = tmp / "old-lib"
        lib_dir.mkdir()
        for name in ("safepath.c", "safepath_crc32c.c", "safepath_platform_user.c"):
            blob = subprocess.run([
                "git", "-C", str(_root), "show", f"{a.old_lib_rev}:20-兼容层与安全路径/{name}"],
                capture_output=True, text=True, encoding="utf-8", errors="replace")
            if blob.returncode != 0:
                print(f"FAIL git show 20 的 {name} @ {a.old_lib_rev}：{blob.stderr.strip()}")
                return 2
            (lib_dir / name).write_text(blob.stdout, encoding="utf-8", newline="\n")
        print(f"库源码来源   : {a.old_lib_rev}:20-兼容层与安全路径/*.c（改前腿）")
    else:
        print("库源码来源   : 工作树 20-兼容层与安全路径/*.c（改后腿）")

    exe = tmp / "ledger_verdict_fixture.exe"
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Wno-unused-parameter",
           "-I", str(API), "-I", str(PKG20), "-I", str(PKG20 / "test"),
           "-I", str(_root / "verify" / "fixtures"), "-I", str(tmp),
           str(lib_dir / "safepath.c"), str(lib_dir / "safepath_crc32c.c"),
           str(lib_dir / "safepath_platform_user.c"),
           str(PKG20 / "test" / "test_device.c"),
           str(HERE / "ledger_verdict_fixture.c"),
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
    if run.returncode != 0:
        print(run.stderr, end="")
        return 2

    if not a.keep:
        import shutil

        shutil.rmtree(tmp, ignore_errors=True)
    else:
        print(f"（保留临时目录：{tmp}）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
