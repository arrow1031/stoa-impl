#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
stfs_pkg.py — 实现包共享构建/验收库（实现仓的基础设施）
============================================================================
本库把"一个实现包该怎么被构建与验收"固化下来，供**所有**实现包复用。
第一个使用者是动作 20（`20-兼容层与安全路径`），它同时是模板来源
（见 `verify/template/`）：新动作只需写一个几十行的适配器声明 `PackageSpec`，
六阶段构建与冻结前核验全部由本库完成。

六阶段（任一失败即非零退出）：
  1 主机编译（C11 -Wall -Wextra -Werror，零告警）
  2 链接验收测试
  3 运行 AC-* 验收测试
  4 UEFI freestanding 编译 + 对侧平台交叉链接测试二进制
  4b 多系统库产物（**只在 SPEC.lib_targets 非空时跑**，见下）
  5 无动态分配（目标文件符号扫描）+ 无断言（实现源码扫描）
  6 头文件 C11 与 C++17 双编译

多系统库产物（B6 · 人类架构：**一块对一库、多系统同库**）
================================================================
一个功能块 = 一份源 = 每个系统一份等价库产物。约定（改名前先读这里）：
  · 落点与命名：`<包目录>/build/lib/<包号>-<os>-<arch>.<ext>`
      包号 = 包目录名前缀小写（`60-跨文件区` → `60`；`A0-Windows集成层` → `a0`）
      os-arch：`windows-x86_64` / `linux-x86_64` / `uefi-x86_64`
      ext：Windows 目标 `.lib`；Linux/UEFI 目标 `.a`
      （扩展名是**惯例**，内容由目标决定：windows 与 uefi 都是 **COFF**，linux 是 **ELF**）
    例：`60-跨文件区/build/lib/60-windows-x86_64.lib`、`60-linux-x86_64.a`、`60-uefi-x86_64.a`
  · 目标是**纯归档（zig ar rcs）**，不做链接、不引入 libc/宿主头：库就是"同一份源码
    在多个系统上的等价物"，谁链接它（驱动/固件/用户态）由各自薄层决定。
  · **默认关**：只有 SPEC 写了 `lib_targets=` 的包才出库，其他包的构建与产物一字不变。
  · 归档成员格式**有牙**：windows-x86_64 与 uefi-x86_64 必须是 COFF(`0x8664`)、
    linux-x86_64 必须是 ELF；不符即红（防止"换了个 -target 其实没换"这类假绿）。
    `uefi` 是 COFF 属**实测**结论（UEFI 二进制格式即 PE/COFF）。
  · UEFI 目标只收 `SPEC.uefi_sources`（freestanding 子集）；其余目标收 `SPEC.sources`
    并剔除 `*_uefi.c`（平台专用源，不属于非 UEFI 系统的库）。

冻结前核验（freeze_check）：
  1 磁盘格式常量：格式头 #define 值与包 README 所述一致
  2 结构尺寸：sizeof 编译期断言与 README 表述一致
  3 尺寸锚定规范常量（而非字面量）
  4 验收矩阵：meta 仓开发包文档中 AC-* 全部 [x]，且证据点名的测试函数真实存在
  5 陈旧引用：已删除/改名的东西不得残留
  6 指针一致性：父子仓 gitlink 与工作区子模块 HEAD 一致

依赖定位（不假设绝对路径）：
  zig : 环境变量 ZIG → PATH → <仓库根>/.tools/ziglang/zig[.exe]
  API : 环境变量 STFS_API_DIR → ../fs-api-design → ../../fs-api-design → ./fs-api-design

跨包依赖解析（resolve_dependencies → DependencyGraph，见 check_deps.py）：
  每个源只有一个所有者包；越界的自有源、非法的 link_only 一律记违规；
  聚合构建按 `dedup_sources` 编译（每源一次）——重复编译在接口层面就不可能发生。
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:  # pragma: no cover
    pass

# 全局陈旧引用黑名单（已被删除或改名的东西，任何实现包都不该再提）
DEFAULT_STALE = ("build.ps1", "setup-ci-deploy-key", "STFS_API_TOKEN")

SYS_INCLUDE_RE = re.compile(r"^\s*#\s*include\s*<\s*([^>]+?)\s*>")

# freestanding 环境**允许**的头（C 标准把它们列为 freestanding 可用，zig 为 x86_64-uefi 自带）
FREESTANDING_OK = frozenset({
    "stddef.h", "stdint.h", "stdbool.h", "stdarg.h", "limits.h",
    "float.h", "iso646.h", "stdalign.h", "stdnoreturn.h",
})


def strip_c_comments(text: str) -> str:
    """剥离 C/C++ 注释（/* */ 与 //），**保持行号**：注释内容换成空格、换行原样保留。

    用于"字面扫描"类闸门（如实现源码不得出现 assert）。扫描器把注释当代码是今天
    第三次咬人的假红来源——闸门的意图是管**代码**，不是管注释里怎么描述它。
    """
    out = []
    i = 0
    n = len(text)
    in_block = False
    in_line = False
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if in_block:
            if ch == "*" and nxt == "/":
                in_block = False
                out.append("  ")
                i += 2
                continue
            out.append("\n" if ch == "\n" else " ")
            i += 1
            continue
        if in_line:
            if ch == "\n":
                in_line = False
                out.append("\n")
            else:
                out.append(" ")
            i += 1
            continue
        if ch == "/" and nxt == "*":
            in_block = True
            out.append("  ")
            i += 2
            continue
        if ch == "/" and nxt == "/":
            in_line = True
            out.append("  ")
            i += 2
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def find_system_includes(text: str) -> list[str]:
    """返回源码里所有**会被真正编译到的宿主头**包含行（带行号）。

    用途：UEFI freestanding 源不得依赖**宿主/宿主 libc 头**——本地 Windows 上 zig 可能借到
    宿主头而"看起来编译通过"，**Linux runner 上必报 `'xxx.h file not found'`**
    （CI #54 就是 `#include <string.h>` 这条红）。

    两条**避免误伤**的规则（都是实测踩出来的）：
      1. `<stddef.h>`/`<stdint.h>` 等 **freestanding 合法头**不算（20 一直在用，CI 也过）；
      2. **只在预处理嵌套深度 0 上判**——`#include <intrin.h>` 这种写在 `#if defined(_MSC_VER)`
         里的包含，UEFI 目标根本不会编译到那支（20 的 `safepath_crc32c.c` 就是这样）。
    已知取舍：`#if 1` 里包的宿主头会被漏报；由**真实编译**兜底（本地 + CI 各编一次）。
    """
    out: list[str] = []
    depth = 0
    for i, ln in enumerate(text.splitlines(), 1):
        s = ln.strip()
        if re.match(r"#\s*(if|ifdef|ifndef)\b", s):
            depth += 1
            continue
        if re.match(r"#\s*endif\b", s):
            depth = max(0, depth - 1)
            continue
        m = SYS_INCLUDE_RE.match(ln)
        if m and depth == 0 and m.group(1) not in FREESTANDING_OK:
            out.append(f"{i}: {s}")
    return out


# ------------------------------------------------------------------ 规格声明


