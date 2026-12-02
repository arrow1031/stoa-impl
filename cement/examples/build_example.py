#!/usr/bin/env python3
"""水泥最小示例的构建（复用仓库 source_closure）。"""
import os, sys, subprocess, importlib.util
from pathlib import Path
HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "tools"))
sys.path.insert(0, str(REPO / "verify"))

def _load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec); sys.modules[name] = m
    spec.loader.exec_module(m); return m

pkg = _load("stfs_pkg", REPO / "verify" / "stfs_pkg.py")
bsu = _load("build_stfs_use", REPO / "tools" / "build_stfs_use.py")
bsu.TOOL_PKGS = ("05-API装配层", "D0-卷与分区管理", "20-兼容层与安全路径",
                 "30-存储抽象层", "40-元数据引擎", "50-日志体系与恢复",
                 "60-跨文件区", "70-文件块与分配", "80-翻译层与热缓存",
                 "90-程序文件夹优化")
srcs, inc = bsu.source_closure()
zig = pkg.find_zig(REPO)
build = HERE / "build"; build.mkdir(exist_ok=True)
os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(build / "zig-cache")
os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]
exe = build / ("hello" + (".exe" if os.name == "nt" else ""))
cmd = [zig, "cc", "-std=c11", "-w", "-I", str(REPO / "fs-api-design"), *inc,
       "-o", str(exe), str(HERE / "hello.c"), *srcs]
print(f"=== 构建 hello：{len(srcs)} 库源 + 40 行示例 ===")
rc = subprocess.run(cmd).returncode
if rc: raise SystemExit(rc)
print(f"OK  {exe}")
