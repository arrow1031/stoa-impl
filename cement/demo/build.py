#!/usr/bin/env python3
"""水泥 demo 构建：复用仓库的 source_closure（不从 .lib 链接，从源码编）。"""
import os, sys, subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "tools"))

import importlib.util
def _load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    sys.modules[name] = m
    spec.loader.exec_module(m)
    return m

sys.path.insert(0, str(REPO / "verify"))
pkg = _load("stfs_pkg", REPO / "verify" / "stfs_pkg.py")
bsu = _load("build_stfs_use", REPO / "tools" / "build_stfs_use.py")

# demo 要真实调库入口（stfs_query_interface 在 05），故用全量实现包闭包
bsu.TOOL_PKGS = ("05-API装配层", "D0-卷与分区管理", "20-兼容层与安全路径",
                 "30-存储抽象层", "40-元数据引擎", "50-日志体系与恢复",
                 "60-跨文件区", "70-文件块与分配", "80-翻译层与热缓存",
                 "90-程序文件夹优化")
srcs, inc = bsu.source_closure()
zig = pkg.find_zig(REPO)
if not zig:
    raise SystemExit("找不到 zig")

build = HERE / "build"; build.mkdir(exist_ok=True)
os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(build / "zig-cache")
os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]

exe = build / ("cement_demo" + (".exe" if os.name == "nt" else ""))
cmd = [zig, "cc", "-std=c11", "-w",
       "-I", str(HERE.parent / "include"), *inc,
       "-o", str(exe),
       str(HERE / "stfs_cement_demo.c"),
       str(HERE.parent / "src" / "mtn_core.c"),
       *srcs]
print(f"=== 构建 {exe.name}：{len(srcs)} 库源 + demo + 水泥核心 ===")
rc = subprocess.run(cmd).returncode
if rc != 0:
    raise SystemExit(rc)
print(f"OK  {exe}")
