#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
verify_freeze.py — 动作 B0（EFI 只读驱动）的冻结前机械核验
============================================================================
与同目录 `build.py` 共用同一份 `SPEC`（导入即可），避免两处规格漂移。

用法：
    python B0-EFI只读驱动/verify_freeze.py

⚠️ **第 4 节（验收矩阵）本批预期为红**，原因不是本包没做，而是：
   共享核验读的是 **meta 仓** `StFS开发包/B0-EFI只读驱动/开发包.md` 里的 `[x]` 标记，
   而该文件目前**没有「实现状态」小节**（`50` 是 50 流自己加的）；
   meta 仓对本条线**只读**（开工任务单明令），故本包**不自行改 meta**、也**不伪造标记**。
   ⇒ 需**协调按 `COORDINATION.md` §5.6 代改**：在 meta 的 B0 开发包文档里增加
   「实现状态」小节并在 `AC-B0.1`~`AC-B0.7` 行标 `[x]`（证据函数名见本包 `FREEZE.md` §AC）。
   在该节落地前，本包的 AC 证据以 `FREEZE.md` §AC + 三条可跑的器具为准
   （`build.py` 的 142 项宿主单测、`test/static_checks.py` 的 11 项、`test/qemu_ovmf.py` 的固件验收）。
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