@dataclass
class PackageSpec:
    """一个实现包的构建/验收规格。动作 20 的取值即事实上的模板。"""

    name: str                             # 包目录名，如 "20-兼容层与安全路径"
    sources: list[str]                    # 实现源（参与编译与两类扫描）
                                          # ⚠ 只写**本包目录内的裸文件名**：一个源只有一个
                                          #   所有者包，别包的源放 link_only（见 resolve_dependencies）
    headers: list[str]                    # 头文件（参与双编译与断言扫描）
    tests: list[str]                      # 测试源
    # 2026-12-16: **包内共享头**（不是对外契约）——仍参与双编译/扫描，但 header_coexist 不把它当公开面。
    internal_headers: list[str] = field(default_factory=list)
    uefi_sources: list[str] = field(default_factory=list)   # 需 freestanding 编译的源
    # 依赖的**其它实现包**目录（仓根相对，如 ["20-兼容层与安全路径"]）：加入 -I 搜索路径。
    # 依赖方向固定为低编号 → 高编号（见 meta 仓开发包的依赖表），反向引用视为设计错误。
    includes: list[str] = field(default_factory=list)
    # 只参与**测试链接**、不属于本包的源（仓根相对，如 ["20-兼容层与安全路径/safepath.c"]）：
    # 本包调用其符号（如 CRC32C、安全路径入口表），但既不归本包所有，也不进本包的
    # 编译/扫描清单——避免把别包的实现算成本包的交付面。
    link_only: list[str] = field(default_factory=list)
    ac_prefix: str = "AC-20"              # 验收 ID 前缀
    ac_first: int = 1
    ac_last: int = 13
    # —— 冻结前核验用（缺省即跳过对应检查） ——
    format_header: str | None = None      # 磁盘格式头文件名
    format_constants: dict[str, str] = field(default_factory=dict)
    struct_sizes: list[tuple[str, int, str]] = field(default_factory=list)
    size_anchor: tuple[str, str] | None = None   # (结构名, 规范常量名)
    stale_tokens: tuple[str, ...] = ()
    meta_doc: str | None = None           # meta 仓内的开发包文档相对路径
    extra_notes: list[str] = field(default_factory=list)
    # 阶段 3 是否要求"测试输出里逐条出现 AC-<前缀>.<n> 标记"（见 stage 3 的说明）。
    # **默认关**：有些包的若干 AC 由**机械判据**验收（符号扫描/双编译/固件脚本），
    # 本来就没有测试标记（如 20.10~20.12、B0 的多数 AC）。只有"测试二进制就是 AC 证据源"
    # 且标记齐全的包才开（当前：50、70）。
    ac_markers_required: bool = False
    # ★L5：验收矩阵「逐条 [x]」的**显式豁免理由**（默认空 ⇒ 不豁免，缺标记照旧红）。
    #   只有"本包当下确实无法达标"且能写清原因时才填；写不清就别填——默认关等于没有。
    freeze_ac_exempt_reason: str = ""
    # 多系统库产物目标（B6）：空 = 不出库（**默认关**，保证老包行为一字不变）。
    # 取值见 LIB_TARGETS：`windows-x86_64` / `linux-x86_64` / `uefi-x86_64`。
    # 落点与命名约定见本文件头"多系统库产物"一节。
    lib_targets: list[str] = field(default_factory=list)


# ------------------------------------------------------------------ 基础工具


def _run(cmd: list[str], cwd: Path | None = None, quiet: bool = False):
    return subprocess.run(cmd, cwd=cwd, check=False,
                          stdout=subprocess.DEVNULL if quiet else None,
                          stderr=subprocess.DEVNULL if quiet else None)


def _capture(cmd: list[str]) -> tuple[int, str]:
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, encoding="utf-8", errors="replace")
    return p.returncode, (p.stdout or "").strip()


def find_zig(root: Path) -> str | None:
    env = os.environ.get("ZIG")
    if env and Path(env).exists():
        return env
    on_path = shutil.which("zig")
    if on_path:
        return on_path
    # 仓根下的 .tools（自足布局）；以及上一级（本仓作为子模块挂在工作区时的便利布局）
    for cand in (root / ".tools/ziglang/zig.exe", root / ".tools/ziglang/zig",
                 root / "../.tools/ziglang/zig.exe", root / "../.tools/ziglang/zig"):
        if cand.exists():
            return str(cand.resolve())
    return None


def find_qemu(root: Path) -> str | None:
    """QEMU 的可执行文件（L2 虚拟机冒烟用）。

    定位：环境变量 `QEMU` → PATH → `<仓根>/.tools/qemu/` → `../.tools/qemu/`。
    **本机实测部署位置**（不落 C 盘）：`F:\\Workspace\\.tools\\qemu\\qemu-system-x86_64.exe`。
    """
    env = os.environ.get("QEMU")
    if env and Path(env).exists():
        return env
    on_path = shutil.which("qemu-system-x86_64")
    if on_path:
        return on_path
    for cand in (root / ".tools/qemu/qemu-system-x86_64.exe",
                 root / ".tools/qemu/qemu-system-x86_64",
                 root / "../.tools/qemu/qemu-system-x86_64.exe",
                 root / "../.tools/qemu/qemu-system-x86_64"):
        if cand.exists():
            return str(cand.resolve())
    return None


def find_ovmf(root: Path) -> tuple[str, str] | None:
    """OVMF 固件的 (code, vars) 两个文件（L2 冒烟用）。

    定位：环境变量 `OVMF_CODE`/`OVMF_VARS` → `<仓根>/.tools/ovmf/` → `../.tools/ovmf/`。
    注意 **vars 必须是可写副本**（固件一次启动会写入若干字节）。
    """
    c_env, v_env = os.environ.get("OVMF_CODE"), os.environ.get("OVMF_VARS")
    if c_env and v_env and Path(c_env).exists() and Path(v_env).exists():
        return c_env, v_env
    names_code = ("edk2-x86_64-code.fd", "OVMF_CODE.fd", "OVMF_CODE_4M.fd")
    names_vars = ("edk2-i386-vars.fd", "OVMF_VARS.fd", "OVMF_VARS_4M.fd")
    for base in (root / ".tools/ovmf", root / "../.tools/ovmf"):
        if not base.is_dir():
            continue
        code = next((base / n for n in names_code if (base / n).exists()), None)
        vars_ = next((base / n for n in names_vars if (base / n).exists()), None)
        if code is not None and vars_ is not None:
            return str(code.resolve()), str(vars_.resolve())
    return None


def find_api_dir(pkg_root: Path) -> str | None:
    env = os.environ.get("STFS_API_DIR")
    if env and (Path(env) / "stfs.h").exists():
        return env
    for cand in (pkg_root / "../fs-api-design", pkg_root / "../../fs-api-design",
                 pkg_root / "fs-api-design"):
        if (cand / "stfs.h").exists():
            return str(cand.resolve())
    return None


# ------------------------------------------------------ 跨包依赖解析（权责唯一）
#
# 各包靠 `sources`（自有）与 `link_only`（依赖的别包源）声明权责。包级测试各自成
# 二进制，**看不出**两个包重复编译同一个源——一旦聚合链接（合练、集成二进制、
# 静态库打包）就是 `multiple definition`。本段把这层关系解析成唯一权威结果：
#   · 每个源只有一个所有者包；
#   · 聚合构建按 `dedup_sources` 编译（每源一次），不要直接拼接各包清单；
#   · 越界（自有源写别处文件）、非法引用（指向自己/不存在的包/拼错名）一律记入 violations。
# 机器强制入口：`verify/check_deps.py`（`run_all.py` 的前置阶段；含合并链接冒烟）。

