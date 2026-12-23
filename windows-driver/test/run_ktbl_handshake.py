#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""run_ktbl_handshake.py — 内核子表尺寸握手的**宿主判据**（编译 + 跑）。

为什么要一个脚本：判据要能在**没有 VM、没有 WDK、没有真机**的情况下几秒钟跑完。
`test_ktbl_handshake.c` 只 include `windows-driver/ktbl_handshake.h` + 契约头 `stfs.h`，
不引 NT 头、不链驱动对象 ⇒ 用 zig cc 当普通 C11 程序编就行（与驱动同一套 zig）。
"""
import os
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
WD = REPO / "windows-driver"
TOOLS = Path(os.environ.get("STFS_TOOLS", "F:/Workspace/.tools"))
ZIG = TOOLS / "ziglang" / "zig.exe"
SRC = WD / "test" / "test_ktbl_handshake.c"
OUT_DIR = WD / "build" / "ktbl_handshake"


def main() -> int:
    if not ZIG.exists():
        print(f"[ktbl] 找不到 zig: {ZIG}（用 STFS_TOOLS 覆盖）", file=sys.stderr)
        return 2
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    exe = OUT_DIR / "test_ktbl_handshake.exe"
    cmd = [str(ZIG), "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
           "-I", str(WD), "-I", str(REPO / "fs-api-design"),
           str(SRC), "-o", str(exe)]
    print("[ktbl] " + " ".join(cmd), flush=True)
    # zig 默认把 global cache 放在 %LOCALAPPDATA%\zig —— 受限环境/受限账户下会 AccessDenied。
    # 与 drvbuild.py 用同一对缓存目录：判据脚本不该因为“工具自己的家目录”而红。
    env = dict(os.environ)
    env.setdefault("ZIG_GLOBAL_CACHE_DIR", str(TOOLS / "zig-global-cache"))
    env.setdefault("ZIG_LOCAL_CACHE_DIR", str(TOOLS / "zig-local-cache"))
    # zig 的**临时文件**跟 %TMP%/%TEMP% 走：受限账户下那个目录可能不可写（实测 Permission denied）。
    # 判据脚本自己给一个可写临时目录，不靠调用者的 shell 环境。
    tmp_dir = OUT_DIR / "tmp"
    tmp_dir.mkdir(parents=True, exist_ok=True)
    env["TMP"] = str(tmp_dir)
    env["TEMP"] = str(tmp_dir)
    rc = subprocess.call(cmd, env=env)
    if rc != 0:
        print(f"[ktbl] 编译失败 rc={rc}", file=sys.stderr)
        return 1
    rc = subprocess.call([str(exe)], env=env)
    if rc != 0:
        print(f"[ktbl] 判据失败 rc={rc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
