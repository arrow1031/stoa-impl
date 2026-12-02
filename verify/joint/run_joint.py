#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
run_joint.py — 环节1 首次合练（20 + 30 + 40）的构建与运行
============================================================================
归属：实现仓 `verify/joint/`（共享工程设施）。

做什么：
  1. 用 `verify/stfs_pkg.py` 的依赖解析（`collect_specs` + `resolve_dependencies`）
     取得**去重后的源集合**（每源恰好编译一次）与各包的 `includes`；
  2. 把 `verify/fixtures/stfs_fixture.c` 与 `verify/joint/joint_main.c` 一起编译链接；
  3. 运行合练测试并透传退出码。

为什么复用共享库而不是自己拼路径：`10-公共约定` §14 要求聚合构建按去重集合编译，
重复编译在接口层面就不该可能——共享库的 `DependencyGraph.dedup_sources` 是唯一权威。

用法：
    python verify/joint/run_joint.py            # 构建 + 运行
    python verify/joint/run_joint.py --keep     # 保留 build/ 产物（默认保留，--clean 先清）
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

# 本脚本被 `run_all.py` / `gate_all.py` 当**子进程**拉起 ⇒ 继承的是 GBK 管道/控制台。
# 与 `run_all.py` / `image_e2e.py` 逐字同形：`errors="replace"` 保证编码失败**不改退出码**
# （否则"打印机的问题"会被误读成"合练失败"）。
try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:  # pragma: no cover
    pass

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent                      # stoa-impl/
VERIFY = REPO / "verify"
sys.path.insert(0, str(VERIFY))
import stfs_pkg as pkg  # noqa: E402

# 合练参与包：环节1 的三个包 + 环节2 入口包（编号即动作号）
JOINT_PKGS = ("20-兼容层与安全路径", "30-存储抽象层", "40-元数据引擎", "50-日志体系与恢复")


def main() -> int:
    ap = argparse.ArgumentParser(description="环节1 合练（20+30+40）")
    ap.add_argument("--clean", action="store_true", help="先清 build/ 再构建")
    a = ap.parse_args()

    specs, skipped = pkg.collect_specs(REPO)
    by_name = dict(specs)
    missing = [p for p in JOINT_PKGS if p not in by_name]
    if missing:
        print("缺实现包：" + ", ".join(missing))
        return 2
    for name, why in skipped:
        print(f"  （跳过 {name}：{why}）")

    joint_specs = [(n, by_name[n]) for n in JOINT_PKGS]
    graph = pkg.resolve_dependencies(specs)       # 全仓解析（权属校验用全量）
    if not graph.ok:
        print("依赖权属校验未通过：")
        for v in graph.violations:
            print("  - " + v)
        return 2

    # 只编译合练涉及的源：三个包的自有源 + 它们声明的 link_only（去重）
    wanted: set[str] = set()
    for name, spec in joint_specs:
        for s in spec.sources:
            wanted.add(f"{name}/{s}")
        for s in spec.link_only:
            wanted.add(s)
    refs = [s for s in graph.dedup_sources if s in wanted]
    unknown = wanted - set(graph.dedup_sources)
    if unknown:
        print("以下源不在依赖图中（包未声明）：" + ", ".join(sorted(unknown)))
        return 2

    zig = pkg.find_zig(REPO)
    if not zig:
        print("找不到 zig：设 ZIG / 放进 PATH / 放到 <仓库根>/.tools/ziglang/")
        return 2
    api = pkg.find_api_dir(REPO / JOINT_PKGS[0])
    if not api:
        print("找不到 stfs.h（fs-api-design 子模块）：git submodule update --init")
        return 2

    build = HERE / "build"
    if a.clean and build.exists():
        shutil.rmtree(build)
    build.mkdir(parents=True, exist_ok=True)
    tmp = build / "zig-tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    for k in ("TMP", "TEMP", "TMPDIR"):
        os.environ[k] = str(tmp)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(build / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]

    # include 路径：每个参与包自己的目录 + 它们声明的依赖包目录 + fixtures + API 仓
    inc: list[str] = ["-I", str(VERIFY / "fixtures"), "-I", api]
    for name, spec in joint_specs:
        inc += ["-I", str(REPO / name)]
        for dep in spec.includes:
            inc += ["-I", str(REPO / dep)]

    exe = build / ("joint_test" + (".exe" if os.name == "nt" else ""))
    # 源集合按**解析后的绝对路径**去重：夹具既由本基座显式给出，也可能被某个包声明在
    # `link_only`（共享设施源，见 §14.1）——同一路径出现两次就会重复编译。
    # 这正是 `check_deps.py` D 段在聚合层面防的那件事，这里在合练层面同样防住。
    srcs_set = {str((VERIFY / "fixtures" / "stfs_fixture.c").resolve()),
                str((HERE / "joint_main.c").resolve())}
    srcs_set |= {str((REPO / s).resolve()) for s in refs}
    srcs = sorted(srcs_set)
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", *inc,
           "-o", str(exe), *srcs]

    print(f"\n=== 合练构建：{len(refs)} 个源（去重后）+ 夹具 + 合练测试 ===")
    for s in sorted(refs):
        print("    " + s)
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0:
        print("构建失败：\n" + (proc.stdout or "").strip())
        return 2

    print("\n=== 运行合练测试 ===")
    rc = subprocess.run([str(exe)]).returncode
    if rc != 0:
        print(f"\n合练未通过（退出码 {rc}）")
        return 1

    # 对侧平台交叉编译核验（与各包阶段 4 同一条纪律）：
    # 只在本机构建的测试**永远看不到**另一平台的 #if 分支——夹具的 POSIX 分支
    # 就是这样在 CI（Linux）上暴露过 `nanosleep` 未声明。这里只编译不运行。
    other = "x86_64-linux-gnu" if os.name == "nt" else "x86_64-windows-gnu"
    other_exe = build / ("joint_test_cross" + (".exe" if os.name != "nt" else ""))
    proc = subprocess.run([zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                           "-target", other, *inc, "-o", str(other_exe), *srcs],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0:
        print(f"\n对侧平台（{other}）交叉编译失败——本机看不到的分支里有编译错误：\n"
              + (proc.stdout or "").strip())
        return 2
    print(f"对侧平台（{other}）交叉编译通过")

    print("\n合练通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