PKG_DIR_RE = re.compile(r"^(?:\d{2}|[A-D]0)-")

#: 共享工程设施的顶层目录名。`link_only` 允许引用它下面的**源**（不属于任何实现包，
#: 故没有"所有者"可查）；语义仍是"依赖但不属本包交付面"。存在性由 `check_deps.py` 校验。
SHARED_FACILITY_DIR = "verify"

#: 挂在实现包命名空间下、但**尚未取得实现包资格**的独立原型登记表（唯一登记点）。
#:
#: 为什么需要它：`C0-压缩引擎` 占的是正式包号（不能像 `E0-引用计数` 那样靠正则匹配不上躲开），
#: 但它自述「独立小库，尚未接进 40」（FREEZE.md）：没有 SPEC、没有 verify_freeze.py，
#: build.py 是自己的 CLI（build|test|readout|readout-index），也不认 `--opt`。
#: 硬塞进实现包体系 = 伪造合规；在各枚举点逐个特判 = 规则分叉（它同时红三条正是这么来的）。
#: 所以规则改成：**实现包 = 命名匹配 PKG_DIR_RE 且未登记在本表**，所有枚举点走 `iter_pkg_dirs()`。
#: 排除只认本表——不是"没有 SPEC 就跳过"（那才会把「缺 SPEC」这条红改绿）。
#: 牙在 `independent_claim_violations()`（`check_deps.py` 每次运行都强制）：登记项一旦长出
#: SPEC 或 verify_freeze.py 就不许再躲（半准入 = 红），登记过期/无效同样红；未登记的目录一律
#: 仍按实现包要求 SPEC 与冻结核验。准入落地后从本表删掉该行。
INDEPENDENT_PROTOTYPE_DIRS: dict[str, str] = {
    "C0-压缩引擎": "独立小库（FREEZE.md：尚未接进 40）；取得 SPEC+verify_freeze.py 准入后删掉本行",
}


def is_pkg_dir(p: Path) -> bool:
    """实现包目录的唯一判定：命名匹配 `^(?:\\d{2}|[A-D]0)-`，且未登记为独立原型。"""
    return p.is_dir() and bool(PKG_DIR_RE.match(p.name)) and p.name not in INDEPENDENT_PROTOTYPE_DIRS


def iter_pkg_dirs(root: Path) -> list[Path]:
    """实现包目录（唯一枚举点）：`<两位数字|字母0>-<名称>` 且不在独立原型登记表里。
    加一个包不需要改任何代码；尚未准入的独立原型必须登记，不能靠缺 SPEC 蒙混（见上表）。"""
    return sorted(p for p in root.iterdir() if is_pkg_dir(p))


def _defines_spec(build_py: Path) -> bool:
    """build.py 模块顶层是否定义 SPEC（静态 AST，不 exec——不为查它去跑别包代码）。"""
    import ast
    try:
        tree = ast.parse(build_py.read_text(encoding="utf-8", errors="replace"))
    except (OSError, SyntaxError):
        return False
    for node in tree.body:
        if isinstance(node, ast.Assign):
            if any(isinstance(t, ast.Name) and t.id == "SPEC" for t in node.targets):
                return True
        elif isinstance(node, ast.AnnAssign):
            if isinstance(node.target, ast.Name) and node.target.id == "SPEC" and node.value is not None:
                return True
    return False


def independent_claim_violations(root: Path) -> list[str]:
    """独立原型登记的牙：登记只能罩住「没有任何实现包资格证据」的目录。

    · 目录不存在 / 名字本就不匹配实现包命名正则 ⇒ 登记已过期或无效（删行）；
    · 目录里出现 verify_freeze.py，或 build.py 顶层定义了 SPEC ⇒ 它已经在是/要做实现包：
      不许停在「一半合规」里靠登记躲门禁——删掉登记，让门禁按缺 SPEC / 缺冻结核验或整包验收去判。
    """
    out: list[str] = []
    for name in INDEPENDENT_PROTOTYPE_DIRS:
        d = root / name
        if not d.is_dir():
            out.append(f"独立原型登记过期：{name} 目录不存在 ⇒ 删掉 verify/stfs_pkg.py 里这条登记")
            continue
        if not PKG_DIR_RE.match(name):
            out.append(f"独立原型登记无效：{name} 本就不匹配实现包命名正则 ⇒ 删掉这条登记")
        if (d / "verify_freeze.py").exists():
            out.append(f"{name} 已有 verify_freeze.py ⇒ 已具备实现包资格，删掉排除登记让门禁接管")
        b = d / "build.py"
        if b.exists() and _defines_spec(b):
            out.append(f"{name}/build.py 已定义 SPEC ⇒ 已具备实现包资格，删掉排除登记让门禁接管")
    return out


def load_spec(pkg_dir: Path) -> tuple[PackageSpec | None, str | None]:
    """导入 `<包目录>/build.py` 取其 `SPEC`（各 build.py 的 CLI 在 __main__ 守卫内）。"""
    import importlib.util

    build_py = pkg_dir / "build.py"
    if not build_py.exists():
        return None, "无 build.py"
    ispec = importlib.util.spec_from_file_location(f"stfs_spec_{pkg_dir.name[:2]}", build_py)
    mod = importlib.util.module_from_spec(ispec)
    try:
        ispec.loader.exec_module(mod)
    except Exception as e:  # noqa: BLE001
        return None, f"导入失败: {type(e).__name__}: {e}"
    spec = getattr(mod, "SPEC", None)
    if spec is None:
        return None, "模块内无 SPEC"
    return spec, None


def collect_specs(root: Path) -> tuple[list[tuple[str, PackageSpec]], list[tuple[str, str]]]:
    """返回 ([(包目录名, SPEC)], [(包目录名, 跳过原因)])。"""
    specs, skipped = [], []
    for d in iter_pkg_dirs(root):
        spec, err = load_spec(d)
        if spec is None:
            skipped.append((d.name, err or "未知原因"))
        else:
            specs.append((d.name, spec))
    return specs, skipped


@dataclass
class DependencyGraph:
    """全部实现包的依赖权属解析结果（聚合构建的唯一权威）。"""

    specs: list[tuple[str, PackageSpec]] = field(default_factory=list)
    owned: dict[str, str] = field(default_factory=dict)        # 源（仓根相对）→ 所有者包
    refs: dict[str, list[str]] = field(default_factory=dict)   # 源 → 引用它的包（含所有者）
    duplicates: list[tuple[str, list[str]]] = field(default_factory=list)
    suspects: list[tuple[str, list[str]]] = field(default_factory=list)  # 跨包同名源
    own_violations: list[str] = field(default_factory=list)    # A：自有源越界/重名
    link_violations: list[str] = field(default_factory=list)   # B：link_only 非法
    # 被引用的**共享工程设施**源（`verify/**`）：无所有者可查，存在性由 check_deps 校验。
    shared_refs: list[str] = field(default_factory=list)

    @property
    def violations(self) -> list[str]:
        return self.own_violations + self.link_violations

    @property
    def dedup_sources(self) -> list[str]:
        """聚合构建应当编译的源（每源恰好一次，仓根相对路径，已排序）。"""
        return sorted(self.refs)

    @property
    def total_refs(self) -> int:
        return sum(len(v) for v in self.refs.values())

    @property
    def ok(self) -> bool:
        return not self.violations


