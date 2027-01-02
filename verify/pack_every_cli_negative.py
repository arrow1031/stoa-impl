#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""pack_every_cli_negative.py — --pack-every 入参解析的 CLI 负例（P2）。

判据：
  · 纯十进制 0..4294967295 之外的值（-1 / +1 / 1.5 / 0x10 / 前导空白 / 非 ASCII 数字 / 4294967296 / 空串）
    必须在参数解析阶段 exit 2 并打印「--pack-every 只接受」，不得进入挂载（不会把 -1 回绕成 4294967295）。
  · 合法边界 0 / 4294967295 允许通过解析（无镜像时后续因缺介质失败，但不得报「只接受」格式错）。
用法：python verify/pack_every_cli_negative.py [--use path/to/stfs_use.exe]
"""
import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_USE = ROOT / "tools" / "build" / ("stfs_use" + (".exe" if sys.platform == "win32" else ""))


def run(use: Path, value: str):
    return subprocess.run([str(use), "--pack-every", value], capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=30)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--use", default=str(DEFAULT_USE))
    a = ap.parse_args()
    use = Path(a.use)
    if not use.is_file():
        print(f"FAIL 找不到 {use}（先构建 tools/build_stfs_use.py）", file=sys.stderr)
        return 2
    bad = ["-1", "+1", "1.5", "0x10", " 1", "1 ", "4294967296", "999999999999999999999",
           "abc", "", "4294967295x", "\uff11"]
    fails = 0
    for v in bad:
        r = run(use, v)
        out = (r.stdout or "") + (r.stderr or "")
        if r.returncode != 2 or "--pack-every 只接受" not in out:
            fails += 1
            print(f"FAIL 负例 {v!r}: rc={r.returncode} out={out.strip()[:200]!r}")
        else:
            print(f"PASS 负例 {v!r}: rc=2 参数阶段拒")
    for v in ["0", "4294967295"]:
        r = run(use, v)
        out = (r.stdout or "") + (r.stderr or "")
        if "--pack-every 只接受" in out:
            fails += 1
            print(f"FAIL 合法边界 {v!r} 被误拒：{out.strip()[:200]!r}")
        else:
            print(f"PASS 合法边界 {v!r}: 未被格式校验误拒（rc={r.returncode}）")
    print(f"==== pack_every_cli_negative：失败 {fails} 项 ====")
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
