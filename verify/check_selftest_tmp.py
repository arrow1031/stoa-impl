#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_selftest_tmp.py —— 「临时目录必须走 `verify/_tmpdir.py`」的**机器判据**。

为什么要有这条（Lead 2026-11-12 定）：把 26 处 `tempfile` 改成共享助手只是一次性清理，
**下次有人新写一个又漏**。判据必须能把"这一类"表达出来：
  全仓 `.py` 里 `tempfile.TemporaryDirectory(` / `tempfile.mkdtemp(`（含 `import tempfile as X`、
  `from tempfile import mkdtemp`）**只许出现在 `verify/_tmpdir.py` 里**，其它地方 ⇒ 红。

口径（别放宽）：
  · 只认**代码 token**（`tokenize`）：注释、docstring 里提到这些名字**不算**（散文 ≠ 调用）；
  · `mkstemp` **不在**本条范围内：它建的是文件（0600 文件在受限令牌下可用），不是 0700 目录；
  · 新增用法请改 `verify/_tmpdir.py`，不要在调用点自己造。

用法
----
    python verify/check_selftest_tmp.py               # 全仓普查（有违规 ⇒ 退出码 1）
    python verify/check_selftest_tmp.py --self-test    # 判据自检（造违规必须被抓）
"""
from __future__ import annotations

import argparse
import io
import re
import sys
import tokenize
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SKIP_PARTS = ("build", "zig-cache", ".git", "__pycache__", ".link-smoke", ".coexist")

#: 唯一允许出现这些调用的文件（仓根相对路径）
ALLOWED = {"verify/_tmpdir.py"}

#: 受管的目录型 API（`mkstemp` 不在其中：那是文件）
DIR_API = ("TemporaryDirectory", "mkdtemp")


def _skipped(p: Path) -> bool:
    try:
        rel = p.relative_to(REPO)
    except ValueError:
        rel = p
    return any(any(s in part for s in SKIP_PARTS) for part in rel.parts[:-1])


def violations_in(text: str) -> list[tuple[int, str]]:
    """返回 [(行号, 命中形态)]。**只看代码 token**：注释/docstring 里的名字不算。"""
    try:
        toks = [t for t in tokenize.generate_tokens(io.StringIO(text).readline)
                if t.type not in (tokenize.COMMENT, tokenize.NL, tokenize.NEWLINE,
                                  tokenize.INDENT, tokenize.DEDENT, tokenize.ENCODING)]
    except (tokenize.TokenError, IndentationError):
        return []
    mod_alias = {"tempfile"}          # `import tempfile` / `import tempfile as X`
    from_imported: set[str] = set()   # `from tempfile import mkdtemp`
    hits: list[tuple[int, str]] = []
    i = 0
    while i < len(toks):
        t = toks[i]
        if t.type == tokenize.NAME and t.string == "import":
            j = i + 1
            if j < len(toks) and toks[j].string == "tempfile":
                if j + 2 < len(toks) and toks[j + 1].string == "as":
                    mod_alias.add(toks[j + 2].string)
        if t.type == tokenize.NAME and t.string == "from":
            if i + 1 < len(toks) and toks[i + 1].string == "tempfile":
                k = i + 2
                while k < len(toks) and toks[k].string != "import":
                    k += 1
                k += 1
                while k < len(toks) and k < i + 10 and toks[k].string != ";":
                    nm = toks[k].string
                    if nm in DIR_API:
                        from_imported.add(nm)
                    k += 1
        # 形态一：<tempfile|alias> . <API>
        if (t.type == tokenize.NAME and t.string in mod_alias and i + 2 < len(toks)
                and toks[i + 1].string == "." and toks[i + 2].string in DIR_API):
            hits.append((t.start[0], f"{t.string}.{toks[i + 2].string}("))
            i += 3
            continue
        # 形态二：from-import 之后裸调 <API>(  —— 只认紧跟 "(" 的那种，防同名变量误报
        if (t.type == tokenize.NAME and t.string in from_imported and i + 1 < len(toks)
                and toks[i + 1].string == "("):
            hits.append((t.start[0], f"{t.string}("))
            i += 2
            continue
        i += 1
    return hits


#: `import _tmpdir` 的文件必须自带**同一种自举**（Lead 2026-11-13 派单）。
#: 为什么：`import _tmpdir` 只在"脚本目录恰好是 sys.path[0]"时成立；被 `runpy` / 别的包装器
#: 从别处调用就 `ModuleNotFoundError` —— 这类"只在某种跑法下才炸"的缺陷靠人记不住，
#: 而且它会让**别人的包装器**替我们踩坑（drv-win 已经被咬过一次）。
#: 两种合法自举：`verify/` 内的脚本用前者；仓外脚本（深度不同）用后者（向上找到含 verify/_tmpdir.py 的根）。
BOOTSTRAP_FORMS = (
    "sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))",
    'sys.path.insert(0, str(_root / "verify"))',
)


def scan_bootstrap(root: Path) -> list[str]:
    """扫 `verify/*.py` 里 `import _tmpdir` 却**没有**统一自举的文件。"""
    out: list[str] = []
    # **全仓**扫（不只 verify/）：仓外脚本（`A0/test/…`、`linux-driver/verify/…`、`windows-driver/test/…`）
    # 也会 `import _tmpdir`，它们的自举同样必须成立 —— 只扫 verify/ 等于给自己造盲区（Lead 2026-11-13）。
    for p in sorted(root.rglob("*.py")):
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        if not re.search(r"(?m)^import _tmpdir\b", text):
            continue
        if any(any(s in part for s in SKIP_PARTS) for part in p.relative_to(root).parts[:-1]):
            continue
        if not any(form in text for form in BOOTSTRAP_FORMS):
            out.append(f"{p.relative_to(root).as_posix()}  `import _tmpdir` 但没有统一自举"
                       f"（缺任一合法自举：{BOOTSTRAP_FORMS[0]} 或 {BOOTSTRAP_FORMS[1]}）")
    return out


def scan(root: Path) -> list[str]:
    out = []
    for p in sorted(root.rglob("*.py")):
        if not p.is_file() or _skipped(p):
            continue
        rel = p.relative_to(root).as_posix()
        if rel in ALLOWED:
            continue
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for ln, form in violations_in(text):
            out.append(f"{rel}:{ln}  {form}")
    return out


def self_test() -> int:
    """有牙：造违规必须被抓；助手自己豁免；散文提到不算；alias 也要抓。"""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import _tmpdir

    ok_n, bad_n = 0, 0

    def chk(cond: bool, label: str, detail: str = "") -> None:
        nonlocal ok_n, bad_n
        if cond:
            ok_n += 1
            print(f"  OK    {label}")
        else:
            bad_n += 1
            print(f"  FAIL  {label}  —— {detail}")

    d, why = _tmpdir.try_mk_tmpdir("tmpcheck-")
    if d is None:
        return _tmpdir.report_unavailable("check_selftest_tmp 自检", why)
    try:
        (d / "verify").mkdir()
        (d / "verify" / "_tmpdir.py").write_text(
            "import tempfile\nD = tempfile.mkdtemp(prefix='x')\n", encoding="utf-8")
        (d / "verify" / "bad_dir.py").write_text(
            "import tempfile\nwith tempfile.TemporaryDirectory() as td:\n    pass\n",
            encoding="utf-8")
        (d / "verify" / "bad_from.py").write_text(
            "from tempfile import mkdtemp\ntmp = mkdtemp()\n", encoding="utf-8")
        (d / "verify" / "bad_alias.py").write_text(
            "import tempfile as tf\ntmp = tf.mkdtemp()\n", encoding="utf-8")
        (d / "verify" / "ok_doc.py").write_text(
            chr(39) * 3 + "这里只是散文：别用 tempfile.TemporaryDirectory()。" + chr(39) * 3,
            encoding="utf-8")
        (d / "verify" / "ok_mkstemp.py").write_text(
            "import tempfile\nfd, p = tempfile.mkstemp(suffix='.img')\n", encoding="utf-8")
        got = scan(d)
        chk(not any("verify/_tmpdir.py" in x for x in got),
            "正例：助手自己出现 mkdtemp ⇒ 豁免（唯一合法处）", str(got))
        chk(any("bad_dir.py" in x for x in got),
            "负对照：`tempfile.TemporaryDirectory(` ⇒ 被抓", str(got))
        chk(any("bad_from.py" in x for x in got),
            "负对照：`from tempfile import mkdtemp` 后裸调 ⇒ 被抓", str(got))
        chk(any("bad_alias.py" in x for x in got),
            "负对照：`import tempfile as tf` 的别名调用 ⇒ 被抓", str(got))
        chk(not any("ok_doc.py" in x for x in got),
            "正例：只在 docstring 里提到 ⇒ 不抓（散文 ≠ 调用）", str(got))
        chk(not any("ok_mkstemp.py" in x for x in got),
            "正例：`mkstemp`（建文件）不在本条范围 ⇒ 不抓", str(got))
        # ---- 自举判据：`import _tmpdir` 缺自举 ⇒ 必须红（Lead 2026-11-13）----
        (d / "verify" / "no_boot.py").write_text("import _tmpdir\nprint(1)\n", encoding="utf-8")
        (d / "verify" / "has_boot.py").write_text(
            "import sys as _sys\nimport pathlib as _pl\n"
            "_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))\n"
            "import _tmpdir\nprint(2)\n", encoding="utf-8")
        boot_bad = scan_bootstrap(d)
        chk(any("no_boot.py" in x for x in boot_bad),
            "负对照：`import _tmpdir` 但没统一自举 ⇒ 被抓（runpy/包装器下会 ModuleNotFoundError）",
            str(boot_bad))
        chk(not any("has_boot.py" in x for x in boot_bad),
            "正例：带统一自举 ⇒ 不抓", str(boot_bad))
    finally:
        import shutil
        shutil.rmtree(d, ignore_errors=True)
    print(f"  —— check_selftest_tmp 判据自检：通过 {ok_n}，失败 {bad_n}")
    return 0 if bad_n == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--root", default=str(REPO))
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    root = Path(a.root).resolve()
    got = scan(root)
    boot = scan_bootstrap(root)
    if boot:
        print(f"=== `import _tmpdir` 缺统一自举：{len(boot)} 处（Lead 2026-11-13）===")
        for x in boot:
            print("  " + x)
        got = got + boot
    if got:
        print(f"=== 临时目录越界：{len(got)} 处（只许出现在 verify/_tmpdir.py）===")
        for x in got:
            print("  " + x)
        print("处置：改成 `from _tmpdir import tmpdir, mk_tmpdir`（verify/ 下的脚本可直接 import；")
        print("      仓外目录的脚本先 sys.path.insert 到 <repo>/verify）。别在调用点自己造 0700 目录。")
        return 1
    print("=== 临时目录口径：0 处越界（全部走 verify/_tmpdir.py）===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