def resolve_dependencies(specs: list[tuple[str, PackageSpec]]) -> DependencyGraph:
    """把各包的 sources/link_only 解析成唯一权威的依赖图。"""
    g = DependencyGraph(specs=list(specs))
    pkg_dirs = {name for name, _ in specs}
    by_base: dict[str, list[str]] = {}

    for name, spec in specs:
        for s in spec.sources:
            if "/" in s or "\\" in s:
                g.own_violations.append(
                    f"{name}: sources 里的 `{s}` 含路径分隔符——自有源必须是本包目录内的裸文件名；"
                    f"引用别包的源请放 link_only")
            qual = f"{name}/{s}"
            if qual in g.owned and g.owned[qual] != name:
                g.own_violations.append(f"{qual} 同时被 {g.owned[qual]} 与 {name} 声明为自有源")
            g.owned[qual] = name
            g.refs.setdefault(qual, []).append(name)
            by_base.setdefault(s, []).append(name)

    for base, owners in sorted(by_base.items()):
        uniq = sorted(set(owners))
        if len(uniq) > 1:
            g.suspects.append((base, uniq))

    for name, spec in specs:
        for s in spec.link_only:
            g.refs.setdefault(s, []).append(name)
            if "/" not in s:
                g.link_violations.append(
                    f"{name}: link_only 的 `{s}` 缺前缀，应为 `<包目录>/{s}` 或 `verify/<设施>/<源>`")
                continue
            d = s.split("/", 1)[0]
            # 共享工程设施（`verify/**`）：不属于任何实现包，故没有"所有者"可查。
            # 语义上正是 link_only（"依赖但不属本包交付面"）；**存在性**由 check_deps 校验
            # （那里有仓根；本函数保持纯函数、不碰文件系统）。见 10-公共约定 §14.1。
            if d == SHARED_FACILITY_DIR:
                g.shared_refs.append(s)
                if ".." in s:
                    g.link_violations.append(
                        f"{name}: link_only 的共享设施源 `{s}` 不得含 `..`（写仓根相对路径）")
                continue
            if d == name:
                g.link_violations.append(f"{name}: link_only 指向本包的源 `{s}`（应放 sources）")
            elif d not in pkg_dirs:
                g.link_violations.append(
                    f"{name}: link_only 的 `{s}` 指向不存在的实现包 `{d}`"
                    f"（共享设施请写成 `{SHARED_FACILITY_DIR}/...`）")
            elif s not in g.owned:
                g.link_violations.append(
                    f"{name}: link_only 的 `{s}` 不在 {d} 的 sources 里"
                    f"（拼写错误，或 {d} 已不再交付该源）")

    for s, users in sorted(g.refs.items()):
        uniq = sorted(set(users))
        if len(uniq) > 1:
            g.duplicates.append((s, uniq))
    return g


def git(*args: str, cwd: Path | None = None) -> str:
    r = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)
    return r.stdout.strip() if r.returncode == 0 else ""


def _is_ident_byte(b: int) -> bool:
    return (0x30 <= b <= 0x39) or (0x41 <= b <= 0x5A) or (0x61 <= b <= 0x7A) or b == 0x5F


def contains_symbol(blob: bytes, sym: bytes) -> bool:
    """目标文件里是否出现**独立**的分配器符号名。

    为什么不是裸子串匹配：`reallocated_sectors` 是 `stfs_device_health_t` 的
    合法字段名（S.M.A.R.T. 归一化必写），它含子串 `realloc`——包 30 实测被
    裸匹配误报。这里要求符号前后都不是标识符字符（[A-Za-z0-9_]），
    真实符号（`malloc`、`realloc@plt`、`operator new`）仍然全部命中。
    """
    start = 0
    n = len(blob)
    while True:
        i = blob.find(sym, start)
        if i < 0:
            return False
        before = blob[i - 1] if i > 0 else 0
        after = blob[i + len(sym)] if i + len(sym) < n else 0
        if not _is_ident_byte(before) and not _is_ident_byte(after):
            return True
        start = i + 1


class Reporter:
    def __init__(self) -> None:
        self.failures: list[str] = []
        self.notes: list[str] = []

    def ok(self, msg: str) -> None:
        print(f"  OK    {msg}")

    def fail(self, msg: str) -> None:
        self.failures.append(msg)
        print(f"  FAIL  {msg}")

    def note(self, msg: str) -> None:
        self.notes.append(msg)

    def summary(self, title: str) -> int:
        print(f"\n================ {title} ================")
        for n in self.notes:
            print(f"  NOTE  {n}")
        if self.failures:
            print(f"  {len(self.failures)} 项未通过：")
            for f in self.failures:
                print(f"   - {f}")
            return 1
        print("  全部通过")
        return 0


# ------------------------------------------------- 多系统库产物（B6，见文件头约定）

#: 目标 → (编译附加参数, 归档扩展名, 源清单字段, 归档成员必须是)
LIB_TARGETS: dict[str, dict] = {
    "windows-x86_64": {"cflags": ["-target", "x86_64-windows-msvc"],
                       "ext": ".lib", "src": "sources", "kind": "COFF"},
    "linux-x86_64":   {"cflags": ["-target", "x86_64-linux-musl"],
                       "ext": ".a", "src": "sources", "kind": "ELF"},
    "uefi-x86_64":    {"cflags": ["-target", "x86_64-uefi", "-ffreestanding"],
                       # **实测**（包 60，2026-10）：zig 的 x86_64-uefi 目标产出的是
                       # **COFF**（UEFI 二进制格式本身就是 PE/COFF），不是 ELF。
                       "ext": ".a", "src": "uefi_sources", "kind": "COFF"},
}


def lib_pkg_id(name: str) -> str:
    """包目录名 → 库文件名里的包号：`60-跨文件区` → `60`；`A0-Windows集成层` → `a0`。"""
    return name.split("-", 1)[0].lower()


def ar_members(path: Path) -> list[tuple[str, int, int]]:
    """解析 ar 归档的 (成员名, 数据偏移, 长度)。

    为什么自己解析而不是 `zig ar t`：本函数还要**按偏移取成员头几个字节**判断
    归档里装的到底是 COFF 还是 ELF —— 那才是"同一份源真的出了两个系统的库"的证据，
    只列名字会被"名字对、内容其实一样"骗过。

    两种 ar 名字形态都要处理（zig ar 实测两种都用）：
      · 短名 = 名字 + `/`；归档的**符号表**成员名为 `/`（跳过）；
      · 长名（>15 字符）在 `//` 长名表里，成员名字段写 `/偏移` —— 不解析它就**漏成员**
        （包 60 实测：6 个源只数到 4 个，`crossfile_atomic.c`/`recover_crossfile.c` 正是长名）。
    """
    blob = path.read_bytes()
    if not blob.startswith(b"!<arch>\n"):
        return []
    raw: list[tuple[str, int, int]] = []
    longnames = b""
    off = 8
    while off + 60 <= len(blob):
        hdr = blob[off:off + 60]
        if hdr[58:60] != b"`\n":
            break
        raw_name = hdr[0:16].decode("ascii", "replace").strip()
        try:
            size = int(hdr[48:58].decode("ascii").strip())
        except ValueError:
            break
        data = off + 60
        if raw_name == "//":
            longnames = blob[data:data + size]
        raw.append((raw_name, data, size))
        off = data + size + (size & 1)
    out: list[tuple[str, int, int]] = []
    for raw_name, data, size in raw:
        if raw_name in ("/", "//") or raw_name.startswith("__.SYMDEF"):
            continue                      # 符号表 / 长名表：不是实现目标文件
        if raw_name.startswith("/") and raw_name[1:].isdigit():
            p = int(raw_name[1:])
            stop = len(longnames)
            # GNU 长名表条目以 `/\n` 结尾；COFF 归档（windows/uefi 目标）以 NUL 结尾 —— 两者都要认
            for term in (b"\n", b"\x00"):
                j = longnames.find(term, p)
                if j >= 0:
                    stop = min(stop, j)
            name = longnames[p:stop].decode("ascii", "replace")
        else:
            name = raw_name
        out.append((name.rstrip("/").strip(), data, size))
    return out


