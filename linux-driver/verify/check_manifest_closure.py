#!/usr/bin/env python3
"""libsrc.manifest 的**闭包判据**（钉住「手抄清单」这一族，第五例见 2026-12-16 勘察）。

为什么要有这条（`docs/PKG40-SOURCE-CLOSURE-2026-12-16.md` 记的是同一族的第四次）：
  40 的源清单在 05/50/D0 的 build.py 里手抄过四份，每加一条源就漏一次，症状一律是
  「链接期 undefined：stfs_meta_xxx」。`linux-driver/libsrc.manifest` 是**第五份手抄**：
  它停在 2026-11 中旬的闭包，到 2026-12-16 已经缺 11 个源（t20 实测 modpost 40 个 undefined）。

本判据的口径（只认外部事实，不认清单自报）：
  ① **清单里的每个路径都必须存在**（typo / 源被挪走 ⇒ 红）；
  ② **清单里每个 .c 的真调用都必须有定义处，且那个定义处也在清单里**（缺 ⇒ 红，并点名谁缺）。

做法（近似但可解释，注释与字符串先剥掉；不猜宏，宏由头文件收集）：
  · 定义 = 包目录（05/20/30/40/50/60/70/80/90/D0/A0）里顶格的函数定义行；
  · 引用 = 清单内 .c 的 `name(`；
  · 排除：C 关键字、任一头文件里的 `#define`、同一文件自己的 static。

用法：
  python3 verify/check_manifest_closure.py            # 正式判定（exit 0 = 闭包完整）
  python3 verify/check_manifest_closure.py --self-test # 有牙自检（四条样本）
  python3 verify/check_manifest_closure.py --list      # 只打印闭包现状，不判
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
DRV = REPO / "linux-driver"
MANIFEST = DRV / "libsrc.manifest"
PKG_DIRS = [
    "05-API装配层", "20-兼容层与安全路径", "30-存储抽象层", "40-元数据引擎",
    "50-日志体系与恢复", "60-跨文件区", "70-文件块与分配", "80-翻译层与热缓存",
    "90-程序文件夹优化", "D0-卷与分区管理", "A0-Windows集成层",
]
KEYWORDS = {
    "if", "for", "while", "switch", "return", "sizeof", "do", "else", "case",
    "defined", "typeof", "_Static_assert", "static_assert",
}


def strip_comments(text: str) -> str:
    """去掉 /* */、//、字符串与字符常量（保留换行，行号不漂）。"""
    out: list[str] = []
    i, n, state = 0, len(text), None
    while i < n:
        c = text[i]
        if state is None:
            if c == "/" and i + 1 < n and text[i + 1] == "*":
                state, i = "block", i + 2
                out.append(" ")
            elif c == "/" and i + 1 < n and text[i + 1] == "/":
                state, i = "line", i + 2
                out.append(" ")
            elif c in "\"'":
                state = "str" if c == '"' else "chr"
                out.append(c)
                i += 1
            else:
                out.append(c)
                i += 1
        elif state == "block":
            if c == "*" and i + 1 < n and text[i + 1] == "/":
                state, i = None, i + 2
            else:
                if c == "\n":
                    out.append("\n")
                i += 1
        elif state == "line":
            if c == "\n":
                state = None
                out.append("\n")
            i += 1
        else:  # str / chr
            if c == "\\":
                out.append(text[i:i + 2])
                i += 2
                continue
            if (state == "str" and c == '"') or (state == "chr" and c == "'"):
                state = None
            out.append(c)
            i += 1
    return "".join(out)


_cache: dict[Path, str] = {}


def read_clean(path: Path) -> str:
    if path not in _cache:
        _cache[path] = strip_comments(path.read_text(encoding="utf-8", errors="replace"))
    return _cache[path]


def package_files(suffix: str) -> list[Path]:
    out: list[Path] = []
    for pkg in PKG_DIRS:
        base = REPO / pkg
        if not base.is_dir():
            continue
        for p in sorted(base.rglob("*" + suffix)):
            parts = [x.lower() for x in p.parts]
            if "test" in parts or "build" in parts or "__pycache__" in parts:
                continue
            out.append(p)
    return out


