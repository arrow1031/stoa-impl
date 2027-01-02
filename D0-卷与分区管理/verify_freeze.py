#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
verify_freeze.py — 动作 D0（卷与分区管理）冻结前机械核验
============================================================================
与同目录 build.py 共用同一份 SPEC（导入即可），避免两处规格漂移。

为什么 D0 现在才补（RETRO-PROJECT §7 / L5）：
  run_all.py 此前压根不调 verify_freeze.py —— 推荐入口上"冻结前机械核验"形同不存在。
  一旦把它接进 run_all，**没有这个适配器的包会当场变红**（D0 就是唯一缺的那个）。
  缺的补上，而不是给闸门开豁免。

用法（在实现仓根目录）：
    python D0-卷与分区管理/verify_freeze.py
    python D0-卷与分区管理/verify_freeze.py --meta-repo F:\\Workspace
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

_build = Path(__file__).resolve().parent / "build.py"
_ns: dict = {"__name__": "_spec_only", "__file__": str(_build)}
exec(compile(_build.read_text(encoding="utf-8"), str(_build), "exec"), _ns)
SPEC: pkg.PackageSpec = _ns["SPEC"]

if __name__ == "__main__":
    sys.exit(pkg.freeze_cli(SPEC, Path(__file__).resolve().parent))
