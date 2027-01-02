#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 模板：新实现动作的构建/验收适配器
============================================================================
复制到新包目录（如 `30-存储抽象层/build.py`）后，只需改下面 `SPEC` 的字段。
六阶段构建与静态检查全部由共享库 `verify/stfs_pkg.py` 完成。

用法（复制后）：
    python 30-存储抽象层/build.py --clean
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

SPEC = pkg.PackageSpec(
    # 目录名必须与 meta 仓 `StFS开发包/` 下的包目录同名（编号一一对应）
    name="NN-包名",
    # 参与编译与两类扫描的实现源
    sources=["xxx.c"],
    # 头文件：参与 C11/C++17 双编译与断言扫描
    headers=["xxx.h"],
    # 测试源（含错误注入设备等测试辅助）
    tests=["test/test_main.c"],
    # 能进 UEFI 固件（供 B0 复用）的源；没有就留空
    uefi_sources=[],
    # 依赖的**其它实现包**目录（仓根相对），加入 -I 搜索路径；没有依赖就留空
    # includes=["20-兼容层与安全路径"],
    # 只参与**测试链接**的别包源（仓根相对）：本包调其符号，但不属于本包交付面
    # link_only=["20-兼容层与安全路径/safepath.c", "20-兼容层与安全路径/safepath_crc32c.c"],
    # 验收标准 ID（与 meta 仓开发包文档的表格一致）
    ac_prefix="AC-NN",
    ac_first=1,
    ac_last=0 + 1,          # TODO 改成实际条数
    # —— 以下仅当本包定义磁盘格式时填写（冻结前核验用） ——
    # format_header="stfs_xxx_layout.h",
    # format_constants={"STFS_XXX_MAGIC": "...", ...},
    # struct_sizes=[("stfs_xxx_t", 64, "某某结构")],
    # size_anchor=("stfs_xxx_t", "STFS_XXX_SIZE"),   # 尺寸锚定规范常量
    # 本包特有的陈旧引用关键词（全局黑名单见 stfs_pkg.DEFAULT_STALE）
    stale_tokens=(),
    # meta 仓内对应开发包文档（供冻结前核验比对 AC 矩阵）
    meta_doc="NN-包名/开发包.md",
)

if __name__ == "__main__":
    sys.exit(pkg.build_cli(SPEC, Path(__file__).resolve().parent))