DEF_RE = re.compile(
    r"^(?:static\s+|inline\s+|const\s+|extern\s+)*"
    r"[A-Za-z_][A-Za-z0-9_]*[\s\*]+(?:\*\s*)?"
    r"([A-Za-z_][A-Za-z0-9_]*)\s*\(",
    re.M,
)
CALL_RE = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(")


def load_manifest() -> list[str]:
    rels: list[str] = []
    for raw in MANIFEST.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        rels.append(line.replace("\\", "/"))
    return rels


def collect_defs() -> tuple[dict[str, str], set[str], dict[str, set[str]]]:
    """(符号 → 定义处相对路径, 宏名, 每个文件自己的 static 符号)。"""
    defs: dict[str, str] = {}
    macros: set[str] = set()
    statics: dict[str, set[str]] = {}
    for p in package_files(".h"):
        for m in re.finditer(r"^#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)", read_clean(p), re.M):
            macros.add(m.group(1))
    for p in package_files(".c"):
        text = read_clean(p)
        rel = p.relative_to(REPO).as_posix()
        for m in DEF_RE.finditer(text):
            sym = m.group(1)
            if sym in KEYWORDS:
                continue
            ls = text.rfind("\n", 0, m.start()) + 1
            le = text.find("\n", m.end())
            if text[ls:le if le > 0 else len(text)].rstrip().endswith(";"):
                continue  # 声明，不是定义
            defs.setdefault(sym, rel)
        statics[rel] = set(
            m.group(1)
            for m in re.finditer(r"^static\s+.*?\b([A-Za-z_][A-Za-z0-9_]*)\s*\(", text, re.M)
        )
    return defs, macros, statics


def analyze(cx: dict[str, str], macros: set[str], statics: dict[str, set[str]],
            rels: list[str]) -> tuple[dict[str, list[tuple[str, str, int]]], list[str]]:
    """返回 (缺源 → [(符号, 调用处, 行)], 清单里不存在的路径)。"""
    present = set(rels)
    absent = [r for r in rels if not (REPO / r).is_file()]
    missing: dict[str, list[tuple[str, str, int]]] = {}
    for rel in rels:
        p = REPO / rel
        if not p.is_file():
            continue
        for lineno, line in enumerate(read_clean(p).splitlines(), 1):
            for m in CALL_RE.finditer(line):
                sym = m.group(1)
                if sym in KEYWORDS or sym in macros:
                    continue
                where = cx.get(sym)
                if where is None or where in present:
                    continue
                if sym in statics.get(rel, set()):
                    continue
                missing.setdefault(where, []).append((sym, rel, lineno))
    return missing, absent


def report(cx, macros, statics, rels) -> int:
    missing, absent = analyze(cx, macros, statics, rels)
    print(f"清单 {len(rels)} 条库源；缺文件 {len(absent)} 个；缺闭包 {len(missing)} 个源")
    for a in absent:
        print(f"  [缺文件] {a}（清单里写着，仓库里没有）")
    total = 0
    for where in sorted(missing):
        syms = sorted({s for s, _, _ in missing[where]})
        total += len(syms)
        print(f"  [缺闭包] {where}  ({len(syms)} 个符号)")
        for s in syms:
            r, line = next((r, l) for ss, r, l in missing[where] if ss == s)
            print(f"            {s}  <- {r}:{line}")
    print(f"闭包外的符号合计 {total} 个")
    return 0 if (not missing and not absent) else 1


def self_test() -> int:
    cx, macros, statics = collect_defs()
    rels = load_manifest()
    fails = 0

    def check(cond: bool, what: str) -> None:
        nonlocal fails
        print(("  ok   " if cond else "  FAIL ") + what)
        if not cond:
            fails += 1

    missing, absent = analyze(cx, macros, statics, rels)
    check(not absent, "正例：清单里的路径都真实存在")
    check(not missing, f"正例：清单闭包完整（当前 {len(rels)} 条）")

    # 负对照 A：从清单里删掉一条**被别的源调用**的源 ⇒ 必须红，并点名它
    victim = None
    for rel in rels:
        if rel.startswith("40-元数据引擎/") and rel.endswith("lock.c"):
            victim = rel
            break
    if victim is None:
        victim = rels[-1]
    dropped = [r for r in rels if r != victim]
    miss2, _ = analyze(cx, macros, statics, dropped)
    check(bool(miss2), f"负对照 A：删掉 {victim} ⇒ 判据变红（有牙）")
    if miss2:
        named = ", ".join(sorted(miss2))
        print(f"         （点名：{named}）")

    # 负对照 B：清单里写一个不存在的路径 ⇒ 必须点名缺文件
    bogus = rels + ["40-元数据引擎/__no_such_source__.c"]
    _, absent2 = analyze(cx, macros, statics, bogus)
    check(len(absent2) == 1, "负对照 B：清单里写不存在的路径 ⇒ 报「缺文件」（有牙）")

    print()
    print(f"==== manifest 闭包自测：通过 {4 - fails}，失败 {fails} ====")
    return 0 if fails == 0 else 1


def main() -> int:
    if "--self-test" in sys.argv:
        return self_test()
    cx, macros, statics = collect_defs()
    rels = load_manifest()
    rc = report(cx, macros, statics, rels)
    if "--list" in sys.argv:
        return 0
    if rc != 0:
        print("\n⇒ 修法：把上面点名的源补进 libsrc.manifest（按包分组，注释只许整行 `#`）。")
        print("  更好的修法：t20_build.sh 由各包 SPEC.sources 生成清单，让这条判据永远不需要红。")
    return rc


if __name__ == "__main__":
    sys.exit(main())
