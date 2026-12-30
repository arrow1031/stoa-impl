#!/usr/bin/env python3
"""构建 40-元数据引擎/bench/io_trace.c —— 逐条设备 I/O 轨迹取证台。

为什么需要单独一个构建脚本：
  bench/io_trace.c 不参与 40-元数据引擎/build.py 的交付源，也没有自己的构建入口；
  而判据③d 需要"按来源归因的读量"，stfs_use 只给总数（且跑在文件介质上，受页缓存干扰）。
  本脚本复用 tools/build_stfs_use.py 的同一条链接闭包，只把主文件换成 io_trace.c
  ⇒ 观测结果与正式工具同源。
"""
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(HERE))

import build_stfs_use as B
import stfs_pkg as pkg


def main() -> int:
    srcs, inc = B.source_closure()
    zig = pkg.find_zig(REPO)
    if not zig:
        raise SystemExit("找不到 zig：设 ZIG / 放进 PATH / 放到 <仓库根>/.tools/ziglang/")
    build = HERE / "build"
    build.mkdir(parents=True, exist_ok=True)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = os.environ.get("STFS_ZIG_GLOBAL_CACHE", str(build / "zig-cache"))
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ.get("STFS_ZIG_LOCAL_CACHE", os.environ["ZIG_GLOBAL_CACHE_DIR"])
    # 2026-12-16: 同 build_stfs_use.py——产物落点可用 STFS_BUILD_OUT 指定
    _out = os.environ.get("STFS_BUILD_OUT")
    exe = Path(_out) if _out else build / ("stfs_io_trace" + (".exe" if os.name == "nt" else ""))
    main_src = str(REPO / "40-元数据引擎" / "bench" / "io_trace.c")
    # 为什么不改 bench 源码：它是只读观测工具，且 -Werror 下的 unused-parameter 属于
    # "本文件在别的构建配置里编译过"的历史残留；用编译选项关掉比改源码更不容易引入语义变化。
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
           "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-unused-variable",
           "-I", str(REPO / "40-元数据引擎"), *inc,
           # ★2026-12-10（Lead）：站点级写记账在 storage.c 里由 #ifdef 守卫；
           # bench 需要它来回答“同一个 LBA 被哪个站点写了几次”。默认关，显式打开。
           *( ["-DSTFS_DBG_WB_SITES"] if os.environ.get("STFS_WB_SITES") == "1" else [] ),
           "-o", str(exe), main_src, *srcs]
    print("=== 构建 " + exe.name + "：io_trace.c + " + str(len(srcs)) + " 个库源 ===")
    rc = subprocess.run(cmd).returncode
    if rc == 0:
        print("OK  " + str(exe))
    return rc


if __name__ == "__main__":
    sys.exit(main())