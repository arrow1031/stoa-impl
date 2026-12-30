#!/usr/bin/env python3
"""quality_scan.py —— 机械质量扫描：抓"声称完成但没有对应用例 / 留痕缺失"。

为什么需要（对应本项目真话三条）：
  * **"要求了却没做，不许静默跳过"**：如果 `FREEZE.md`/`README.md` 把某条 AC 标成 `[x]`，
    却在该包的测试源里找不到对应的用例函数，那这条"完成"就是**纸面完成**。
    机器应该能看见它 —— 本脚本就是那台机器。
  * **"一个不会失败的自检等于没有自检"**：标 `[x]` 的 AC 必须至少能找到**一个**用例名，
    且该包测试文件里应出现"负对照/反向"类断言（启发式提示，不直接判红）。
  * **冻结记录的形式纪律**：`FREEZE.md` 第一节必须是 §0 冻结次序；不许写"当前指针"哈希
    （指针以父仓 gitlink 为准）。

判红（exit 1）：
  Q1 `FREEZE.md` 缺失，或没有 §0 冻结次序节。
  Q2 `[x]` 的 AC 找不到用例（<包>/test/*.c 里既无 `ac<xx>_<n>` 形态，也无该 AC id 字面量）。
  Q3 `FREEZE.md` 出现"当前指针"后紧跟 7~40 位十六进制哈希（违反"不写当前指针"）。
判黄（提示，不影响退出码）：
  Q4 标 `[x]` 的包测试里没有出现"负对照 / 反向 / 不通过 / 应该失败"类字样。
  Q5 `README.md` 里的检查数（N 项检查）与 `test_main.c` 里的断言宏数量级差异过大。

用法：
    python verify/quality_scan.py            # 扫描全部包
    python verify/quality_scan.py --only 50
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir
import stfs_pkg as _pkg  # noqa: E402  —— 实现包发现的唯一权威（is_pkg_dir / iter_pkg_dirs）

ROOT = Path(__file__).resolve().parent.parent

# Windows 控制台默认 GBK：打印中文时可能 UnicodeEncodeError 崩掉扫描器本身。统一 UTF-8。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

AC_IN_FREEZE = re.compile(r"`?(AC-([0-9A-Za-z]+)\.([0-9]+))`?")
HASH_AFTER_POINTER = re.compile(r"当前指针[^\n]{0,40}?\b[0-9a-f]{7,40}\b")
NEG_HINTS = ("负对照", "反向", "应该失败", "必须失败", "不可", "reject", "negative", "fail")
CHECK_COUNT = re.compile(r"(\d+)\s*项检查")
def packages(only: str | None) -> list[Path]:
    out = []
    for p in sorted(ROOT.iterdir()):
        # 与 run_all.py / gate_all.py **同一套包发现规则**（唯一权威 stfs_pkg.is_pkg_dir）：
        # 命名匹配 `^(?:\d{2}|[A-D]0)-` 且未登记为独立原型。曾经这里只认数字前缀 ⇒
        # **B0 被漏扫**（"门禁覆盖不到"比"没有门禁"更危险）。
        if not _pkg.is_pkg_dir(p):
            continue
        if only and not p.name.startswith(only):
            continue
        if (p / "test").is_dir() or (p / "FREEZE.md").exists():
            out.append(p)
    return out


def read(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def test_sources(pkg: Path) -> str:
    """该包的全部测试源（.c 与 .py 都算）。

    为什么要含 .py：有些包的关键验收在 **Python 器具**里（如 `B0` 的 `test/qemu_ovmf.py`
    才是真固件判据、`test/static_checks.py` 是调用图判据）。只扫 `.c` 会把它们判成"纸面完成"。
    """
    test_dir = pkg / "test"
    if not test_dir.is_dir():
        return ""
    out = []
    for pat in ("*.c", "*.py"):
        out.extend(read(f) for f in sorted(test_dir.rglob(pat)))
    return "\n".join(out)


# 在 AC 行里"点名"的候选证据标识：`file::name`、`name()`、`name.py`
EVIDENCE_RE = re.compile(r"(?:[A-Za-z0-9_./\\-]+::)?([A-Za-z_][A-Za-z0-9_]{2,})\s*\(\)"
                         r"|([A-Za-z_][A-Za-z0-9_]*\.py)")


def named_evidence(row: str) -> list[str]:
    names: list[str] = []
    for m in EVIDENCE_RE.finditer(row):
        name = m.group(1) or m.group(2) or ""
        if name:
            names.append(name)
    return names


def claimed_acs_rows(doc: str, window: int = 14) -> dict[str, str]:
    """取"**这条 AC 被标为完成**"的行 → `{ac: 行原文}`。

    关键在**相邻性**：`[x]` 必须与 AC 编号挨着（表格 `| AC-50.5 | [x] |` 或行内 `AC-50.5 [x]`）。
    反例（真实误报，已修）：散文句"`AC-50.8`/`AC-50.10`/`AC-50.13` 未具备，其余 9 条 [x]"
    曾被当成"这三条也标了 [x]"⇒ 扫描器必须按**距离**判定，而不是"同一行出现过 [x]"。
    """
    rows: dict[str, str] = {}
    for line in doc.splitlines():
        low = line.lower()
        idx = low.find("[x]")
        while idx != -1:
            for m in AC_IN_FREEZE.finditer(line):
                if abs(m.start() - idx) <= window:
                    rows[m.group(1)] = line
            idx = low.find("[x]", idx + 1)
    return rows


def claimed_acs(doc: str) -> set[str]:
    """只要 AC 编号集合（自检与统计用）。"""
    return set(claimed_acs_rows(doc))


def self_test() -> int:
    """自检：**故意造出违规**，确认检测器真的会红。

    为什么必须有：一个从不报警的扫描器等于没有扫描器（本项目真话第一条）。
    这里用合成文本直接调用各检测规则，不碰仓库文件。
    """
    cases: list[tuple[str, bool, str]] = []

    # 1) 声称完成但无用例 → Q2 必须抓到
    claimed = claimed_acs("| 项 | 状态 |\n| :-- | :-- |\n| AC-99.1 | [x] | 做了 |\n")
    cases.append(("表格里 [x] 的 AC 能被识别", "AC-99.1" in claimed, f"claimed={sorted(claimed)}"))
    fake_src = "void test_something(void) { }"
    hit = not any(f.lower() in fake_src.lower() for f in ("ac99_1", "ac-99.1"))
    cases.append(("无用例时判红条件成立", hit, "应判红"))

    # 2) 「当前指针」后跟哈希 → Q3 必须抓到
    m = HASH_AFTER_POINTER.search("| 当前指针 | `9d9d92b`（父仓 gitlink） |")
    cases.append(("当前指针哈希被 Q3 抓到", m is not None, f"match={m.group(0) if m else None}"))

    # 3) 缺 §0 冻结次序 → Q1 必须抓到；且要认 `## §0` 这种写法
    no_sec0 = "# 包 20 冻结记录\n\n## 1. 冻结基准\n"
    cases.append(("缺 §0 时判红条件成立", not has_sec0_first(no_sec0)[0], "应判红"))
    with_sec0 = "# 包 20 冻结记录\n\n## 0. 冻结次序（先看这段）\n"
    cases.append(("规范写法 `## 0. 冻结次序` 通过", has_sec0_first(with_sec0)[0], "应通过"))
    with_sec0b = "## §0 冻结次序\n"
    cases.append(("`## §0 冻结次序` 也要通过（原判据在此误判 ⇒ 模型空转）",
                  has_sec0_first(with_sec0b)[0], "应通过"))
    late_sec0 = "# 包 X\n\n## 1. 冻结基准\n\n## 0. 冻结次序\n"
    cases.append(("§0 排在后面不算（纪律的本意是「先看这段」）",
                  not has_sec0_first(late_sec0)[0], "应判红"))

    # 4) 行内写法 `AC-20.7 [x]` 也要能识别
    inline = claimed_acs("- AC-20.7 [x] 降级可见\n")
    cases.append(("行内 [x] 写法能被识别", "AC-20.7" in inline, f"claimed={sorted(inline)}"))

    # 5) **散文行不许误判**（真实误报）：远处出现的 [x] 不能算作这些 AC 的完成标记
    prose = claimed_acs("`AC-50.8` / `AC-50.10` / `AC-50.13` 未具备；其余 9 条 [x]\n")
    cases.append(("散文行的远处 [x] 不误判", not prose, f"claimed={sorted(prose)}"))

    # 6) 表格行仍然要认
    table = claimed_acs("| `AC-50.5` | [x] | 本批 |\n")
    cases.append(("表格行 [x] 仍被识别", "AC-50.5" in table, f"claimed={sorted(table)}"))

    # 7) BOM 检查必须有牙（合成一个带 BOM 的文件）
    import tempfile
    with _tmpdir.tmpdir() as td:
        d = Path(td)
        (d / "clean.py").write_text("print(1)\n", encoding="utf-8")
        (d / "bom.py").write_bytes(b"\xef\xbb\xbf" + b"print(1)\n")
        got = files_with_bom(d)
        cases.append(("Q6 抓到带 BOM 的文件、不误报干净的",
                      got == ["bom.py"], f"got={got}"))

    bad = [(n, d) for n, ok, d in cases if not ok]
    print("==== quality_scan 自检 ====")
    for name, ok, detail in cases:
        print(f"  {'OK  ' if ok else 'FAIL'} {name}   （{detail}）")
    print(f"\n{len(cases)} 例：通过 {len(cases) - len(bad)}，失败 {len(bad)}")
    if bad:
        print("==> 检测器**没有牙**，先修它再用它判别人。")
        return 1
    print("==> 检测器有牙（能抓到合成的违规）。")
    return 0


def has_sec0_first(freeze_text: str) -> tuple[bool, str]:
    """判"**第一个二级标题就是 §0 冻结次序**"（项目纪律的本意，不只是"存在 §0"）。

    返回 (是否通过, 说明)。**为什么值得较真**：`FREEZE.md` §0 冻结次序是给下游看的
    "先看这段"，它排在后面等于没有。判据要容忍几种常见写法（实测踩过的）：
      `## 0. 冻结次序（先看这段）`（20/50 的规范写法）
      `## §0 冻结次序`（包 70 的商汤闭环这么写 —— 原判据只认 `0[.\\s]`，把它误判成"缺失"，
       于是模型在"猜规则"里空转，**把推理过程写进了文件**）
    """
    h2 = [ln.strip() for ln in freeze_text.splitlines() if ln.strip().startswith("## ")]
    if not h2:
        return False, "没有二级标题"
    body = h2[0][3:].strip()
    ok = bool(re.match(r"^(?:§\s*)?(?:0|零)\s*[\.\s、\)：:）]?", body)) or \
        ("冻结次序" in body and re.search(r"(?:§\s*)?(?:0|零)", body))
    return (True, body) if ok else (False, f"第一个二级标题是 `{h2[0]}`")


def files_with_bom(root: Path) -> list[str]:
    """列出带 UTF-8 BOM 的文本文件。

    **为什么判红**：实测踩过两次——PowerShell 的 `Set-Content -Encoding UTF8` 会写 BOM；
    带 BOM 的脚本被 `exec(compile(path.read_text('utf-8'), ...))` 载入时直接报
    `SyntaxError: invalid non-printable character U+FEFF`（`50/verify_freeze.py` 当时就是这么红的）。
    编译器容忍 BOM，所以它**不会在编译阶段暴露**，只在"当文本读进来再编译"的路径上炸。
    """
    out: list[str] = []
    for p in sorted(root.rglob("*")):
        if not p.is_file() or any(x in p.parts for x in ("build", "__pycache__")):
            continue
        if p.suffix not in (".py", ".c", ".h", ".md"):
            continue
        try:
            if p.read_bytes().startswith(b"\xef\xbb\xbf"):
                out.append(p.relative_to(root).as_posix())
        except OSError:
            continue
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--only")
    ap.add_argument("--self-test", action="store_true", help="造合成违规验证检测器有牙")
    args = ap.parse_args()

    if args.self_test:
        return self_test()

    hard: list[str] = []
    soft: list[str] = []
    checked = 0

    for pkg in packages(args.only):
        freeze = pkg / "FREEZE.md"
        readme = pkg / "README.md"
        fz = read(freeze)
        rd = read(readme)
        src = test_sources(pkg)
        checked += 1

        # Q1 冻结记录形式
        if not freeze.exists():
            hard.append(f"Q1 {pkg.name}: 缺 FREEZE.md")
        else:
            ok0, why0 = has_sec0_first(fz)
            if not ok0:
                hard.append(f"Q1 {pkg.name}: FREEZE.md 的**第一个二级标题**必须是 §0 冻结次序"
                            f"（{why0}）。期望形如 `## 0. 冻结次序（先看这段）`"
                            f"（`## §0 冻结次序` 也认）——它是给下游的「先看这段」，排后面等于没有")

        # Q6 不许带 UTF-8 BOM（会让 exec(compile(...)) 报 U+FEFF）
        bom = files_with_bom(pkg)
        if bom:
            hard.append(f"Q6 {pkg.name}: 这些文件带 UTF-8 BOM（读成文本再编译会报 U+FEFF）："
                        f"{', '.join(bom)}—— 用无 BOM 的方式写（Python 写文件 / `Set-Content` 别用 UTF8）")

        # Q3 不许写"当前指针"哈希
        for m in HASH_AFTER_POINTER.finditer(fz):
            hard.append(f"Q3 {pkg.name}/FREEZE.md: 「当前指针」后出现哈希 —— {m.group(0)[:60]!r}"
                        f"（指针以父仓 gitlink 为准，不许写死）")

        # Q2 声称完成的 AC 必须有用例
        claimed_rows = claimed_acs_rows(fz) | claimed_acs_rows(rd)
        claimed = set(claimed_rows)
        lower_src = src.lower()
        for ac in sorted(claimed):
            pkg_no, item = ac.split(".")[0], ac.split(".")[1]
            forms = (f"ac{pkg_no}_{item}", f"ac_{pkg_no}_{item}", f"ac{pkg_no}.{item}",
                     ac.lower(), f"ac{pkg_no}{item}")
            if any(f.lower() in lower_src for f in forms):
                continue
            # 允许"点名真实存在的用例函数/脚本"（`::name`、`name()`、`name.py`）——
            # 这比强制 AC 编号命名更贴近实情，但**仍然有牙**：编造的名字在测试源里找不到。
            names = named_evidence(claimed_rows[ac])
            if names and any(n in src for n in names):
                continue
            hard.append(f"Q2 {pkg.name}: `{ac}` 标为完成，但 test/ 下找不到对应用例"
                        f"（找过 {'/'.join(forms)}"
                        + (f" 与点名 {names}" if names else "")
                        + "）—— 纸面完成？")

        # Q4/Q5 提示
        if claimed and src and not any(h in src for h in NEG_HINTS):
            soft.append(f"Q4 {pkg.name}: 标为完成的 AC 有 {len(claimed)} 条，但测试源里"
                        f"看不到「负对照/应该失败」类字样（用例可能没有牙）")
        counts = [int(m.group(1)) for m in CHECK_COUNT.finditer(rd)]
        if counts and src:
            approx = len(re.findall(r"\bCHECK\s*\(", src))
            if approx and max(counts) > 4 * approx:
                soft.append(f"Q5 {pkg.name}: README 声称 {max(counts)} 项检查，"
                            f"而测试里 CHECK( 约 {approx} 处（口径差异？）")

    print(f"==== 质量扫描（{checked} 个包） ====")
    if hard:
        print(f"\n判红 {len(hard)} 条：")
        for h in hard:
            print(f"  {h}")
    if soft:
        print(f"\n提示 {len(soft)} 条（不影响退出码）：")
        for s in soft:
            print(f"  {s}")
    if not hard and not soft:
        print("无发现。")
    print(f"\n结论：{'FAIL（有纸面完成或留痕缺失）' if hard else 'PASS'}")
    return 1 if hard else 0


if __name__ == "__main__":
    sys.exit(main())
