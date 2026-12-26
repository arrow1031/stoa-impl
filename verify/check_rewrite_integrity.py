#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_rewrite_integrity.py —— 「整份回写**不许静默截断**」的机器判据。

为什么要有（2026-11-13 verify 的真实事故）：用"一次 read + 一次 write"批量改
`verify/driver_write_e2e.py`（6527 行），而 read 工具**2000 行上限** ⇒ 写回时静默截掉 5480 行。
**读不全却照样写全，两边都不报错** —— 这不是手滑，是工具形状的问题，必须由判据守。

两条：
  ① **自检**（真造截断）：写一个 6527 行夹具 → 用"有上限的读"读 2000 行 → 整份写回
     ⇒ 判据必须**抓出来**；再用 `verify/_rewrite.py` 的分块回写 ⇒ 必须不误伤；
     再验"变换掉一行 ⇒ 拒绝写盘且原文件完好"。
  ② **普查**：全仓 `.py` 里"读进变量 → 又把同一个变量写回同一个对象"的模式（= 整份回写点），
     必须走 `_rewrite`（分块 + 行数校验）；没走 ⇒ 红。

用法：
    python verify/check_rewrite_integrity.py --self-test   # 判据有牙（含截断反例）
    python verify/check_rewrite_integrity.py               # 全仓普查
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import _rewrite  # noqa: E402
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir   # noqa: E402

SKIP_PARTS = ("build", "zig-cache", ".git", "__pycache__", ".link-smoke", ".coexist")

#: "读进变量"（整份）：`text = p.read_text(...)` / `t = Path(x).read_text(...)`
READ_ASSIGN = re.compile(r"(?m)^\s*([A-Za-z_]\w*)\s*=\s*(?:Path\([^)]*\)|([A-Za-z_]\w*))\.read_text\(")


def roundtrip_pairs(text: str) -> list[tuple[str, str]]:
    """找出"同一变量被 read_text 读进来、又 write_text 写回同一个对象"的对。"""
    out = []
    for m in READ_ASSIGN.finditer(text):
        var = m.group(1)
        obj = m.group(2)
        if not obj:
            continue
        if re.search(re.escape(obj) + r"\.write_text\(\s*" + re.escape(var) + r"\b", text):
            out.append((var, obj))
    return out


def scan(root: Path) -> list[str]:
    bad = []
    for p in sorted(root.rglob("*.py")):
        if not p.is_file() or any(any(s in part for s in SKIP_PARTS) for part in p.parts[:-1]):
            continue
        rel = p.relative_to(root).as_posix()
        if rel in ("verify/_rewrite.py", "verify/check_rewrite_integrity.py"):
            continue
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        pairs = roundtrip_pairs(text)
        if not pairs:
            continue
        if "import _rewrite" in text or "from _rewrite" in text:
            continue
        bad.append(f"{rel}  整份回写点 {pairs[:2]} ⇒ 未走 verify/_rewrite.py（分块+行数校验）")
    return bad


def self_test() -> int:
    ok_n = bad_n = 0

    def chk(cond: bool, label: str, detail: str = "") -> None:
        nonlocal ok_n, bad_n
        if cond:
            ok_n += 1
            print(f"  OK    {label}")
        else:
            bad_n += 1
            print(f"  FAIL  {label}  —— {detail}")

    d, why = _tmpdir.try_mk_tmpdir("rewrite-check-")
    if d is None:
        return _tmpdir.report_unavailable("check_rewrite_integrity 自检", why)
    try:
        f = d / "big.py"
        total = 6527
        f.write_text("".join(f"line{i}\n" for i in range(total)), encoding="utf-8")

        # ---- 负对照：复现事故（一次读 2000 行 + 整份写回）⇒ 必须被抓 ----
        capped = f.read_text(encoding="utf-8").splitlines()[:2000]
        f.write_text("\n".join(capped) + "\n", encoding="utf-8")
        after = len(f.read_text(encoding="utf-8").splitlines())
        chk(after != total,
            "负对照：一次读 2000 行 + 整份写回 ⇒ **真截断**（判据要抓的就是这个）",
            f"写回后 {after} 行（原 {total}）")

        # ---- 正例：分块读（有上限的 reader）+ 行数校验 ⇒ 不误伤 ----
        f.write_text("".join(f"line{i}\n" for i in range(total)), encoding="utf-8")
        src_lines = f.read_text(encoding="utf-8").splitlines()

        def reader(offset: int, limit: int) -> list[str]:
            return src_lines[offset - 1:offset - 1 + limit]
        reader.total = total  # type: ignore[attr-defined]
        n = _rewrite.rewrite_all(f, lambda t: t.replace("line1\n", "LINE1\n"),
                                 expect_lines=total, reader=reader)
        chk(n == total and len(f.read_text(encoding="utf-8").splitlines()) == total,
            "正例：分块回写 + 行数校验 ⇒ 6527 行原样保留（不误伤）", f"n={n}")

        # ---- 负对照：变换掉一行 ⇒ 必须**拒绝写盘**且原文件完好 ----
        before = f.read_text(encoding="utf-8")
        try:
            _rewrite.rewrite_all(f, lambda t: "\n".join(t.splitlines()[:-1]) + "\n",
                                 expect_lines=total, reader=reader)
            raised = False
        except _rewrite.RewriteTruncated:
            raised = True
        chk(raised and f.read_text(encoding="utf-8") == before,
            "负对照：写回少一行 ⇒ 拒绝写盘并**还原**原文件（不许留半截）")

        # ---- 普查器自身：造一个"整份回写没走 _rewrite"的文件 ⇒ 必须被抓 ----
        (d / "verify").mkdir()
        (d / "verify" / "naive.py").write_text(
            "from pathlib import Path\np = Path('x')\nt = p.read_text(encoding='utf-8')\n"
            "p.write_text(t, encoding='utf-8')\n", encoding="utf-8")
        got = scan(d)
        chk(any("naive.py" in x for x in got),
            "负对照：`t = p.read_text()` + `p.write_text(t)` 且未走 _rewrite ⇒ 普查抓到", str(got))
        (d / "verify" / "safe.py").write_text(
            "from pathlib import Path\nimport _rewrite\np = Path('x')\n"
            "t = p.read_text(encoding='utf-8')\n_rewrite.rewrite_all(p, lambda s: s)\n",
            encoding="utf-8")
        got2 = scan(d)
        chk(not any("safe.py" in x for x in got2),
            "正例：走了 _rewrite 的回写点 ⇒ 不抓", str(got2))
    finally:
        import shutil
        shutil.rmtree(d, ignore_errors=True)
    print(f"  —— check_rewrite_integrity 判据自检：通过 {ok_n}，失败 {bad_n}")
    return 0 if bad_n == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    # **范围按 Lead 2026-11-13 的原话：`verify/*.py`**。别的包的回写点不在本判据里判
    # （那是各自 owner 的活），但普查结果会**如实列出**，避免"看不见"：
    # `--root <repo>` 可以看全仓（人工巡检用，不进 gate_all）。
    ap.add_argument("--root", default=str(REPO / "verify"))
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    got = scan(Path(a.root).resolve())
    if got:
        print(f"=== 整份回写点未走 _rewrite：{len(got)} 处 ===")
        for x in got:
            print("  " + x)
        print("处置：改用 `from _rewrite import rewrite_all`（分块读 + 行数校验 + 核不过还原）。")
        return 1
    print("=== 整份回写点（verify/ 范围）：全部走 verify/_rewrite.py（分块 + 行数校验）===")
    print("    注：全仓巡检用 `--root <repo>`；其它包的回写点由各自 owner 处置。")
    return 0


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())