def obj_kind(blob: bytes) -> str:
    """目标文件类别（只看头部魔数，够判"这份归档属于哪个系统"）。"""
    if blob[:4] == b"\x7fELF":
        return "ELF"
    if blob[:2] == b"\x64\x86":      # e_machine = 0x8664 (x86_64) 小端
        return "COFF"
    return "?"


def lib_sources(spec: "PackageSpec", target: str) -> list[str]:
    """某库目标该收的源清单（**唯一答案来源**：`build_libs` 与入库取证器具共用同一函数）。

    规则：UEFI 目标只收 `SPEC.uefi_sources`；其余目标收 `SPEC.sources` 并**剔除 `*_uefi.c`**
    （平台专用源只属于它自己的系统）。未知目标名 ⇒ 空表（由调用方判红，不静默通过）。
    """
    t = LIB_TARGETS.get(target)
    if t is None:
        return []
    names = list(getattr(spec, t["src"]))
    if t["src"] == "sources":
        names = [n for n in names if not n.endswith("_uefi.c")]
    return names


def build_libs(spec: "PackageSpec", pkg_root: Path, build_dir: Path, zig: str,
               base_cflags: list[str], inc: list[str], r: "Reporter",
               opt_tag: str) -> list[Path]:
    """按 `spec.lib_targets` 出多系统库产物；返回落盘的库文件列表。

    **纯归档**：每目标独立编译 → `zig ar rcs`；不链接、不碰其它包。
    """
    libs: list[Path] = []
    libdir = build_dir / "lib"
    libdir.mkdir(parents=True, exist_ok=True)
    for target in spec.lib_targets:
        t = LIB_TARGETS.get(target)
        if t is None:
            r.fail(f"未知的库目标 `{target}`（可选：{', '.join(LIB_TARGETS)}）")
            continue
        # 源选择走**唯一答案来源**（与入库取证器具共用，不给第二份规则）
        names = lib_sources(spec, target)
        if not names:
            r.fail(f"{target}: 源清单（{t['src']}）为空，无法出库")
            continue
        objdir = build_dir / "libobj" / target
        objdir.mkdir(parents=True, exist_ok=True)
        objs: list[str] = []
        bad = 0
        for name in names:
            obj = objdir / (Path(name).stem + ".obj")
            rc, out = _capture([zig, "cc", *base_cflags, *t["cflags"], *inc,
                                "-c", str(pkg_root / name), "-o", str(obj)])
            if rc == 0:
                objs.append(str(obj))
            else:
                bad += 1
                tail = (out or "").strip()
                if tail:
                    r.fail(f"{target}: 编译失败 {name}\n{tail}")
                else:
                    # ★2026-12-16（Lead 判据）：**编译失败但编译器一句话都没说** ⇒ 直接判红，
                    #   并且写明「疑似环境」。为什么不静默重试：`rc!=0 且输出为空` 说明进程
                    #   没走到编译器报错那一步（共享 zigcache 竞争 / 杀软扫产物 / 被中途杀掉），
                    #   而「看起来成功」与「没观测到」是同一类事故 —— 空输出不是「没事」。
                    r.fail(f"{target}: 编译失败 {name}，但编译器**没有任何输出** ⇒ 判红"
                           f"（疑似环境：共享 zigcache 竞争 / 杀软扫产物；请重跑并核对，不许当作没事）")
        if bad:
            continue
        lib = libdir / f"{lib_pkg_id(spec.name)}-{target}{opt_tag}{t['ext']}"
        rc, out = _capture([zig, "ar", "rcs", str(lib), *objs])
        if rc != 0 or not lib.is_file():
            r.fail(f"{target}: 归档失败\n{out}")
            continue
        blob = lib.read_bytes()
        members = ar_members(lib)
        kinds = sorted({obj_kind(blob[o:o + 4]) for _, o, _ in members})
        if len(members) != len(names) or kinds != [t["kind"]]:
            r.fail(f"{target}: 归档内容不符 —— 成员 {len(members)}/{len(names)} 个，"
                   f"格式 {kinds}（期望 {[t['kind']]}）")
            continue
        libs.append(lib)
        r.ok(f"{lib.relative_to(pkg_root)} ← {len(members)} 个 {kinds[0]} 目标文件"
             f"（{target}，源 {t['src']}）")
    return libs


# ------------------------------------------------------------------ 六阶段构建


