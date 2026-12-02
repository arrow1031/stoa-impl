#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
verify_freeze.py — 开发包 `80-翻译层与热缓存` 的冻结前机械核验
============================================================================
与同目录 `build.py` **共用同一份 `SPEC`**（导入即可），避免两处规格漂移。

为什么本文件由**协调**补（而不是建包流自带）：建包流当时刻意不加它，理由是"加了会因
`freeze_check` 阶段 4（AC 矩阵比对 meta 开发包文档）而红，而红的原因在 meta 侧
（`80-翻译层与热缓存/开发包.md` 的验收表原为三列、无 `[x]`）"。协调已按纪律回写 meta 的
**实现状态 AC 状态表**（`AC-80.4` / `.5` / `.6`），故本文件现在**可以且应当**在场：
它把"父仓 gitlink == 本仓 HEAD"、"本仓 fs-api-design 指针"、"AC 矩阵逐条 `[x]`"、
"无陈旧引用"这几条机械判据真正接进总门禁。

用法：
    python 80-翻译层与热缓存/verify_freeze.py
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

_build = Path(__file__).resolve().parent / "build.py"
_ns: dict = {"__name__": "_spec_only", "__file__": str(_build)}
exec(compile(_build.read_text(encoding="utf-8"), _build, "exec"), _ns)
SPEC: pkg.PackageSpec = _ns["SPEC"]

if __name__ == "__main__":
    sys.exit(pkg.freeze_cli(SPEC, Path(__file__).resolve().parent))
