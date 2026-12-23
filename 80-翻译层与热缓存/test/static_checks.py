#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""test/static_checks.py — 包 80 的**机械判据器具**（`AC-80.11`：热路径不分配）
============================================================================
开发包《验收标准》`AC-80.11`：**热路径不分配（符号表检查）**（验证方式：同 `AC-20.10`）。

三条判据（逐条自带"坏样本必须红"的自检）：

  S1 **源码层**：本包声明的实现源（**去注释后**）不得出现分配调用
     （`malloc` / `calloc` / `realloc` / `operator new` / 独立 `free(`）。
     —— 为什么去注释：本包的注释**必须**能写"热路径不分配"这句真话。
     —— 为什么不能用裸 `free(` 匹配：包内有个静态函数叫 `tl_cache_free()`，
        `\bfree\s*\(` 的词边界不会命中它（前缀是 `_`）—— 这一条有专门的自检样本防误报。
  S2 **可自由站立**：`hotpath.c` 必须同时出现在 `sources` 与 `uefi_sources` 里。
     —— UEFI 目标下**根本没有分配器可用**，因此"它能编过 UEFI"本身就是一条结构性证据
        （判据取自 `build.py` 的 `SPEC`，不另抄一份清单）。
  S3 **符号表层**（`AC-80.11` 的字面验证方式）：对 `build/` 下由 `build.py` 产出的
     **目标文件**复扫分配器符号（复用共享实现点 `verify/stfs_pkg.contains_symbol`）。
     —— 目标文件不存在 ⇒ **判为未通过**并提示先跑 `build.py`：不做"查不到就当通过"的静默跳过
        （那种判据等于没有）。

用法：
    python 80-翻译层与热缓存/build.py                       # 先构建（S3 需要目标文件）
    python 80-翻译层与热缓存/test/static_checks.py
    python 80-翻译层与热缓存/test/static_checks.py --quiet
