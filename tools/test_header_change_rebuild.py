#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
test_header_change_rebuild.py — 回归用例：改头文件 ⇒ 直接跑用例 ⇒ 结论必须反映改动
====================================================================================
防的正是 T18 假绿事故：改 `D0-卷与分区管理/d0_selfdesc.h` 的 `D0_VBR_OEM_ID` 为
"BADBAD!!"，**不手动删 exe**，直接跑 `tools/test_mkfs_selfdesc.py`：

  1. 用例必须先自行重建（build_d0_mkfs.py 的内容指纹感知到头文件变化）；
  2. 重建后用例必须**变红**（断言 ② OEM ID 不符），rc != 0 且输出含 BADBAD；
  3. 恢复原值后再跑，必须**全绿**（rc == 0 且 FAIL=0）。

任一步不符 ⇒ 本用例 rc=1（构建陈旧/用例无牙回归）。原值用 try/finally 保证恢复。

用法：
    python tools/test_header_change_rebuild.py
退出码：0 = 有牙且自包含；1 = 回归（完整输出不吞）。
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

for _s in (sys.stdout, sys.stderr):
    try:
        _s.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[attr-defined]
    except Exception:
        pass

HERE = Path(__file__).resolve().parent
HEADER = HERE.parent / "D0-卷与分区管理" / "d0_selfdesc.h"
TEST = HERE / "test_mkfs_selfdesc.py"
GOOD = '"STFS    "'
BAD = '"BADBAD!!"'


def run_test():
    proc = subprocess.run([sys.executable, str(TEST)], capture_output=True,
                          encoding="utf-8", errors="replace")
    out = (proc.stdout or "") + (proc.stderr or "")
    sys.stdout.write(out)          # 纪律：完整输出不吞
    return proc.returncode, out


def set_oem(value):
    text = HEADER.read_text(encoding="utf-8")
    new, n = re.subn(r'(#define\s+D0_VBR_OEM_ID\s+)"[^"]*"', r"\1" + value, text)
    if n != 1:
        raise SystemExit("定位 D0_VBR_OEM_ID 失败（命中 %d 处）" % n)
    HEADER.write_text(new, encoding="utf-8")


BAK = HEADER.with_suffix(".h.hdrbak")


def _recover_if_dirty():
    """**开跑前先自愈**：上一次若被硬杀（超时/Ctrl-C/SIGKILL）留下备份，先恢复再干活。

    为什么必须有（维护者 2026-11-12）：try/finally 挡不住"进程被硬杀" —— 那种情况下
    `D0-卷与分区管理/d0_selfdesc.h` 会留成坏值，而**下一个看到的人会以为是别人改的**
    （"工具把仓库弄脏"的事故最难追）。⇒ 备份文件即"脏标记"，下次启动无条件先还原。
    """
    if BAK.exists():
        print("[self-heal] 发现上次未恢复的备份 ⇒ 先还原 %s" % HEADER.name)
        HEADER.write_text(BAK.read_text(encoding="utf-8"), encoding="utf-8")
        BAK.unlink()


def main():
    _recover_if_dirty()
    BAK.write_text(HEADER.read_text(encoding="utf-8"), encoding="utf-8")   # 备份即脏标记
    set_oem(BAD)
    try:
        rc_bad, out_bad = run_test()
    finally:
        set_oem(GOOD)              # 无论断言结果如何，先恢复，绝不把坏值留在树上
        try:
            BAK.unlink()
        except OSError:
            pass
    print("=" * 72)
    teeth = (rc_bad != 0 and "[FAIL]" in out_bad and "BADBAD" in out_bad
             and "构建" in out_bad)  # 须见自行重建的痕迹（指纹感知到头变更）
    print(("有牙 OK" if teeth else "** 无牙 FAIL **")
          + "：改 OEM ID 后 rc=%d（要求 !=0 且含 [FAIL] 与 BADBAD，且见自行重建输出）" % rc_bad)

    rc_good, out_good = run_test()
    green = rc_good == 0 and "FAIL=0" in out_good
    print(("恢复后全绿 OK" if green else "** 恢复后未全绿 FAIL **")
          + "：rc=%d" % rc_good)

    ok = teeth and green
    print("result:", "HDR_REBUILD_OK" if ok else "HDR_REBUILD_FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
