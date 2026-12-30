"""tools/_builddir.py — 构建输出目录的重置（符号链接安全，唯一实现）。

背景（2026-10-26 实测）：本仓把 `tools/build` 指向仓外大容量目录（`/m/stfs-build`，
8.2 GB 级），在 Windows 侧表现为**NTFS junction**（`LinkType=Junction`，指向 `M:/stfs-build`）。
`os.path.islink()` 对 junction 返回 False，而 `shutil.rmtree()` 遍历时撞上重解析点会抛
"Cannot call rmtree on a symbolic link"，于是六个 `build*.py` 的
`--clean` 会直接崩掉 —— 进而让 `image_e2e.py` / `pack_e2e.py` / 门禁里的工具构建步
全部红在"清理目录"这种无关的地方。

为什么抽成一个文件而不是各脚本各写一遍：这是同一件事（"把产物清干净、但保住落点约定"），
六个脚本各写一遍就会漂移，正是本仓反复吃亏的"同一逻辑两处实现"。

语义（三条，缺一不可）：
  · 目标是**符号链接** ⇒ **保留链接**，只清空它指向的真实目录内容（落点约定不变）；
  · 目标是普通目录 ⇒ 直接删掉（调用方随后 mkdir）；
  · 目标不存在 ⇒ 什么都不做（不制造目录）。
"""
from __future__ import annotations

import os
import shutil
from pathlib import Path


def _is_redirect(build: Path) -> bool:
    """目标本身是不是"重定向"（符号链接 / NTFS junction）。

    为什么必须单独判 junction：本仓的 `tools/build` 在 Windows 上是 Junction
    （`Get-Item .LinkType` = `Junction`），而 `os.path.islink()` 对它返回 **False**，
    `shutil.rmtree()` 却会在遍历时抛错 —— 只判 islink 等于没修（2026-10-26 实测）。
    """
    if os.path.islink(build):
        return True
    is_junction = getattr(os.path, "isjunction", None)
    if is_junction is not None:
        return bool(is_junction(build))
    st = os.lstat(build)
    return bool(getattr(st, "st_file_attributes", 0) & 0x400)   # FILE_ATTRIBUTE_REPARSE_POINT


def reset(build: Path) -> None:
    """清空构建输出目录（符号链接 / junction 安全）。见模块 docstring 的三条语义。"""
    if _is_redirect(build):
        real = Path(os.path.realpath(build))
        if not real.is_dir():
            raise SystemExit("tools/build: 重定向目标不是目录：" + str(real))
        for child in real.iterdir():
            if child.is_dir() and not child.is_symlink():
                shutil.rmtree(child)
            else:
                child.unlink()
        return
    if build.is_dir():
        shutil.rmtree(build)
