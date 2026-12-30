#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""orphan_criteria.py —— 「判据存在但**没人跑**」的机械普查（Lead 2026-11-12 任务 C）。

为什么要有：`test_kernel_types.c` 抄写头的防漂移判据**从来没被任何构建跑过**（05 的 SPEC.tests
里没有它），那些 STFS_STATIC_ASSERT 一次都没执行，而 CHANGELOG/PROGRESS 一直拿它当判据。
**"判据存在但没人跑"比没有判据更坏：它让人以为有。**

判据：一个"判据文件"（测试 / 校验脚本 / self-test）若在**其它任何**文本里都没被提到
（构建清单、门禁脚本、CI、别的测试），就记一笔。**fail-closed 只用于"找不到证据"，不用于"看起来像"**。
局限（如实）：这是**文本引用**判据，不是执行判据 —— 一个被提到但实际跑不到的文件它看不见；
反过来，动态拼名字的调用也可能漏判。所以它是"清单工具"，不是"通过证明"。

用法
----
    python verify/orphan_criteria.py               # 打印孤儿判据清单（有孤儿 ⇒ 退出码 1）
    python verify/orphan_criteria.py --self-test   # 判据自检（有牙：造一个孤儿必须被抓）
"""
from __future__ import annotations

import argparse
import ast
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

REPO = Path(__file__).resolve().parent.parent
#: 构建产物目录一律不算语料（注意 "build-arm"/"zig-cache" 这类名字，用子串判而不是等值判）
SKIP_PARTS = ("build", "zig-cache", ".git", "__pycache__", ".link-smoke", ".coexist")


def skipped(p: Path, root: Path) -> bool:
    """构建产物**目录**不算语料 —— **只判目录段，不判文件名**。

    F8（2026-11-12 实测）：旧实现对**每一段**做子串判，于是 `tools/test_header_change_rebuild.py`
    因为文件名里含 "build" 被整份排除出语料 ⇒ 它跑的 `test_mkfs_selfdesc.py` 全仓无人认领，
    报成孤儿。**排除规则误伤文件名 = 语料静默缺失 = 假红/假绿都看不出来。**
    """
    try:
        rel = p.relative_to(root)
    except ValueError:
        rel = p
    return any(any(s in part for s in SKIP_PARTS) for part in rel.parts[:-1])


_OPEN = "([{"
_CLOSE = ")]}"


def _bracket_delta(line: str) -> int:
    """这一行的**括号净变化**；字符串与 `#` 注释里的括号不算。

    F10（2026-11-12 自己踩的坑）：一开始用正则剥字符串 —— 而本文件里就有一行
    `re.compile(r'"[^"\n]*"…')`，正则遇到**自己**就判"引号不配平" ⇒ 括号深度再也不回零 ⇒
    `logical_lines` 把**整份文件接成一行** ⇒ 注释里的 `cement/test/minimal_fs.c` 跟远处的
    `run(` 拼在一起，被判成"被编译"（孤儿凭空消失 = **假绿**）。⇒ 改成逐字符扫描。
    """
    d = 0
    i, n = 0, len(line)
    quote = ""
    while i < n:
        ch = line[i]
        if quote:
            if ch == chr(92):
                i += 2
                continue
            if len(quote) == 3:
                if line.startswith(quote, i):
                    i += 3
                    quote = ""
                    continue
            elif ch == quote:
                quote = ""
            i += 1
            continue
        if ch == "#":
            break
        if ch in chr(34) + chr(39):
            if line.startswith(ch * 3, i):
                quote = ch * 3
                i += 3
            else:
                quote = ch
                i += 1
            continue
        if ch in _OPEN:
            d += 1
        elif ch in _CLOSE:
            d -= 1
        i += 1
    return d


def _continues(line: str) -> bool:
    """这一行"还没写完"（下一行是它的续行）吗？按**物理行尾**判，不跨行记忆状态。"""
    s = line.rstrip()
    if not s or s.lstrip().startswith("#"):
        return False
    if s.endswith(("(", "[", "{", ",")):
        return True
    return _bracket_delta(s) > 0


def logical_lines(text: str) -> list[str]:
    """把**括号续行**接成一条逻辑行（其余一行一条）。

    F9（2026-11-12 verify 实测）：`gate_all` 里常写成

        results.append(run("surface 台账不漂（--check）",
                           ["verify/gen_surface_owners.py", "--check"], tail=6))

    —— 文件名在**续行**上。旧实现逐**物理行**判 ⇒ 明明已经接进门禁，仍报孤儿。
    只接"括号未闭合"的续行（同一条语句）；**不做 token 拼行** —— 那一版曾把孤儿从 14 撑到 44，
    因为位置信息全丢了（"同行既有名字又有 run("的失真）。
    """
    out: list[str] = []
    buf: list[str] = []
    for line in text.splitlines():
        if buf and _continues(buf[-1]):
            buf.append(line)
        else:
            if buf:
                out.append(" ".join(buf))
            buf = [line]
        if len(buf) >= 12:            # 安全阀：**绝不**把整份文件接成一行（F10）
            out.append(" ".join(buf))
            buf = []
    if buf:
        out.append(" ".join(buf))
    return out


def candidates(root: Path) -> list[Path]:
    """候选"判据文件"：测试源、门禁脚本、self-test、冻结/变异脚本。"""
    out = []
    for p in root.rglob("*"):
        if not p.is_file() or skipped(p, root):
            continue
        rel = p.relative_to(root).as_posix()
        name = p.name
        # **头文件不是"要跑的东西"**（它被 include，不单独跑）；`*.inc.c` 是"被 include 的实现"
        # （由别的 TU 编译进去），也不算独立判据 —— 否则它们会被误报成孤儿。
        if p.suffix == ".h" or name.endswith(".inc.c"):
            continue
        # **产物不是判据**（F4，lib-80-90-d0 扫出 2026-11-12）：`verify/carrier-build/test_assembly.lib`
        # 名字以 `test_` 开头，但它是**编译产物**（静态库），从不"被跑"⇒ 旧实现按名字前缀把它收成
        # 候选，于是报"无人执行"。判据只能是被执行的**源**（EXEC_SUFFIX），产物后缀一律不收。
        if p.suffix not in EXEC_SUFFIX:
            continue
        is_test = ("/test/" in rel and p.suffix in (".c", ".py")) or name.startswith("test_")
        is_gate = rel.startswith("verify/") and p.suffix == ".py"
        is_freeze = name in ("verify_freeze.py", "mutate.py", "run_slice_test.py")
        is_tool_test = rel.startswith("tools/") and (name.startswith("test_") or name.startswith("selftest_"))
        if is_test or is_gate or is_freeze or is_tool_test:
            out.append(p)
    return sorted(out)


#: 语料**只认可执行的调用面**：.md 一律不算（散文提到 ≠ 有人跑），handoff/ 是交接与证据产物。
EXEC_SUFFIX = (".py", ".c", ".h", ".sh", ".ps1", ".cmd", ".yml", ".yaml", ".json")


def blank_docstrings(text: str) -> str:
    """把 **docstring 覆盖的行**置空（**保留行号**），其余原样返回。

    F3（lib-80-90-d0 扫出 2026-11-12）：`80/test/static_checks.py` 只在 `80/build.py` 的
    **docstring** 里被提到，而 `gate_all`/`run_all` 都是 0 命中 —— 旧实现把"docstring 里提到"
    当成了"有人跑"。**文档提到 ≠ 执行。**

    与上一版失败做法的区别（那版把 token 拼成一行 ⇒ 孤儿 14 → 44）：这里**只按 token 的
    `start/.end` 行号把 docstring 的行置空**，行号与其余文本一律不动 ⇒ 位置信息不丢，
    不会出现"同一行里既有名字又有 run("的失真。
    """
    import io
    import tokenize
    lines = text.splitlines()
    try:
        toks = list(tokenize.generate_tokens(io.StringIO(text).readline))
    except (tokenize.TokenError, IndentationError):
        return text
    # 有效 token 序列（去掉 COMMENT/NL），便于看"前后"
    sig = [t for t in toks if t.type not in (tokenize.COMMENT, tokenize.NL)]
    for i, tok in enumerate(sig):
        if tok.type != tokenize.STRING:
            continue
        prev = sig[i - 1].type if i > 0 else None
        nxt = sig[i + 1].type if i + 1 < len(sig) else None
        # **docstring 的判据是"独立成句"**：前面是 NEWLINE/INDENT/DEDENT/文件开头，
        # **并且**后面紧跟 NEWLINE（语句结束）。
        # 第一版漏了"后面必须是 NEWLINE"这一半 ⇒ 把 `run("verify/x.py", …)` 里的路径字面量
        # 也当 docstring 置空了 ⇒ 孤儿从 8 暴涨到 41（自检当场没抓住，是我跑正判才发现的）。
        if prev in (tokenize.NEWLINE, tokenize.INDENT, tokenize.DEDENT, None) \
                and nxt == tokenize.NEWLINE:
            # **首行留一句 `""`**（保留缩进）：函数/类体若只有 docstring，整段清空会让代码
            # 变成"空体" ⇒ `ast.parse` 直接 SyntaxError ⇒ 下游按 AST 的判据（编译清单、
            # 变量间接执行）会**静默失效**。实测踩过：`test_mkfs_selfdesc.py` 因此仍被误报。
            first = tok.start[0]
            lead = lines[first - 1][:len(lines[first - 1]) - len(lines[first - 1].lstrip())]
            lines[first - 1] = lead + chr(34) * 2
            for r in range(first + 1, min(tok.end[0], len(lines)) + 1):
                lines[r - 1] = ""
    return chr(10).join(lines)


def code_only_py(text: str) -> str:
    """**只保留 .py 的代码 token**（去掉注释与 docstring）。

    为什么必须有（F3，lib-80-90-d0 扫出 2026-11-12）：`80/test/static_checks.py` 只在
    `80/build.py` 的 **docstring** 里被提到，而 `gate_all`/`run_all` 都是 0 命中 ——
    旧实现把"docstring 里提到"当成了"有人跑"。**文档提到 ≠ 执行**（与"散文不算证据"同形状）。
    """
    import io
    import tokenize
    out = []
    try:
        for tok in tokenize.generate_tokens(io.StringIO(text).readline):
            if tok.type == tokenize.COMMENT:
                continue
            # **字符串要留**（构建清单里的 "xxx.c" 就是路径证据），但**长字符串（docstring）丢掉**：
            # docstring 里提到名字 = 文档提到，不是执行（F3 的成因）。60 字符是经验阈值。
            if tok.type == tokenize.STRING and len(tok.string) > 60:
                continue
            out.append(tok.string)
    except (tokenize.TokenError, IndentationError):
        return text
    return " ".join(out)


def corpus(root: Path) -> dict[str, str]:
    texts = {}
    for p in root.rglob("*"):
        if not p.is_file() or skipped(p, root):
            continue
        rel = p.relative_to(root).as_posix()
        if rel.startswith("handoff-"):
            continue                      # 交接/审计/证据产物：职责是记录事实，不是被检语料
        # **已知缺陷（F3，KNOWN-FAIL）**：docstring 里的名字仍被算成"有人跑" ——
        # 例如 80/test/static_checks.py 只在 80/build.py 的 docstring 里被提到，本工具抓不到。
        # 我试过用 tokenize 只留代码 token，结果**过报**（14 → 44：把 gate_all 里明明在跑的
        # quality_scan.py / header_surface.py 也报成孤儿）—— token 拼成一行后"同行既有名字又有
        # run("的判断失真。⇒ **已回退**，等下次用"按 token 位置判断是否落在 docstring 区间"重做。
        if p.suffix in (".md", ".txt"):
            continue                      # 散文不算"有人跑"（docstring 同理，见 blank_docstrings）
        if p.suffix not in (".py", ".c", ".h", ".yml", ".yaml", ".json", ".ps1", ".cmd"):
            continue
        try:
            raw = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        texts[rel] = blank_docstrings(raw) if p.suffix == ".py" else raw
    return texts

#: **"已登记" = 出现在构建脚本的编译清单里**（SPEC 的 tests/sources/link_only 或 tools/build*.py 的源列表），
#: 不是"被任意 .py 文本提到"。audit 第四轮的实例：cement/README 称"15 断言全过"，
#: 而它的 build.py **只编 stfs_cement_demo.c**，跑不到 minimal_fs.c ⇒ 旧口径把"被提到"当成"被编译"。
BUILD_SCRIPT_HINTS = ("build.py", "build_", "build_stfs_use.py", "build_d0_mkfs.py")

#: "有人跑"的判据 = 出现在**可执行调用面**且该行像**执行动作**（子进程/import/steps 列表/脚本调用）。
#: 旧实现只查"名字是否出现"，于是审计报告与裁定文档里的一句"它零调用者"都算"有人跑" ⇒ 报 0 的假绿。
#:
#: ★2026-12-14（gate-payoff）：补 `gstep(`。gate_all 的全局判据经 `gstep(title, argv)` 分发
#: （档位切换：快档 defer / 慢档真跑，见该文件 `def gstep`），而本表的执行动作词表里只有
#: `run(` —— 于是 `verify/gen_surface_owners.py` 明明由门禁执行，却被报成**真孤儿**。
#: 这是判据的**词表**没跟上门禁的**写法**，不是那个文件没人跑：判据要能表达「经包装器执行」。
#: （只补 `gstep(` / `runpy(` 两个**真的会执行**的包装器；`defer(` 是「本次没跑」的声明，绝不能算。）
RUN_PAT = re.compile(
    r"subprocess|Popen|check_call|check_output|os\.system|exec\(|runpy|import\s|"
    r"\brun\(|\bcall\(|SPEC|steps|TESTS|tests|sources|link_only|"
    r"-File|-Command|python|py\s|bash|sh\s|cmd\s|Invoke-|mandatory_step|results\.append|"
    r"\bgstep\(|\brunpy\(",

    re.I)


#: "这个 .py 会不会发起编译" —— 只有会编译的脚本里的字面量才算编译清单。
COMPILE_ACTION_PAT = re.compile(r"\bzig\b|\bcc\b|\bcl\b|compile|\blink\b|\.exe|\"-o\"|'-o'")


def _docstring_ids(tree: ast.AST) -> set[int]:
    """模块/函数/类的**文档字符串**节点 id（它们也是 STRING 常量，但不是编译清单）。"""
    ids: set[int] = set()
    for node in ast.walk(tree):
        if not isinstance(node, (ast.Module, ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
            continue
        body = getattr(node, "body", None)
        if body and isinstance(body[0], ast.Expr) and isinstance(body[0].value, ast.Constant) \
                and isinstance(body[0].value.value, str):
            ids.add(id(body[0].value))
    return ids


def compile_script_basenames(text: str) -> set[str]:
    """**会发起编译的 .py** 里以字面量出现的源文件名（**跨多行也算**）。

    F5（2026-11-12 verify 实测）：`B0/test/qemu_ovmf.py` 把 UEFI 那两个源写进**多行列表**再喂给
    `run([*common, "-o", str(app), str(PKG / "test" / "uefi_app.c"), …])`，`common` 里才是
    `zig cc`。旧实现要求"名字与 zig/cc **同一行**"⇒ 把 `uefi_app.c` / `uefi_link_stubs.c`
    误报成孤儿（它们确实被编译，只是清单跨行、且编译器经变量传入）。

    判据仍是"出现在**编译调用**里"，不是"文件里提过它"：
      · 只认**会发起编译的 .py**（源码里出现 zig/cc/compile/link 之类动作）；
      · 只认 **AST 字符串字面量**（注释与 docstring 一律不算 —— 散文提到 ≠ 被编译）；
      · 反例仍然红：`cement/test/minimal_fs.c` 只在 README 里出现，任何 .py 里都没有字面量 ⇒ 仍报孤儿。
    """
    if not COMPILE_ACTION_PAT.search(text):
        return set()
    try:
        tree = ast.parse(text)
    except SyntaxError:
        return set()
    skip = _docstring_ids(tree)
    out: set[str] = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Constant) and isinstance(node.value, str) \
                and id(node) not in skip:
            v = node.value.strip()
            if v.endswith((".c", ".h")):
                out.add(Path(v).name)
    return out


def indirect_vars(text: str, target_name: str) -> set[str]:
    """`V = <含 target_name 字面量>` 里的 **V**（= 通过变量间接执行的入口）。

    F6（2026-11-12 verify 实测）：`tools/test_header_change_rebuild.py` 写的是
    `TEST = HERE / "test_mkfs_selfdesc.py"` 然后 `subprocess.run([sys.executable, str(TEST)])`
    ⇒ 旧实现只看"文件名是否出现在执行行"，于是把**真被跑**的脚本误报成孤儿。
    **注意**：调用方还必须自己"活着"（见 `orphans()` 的不动点），否则等于"死人跑死人"。
    """
    try:
        tree = ast.parse(text)
    except SyntaxError:
        return set()
    vs: set[str] = set()
    for node in ast.walk(tree):
        if not isinstance(node, ast.Assign):
            continue
        lits = [s.value for s in ast.walk(node.value)
                if isinstance(s, ast.Constant) and isinstance(s.value, str)]
        if not any(Path(s).name == target_name for s in lits):
            continue
        for tgt in node.targets:
            if isinstance(tgt, ast.Name):
                vs.add(tgt.id)
    return vs


def registered_basenames(root: Path) -> set[str]:
    """构建脚本里**以字符串字面量出现的**源文件名（= 真被编译/链接的那些）。"""
    names: set[str] = set()
    for p in root.rglob("*.py"):
        if not p.is_file() or skipped(p, root):
            continue
        base = p.name
        if not any(h in base for h in BUILD_SCRIPT_HINTS):
            continue
        t = p.read_text(encoding="utf-8", errors="replace")
        for m in re.finditer(r"[\"\']([A-Za-z0-9_\-/\.]+\.(?:c|h))[\"\']", t):
            names.add(Path(m.group(1)).name)
    return names


def orphans(root: Path) -> list[str]:
    """返回"没有任何**可执行调用面**会跑它"的判据文件（仓根相对路径）。

    两条口径（对应两种"跑法"）：
      · **.c/.h 测试**：必须出现在**构建脚本的编译清单**里（字符串字面量），
        不是"被任意 .py 文本提到" —— "被提到" ≠ "被编译运行"（cement/minimal_fs.c 的教训）；
      · **.py 脚本**：引用行必须同时像**执行动作**（子进程/import/steps 列表），散文不算。
    """
    texts = corpus(root)
    reg = registered_basenames(root)
    # 会发起编译的 .py 里的源名字面量（跨多行；见 compile_script_basenames 的 F5）
    astc: set[str] = set()
    for other, t in texts.items():
        if other.endswith(".py"):
            astc |= compile_script_basenames(t)
    cands = [p.relative_to(root).as_posix() for p in candidates(root)]
    alive: set[str] = set()          # 有人跑的（直接命中）
    indirect: dict[str, set[str]] = {}   # rel -> 间接跑它的文件
    for p in candidates(root):
        rel = p.relative_to(root).as_posix()
        stem = p.stem
        pat = re.compile(r"(?<![A-Za-z0-9_])" + re.escape(stem) + r"(?![A-Za-z0-9_])")
        is_c = p.suffix in (".c", ".h")
        hit = False
        for other, t in texts.items():
            if other == rel:
                continue
            for line in logical_lines(t):
                if not pat.search(line):
                    continue
                if is_c:
                    # .c 只认"被编译"：构建脚本的编译清单（上面 reg）**或**某个 .py 的
                    # **编译命令行**上出现它（run_slice_test.py 的 zig cc … slice_create_test.c）
                    if re.search(r"zig|\bcc\b|\bcl\b|compile|\.exe|\"-o\"", line):
                        hit = True
                        break
                    continue
                if RUN_PAT.search(line):
                    hit = True
                    break
            if hit:
                break
        if is_c and (p.name in reg or p.name in astc):
            hit = True                     # 出现在编译清单里（含跨行的编译调用实参）
        if hit:
            alive.add(rel)
            continue
        # **间接执行**：`V = HERE / "x.py"` + `subprocess.run([str(V)])`（F6）。
        # 只登记，不立刻算活 —— 调用方自己得先活着（下面做不动点），否则就是"死人跑死人"。
        if p.suffix == ".py":
            runners: set[str] = set()
            for other, t in texts.items():
                if other == rel:
                    continue
                vs = indirect_vars(t, p.name)
                if not vs:
                    continue
                for line in logical_lines(t):
                    if RUN_PAT.search(line) and any(
                            re.search(r"(?<![A-Za-z0-9_])" + re.escape(v) + r"(?![A-Za-z0-9_])", line)
                            for v in vs):
                        runners.add(other)
                        break
            if runners:
                indirect[rel] = runners
    # 不动点：间接执行只在"调用方自己活着"时传递（最多几轮，规模很小）
    changed = True
    while changed:
        changed = False
        for rel, runners in indirect.items():
            if rel in alive:
                continue
            if runners & alive:
                alive.add(rel)
                changed = True
    return [rel for rel in cands if rel not in alive]


# 临时目录统一走 `verify/_tmpdir.py`（0700 目录在受限令牌下不可用；F7 的教训见该文件头）。
# **不再自带一份实现**：`check_selftest_tmp.py` 会强制"全仓只许有一处"。


EXEMPT_PATH = "verify/orphan-exempt.txt"


def classify(got: list[str], exempt: dict[str, str], root: Path) -> tuple[list[str], list[str]]:
    """把"没人跑"分成**真孤儿**与**已登记的非常设判据**，并给登记表做双向核。

    返回 (真孤儿, 登记表问题)。**登记了但已经不是孤儿 ⇒ 过期**：这条防的是"登记表慢慢
    烂成许可清单"（同 `check_release_paths` 的 baseline 腐烂）。
    """
    probs: list[str] = []
    for rel in sorted(exempt):
        if not (root / rel).exists():
            probs.append(f"登记了**不存在**的文件：{rel}")
        elif rel not in got:
            probs.append(f"登记**过期**（它现在有人跑了）：{rel} ⇒ 删掉这一行")
    return [g for g in got if g not in exempt], probs


def load_exempt(root: Path) -> tuple[dict[str, str], list[str]]:
    """读"非常设判据"登记表 ⇒ ({仓根相对路径: 行原文}, [格式问题])。

    为什么要有这张表（Lead 2026-11-12 裁定）：`check_batch_files.py` 这类**需参数的批次工具**、
    `linux_core_selftest.py` 这类**只在别的平台跑**的判据，既不是孤儿也不该接进 Windows 门禁 ——
    判据必须能**表达这一类**，而不是靠"没人看报告"。

    纪律（防"许可清单"腐烂）：每行必须带 `类别=` 与 `理由=`；登记了却已经不孤儿 ⇒ 过期要删行；
    登记了但文件不存在 ⇒ 红。见 `main()` 的双向核。
    """
    out: dict[str, str] = {}
    bad: list[str] = []
    path = root / EXEMPT_PATH
    if not path.exists():
        return out, bad
    for i, ln in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
        s = ln.strip()
        if not s or s.startswith("#"):
            continue
        rel = s.split("#", 1)[0].strip().replace(chr(92), "/")
        if not rel:
            bad.append(f"{EXEMPT_PATH}:{i} 只有理由没有路径")
            continue
        if "类别=" not in s or "理由=" not in s:
            bad.append(f"{EXEMPT_PATH}:{i} 缺 `类别=`/`理由=`：{rel}")
            continue
        out[rel] = s
    return out, bad


def self_test() -> int:
    """有牙：造一个"没人提到"的判据文件，必须被抓；再造一个被引用的，必须不抓。"""
    ok_n, bad_n = 0, 0

    def chk(cond: bool, label: str, detail: str = "") -> None:
        nonlocal ok_n, bad_n
        if cond:
            ok_n += 1
            print(f"  OK    {label}")
        else:
            bad_n += 1
            print(f"  FAIL  {label}  —— {detail}")

    with _tmpdir.tmpdir("orphan-selftest-") as td:
        root = Path(td)
        (root / "verify").mkdir()
        (root / "05-x").mkdir()
        (root / "05-x" / "test").mkdir()
        (root / "verify" / "gate_all.py").write_text("steps = ['verify/used_gate.py']\n", encoding="utf-8")
        (root / "verify" / "used_gate.py").write_text("print(1)\n", encoding="utf-8")
        (root / "verify" / "lonely_gate.py").write_text("print(2)\n", encoding="utf-8")
        (root / "05-x" / "test" / "test_kernel_types.c").write_text("int x;\n", encoding="utf-8")
        (root / "05-x" / "build.py").write_text("tests = ['test_other.c']\n", encoding="utf-8")
        got = orphans(root)
        chk("verify/lonely_gate.py" in got, "负对照：没人提到的门禁脚本 ⇒ 被抓", str(got))
        chk("verify/used_gate.py" not in got, "正例：被 gate_all 提到的门禁脚本 ⇒ 不抓", str(got))
        chk("05-x/test/test_kernel_types.c" in got,
            "负对照：不在任何构建清单里的测试 ⇒ 被抓（正是 test_kernel_types.c 那类）", str(got))
        # **被文档提到但没人跑** —— 现实里最常发生的那种（审计报告/裁定文档都提它）
        (root / "STFS-RULINGS.md").write_text(
            "## R9" + chr(10) + chr(10) + "verify/lonely_gate.py 目前零调用者。" + chr(10),
            encoding="utf-8")
        (root / "handoff-2026-11-11" / "blocks").mkdir(parents=True)
        (root / "handoff-2026-11-11" / "blocks" / "audit.md").write_text(
            "审计：verify/lonely_gate.py 没有任何构建跑过。" + chr(10), encoding="utf-8")
        got2 = orphans(root)
        chk("verify/lonely_gate.py" in got2,
            "负对照：被 .md 文档提到但没人跑 ⇒ 仍须被抓（散文不算执行）", str(got2))
        # ---- F5：编译清单**跨行**（名字与 zig/cc 不同行、编译器经变量传入）----
        # 正例：qemu_ovmf.py 那种"多行列表喂给 run(...)" ⇒ 真被编译，不许报孤儿
        (root / "B0").mkdir()
        (root / "B0" / "test").mkdir()
        (root / "B0" / "test" / "uefi_app.c").write_text("int x;\n", encoding="utf-8")
        (root / "B0" / "test" / "qemu_ovmf.py").write_text(
            "common = [zig, \"cc\", \"-target\", \"x86_64-uefi\"]\n"
            "rc = run([*common, \"-o\", str(app),\n"
            "          str(PKG / \"test\" / \"uefi_app.c\")])\n",
            encoding="utf-8")
        # 负对照：同一文件里**只在 docstring 里提过**的 .c ⇒ 仍须被抓（散文不算编译）
        (root / "B0" / "test" / "only_doc.c").write_text("int y;\n", encoding="utf-8")
        (root / "B0" / "build.py").write_text(
            "\"\"\"\n另见 test/only_doc.c（这里只是散文）\n\"\"\"\n"
            "tests = [\"uefi_other.c\"]\n",
            encoding="utf-8")
        got3 = orphans(root)
        chk("B0/test/uefi_app.c" not in got3,
            "F5 正例：编译清单跨行（多行列表喂 run）⇒ 不抓", str(got3))
        chk("B0/test/only_doc.c" in got3,
            "F5 负对照：只在 docstring 里提过 ⇒ 仍须被抓（散文不算编译）", str(got3))
        # ---- F6：`V = HERE / \"x.py\"` 再 `subprocess.run([str(V)])` ----
        (root / "verify" / "gate_all.py").write_text(
            "steps = ['verify/used_gate.py', 'verify/live_runner.py',"
            " 'verify/rebuild_runner.py']\n",
            encoding="utf-8")
        (root / "verify" / "live_runner.py").write_text(
            "import subprocess\n"
            "TEST = HERE / \"indirect_live.py\"\n"
            "subprocess.run([sys.executable, str(TEST)])\n",
            encoding="utf-8")
        # ---- F8：文件名里含 \"build\" 的脚本**仍是语料**（旧实现按文件名子串排除）----
        (root / "verify" / "rebuild_runner.py").write_text(
            "steps = ['verify/via_build_named.py']\n", encoding="utf-8")
        (root / "verify" / "via_build_named.py").write_text("print(5)\n", encoding="utf-8")
        # ---- F9：多行 `results.append(run(...))`，路径写在**续行**上 ----
        (root / "verify" / "gate_all.py").write_text(
            "steps = ['verify/used_gate.py', 'verify/live_runner.py',"
            " 'verify/rebuild_runner.py']\n"
            "results.append(run(\"续行里的判据\",\n"
            "                   [\"verify/cont_gate.py\"], tail=3))\n",
            encoding="utf-8")
        (root / "verify" / "cont_gate.py").write_text("print(6)\n", encoding="utf-8")
        (root / "verify" / "indirect_live.py").write_text("print(3)\n", encoding="utf-8")
        (root / "verify" / "dead_runner.py").write_text(
            "import subprocess\n"
            "T2 = HERE / \"indirect_dead.py\"\n"
            "subprocess.run([sys.executable, str(T2)])\n",
            encoding="utf-8")
        (root / "verify" / "indirect_dead.py").write_text("print(4)\n", encoding="utf-8")
        got4 = orphans(root)
        chk("verify/indirect_live.py" not in got4,
            "F6 正例：经变量被执行、且调用方自己活着 ⇒ 不抓", str(got4))
        chk("verify/indirect_dead.py" in got4,
            "F6 负对照：只有**没人跑**的脚本间接跑它 ⇒ 仍须被抓（死人跑死人）", str(got4))
        chk("verify/via_build_named.py" not in got4,
            "F8 正例：文件名含 build 的脚本仍在语料里（排除规则只判目录）", str(got4))
        got5 = orphans(root)
        chk("verify/cont_gate.py" not in got5,
            "F9 正例：路径写在多行 run(…) 的**续行**上 ⇒ 也算接进门禁", str(got5))
        # ---- 登记表（"非常设判据"这一类）四条控制 ----
        (root / "verify" / "need_args.py").write_text("print(7)\n", encoding="utf-8")
        (root / "verify" / "exempt.txt").write_text("", encoding="utf-8")
        (root / "verify" / "orphan-exempt.txt").write_text(
            "# 登记 ≠ 豁免\n"
            "verify/need_args.py   # 类别=需参数的批次工具 | 理由=裸跑没有固定入口\n"
            "verify/cont_gate.py   # 类别=x | 理由=y\n"
            "verify/ghost_gate.py  # 类别=x | 理由=y\n"
            "verify/lonely_gate.py  类别=缺理由键\n",
            encoding="utf-8")
        got6 = orphans(root)
        exempt, bad6 = load_exempt(root)
        real6, probs6 = classify(got6, exempt, root)
        chk("verify/need_args.py" not in real6 and "verify/need_args.py" in got6,
            "登记正例：需参数的工具登记后不算**真**孤儿（但仍如实列在\"没人跑\"里）", str(real6))
        chk(any("cont_gate.py" in x for x in probs6),
            "负对照：登记了却已经有人跑 ⇒ **过期**（逼人删行，防登记表烂成许可清单）", str(probs6))
        chk(any("ghost_gate.py" in x for x in probs6),
            "负对照：登记了不存在的文件 ⇒ 红", str(probs6))
        chk(any("lonely_gate.py" in x for x in bad6),
            "负对照：登记行缺 `类别=`/`理由=` ⇒ 红（不许只写路径）", str(bad6))
        # ---- F10：logical_lines 不许把整份文件接成一行 ----
        hazard = ('_R = re.compile(r' + chr(39) + '"[^"\\n]*"' + chr(39) + ')' + chr(10)
                  + "# 备注：cement/test/ghost.c 只是散文" + chr(10)
                  + "subprocess.run([\"echo\"])" + chr(10))
        chk(not any("ghost.c" in ln and "subprocess" in ln for ln in logical_lines(hazard)),
            "F10 负对照：正则里的引号不许把注释与 run( 接成一行（假绿的来源）",
            str(logical_lines(hazard)))
    print(f"  —— orphan_criteria 判据自检：通过 {ok_n}，失败 {bad_n}")
    return 0 if bad_n == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    got = orphans(REPO)
    exempt, bad = load_exempt(REPO)
    # **登记 ≠ 豁免**：登记表只用来表达"这一类不是常设判据"（如需参数的批次工具），
    # 而且**双向核**——登记了却已经不是孤儿 ⇒ 过期（要删行）；登记了但文件不存在 ⇒ 红。
    # 否则登记表会慢慢烂成"许可清单"（与 check_release_paths 的 baseline 腐烂同一个坑）。
    real, probs = classify(got, exempt, REPO)
    probs = list(bad) + probs
    print(f"=== 孤儿判据普查：候选 {len(candidates(REPO))} 个，没人跑的 {len(got)} 个，"
          f"其中已登记 {len(got) - len(real)} 个 ⇒ 真孤儿 {len(real)} 个 ===")
    for g in real:
        print("  ORPHAN " + g)
    for rel in sorted(exempt):
        print("  REGISTERED " + exempt[rel])
    for x in probs:
        print("  BAD-EXEMPT " + x)
    if real or probs:
        print("\n处置：接进对应 build.py 的 SPEC.tests / gate_all / CI；确属非常设判据（需参数/仅他平台）"
              "就写进 verify/orphan-exempt.txt，**必须带 类别= 与 理由=**。")
    return 0 if not real and not probs else 1


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())