退出码：0 = 三条判据全过（且自检全绿）；1 = 有不符。
"""

import importlib.util
import re
import sys
from pathlib import Path

PKG_ROOT = Path(__file__).resolve().parent.parent
REPO_ROOT = PKG_ROOT.parent


def _load(path: Path, modname: str):
    spec = importlib.util.spec_from_file_location(modname, path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"无法加载 {path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


B = _load(PKG_ROOT / "build.py", "p80_build")

# `build.py` 在导入时已把 `verify/` 放进 `sys.path`；此处**按模块名导入**而不是自己再
# `exec_module` 一遍 —— 共享库里有 `@dataclass`，二次加载会让 dataclass 找不到模块而报错。
import stfs_pkg as _pkg_mod  # noqa: E402

contains_symbol = _pkg_mod.contains_symbol

# 分配调用：`\b` 保证 `tl_cache_free(` 这类**内含** `free` 的标识符不被误伤。
ALLOC_RE = re.compile(
    r"\bmalloc\s*\(|\bcalloc\s*\(|\brealloc\s*\(|\boperator\s+new\b|\bfree\s*\(")
ALLOC_SYMS = (b"malloc", b"calloc", b"realloc", b"operator new")


def strip_comments(text: str) -> str:
    """去掉 `//` 与 `/* */` 注释（保留换行，使行号不变）。五态状态机，防字符串里的 `//` 假绿。"""
    out = []
    i = 0
    n = len(text)
    state = 0  # 0=正常 1=行注释 2=块注释 3=字符串 4=字符
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == 0:
            if c == "/" and nxt == "/":
                state = 1
                out.append("  ")
                i += 2
                continue
            if c == "/" and nxt == "*":
                state = 2
                out.append("  ")
                i += 2
                continue
            if c == '"':
                state = 3
            elif c == "'":
                state = 4
            out.append(c)
            i += 1
            continue
        if state == 1:
            out.append(c if c == "\n" else " ")
            if c == "\n":
                state = 0
            i += 1
            continue
        if state == 2:
            if c == "*" and nxt == "/":
                state = 0
                out.append("  ")
                i += 2
                continue
            out.append(c if c == "\n" else " ")
            i += 1
            continue
        if c == "\\":
            out.append(c)
            out.append(nxt)
            i += 2
            continue
        if (state == 3 and c == '"') or (state == 4 and c == "'"):
            state = 0
        out.append(c)
        i += 1
    return "".join(out)


def find_alloc_calls(code: str):
    """返回 [(行号, 命中片段)]。"""
    hits = []
    for i, line in enumerate(code.splitlines(), 1):
        for m in ALLOC_RE.finditer(line):
            hits.append((i, m.group(0)))
    return hits


def main() -> int:
    quiet = "--quiet" in sys.argv[1:]
    checks = []

    def add(label: str, ok: bool, detail: str) -> None:
        checks.append((label, ok, detail))
        if not quiet:
            print(f"  {'OK  ' if ok else 'FAIL'} {label}   （{detail}）")

    if not quiet:
        print("==== 包 80 静态/机械判据（AC-80.11：热路径不分配）====")
        print(f"  （符号表复扫复用 {REPO_ROOT.name}/verify/stfs_pkg.py::contains_symbol；"
              f"实现清单取自包内 build.py 的 SPEC）")

    # ---- S1 源码层：实现源去注释后无分配调用 ----
    bad = []
    for name in B.SPEC.sources:
        p = PKG_ROOT / name
        if not p.is_file():
            bad.append(f"缺实现源 {name}")
            continue
        code = strip_comments(p.read_text(encoding="utf-8", errors="replace"))
        for line, frag in find_alloc_calls(code):
            bad.append(f"{name}:{line}: {frag}")
    add("S1 实现源（去注释后）无分配调用（malloc/calloc/realloc/operator new/free）",
        not bad, "0 处" if not bad else "；".join(bad))

    # ---- S2 热路径必须是可自由站立源（UEFI 目标下没有分配器） ----
    hp_in_src = "hotpath.c" in B.SPEC.sources
    hp_in_uefi = "hotpath.c" in B.SPEC.uefi_sources
    add("S2 hotpath.c 同时在 sources 与 uefi_sources（freestanding ⇒ 无分配器可用）",
        hp_in_src and hp_in_uefi, f"sources={hp_in_src} uefi_sources={hp_in_uefi}")

    # ---- S3 符号表层：目标文件复扫（AC-80.11 的字面验证方式） ----
    build_dir = PKG_ROOT / "build"
    objs = [build_dir / n.replace(".c", ".obj") for n in B.SPEC.sources]
    missing = [o.name for o in objs if not o.is_file()]
    if missing:
        add("S3 目标文件符号表复扫（需先跑 build.py）", False,
            "缺目标文件 " + ", ".join(missing) + " ⇒ 先跑 `python 80-翻译层与热缓存/build.py`")
    else:
        # **防陈旧**：目标文件比源码旧 ⇒ 它可能是**上一轮**的产物，扫它就是假绿
        # （先例：批 80-C 的定向变异 M5 第一版 —— 变异版编译失败，旧 obj 却报了 OK）。
        stale = []
        for name, o in zip(B.SPEC.sources, objs):
            if o.stat().st_mtime < (PKG_ROOT / name).stat().st_mtime:
                stale.append(f"{o.name} 比 {name} 旧")
        sym_hits = []
        for o in objs:
            blob = o.read_bytes()
            for s in ALLOC_SYMS:
                if contains_symbol(blob, s):
                    sym_hits.append(f"{o.name}:{s.decode()}")
        detail = []
        if stale:
            detail.append("目标文件陈旧（先重跑 build.py）：" + "；".join(stale))
        if sym_hits:
            detail.append("分配器符号：" + "；".join(sym_hits))
        add("S3 目标文件非陈旧且符号表无分配器符号（与 build.py 阶段 5 同一实现点）",
            not stale and not sym_hits,
            f"扫了 {len(objs)} 个目标文件，0 处分配器符号、无陈旧" if not detail
            else " | ".join(detail))

    # ---- 检测器自检（有牙 + 不误报） ----
    cases = [
        ("代码里 malloc(4) ⇒ 必红", "void *p = malloc(4);", True),
        ("代码里 calloc/realloc ⇒ 必红", "a = calloc(1, 2); b = realloc(a, 3);", True),
        ("代码里 operator new ⇒ 必红", "void *q = operator new;", True),
        ("独立 free( ⇒ 必红", "free(p);", True),
        ("注释里写 malloc ⇒ 不红（判据不惩罚真话）", "/* 本层没有 malloc/calloc */\nint x = 1;", False),
        ("tl_cache_free( 是**前缀词**不是分配调用 ⇒ 不红（防误报）",
         "static void tl_cache_free(stfs_tl_cache_t *c);\nvoid f(void) { tl_cache_free(NULL); }", False),
        ("字符串字面量里的 // 不吃掉后续代码 ⇒ 仍红（防假绿）",
         'const char *s = "//";\nvoid *p = malloc(8);', True),
    ]
    st_bad = []
    for label, text, want in cases:
        got = bool(find_alloc_calls(strip_comments(text)))
        if got != want:
            st_bad.append(f"{label}（期望 {want} 实得 {got}）")
    add(f"S4 检测器自检（{len(cases)} 例：坏样本必红、注释与前缀词不误报）",
        not st_bad, "全绿" if not st_bad else "；".join(st_bad))

    fails = [c for c in checks if not c[1]]
    if not quiet:
        print(f"\n{len(checks)} 项：通过 {len(checks) - len(fails)}，失败 {len(fails)}")
    if fails:
        print("==> 热路径不分配（AC-80.11）未过。")
        return 1
    print("[AC-80.11] PASS 热路径不分配：实现源无分配调用、hotpath.c 在 uefi_sources、"
          "目标文件符号表无分配器符号（复用 verify/stfs_pkg.contains_symbol）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
