#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
verify_freeze.py — 动作 20 冻结前机械核验
============================================================================
本文件只是**适配器**：六类核验的实现在共享库 `verify/stfs_pkg.py`
（与 `build.py` 共用同一份 `PackageSpec`，避免两处漂移）。

用法：
    python verify_freeze.py                    # 自动定位 meta 仓（工作区布局）
    python verify_freeze.py --meta-repo <path> # 指定 meta 仓根

CI 里通常只跑代码侧检查（meta 仓不在场时验收矩阵与父仓指针检查自动跳过）。
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

# 与 build.py 的规格保持同源：导入其 SPEC，杜绝两处各写一份
_build = Path(__file__).resolve().parent / "build.py"
_ns: dict = {"__name__": "_spec_only", "__file__": str(_build)}
exec(compile(_build.read_text(encoding="utf-8"), str(_build), "exec"), _ns)
SPEC: pkg.PackageSpec = _ns["SPEC"]

if __name__ == "__main__":
    sys.exit(pkg.freeze_cli(SPEC, Path(__file__).resolve().parent))