def build(spec: PackageSpec, pkg_root: Path, clean: bool, skip_tests: bool,
          opt: str | None = None) -> int:
    repo_root = pkg_root.parent
    build_dir = pkg_root / "build"
    is_win = os.name == "nt"
    exe_suffix = ".exe" if is_win else ""

    zig = find_zig(repo_root)
    api = find_api_dir(pkg_root)
    if not zig:
        print("找不到 zig：设 ZIG 环境变量、或把 zig 放进 PATH、或放到 <仓库根>/.tools/ziglang/")
        return 2
    if not api:
        print("找不到 stfs.h：设 STFS_API_DIR、或初始化 fs-api-design 子模块"
              "（git submodule update --init）")
        return 2

    if clean and build_dir.exists():
        # 2026-12-18：build/ 可能是 junction（各包的 build → _arena 的重定向，见 memory）。
        #   Python 3.12 的 shutil.rmtree 对 symlink/junction 直接 OSError ⇒ 清空内容、留住链接。
        if build_dir.is_symlink() or (hasattr(build_dir, 'is_junction') and build_dir.is_junction()):
            for ch in build_dir.iterdir():
                if ch.is_dir() and not ch.is_symlink():
                    shutil.rmtree(ch)
                else:
                    ch.unlink()
        else:
            shutil.rmtree(build_dir)
    build_dir.mkdir(parents=True, exist_ok=True)
    # zig 需要可写缓存目录；受限环境下 HOME/%LOCALAPPDATA% 可能不可写，故放进包内
    tmp = build_dir / "zig-tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    for k in ("TMP", "TEMP", "TMPDIR"):
        os.environ[k] = str(tmp)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(build_dir / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]

    r = Reporter()
    cflags = ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror"]
    if opt:
        cflags.append(f"-O{opt}")
    # freestanding（UEFI）编译单独拼装：它历来不走 cflags（自己带 -ffreestanding/-target）。
    # 优化档**必须同时作用于它**——固件那一支才是真正的发布形态。
    freestanding_opt = [f"-O{opt}"] if opt else []
    # 产物名按档位加后缀 ⇒ "历史默认档"与"对照档（如 -O2）"的**产物并存、互不覆盖**，
    # 于是门禁里可以先后跑两档，日志与产物都对得上号。
    opt_tag = f"_o{opt}" if opt else ""

    inc = ["-I", str(pkg_root), "-I", api]
    for dep in spec.includes:
        inc += ["-I", str((repo_root / dep).resolve())]
    # 只参与测试链接的别包源（仓根相对）——不进本包的编译与扫描清单
    link_only = [str((repo_root / s).resolve()) for s in spec.link_only]
    for dep in spec.link_only:
        if not (repo_root / dep).exists():
            print(f"link_only 指定的源不存在：{dep}（相对仓根 {repo_root}）")
            return 2

    print()
    print(f"包   = {spec.name}")
    print(f"zig  = {zig}")
    print(f"api  = {api}")
    print(f"host = {'Windows' if is_win else 'POSIX'}")
    print(f"opt  = {('-O' + opt) if opt else '（未指定 ⇒ 历史默认档；zig 默认 Debug/-O0）'}"
          + (f"   产物后缀 = {opt_tag}" if opt_tag else ""))

    print(f"\n=== [1/6] 主机目标编译（C11 -Wall -Wextra -Werror{(' -O' + opt) if opt else ''}） ===")
    objs: list[str] = []
    # 本次**真的编译成功**的实现源 → 目标文件。阶段 5 只扫这些：
    # 编译失败时磁盘上会留着**上一轮的旧目标文件**，扫它就会打出"OK 无分配器符号"
    # 这种**假绿**（先例：包 80 批 80-C 的定向变异 M5 —— 变异版编译失败，
    # 阶段 5 却对着旧 obj 报了 OK）。判据只许更严，故改为"只扫本轮产物 + 明说少扫了谁"。
    built_objs: dict[str, Path] = {}
    for name in spec.sources:
        obj = build_dir / name.replace(".c", f"{opt_tag}.obj")
        rc, out = _capture([zig, *cflags, *inc, "-c", str(pkg_root / name), "-o", str(obj)])
        if rc == 0:
            r.ok(name)
            objs.append(str(obj))
            built_objs[name] = obj
        else:
            r.fail(f"{name}\n{out}")

    print("\n=== [2/6] 测试可执行文件 ===")
    exe = build_dir / f"stfs_{spec.ac_prefix.lower().replace('-', '')}_test{opt_tag}{exe_suffix}"
    if not r.failures:
        rc, out = _capture([zig, *cflags, *inc, "-o", str(exe),
                            *[str(pkg_root / s) for s in spec.tests], *objs,
                            *link_only])
        if rc == 0:
            r.ok(exe.name)
        else:
            r.fail(f"测试链接失败\n{out}")

    if not skip_tests and not r.failures:
        print("\n=== [3/6] 运行验收测试 ===")
        # 抓输出（而不是让它直接继承 stdout）：既为了**照原样打印**给 CI 日志，
        # 也为了在 `ac_markers_required` 时**逐条**核对 AC 标记。
        # 为什么加这条（已知口子，COORDINATION §7 #58 立过案）：原先只看退出码 ⇒
        # **测试可以静默通过**（什么都不打印、永远 return 0 也算"过"）。
        # 标记 + 退出码**双重**表达才算证据。
        proc = subprocess.run([str(exe)], capture_output=True, text=True,
                              encoding="utf-8", errors="replace")
        out = (proc.stdout or "") + (proc.stderr or "")
        if out.strip():
            print(out.rstrip())
        if proc.returncode != 0:
            r.fail(f"测试报告失败，退出码 {proc.returncode}")
        else:
            r.ok("全部测试通过")
        if spec.ac_markers_required:
            missing = [f"{spec.ac_prefix}.{n}" for n in range(spec.ac_first, spec.ac_last + 1)
                       if not re.search(rf"{re.escape(spec.ac_prefix)}\.{n}\b", out)]
            if missing:
                r.fail(f"测试输出缺少逐条 AC 标记：{', '.join(missing)}"
                       f"（本包开了 `ac_markers_required`：测试二进制是该包 AC 的证据源，"
                       f"必须逐条打印 `<AC 编号> PASS/FAIL`，便于人判读与机器核对）")
            else:
                r.ok(f"逐条 AC 标记齐全（{spec.ac_prefix}.{spec.ac_first}"
                     f"~{spec.ac_prefix}.{spec.ac_last}）")
        else:
            # ★L5 第三条路（Lead 定调）：不改红（那是制造假红），也不留默认关的白洞——
            #   **让它可见**：每次跑闸门都明确打出"本包没有逐条 AC 证据"。
            print("  [not-covered] %s：ac_markers_required=false"
                  "（测试未逐条打印 AC 标记 ⇒ 本包缺逐条 AC 证据，属已知缺口）"
                  % (spec.name if getattr(spec, "name", "") else "本包"))
            r.note(f"ac_markers_required=false：{spec.ac_prefix} 无逐条 AC 标记证据"
                   f"（已知缺口，见 verify/GATE-ROSTER.md#ac-markers）")
    else:
        print("\n=== [3/6] 跳过测试 ===")

    print("\n=== [4/6] UEFI freestanding + 对侧平台编译核验 ===")
    # 先做**机械前置检查**：freestanding 源不得包含任何**系统头**（`#include <...>`）。
    #
    # 为什么必须显式检查（教训，CI #54 红）：包 50 的 `layer.c`/`journal_alloc.c` 曾
    # `#include <string.h>` 用 `memset` —— **Windows 本地编译能过**（zig 借到宿主头），
    # **Linux runner 上必红**：`fatal error: 'string.h' file not found`。
    # 也就是说"本地全绿"曾经骗过我们一次。这条检查让它在**本地**就现形，且是**跨包**通用的。
    for name in spec.uefi_sources:
        path = pkg_root / name
        # 声明了却没落盘的源：给**清晰**的失败信息，不要 traceback
        # （包 70 的批 70-A 迭代中撞过：SPEC 先声明 grow.c、文件后写 ⇒ FileNotFoundError，
        #   回灌给模型的信息反而变成了 Python 栈，帮不上忙）
        if not path.exists():
            r.fail(f"声明的 UEFI 源不存在：{name} —— `sources`/`uefi_sources` 只允许列"
                   f"**已落盘**的文件（未落盘的源会让构建直接失败）")
            continue
        bad = find_system_includes(path.read_text(encoding="utf-8", errors="replace"))
        if bad:
            r.fail(f"{name}（UEFI freestanding 源）包含系统头 —— Linux CI 会报 "
                   f"'xxx.h file not found'；请像本包既有做法那样用显式循环/自备助手：\n    "
                   + "\n    ".join(bad))
        else:
            r.ok(f"{name} 未包含系统头（freestanding 前置检查）")

    for name in spec.uefi_sources:
        obj = build_dir / name.replace(".c", f"_uefi{opt_tag}.obj")
        rc, out = _capture([zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            *freestanding_opt,
                            "-ffreestanding", "-target", "x86_64-uefi", *inc,
                            "-c", str(pkg_root / name), "-o", str(obj)])
        if rc == 0:
            r.ok(f"{name} (x86_64-uefi{(' -O' + opt) if opt else ''})")
        else:
            r.fail(f"{name} uefi\n{out}")

    other = "x86_64-linux-gnu" if is_win else "x86_64-windows-gnu"
    other_exe = build_dir / (f"cross_test_linux{opt_tag}" if is_win
                             else f"cross_test_windows{opt_tag}.exe")
    rc, out = _capture([zig, *cflags, "-target", other, *inc, "-o", str(other_exe),
                        *[str(pkg_root / s) for s in spec.tests],
                        *[str(pkg_root / s) for s in spec.sources],
                        *link_only])
    label = "POSIX" if is_win else "Windows"
    if rc == 0:
        r.ok(f"{other} 交叉链接测试二进制（{label} 分支核验，不运行）")
    else:
        r.fail(f"{label} 分支交叉链接失败\n{out}")

    if spec.lib_targets:
        print(f"\n=== [4b/6] 多系统库产物（{', '.join(spec.lib_targets)}） ===")
        print(f"落点约定：build/lib/<包号>-<os>-<arch>.<ext>（包号={lib_pkg_id(spec.name)}）")
        build_libs(spec, pkg_root, build_dir, zig, cflags[1:], inc, r, opt_tag)
    # 未声明 lib_targets 的包：**什么都不打印**（老包的门禁日志逐行不变，见文件头约定）

    print("\n=== [5/6] 无动态分配 + 无断言 ===")
    alloc_syms = (b"malloc", b"calloc", b"realloc", b"operator new")
    alloc_hit = 0
    for name, obj in built_objs.items():
        blob = obj.read_bytes()
        for sym in alloc_syms:
            if contains_symbol(blob, sym):
                alloc_hit += 1
                r.fail(f"含分配器符号 {sym.decode()}：{name}")
    if alloc_hit == 0:
        r.ok(f"{len(built_objs)} 个实现目标文件均未出现分配器符号")
    skipped = [n for n in spec.sources if n not in built_objs]
    if skipped:
        # 不静默跳过：明说"这些没被扫到，因为本轮没编译成功（阶段 1 已报红）"
        r.note("本阶段**未扫**这些实现源的目标文件（本轮未编译成功，阶段 1 已报红）："
               + ", ".join(skipped))

    hits = []
    missing = [name for name in [*spec.sources, *spec.headers] if not (pkg_root / name).is_file()]
    if missing:
        # 声明了却未落盘：给**可行动**的报错，不要 Python 栈
        # （包 60 批 60-A 就撞过：框架抛 FileNotFoundError，回灌给模型的是一串栈，
        #   它无法据此修正 ⇒ 白跑 20 轮。纪律："只列已落盘的文件"。）
        r.fail("声明的实现源或头文件不存在：" + ", ".join(missing)
               + " —— `sources`/`headers` 只允许列**已落盘**的文件")
    for name in [*spec.sources, *spec.headers]:
        path = pkg_root / name
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        # ★2026-11-09（第三次咬人）：这条闸门是**字面**扫描，注释里的英文关键词也算命中
        #   ——"20/B0 的注释里写了 static assert"就让两包 fail(1)，纯措辞造成的假红。
        #   闸门的意图是"实现代码里别调 assert()"，不该管注释里怎么描述它。
        #   所以扫描前**剥离 C 注释**（保持行号：注释替换成空格、保留换行）。
        for lineno, line in enumerate(strip_c_comments(text).splitlines(), start=1):
            if "assert" in line:  # 大小写敏感：STFS_STATIC_ASSERT 不匹配
                hits.append(f"{name}:{lineno}")
    if not hits and not missing:
        r.ok("实现源码扫描为空（大小写敏感 assert）")
    else:
        r.fail("源码含 assert: " + "; ".join(hits))

    print("\n=== [6/6] 头文件 C11 与 C++17 双编译 ===")
    body = "".join(f'#include "{h}"\n' for h in spec.headers)
    hdr_c = build_dir / f"hdr_check{opt_tag}.c"
    hdr_cpp = build_dir / f"hdr_check{opt_tag}.cpp"
    hdr_c.write_text(body + "int main(void) { return 0; }\n", encoding="ascii")
    hdr_cpp.write_text(body + "int main() { return 0; }\n", encoding="ascii")
    rc, out = _capture([zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", *inc,
                        "-c", str(hdr_c), "-o", str(build_dir / f"hdr_check_c{opt_tag}.obj")])
    if rc == 0:
        r.ok("C11 编译头文件")
    else:
        r.fail(f"C11 头文件编译失败\n{out}")
    rc, out = _capture([zig, "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", *inc,
                        "-c", str(hdr_cpp),
                        "-o", str(build_dir / f"hdr_check_cpp{opt_tag}.obj")])
    if rc == 0:
        r.ok("C++17 编译头文件")
    else:
        r.fail(f"C++17 头文件编译失败\n{out}")

    return r.summary("构建与验收结果")


