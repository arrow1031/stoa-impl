#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
verify_wbsite.py — 动作 30 写字节分桶对账自检（票 #3 判据的可执行形态）
============================================================================
票 #3 的判据是：**开关打开时 `[WBSITE]` 之和 == `io write_bytes`**（含一次故意触发
快速重试的用例）；**开关关掉时行为与改前一致**。这两句必须能被机器判死，故本脚本把
同一份自检源码编**两次**（默认构建 / `-DSTFS_DBG_WB_SITES`），各跑 N 次并核对读数
可复现：

    OFF 构建：io_write_bytes 只记一次基写（与改前逐字一致），分桶零自增。
    ON  构建：io_write_bytes 与分桶都按**设备实际收到的写**记，两者相等。

判据落在 `test/test_wbsite.c` 里（设备侧次数/扇区由测试设备自己数，不取 30 的自述）。

用法（在实现仓根目录）：
    python 30-存储抽象层/verify_wbsite.py
    python 30-存储抽象层/verify_wbsite.py --runs 5

退出码：0 = 两档都过且读数可复现；1 = 有红；2 = 工具链/子模块缺失（环境问题）。
"""

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

_PKG = Path(__file__).resolve().parent
_REPO = _PKG.parent
_SAFEPATH = "20-兼容层与安全路径"
_SOURCES = ["storage.c", "storage_crc.c", "storage_badsector.c", "storage_smart.c"]
_LINK_ONLY = [f"{_SAFEPATH}/safepath.c", f"{_SAFEPATH}/safepath_crc32c.c"]
_TESTS = ["test/test_wbsite.c", "test/test_device.c"]


def _env(build_dir: Path) -> Path:
    build_dir.mkdir(parents=True, exist_ok=True)
    tmp = build_dir / "zig-tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    for k in ("TMP", "TEMP", "TMPDIR"):
        pkg.os.environ[k] = str(tmp)
    pkg.os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(build_dir / "zig-cache")
    pkg.os.environ["ZIG_LOCAL_CACHE_DIR"] = str(build_dir / "zig-cache")
    return build_dir


def _build(zig: str, api: str, out: Path, define: str | None) -> tuple[int, str]:
    cflags = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror"]
    if define:
        cflags.append(f"-D{define}")
    inc = ["-I", str(_PKG), "-I", api, "-I", str(_REPO / _SAFEPATH),
           "-I", str(_REPO / "verify" / "fixtures")]
    cmd = [*cflags, *inc, "-o", str(out),
           *[str(_PKG / s) for s in _TESTS],
           *[str(_PKG / s) for s in _SOURCES],
           *[str(_REPO / s) for s in _LINK_ONLY]]
    return pkg._capture(cmd)


def _run_n(exe: Path, runs: int) -> tuple[bool, str, str]:
    """跑 runs 次，要求每次退出码 0 且输出逐字相同（读数可复现）。"""
    first: str | None = None
    for i in range(runs):
        rc, out = pkg._capture([str(exe)])
        if rc != 0:
            return False, out, f"第 {i + 1} 次运行退出码 {rc}"
        if first is None:
            first = out
        elif out != first:
            return False, out, f"第 {i + 1} 次读数与第 1 次不同（不可复现）"
    return True, first or "", ""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--runs", type=int, default=3, help="每种构建跑几次（默认 3，取一致性）")
    args = ap.parse_args()

    zig = pkg.find_zig(_REPO)
    api = pkg.find_api_dir(_PKG)
    if not zig:
        print("找不到 zig：设 ZIG 环境变量、或放进 PATH、或 <仓库根>/.tools/ziglang/")
        return 2
    if not api:
        print("找不到 stfs.h：设 STFS_API_DIR、或 git submodule update --init")
        return 2

    build_dir = _env(_PKG / "build" / "wbsite")
    suffix = ".exe" if pkg.os.name == "nt" else ""

    failed = 0
    for tag, define in (("OFF", None), ("ON", "STFS_DBG_WB_SITES")):
        exe = build_dir / f"wbsite_{tag.lower()}{suffix}"
        rc, log = _build(zig, api, exe, define)
        if rc != 0:
            print(f"[{tag}] 编译失败\n{log}")
            failed += 1
            continue
        ok, out, why = _run_n(exe, max(1, args.runs))
        print(f"===== [{tag}] {'定义' if define else '未定义'} STFS_DBG_WB_SITES "
              f"（{args.runs} 次一致={ok}）=====")
        print(out.rstrip())
        if not ok:
            print(f"[{tag}] 红：{why}")
            failed += 1

    if failed:
        print(f"\nRESULT: FAIL（{failed} 档未过）")
        return 1
    print("\nRESULT: OK（OFF 与改前一致 / ON 分桶之和 == io_write_bytes）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
