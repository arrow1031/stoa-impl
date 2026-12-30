#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
selftest_format_provider.py — 格式化 provider 的**离线**自测入口（零介质、零 VM）
============================================================================
做的事只有两件：
  1. 构建 uStfs.dll（复用 windows-format/build_uStfs.py；源闭包与 d0_mkfs 同一权威）
  2. 跑 windows-format/test/test_exports.py（导出集合 + 入参校验 + 不碰介质）

稳定约定（供闸门消费）：
  rc 0 = 全绿 ｜ 1 = 红（构建失败/用例失败/缺工具链） ｜ 2 = 用法错误
  末行：SUMMARY format_provider verdict=PASS|FAIL checks=<n> failed=<m> build=<ok|fail>
  JSON：{"suite":"format_provider","verdict":...,"checks":n,"failed":m,"build":"ok|fail","rc":...}
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent
BUILD = REPO / "windows-format" / "build_uStfs.py"
TEST = REPO / "windows-format" / "test" / "test_exports.py"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--json-out", default="")
    ap.add_argument("--no-build", action="store_true")
    a = ap.parse_args()

    build_ok = "skip"
    if not a.no_build:
        print("== 构建 uStfs.dll ==")
        p = subprocess.run([sys.executable, str(BUILD)], capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        print(p.stdout.rstrip())
        if p.returncode != 0:
            print(p.stderr.rstrip())
            build_ok = "fail"
            print("SUMMARY format_provider verdict=FAIL checks=0 failed=1 build=fail")
            if a.json_out:
                pathlib.Path(a.json_out).write_text(json.dumps(
                    {"suite": "format_provider", "verdict": "FAIL", "checks": 0,
                     "failed": 1, "build": "fail", "rc": 1}), encoding="utf-8")
            return 1
        build_ok = "ok"

    print("== 单元测试（不碰介质）==")
    p = subprocess.run([sys.executable, str(TEST)], capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    print(p.stdout.rstrip())
    if p.returncode != 0:
        print(p.stderr.rstrip())
    m = re.search(r"RESULT: (PASS|FAIL) checks=(\d+) failed=(\d+)", p.stdout)
    checks = int(m.group(2)) if m else 0
    failed = int(m.group(3)) if m else 1
    verdict = "PASS" if (p.returncode == 0 and m and m.group(1) == "PASS" and failed == 0) else "FAIL"
    print("SUMMARY format_provider verdict=%s checks=%d failed=%d build=%s"
          % (verdict, checks, failed, build_ok))
    if a.json_out:
        pathlib.Path(a.json_out).write_text(json.dumps(
            {"suite": "format_provider", "verdict": verdict, "checks": checks,
             "failed": failed, "build": build_ok, "rc": 0 if verdict == "PASS" else 1},
            ensure_ascii=False, indent=1), encoding="utf-8")
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