# ------------------------------------------------------------------ 冻结前核验


def _header_defines(header: Path) -> dict[str, int]:
    out: dict[str, int] = {}
    for line in header.read_text(encoding="utf-8").splitlines():
        m = re.match(r"#define\s+(STFS_[A-Z0-9_]+)\s+(.+?)\s*(/\*.*)?$", line)
        if not m:
            continue
        name, expr = m.group(1), re.sub(r"[uUlL]+\b", "", m.group(2).strip())
        if re.fullmatch(r"\d+", expr):
            out[name] = int(expr)
            continue
        # 2026-12-17：也要认 0x 十六进制（STFS_VOLHEAD_INCOMPAT_CHUNK_COMPRESSION = 0x…ull）
        if re.fullmatch(r"0[xX][0-9a-fA-F]+", expr):
            out[name] = int(expr, 16)
            continue
        for k, v in out.items():
            expr = expr.replace(k, str(v))
        if re.fullmatch(r"[\d\s()+\-*]+", expr):
            out[name] = int(eval(expr))  # 仅算术，来源为本地头文件
    return out


def freeze_check(spec: PackageSpec, pkg_root: Path, meta_repo: Path | None) -> int:
    r = Reporter()
    # 缺 README.md 时给**可行动**的报错，不要 Python 栈
    # （包 60 批 60-A 撞过：任务书把文档留到门禁通过后补，而冻结核验无条件读 README ⇒ 崩）
    readme_path = pkg_root / "README.md"
    if not readme_path.is_file():
        r.fail("缺 README.md：冻结前核验要求包内有 README（文件清单 + AC 覆盖表 + 复现命令）")
        readme = ""
    else:
        readme = readme_path.read_text(encoding="utf-8", errors="replace")
    hdr_path = pkg_root / spec.format_header if spec.format_header else None
    hdr = hdr_path.read_text(encoding="utf-8") if hdr_path and hdr_path.exists() else ""
    consts = _header_defines(hdr_path) if hdr_path and hdr_path.exists() else {}

    print("\n=== 1. 磁盘格式常量 vs README ===")
    if not spec.format_constants:
        print("  SKIP  本包未声明格式常量")
    else:
        before = len(r.failures)
        for name, want in spec.format_constants.items():
            if name not in consts:
                r.fail(f"{name} 未在 {spec.format_header} 中定义")
            elif str(consts[name]) != want:
                r.fail(f"{name} = {consts[name]}，期望 {want}")
            elif want not in readme:
                r.fail(f"README 未出现 {name} 的值 {want}（文档与格式可能已漂移）")
        if len(r.failures) == before:
            r.ok(f"{len(spec.format_constants)} 个格式常量与 README 一致")

    print("\n=== 2. 结构尺寸断言 ===")
    for struct, size, what in spec.struct_sizes:
        anchored = bool(spec.size_anchor and spec.size_anchor[0] == struct)
        pat = (rf"sizeof\({struct}\)\s*==\s*(?:{size}\b|{spec.size_anchor[1]})"
               if anchored else rf"sizeof\({struct}\)\s*==\s*{size}\b")
        if re.search(pat, hdr):
            if str(size) not in readme:
                r.fail(f"README 未给出{what}尺寸 {size}")
            else:
                r.ok(f"{what}尺寸断言 == {size}，README 亦有")
        else:
            r.fail(f"缺少{what}尺寸 == {size} 的编译期断言")

    print("\n=== 3. 尺寸锚定规范常量 ===")
    if spec.size_anchor:
        struct, macro = spec.size_anchor
        if re.search(rf"sizeof\({struct}\)\s*==\s*{macro}", hdr):
            r.ok(f"{struct} 尺寸引用 {macro}（非字面量）")
        else:
            r.fail(f"{struct} 尺寸未锚定 {macro}")
    else:
        print("  SKIP  本包未声明尺寸锚点")

    print("\n=== 4. 验收矩阵（需要 meta 仓） ===")
    doc = (meta_repo / spec.meta_doc) if (meta_repo and spec.meta_doc) else None
    if doc is None or not doc.exists():
        r.note(f"未找到 meta 开发包文档（{doc}），跳过验收矩阵检查")
        print("  SKIP  文档不在场")
    else:
        text = doc.read_text(encoding="utf-8")
        pat = re.compile(rf"\|\s*`({re.escape(spec.ac_prefix)}\.(\d+))`\s*\|\s*\[x\]\s*\|([^\n]*)")
        marked = {m.group(2): m.group(3) for m in pat.finditer(text)}
        test_src = "\n".join((pkg_root / t).read_text(encoding="utf-8") for t in spec.tests)
        missing = [f"{spec.ac_prefix}.{i}" for i in range(spec.ac_first, spec.ac_last + 1)
                   if str(i) not in marked]
        if missing:
            # ★L5：**显式豁免**（不是默认关）—— 只有写清"为什么这条闸门在本包当下不适用"
            #   才允许降级成 NOTE；没有理由就照旧红（默认关等于没有，今天已经吃过这个亏）。
            _why = str(getattr(spec, "freeze_ac_exempt_reason", "") or "").strip()
            if _why:
                r.note(f"验收矩阵豁免（理由已在 SPEC 写明）：{', '.join(missing)}")
                print(f"  NOTE  未标 [x] 的项按豁免处理：{_why}")
            else:
                r.fail(f"未标记 [x] 的验收项：{', '.join(missing)}")
        else:
            r.ok(f"{spec.ac_prefix}.{spec.ac_first} ~ {spec.ac_prefix}.{spec.ac_last} 全部标记 [x]")
        for idx, evidence in marked.items():
            names = re.findall(r"::(test_[a-z0-9_]+)", evidence) or \
                    re.findall(r"`?(test_[a-z0-9_]+)\(\)", evidence)
            for fn in names:
                if f"{fn}(" not in test_src:
                    r.fail(f"{spec.ac_prefix}.{idx} 证据点名的 {fn}() 在测试源中不存在")

    print("\n=== 5. 陈旧引用 ===")
    before = len(r.failures)
    tokens = (*DEFAULT_STALE, *spec.stale_tokens)
    # 基础设施文件自身会**作为规格数据**列出这些关键词（本库的清单、适配器的 spec），
    # 故跳过它们；扫描目标是源码注释、文档与测试——陈旧引用真正会残留的地方。
    infra = {"verify_freeze.py", "stfs_pkg.py", "build.py", "run_all.py"}
    for path in sorted(pkg_root.rglob("*")):
        if not path.is_file() or "build" in path.parts:
            continue
        if path.suffix not in (".c", ".h", ".py", ".md"):
            continue
        if path.name in infra:
            continue
        body = path.read_text(encoding="utf-8", errors="replace")
        for t in tokens:
            if t in body:
                r.fail(f"{path.relative_to(pkg_root)} 含陈旧引用：{t}")
    if len(r.failures) == before:
        r.ok("无陈旧引用（" + " / ".join(tokens) + "）")

    print("\n=== 6. 指针一致性（需要工作区布局） ===")
    impl_head = git("rev-parse", "HEAD", cwd=pkg_root.parent)
    api_pin = git("-C", str(pkg_root.parent), "ls-tree", "HEAD", "fs-api-design")
    api_head = git("rev-parse", "HEAD", cwd=pkg_root.parent / "fs-api-design")
    if impl_head and api_pin and api_head:
        pinned = api_pin.split()[2]
        if pinned == api_head:
            r.ok(f"本仓 fs-api-design gitlink == 子模块 HEAD（{pinned[:7]}）")
        else:
            r.fail(f"fs-api-design gitlink {pinned[:7]} != 子模块 HEAD {api_head[:7]}")
    else:
        r.note("非工作区布局或缺 git 信息，跳过本仓子模块指针检查")

    parent = pkg_root.parent.parent
    if (parent / ".git").exists():
        sub = pkg_root.parent.name
        link = git("ls-tree", "HEAD", sub, cwd=parent)
        if link and impl_head:
            if link.split()[2] == impl_head:
                r.ok(f"父仓 {sub} gitlink == 本仓 HEAD（{impl_head[:7]}）")
            else:
                r.fail(f"父仓 {sub} gitlink {link.split()[2][:7]} != 本仓 HEAD {impl_head[:7]}")
    else:
        r.note("未找到父仓，跳过父仓 gitlink 检查")

    for n in spec.extra_notes:
        r.note(n)

    return r.summary("冻结前核验结果")


