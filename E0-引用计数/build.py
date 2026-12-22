#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — E0（引用计数独立原型）构建 / 测试 / 变异自证
============================================================================
本目录是**不接主链的独立小库**：不依赖 40/70/05，不改盘上格式，不改公开 ABI。
构建只用 zig cc（仓库既有工具链；查找顺序：ZIG 环境变量 → PATH → 仓库/父目录
.tools/ziglang/）。

跑什么（任一步不符合预期就退非 0）：
  1. test_refcount      —— 引用计数表单测 + 确定性随机 oracle 对拍（必须全绿）
  2. test_clone_model   —— 判据 ①~④ 玩具对象图模型（必须全绿）
  3. 变异自证            —— 用 -DTOY_MUTANT_RELEASE_FREES 重编（把"递减"改成
                            "直接释放"），只跑 criterion3，**必须红**（退出码 != 0）；
                            变异版反而绿 = 判据没牙 ⇒ 构建失败。

用法：
    python build.py            # 全流程
    python build.py --clean    # 先清 build/ 再跑
"""
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

PKG = Path(__file__).resolve().parent


def find_zig() -> str | None:
    env = os.environ.get("ZIG")
    cands = []
    if env:
        cands.append(Path(env))
    on_path = shutil.which("zig")
    if on_path:
        cands.append(Path(on_path))
    for base in (PKG, PKG.parent, PKG.parent.parent):
        cands.append(base / ".tools" / "ziglang" / "zig.exe")
        cands.append(base / ".tools" / "ziglang" / "zig")
    for c in cands:
        if c.is_file():
            return str(c)
    return None


def run(cmd: list[str], cwd: Path) -> int:
    print("+ " + " ".join(cmd))
    p = subprocess.run(cmd, cwd=str(cwd))
    return p.returncode


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--clean", action="store_true")
    args = ap.parse_args()

    zig = find_zig()
    if zig is None:
        print("找不到 zig：设 ZIG 环境变量，或放到仓库/父目录 .tools/ziglang/")
        return 2

    # 默认 build/ 在包内；受限环境（进程无法在仓库子目录建文件）可用 E0_BUILD_DIR 指到别处。
    bdir = Path(os.environ.get("E0_BUILD_DIR", str(PKG / "build")))
    if args.clean and bdir.exists():
        shutil.rmtree(bdir)
    bdir.mkdir(parents=True, exist_ok=True)
    tmp = bdir / "zig-tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env["ZIG_GLOBAL_CACHE_DIR"] = str(tmp)
    env["ZIG_LOCAL_CACHE_DIR"] = str(tmp)
    # zig 需要可写的临时目录；把 TMP/TEMP 也指到构建目录（受限环境里默认 %TEMP% 可能不可写）
    env["TMP"] = str(tmp)
    env["TEMP"] = str(tmp)

    def cc(out_name: str, sources: list[str], extra: list[str]) -> int:
        out = bdir / out_name
        cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
               *extra, "-I", str(PKG), *sources, "-o", str(out)]
        p = subprocess.run(cmd, cwd=str(PKG), env=env)
        return p.returncode

    # 1) 表单测
    if cc("test_refcount.exe", ["refcount.c", "test/test_refcount.c"], []) != 0:
        print("[E0] FAIL: test_refcount build")
        return 1
    if run([str(bdir / "test_refcount.exe")], PKG) != 0:
        print("[E0] FAIL: test_refcount")
        return 1

    # 2) COW 克隆模型（正常版必须全绿）
    if cc("test_clone_model.exe", ["refcount.c", "test/test_clone_model.c"], []) != 0:
        print("[E0] FAIL: test_clone_model build")
        return 1
    if run([str(bdir / "test_clone_model.exe")], PKG) != 0:
        print("[E0] FAIL: test_clone_model")
        return 1

    # 3) 变异自证：直接释放突变体必须让 criterion3 红
    if cc("test_clone_mutant.exe", ["refcount.c", "test/test_clone_model.c"],
          ["-DTOY_MUTANT_RELEASE_FREES"]) != 0:
        print("[E0] FAIL: mutant build")
        return 1
    rc = run([str(bdir / "test_clone_mutant.exe"), "criterion3"], PKG)
    if rc == 0:
        print("[E0] FAIL: mutation NOT caught (criterion3 stayed green with direct-free mutant)")
        return 1
    print("[E0] MUTATION CAUGHT: criterion3 red under direct-free mutant (rc=%d)" % rc)
    print("[E0] OK: table unit tests + criterion1..4 + mutation self-proof")
    return 0


if __name__ == "__main__":
    sys.exit(main())