# ------------------------------------------------------------------ CLI 适配

#: `--opt` 的说明文本（**只有一处**：`build_cli` 与各包自建 `main()` 共用同一份措辞，
#: 免得"默认档到底翻没翻"在十几个 build.py 里各说各话）。
OPT_ARG_HELP = ("显式优化档（0/1/2/3/s/z）⇒ 编译追加 -O<N>，产物名加 _o<N> 后缀；"
                "**不给则保持历史默认档**（zig 默认 Debug/-O0）——"
                "本开关的存在意义是让'对照档'与'默认档'并存对拍，而不是翻默认档")


def add_opt_argument(ap: argparse.ArgumentParser) -> None:
    """给自建 argparse 的包 build.py 挂上 `--opt`（用 `build_cli` 的包不需要调用）。"""
    ap.add_argument("--opt", metavar="N", default=None, help=OPT_ARG_HELP)


def build_cli(spec: PackageSpec, pkg_root: Path) -> int:
    ap = argparse.ArgumentParser(description=f"构建与验收：{spec.name}")
    ap.add_argument("--clean", action="store_true", help="先清 build/ 再构建")
    ap.add_argument("--skip-tests", action="store_true", help="只编译与静态检查")
    add_opt_argument(ap)
    a = ap.parse_args()
    return build(spec, pkg_root, a.clean, a.skip_tests, a.opt)


def freeze_cli(spec: PackageSpec, pkg_root: Path) -> int:
    ap = argparse.ArgumentParser(description=f"冻结前核验：{spec.name}")
    ap.add_argument("--meta-repo", help="meta 仓根目录（含 StFS开发包/）")
    a = ap.parse_args()
    meta = Path(a.meta_repo) if a.meta_repo else pkg_root.parent.parent / "StFS开发包"
    return freeze_check(spec, pkg_root, meta)
