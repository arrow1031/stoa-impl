#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ruling_gates.py —— 把 8 条设计裁定变成机械判据（依据：仓内 STFS-RULINGS.md）。

铁则：判据必须能证明「改坏会红」。**fail-closed**：找不到判据载体 ⇒ 红，不是跳过。
**PARTIAL**：静态判据只能证「必要条件」，充分性要运行期证据 ⇒ 显示 PARTIAL、**不算绿**
（可见的未做 > 不可见的做错）。

2026-11-12 第四轮修订（audit 逐条打过之后）：
  · R6 撤回"写死 handoff 路径"的错改 —— 裁定锚在**仓内** STFS-RULINGS.md，handoff 横幅只是第二份；
  · R3 改锚 stfs_xf_commit_durable（T7 另立 log 层，锚旧函数按设计做完也不绿）；
  · R2 要求 poll 与 schedule **在同一函数体**内（旧实现只看"文件里有定时器 API"）；
  · R1/R4/R8 只认 **.c 里的真实调用行**（剥注释、排除 typedef/声明），不把定义当调用；
  · R4 拆**两个驱动分别判**（Linux 无条件 replay；Windows 在 rw_optin 分支 ⇒ 默认不合规）；
  · **裁定依据全部读仓内 STFS-RULINGS.md**（B8：仓外协作目录不进判据）。

用法：python verify/ruling_gates.py [--self-test]
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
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
RULINGS = REPO / "STFS-RULINGS.md"

#: PARTIAL：静态判据只证明必要条件 ⇒ 不算绿
PARTIAL_CHECKS = set()

PROD_DIRS = ("05-API装配层", "A0-Windows集成层", "windows-driver", "linux-driver",
             "40-元数据引擎", "70-文件块与分配", "50-日志体系与恢复", "30-存储抽象层")

SKIP_PARTS = ("build", ".git", "__pycache__", ".link-smoke", ".coexist", "carrier-build")


def _files(root: Path, suffix=(".c", ".h", ".md", ".py")):
    for p in root.rglob("*"):
        if not p.is_file() or p.suffix not in suffix:
            continue
        if any(x in p.parts for x in SKIP_PARTS):
            continue
        yield p


def _strip(t: str) -> str:
    """剥注释但**保留行号**（行号也是证据：错行号会把下一个人送错地方）。"""
    out = []
    i, n = 0, len(t)
    in_blk = False
    for line in t.splitlines():
        buf, j = [], 0
        while j < len(line):
            if in_blk:
                k = line.find("*/", j)
                if k < 0:
                    j = len(line)
                    continue
                in_blk, j = False, k + 2
                continue
            if line.startswith("/*", j):
                k = line.find("*/", j + 2)
                if k < 0:
                    in_blk = True
                    j = len(line)
                    continue
                j = k + 2
                continue
            if line.startswith("//", j):
                break
            buf.append(line[j])
            j += 1
        out.append("".join(buf))
    return chr(10).join(out)


def call_sites(root: Path, sym: str, pkg: str | None = None) -> list[str]:
    """**只认 .c 里的真实调用行**：剥注释（保行号）、排除 typedef/声明行。"""
    hits = []
    for p in _files(root, (".c",)):
        rel = p.relative_to(root).as_posix()
        if "/test/" in rel or rel.split("/")[0] not in PROD_DIRS:
            continue
        if pkg and rel.split("/")[0] != pkg:
            continue
        body = _strip(p.read_text(encoding="utf-8", errors="replace"))
        for i, line in enumerate(body.splitlines(), 1):
            if "typedef" in line:
                continue
            if re.search(r"(?<![A-Za-z0-9_])" + re.escape(sym) + r"\s*\(", line):
                hits.append(f"{rel}:{i}")
    return hits


def same_function(root: Path, pkg: str, a: str, b: str) -> list[str]:
    """a 与 b 出现在**同一函数体**内（按行号区间近似：同一文件内 b 的上一个函数起点 <= a <= 下一个函数起点）。"""
    out = []
    for p in _files(root, (".c",)):
        rel = p.relative_to(root).as_posix()
        if rel.split("/")[0] != pkg:
            continue
        body = _strip(p.read_text(encoding="utf-8", errors="replace"))
        lines = body.splitlines()
        starts = [i for i, ln in enumerate(lines, 1)
                  if re.match(r"^[A-Za-z_].*\b[A-Za-z_][A-Za-z0-9_]*\s*\([^;]*$", ln)
                  or re.match(r"^static\b.*\(", ln)]
        pa = [i for i, ln in enumerate(lines, 1) if re.search(r"\b" + re.escape(a) + r"\b", ln)]
        pb = [i for i, ln in enumerate(lines, 1) if re.search(r"\b" + re.escape(b) + r"\b", ln)]
        for x in pa:
            lo = max([s for s in starts if s <= x], default=0)
            hi = min([s for s in starts if s > x], default=len(lines) + 1)
            if any(lo < y < hi for y in pb):
                out.append(f"{rel}:{x}")
    return out


# ---------------------------------------------------------------- 逐条

_R1S_CACHE: dict = {}


def r1(root: Path):
    """R1：删除回收必须**真的接在生产路径上**，且**充分性**要有端到端证据。

    两段，缺一即红（2026-11-15 按人类「都做」指示收口，与 R2 同一做法）：

      · **静态必要条件**：`stfs_meta_object_release_deleted` 与 `stfs_free_footprinted`
        在 `.c` 里有**真实调用行**（不是只声明、不是只在注释里）。

      · **充分性证据**：`R1s 删除回收·充分性（端到端）` 必须绿 —— 那条就是端到端跑
        “删掉之后空间真的能回收”，即 R1 想要证明的东西。

    **为什么不是放宽**：原来 R1 与 R1s 各自独立、R1 以 PARTIAL 计（等于红），
    但 R1s 绿的时候 R1 的充分性其实**已经被证明过**——PARTIAL 是“标记过期”，
    不是“证据缺失”。这里把它改成**显式依赖 R1s**：R1 绿 ⇔ 静态必要 ∧ R1s 绿。
    依赖是单向的、可核的；R1s 一旦红，R1 跟着红。
    """
    need = ("stfs_meta_object_release_deleted", "stfs_free_footprinted")
    ev, missing = [], []
    for sym in need:
        cs = call_sites(root, sym)
        ev.append(f"{sym}: {len(cs)} 处真实调用")
        if not cs:
            missing.append(sym)
    if missing:
        return False, f"生产路径（.c 真实调用行）零命中 {missing}；" + "；".join(ev)
    key = str(root.resolve())
    if key not in _R1S_CACHE:
        _R1S_CACHE[key] = r1_suff(root)
    suff_ok, suff_ev = _R1S_CACHE[key]
    if not suff_ok:
        return False, "；".join(ev) + "；**充分性未过**（R1s 红）：" + str(suff_ev)[:120]
    return True, "；".join(ev) + "；充分性由 R1s 端到端证明：" + str(suff_ev)[:120]


def r2(root: Path):
    """R2：`stfs_st_smart_poll` 必须被**周期**调用，且周期性要有**运行期证据**。

    两段，缺一即红（2026-11-14 人类批准「做 2」后接上）：

      · **静态必要条件**：poll 与定时器 API（KeSetTimer / schedule_delayed_work /
        mod_timer / timer_setup）出现在**同一函数体**里 —— 只看“文件里有定时器 API”
        会假绿（stfs_win.c 有 9 处无关 KeSetTimer）。

      · **运行期证据**：`verify/evidence/r2-smart-periodic.log` + `.meta` 必须过
        `verify/smart_periodic_evidence.py`（≥3 次 poll、间隔在 [0.5,2.0]×标称周期、
        模块 sha256 与 commit 与仓内一致、复现步骤非空）。

    **为什么这条必须加运行期**：静态只能证“周期调度写在了同一函数体”，证不出
    “它真的按周期跑了”。2026-11-13 起 R2 一直以 PARTIAL 挂着正是这个原因；
    2026-11-14 在真内核（6.8.0-149-generic + QEMU）上跑到 4 拍 61.4 s 间隔后收口。
    """
    static_ok = False
    static_ev = ""
    for pkg in ("windows-driver", "linux-driver"):
        got = same_function(root, pkg, "stfs_st_smart_poll", "KeSetTimer")
        got += same_function(root, pkg, "stfs_st_smart_poll", "schedule_delayed_work")
        got += same_function(root, pkg, "stfs_st_smart_poll", "mod_timer")
        got += same_function(root, pkg, "stfs_st_smart_poll", "timer_setup")
        if got:
            static_ok = True
            static_ev = "poll 与周期调度在**同一函数体**：%s" % (got[:2],)
            break
    if not static_ok:
        return False, ("找不到「poll 与定时器在同一函数体」的调用点 —— 只看"
                       "『文件里有定时器 API』会假绿（stfs_win.c 有 9 处无关 KeSetTimer）")

    log = root / "verify" / "evidence" / "r2-smart-periodic.log"
    meta = root / "verify" / "evidence" / "r2-smart-periodic.meta"
    if not log.is_file() or not meta.is_file():
        return False, (static_ev + "；**运行期证据缺失**（%s / %s）—— 静态证不出“真的按周期跑了”"
                       % (log.name, meta.name))
    import subprocess as _sp
    r = _sp.run([sys.executable, str(root / "verify" / "smart_periodic_evidence.py"),
                 str(log), "--meta", str(meta)], capture_output=True, text=True)
    out = ((r.stdout or "") + (r.stderr or "")).strip().replace(chr(10), " ")
    if r.returncode != 0:
        return False, static_ev + "；**运行期证据未过**：" + out[:160]
    return True, static_ev + "；运行期证据通过：" + out[:150]


def _func_bodies(t: str):
    """把一份 .c 切成 {函数名: 函数体}（够用的近似：顶层 `名字(...) {` 到行首 `}`）。"""
    out = {}
    for m in re.finditer(r"(?m)^[A-Za-z_][\w \*]*\b([a-z_][\w]*)\s*\([^;{]*\)\s*\{", t):
        name = m.group(1)
        i = m.end() - 1
        j = re.search(r"(?m)^\}", t[i:])
        out.setdefault(name, t[i:i + (j.start() if j else 6000)])
    return out


def r3(root: Path):
    """R3：xf 提交必须**真的落盘**（到达 write_fn）。

    ⚠️ 判据不能只看 `stfs_xf_commit_durable` 的**函数体**：它按设计调
    `stfs_xf_region_commit_begin/end`，而 write_fn 在那两个函数里。
    只锚本体 ⇒ **按设计做完也红**（这正是 design-audit 点过的 B3「锚错对象」）。
    ⇒ 走**一层调用图**：本体 + 本体直接调用的本文件函数。
    """
    hits = call_sites(root, "stfs_xf_commit_durable") + call_sites(root, "xf_commit_durable")
    direct, one_level = [], []
    for p in _files(root / "60-跨文件区", (".c",)):
        t = _strip(p.read_text(encoding="utf-8", errors="replace"))
        funcs = _func_bodies(t)
        body = funcs.get("stfs_xf_commit_durable")
        if body is None:
            continue
        if "write_fn" in body:
            direct.append(p.name)
            continue
        called = [n for n in funcs
                  if n != "stfs_xf_commit_durable" and re.search(r"\b" + re.escape(n) + r"\s*\(", body)]
        via = sorted(n for n in called if "write_fn" in funcs[n])
        if via:
            one_level.append(f"{p.name}: via {via[:2]}")
    if direct or one_level:
        return True, (f"xf_commit_durable 到达 write_fn：直接 {direct or '-'}；"
                      f"一层 {one_level or '-'}；调用点 {hits[:2]}")
    return False, ("stfs_xf_commit_durable 及其**一层被调函数**里都找不到 write_fn 调用"
                   "（锚旧 stfs_xf_commit 会假红：T7 另立 log 层，按设计做完也不绿）")


def _inside_guard(text: str, line_no: int, macros) -> str | None:
    """第 line_no 行（1-based）是否落在 `#ifdef/#ifndef/#if defined(<macros>)` 的块内？

    **为什么必须有这条**：R4 原来只 grep "调用点在不在某个 .c 里"，
    而 Linux 的 replay 整段在 `#ifdef STFS_LINUX_WITH_RULINGS`（**默认关**）里
    ⇒ 判据报了 OK，实际**默认路径根本不 replay** —— 和 Windows 的 opt-in 是**同一个缺陷**。
    这类"看不见 #ifdef"的假绿，是本仓反复出现的形状。
    """
    # 每层 = [命中宏 或 None, 是否在 #else 分支]
    # ⚠️ **必须处理 #else**：`#ifdef X ... #else ... #endif` 里，#else 之后的代码
    #    **不在** X 的守卫内。不处理会把"负对照分支"误判成"被开关关掉"。
    stack = []
    for ln in text.split("\n")[:line_no]:
        s = ln.strip()
        if re.match(r"#\s*(if|ifdef|ifndef)\b", s):
            hit = None
            for m in macros:
                if re.search(r"\b" + re.escape(m) + r"\b", s):
                    hit = m
                    break
            stack.append([hit, False])
        elif re.match(r"#\s*else\b", s):
            if stack:
                stack[-1][1] = not stack[-1][1]
        elif re.match(r"#\s*endif\b", s):
            if stack:
                stack.pop()
    for hit, in_else in stack:
        if hit and not in_else:
            return hit
    return None


def _macro_default_on(root: Path, pkg: str, macro: str) -> bool:
    """该宏在**默认构建**里生效吗？

    两个来源，任一成立即算默认生效：
      1. Makefile 里有一行 `-D<macro>` **不在任何 `ifeq/ifdef` 块内**；
      2. 源码里 `#define <macro>` 且不在条件块内。
    **为什么需要这条**：光看"调用点在 #ifdef 里"会**误判**——如果 Makefile 无条件
    `-D` 了那个宏，那段代码在默认构建里**是会编译的**。反过来，"宏存在但默认关"才是缺陷。
    """
    mk = root / pkg / "Makefile"
    if mk.is_file():
        lines = mk.read_text(encoding="utf-8", errors="replace").split("\n")
        depth = 0
        for ln in lines:
            s = ln.strip()
            if re.match(r"(ifeq|ifneq|ifdef|ifndef)\b", s):
                depth += 1
                continue
            if s.startswith("endif"):
                depth = max(0, depth - 1)
                continue
            if depth == 0 and ("-D" + macro) in s:
                return True
    for p in _files(root / pkg, (".h", ".c")):
        t = p.read_text(encoding="utf-8", errors="replace")
        if re.search(r"(?m)^\s*#\s*define\s+" + re.escape(macro) + r"\b", t):
            if _inside_guard(t, 10 ** 9, (macro,)) is None:
                return True
    return False


def _line_no(hit: str) -> int:
    m = re.search(r":(\d+)$", hit)
    return int(m.group(1)) if m else 0


def r4(root: Path):
    """断电修复：**两个驱动分开判**，且**必须看见 #ifdef 开关**。

    合规定义（裁定 4）：replay 在**默认**挂载路径上执行 ——
    不在 `g_stfs_rw_optin` 分支里、不在默认关闭的 `#ifdef` 里。
    """
    out, bad = [], []
    linux_guards = ("STFS_LINUX_WITH_RULINGS", "CONFIG_STFS_LINUX_WITH_RULINGS")
    win_guards = ("STFS_WIN_TEST_NO_REPLAY", "STFS_WIN_TEST_REPLAY_FORCE_BAD")
    # ---- Linux ----
    lin_files = list(_files(root / "linux-driver", (".c",)))
    lin_hits = [h for p in lin_files
                for h in call_sites(root, "stfs_journal_replay_timed", "linux-driver")
                if h.startswith(p.relative_to(root).as_posix())]
    lin_ok = []
    for h in lin_hits:
        rel = h.rsplit(":", 1)[0]
        t = (root / rel).read_text(encoding="utf-8", errors="replace")
        g = _inside_guard(t, _line_no(h), linux_guards)
        if g and _macro_default_on(root, "linux-driver", g):
            g = None      # 宏在默认构建里无条件定义 ⇒ 这段代码默认会编译 ⇒ 不算"默认关"
        if g:
            bad.append(f"Linux: replay 在 `#ifdef {g}`（**默认关**）里 ⇒ 默认路径不 replay（{rel}:{_line_no(h)}）")
        else:
            lin_ok.append(h)
    if not lin_hits:
        bad.append("Linux: 找不到 replay 调用点")
    elif lin_ok:
        out.append(f"Linux: replay 在默认路径 {lin_ok[:2]}")
    # ---- Windows ----
    # 2026-11-13：驱动侧收口后**两种形态都认** ——
    #   · 旧形态：直连 50 的 `stfs_journal_replay_timed(...)`（绕过公开 ABI）；
    #   · 新形态：表成员 `d->ktbl.journal_replay(...)`（B5 收口后的唯一形态）。
    # 只认旧形态会让"把直连换成表成员"这个**正确动作**被判成"找不到 replay 调用点"——
    # 那是判据在罚改对的人。两种都认，且都还要过下面的 #ifdef / rw_optin 门。
    win_hits = []
    for _sym in ("journal_replay", "stfs_journal_replay_timed"):
        win_hits += call_sites(root, _sym, "windows-driver")
    win_hits = sorted(set(win_hits), key=_line_no)
    if not win_hits:
        bad.append("Windows: 找不到 replay 调用点")
    for h in win_hits[:1]:
        rel = h.rsplit(":", 1)[0]
        t = (root / rel).read_text(encoding="utf-8", errors="replace")
        n = _line_no(h)
        g = _inside_guard(t, n, win_guards)
        if g:
            bad.append(f"Windows: replay 在 `#ifdef {g}` 里（{rel}:{n}）")
            continue
        # rw_optin 门：找到该行之前最近的 `if (g_stfs_rw_optin != 0u`
        gate = 0
        for i, ln in enumerate(t.split("\n")[:n], start=1):
            if "g_stfs_rw_optin" in ln and "if" in ln:
                gate = i
        if gate:
            bad.append(f"Windows: replay 在 `g_stfs_rw_optin` 分支里（门在 :{gate}，调用在 :{n}）"
                       f" ⇒ 默认 opt-in，默认路径不 replay")
        else:
            out.append(f"Windows: replay 在默认路径 {rel}:{n}")
    if bad:
        return False, "；".join(out + bad)
    return True, "；".join(out)


def r5(root: Path):
    neg = re.compile(r"禁止|不许|不是|违反|不得|别混用|该不该|作废")
    banned = ("设计上限", "与卷容量同量级")
    bad = []
    for p in _files(root):
        rel = p.relative_to(root).as_posix()
        if rel == "verify/ruling_gates.py" or rel.startswith("handoff-"):
            continue
        t = p.read_text(encoding="utf-8", errors="replace")
        for i, line in enumerate(t.splitlines(), 1):
            hl, hs = "设计上限" in line, "与卷容量同量级" in line
            if not (hl or hs) or neg.search(line) or line.lstrip().startswith("#"):
                continue
            if hs and not hl and not re.search(r"128|闸门|段数|数量上限", line):
                continue
            bad.append(f"{rel}:{i}")
    debt = None
    for p in _files(root):
        t = p.read_text(encoding="utf-8", errors="replace")
        if re.search(r"(?m)^#{1,6}\s*§?\s*D-4\b", t) or re.search(r"(?m)^\|.*\*\*D-4\*\*", t):
            debt = p.relative_to(root).as_posix()
            break
    if bad:
        return False, "禁止表述命中：" + "；".join(bad[:5])
    if not debt:
        return False, "债务表里找不到 D-4（闸门没登记 = 没到期日）"
    return True, f"无禁止表述；D-4 登记在 {debt}"


def r6(root: Path):
    """**主锚 = 仓内 STFS-RULINGS.md 的 R6 一节**（撤回"写死 handoff 路径"的错改）。"""
    rulings = root / "STFS-RULINGS.md"
    if not rulings.exists():
        return False, f"主锚缺失：{rulings.as_posix()}（裁定依据必须在仓内）"
    t = rulings.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"(?ms)^##\s*R6\b(.*?)(?=^##\s|\Z)", t)
    if not m:
        return False, "STFS-RULINGS.md 里找不到 R6 一节（主锚缺失，不是横幅缺失）"
    sec = m.group(1)
    if "作废" not in sec:
        return False, "R6 一节没有宣布「作废」（主锚未表态）"
    if not re.search(r"映射块|替代|R1\s*v2|内嵌\s*next", sec):
        return False, "R6 宣布作废但没写**替代关系**（映射块 / R1 v2）"
    return True, "STFS-RULINGS.md R6 节：已宣布作废并写替代关系（handoff 横幅是第二份，不进判据）"
def r7(root: Path):
    """唯一读法：**主锚 = 仓内 STFS-RULINGS.md 的 R7 一节**（B8：不再读仓外协作目录）。"""
    rulings = root / "STFS-RULINGS.md"
    if not rulings.exists():
        return False, f"主锚缺失：{rulings.as_posix()}"
    t = rulings.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"(?ms)^##\s*R7\b(.*?)(?=^##\s|\Z)", t)
    if not m:
        return False, "STFS-RULINGS.md 里找不到 R7 一节（主锚缺失）"
    sec = m.group(1)
    if not ("唯一读法" in sec and "判据 ≠ 检测" in sec):
        return False, "R7 一节缺「唯一读法」或「判据 ≠ 检测」（主锚未表态）"
    contra = re.compile(r"不做检测.*(不要写测试|无需测试|不用判据)|"
                        r"(不要写测试|无需测试|不用判据).*不做检测")
    for q in _files(root):
        rel = q.relative_to(root).as_posix()
        if rel == "verify/ruling_gates.py":
            continue
        for i, line in enumerate(q.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            if contra.search(line) and "不等于" not in line:
                return False, f"出现相反读法：{rel}:{i}"
    return True, "R7 主锚（仓内）：唯一读法在位；无相反读法"
    return True, "唯一读法在位；无相反读法"


def r8(root: Path):
    """L2 落在 **40 的挂载路径**；驱动侧只查"挂载失败把该码透出"。"""
    acq = call_sites(root, "stfs_meta_lease_acquire", "40-元数据引擎")
    if not acq:
        return False, "40 的挂载路径里找不到 stfs_meta_lease_acquire 真实调用行（L2 未落地）"
    # 驱动必须把"卷被别的实例租走"如实透出给上层。
    # ⚠️ 命中面 = **两个码都算**：v1.20.0 起专用码是 `STFS_ERR_VOLUME_LEASED`，
    #    而 40 内部在专用码落地前用的是 `STFS_ERR_ALREADY_MOUNTED`（临时码，注释里写明）。
    #    只认旧码 ⇒ 驱动改用专用码后这条判据会**假红**（判据自己过期，不是实现退步）。
    codes = ("STFS_ERR_VOLUME_LEASED", "STFS_ERR_ALREADY_MOUNTED", "VOLUME_LEASED", "ALREADY_MOUNTED")
    drv = []
    for pkg in ("windows-driver", "linux-driver"):
        for p in _files(root / pkg, (".c",)):
            txt = p.read_text(encoding="utf-8", errors="replace")
            if any(c in txt for c in codes):
                drv.append(p.relative_to(root).as_posix())
    if not drv:
        return False, (f"40 侧租约已接线（{acq[:2]}），但**驱动侧没有把租约冲突码透出**"
                       f"（任一：{codes[0]} / {codes[1]}） ⇒ 第二个写者会静默降级（drv-win/drv-linux 的活）")
    return True, f"40 租约调用点={acq[:2]}；驱动透出={drv[:2]}"


def r1_suff(root: Path):
    """R1 的**充分性**：端到端执行，不是静态断言。

    为什么要单独一条：r1 只证「release 入口被调用过」这个**必要条件**；删除路径完全可能
    「调了入口、只还了对象头」，簇照样漏（2026-11-12 实测就是这样：删 64 KiB 文件只还 1 簇、
    alloc_walk 少报 18 簇）。充分性只能靠**跑**。

    判据（与实现无关，不依赖 DELAYED 语义）：
      alloc_walk 里「消失」的簇数 **<=** 真正归还的簇数。
    生产链：file_open(CREATE) → write 64 KiB → dir_remove → recycle_sweep(force) → alloc_walk 对比。
    """
    exe = root / "tools" / "build" / ("api_write_probe" + (".exe" if os.name == "nt" else ""))
    # **先重建，再跑**（2026-11-12 verify 复核后改）：
    # 旧实现只查 exe.exists() ⇒ **源码改了没重建**时会拿旧二进制判绿 —— 正是铁则点名的
    # 「变异体编译失败时旧二进制还在」那一类假绿。判据必须**自持前置**（同
    # `selftest_format_provider.py` 先构建 uStfs.dll 的先例），否则"新鲜度"永远靠人记得。
    builder = root / "tools" / "build_api_write_probe.py"
    if not builder.exists():
        return False, f"探针构建脚本缺失：{builder.as_posix()} ⇒ 充分性无法验证（fail-closed）"
    try:
        b = subprocess.run([sys.executable, str(builder)], cwd=str(root),
                           capture_output=True, text=True, timeout=900)
    except Exception as e:
        return False, f"探针重建无法执行：{type(e).__name__}: {e}"
    if b.returncode != 0:
        blob = (b.stdout or "") + (b.stderr or "")
        # 只读环境（例如 verify 会话的沙箱写不进 tools/build/）⇒ 重建不可能成功。
        # 这时**不能**直接判绿，也**不能**假装重建过：改用**新鲜度判据**（只读、同样能抓"源码改了没重建"）。
        if ("AccessDenied" in blob or "Permission denied" in blob or "PermissionError" in blob):
            newest, newest_name = 0.0, ""
            for src in sorted((root / "tools").glob("*.c")) + sorted((root / "tools").glob("*.h")):
                try:
                    m = src.stat().st_mtime
                except OSError:
                    continue
                if m > newest:
                    newest, newest_name = m, src.name
            if not exe.exists():
                return False, "只读环境且 exe 不存在 ⇒ 充分性无法验证（fail-closed）"
            exe_m = exe.stat().st_mtime
            if newest > exe_m:
                return False, (f"只读环境无法重建，且**探针陈旧**：{newest_name} 比 exe 新 ⇒ "
                               f"源码改了没重建，旧二进制会给假绿（fail-closed）")
            # 新鲜度 OK ⇒ 继续用现有 exe 跑（证据仍是真的端到端执行）
        else:
            tail = blob.strip().splitlines()
            return False, (f"探针重建失败（rc={b.returncode}）⇒ 充分性无法验证（fail-closed）；"
                           f"**绝不用旧 exe 判绿**（源码改了没重建会给出假绿）。"
                           f"尾部：{tail[-1][:120] if tail else '无输出'}")
    if not exe.exists():
        return False, "探针重建报成功但 exe 不存在 ⇒ fail-closed（不许当成通过）"
    # **镜像必须自带**（2026-11-12 verify 实测）：探针默认镜像在**仓库外**
    # （`F:\Workspace\vm\api_write_probe.img`）。受限会话写不进那个目录 ⇒
    # `d0_format_volume` 直接返回 `DEVICE_WRITE_PROTECTED`（-121）⇒ 判据在任何沙箱会话里
    # **恒红**；两个会话共用同一个镜像还会互相踩（并发跑会读到对方写的半成品）。
    # ⇒ 判据自带镜像（仓内 `tools/build/`，已被 `*/build/` gitignore，每 checkout 一份）。
    # 这不是放宽：镜像写不进去时仍然红（见下面 rc=2 分支），只是把"前置"从仓库外挪成自持。
    image = root / "tools" / "build" / "r1s-probe.img"
    try:
        pr = subprocess.run([str(exe), "--image", str(image)], cwd=str(root),
                            capture_output=True, text=True, timeout=600)
    except Exception as e:  # 超时/无法执行都算没验证
        return False, f"探针无法执行：{type(e).__name__}: {e}"
    tail = ""
    for line in (pr.stdout or "").splitlines():
        if "API 写取证" in line:
            tail = line.strip()
    if pr.returncode == 0:
        return True, f"端到端执行通过：{tail or 'rc=0'}"
    # **rc=2 要单独报**（Lead 2026-11-12）：探针自身 rc=2 是"前置不满足 / 重建竞态"
    # （实测：撞上别人正在改 05/80 的窗口就会这样），**不是删除回收失败**。
    # 旧实现把两者都写成"端到端执行失败"⇒ 下一个人会去查错方向。
    lines_out = [x for x in (pr.stdout or "").splitlines() if x.strip()]
    extra = " ｜ ".join(lines_out[-3:])[:240] if lines_out else "无输出"
    if pr.returncode == 2:
        return False, ("**探针自身前置不满足（rc=2）** —— 不是删除回收失败，"
                       "很可能是重建/前置竞态（别人正在改 05/80 时会撞上）。"
                       f"探针输出尾部：{extra}")
    return False, (f"端到端执行失败（rc={pr.returncode}）：{tail or '无摘要'} ⇒ "
                   f"删除回收有泄漏，见 verify/evidence/r1-reclaim-2026-11-12.txt ｜ 尾部：{extra}")


def _fn_body(text: str, sym: str):
    """取 `sym` 的**函数体**（只认定义，不认调用）；**容忍多行签名**。

    为什么不用现成的 `_func_bodies`（2026-11-13 实测）：它的正则要求签名**一行内**以 `{` 结尾，
    而真实实现与 R9 的合成夹具都是多行签名 ⇒ 切不出函数体 ⇒ 判据会**恒红**（判据自己的 bug，
    不是实现退步）。这里改成"找到 `sym(` → 配平括号 → 下一个非空白字符必须是 `{`"。
    """
    for m in re.finditer(r"\b" + re.escape(sym) + r"\s*\(", text):
        i = m.end() - 1
        depth = 0
        j = i
        while j < len(text):
            if text[j] == "(":
                depth += 1
            elif text[j] == ")":
                depth -= 1
                if depth == 0:
                    break
            j += 1
        k = j + 1
        while k < len(text) and text[k] in " \t\r\n":
            k += 1
        if k >= len(text) or text[k] != "{":
            continue                      # 是调用/声明，不是定义
        depth = 0
        e = k
        while e < len(text):
            if text[e] == "{":
                depth += 1
            elif text[e] == "}":
                depth -= 1
                if depth == 0:
                    break
            e += 1
        return text[k:e + 1]
    return None


def r9(root: Path):
    """R9：`file_query` 的反向指针 = **版本门控**（主锚 `STFS-RULINGS.md` 的 R9 节）。

    为什么现在才加（Lead 2026-11-13 派单）：R9 之前**只活在裁定文档里** —— `ruling_gates`
    里没有它的检查，等于"裁定了但没人守"。这条按四条**可机械核**的事实判（都不需要真机）：
      ① **唯一入口**：`stfs_meta_file_query_by_id` 有声明（.h）+ 实现（.c），调用点只在 05；
      ② **旧卷门控在位**：实现体里出现 `format_minor` 类常量 **且** `STFS_ERR_NOT_SUPPORTED`；
      ③ **错误码不许混**：实现体里 `NOT_FOUND` 与 `NOT_SUPPORTED` 两条路径都在；
      ④ **行结构已改名**：`stfs_meta_layout.h` 里 `parent_folder_id` / `attrs_slot` **同结构体**，
         且该结构体里**不再有** `reserved0` / `reserved1` 成员。

    **三态**：现在实现没落地 ⇒ 如实 **FAIL**（不是跳过、不是 PARTIAL 白名单）；落地后自己转绿。
    如实标注：本条判的是**静态必要条件**（门控/字段/错误码在不在），N=8 的端到端逐个查不在本条内。
    """
    sym = "stfs_meta_file_query_by_id"
    decl = []
    for p in _files(root, (".h",)):
        body = _strip(p.read_text(encoding="utf-8", errors="replace"))
        if re.search(r"\b" + sym + r"\s*\(", body):
            decl.append(p.relative_to(root).as_posix())
    impl = []
    for p in _files(root, (".c",)):
        body = _strip(p.read_text(encoding="utf-8", errors="replace"))
        if re.search(r"\b" + sym + r"\s*\(", body):
            impl.append((p, body))
    if not decl:
        return False, (f"R9 未落地：`{sym}` 没有声明（.h）⇒ 裁定只活在文档里"
                       f"（如实红；实现落地后本判据自己转绿）")

    # **定义 ≠ 被提到**：调用点（05 的 `assembly.c`）也含 `sym(`，但它切不出函数体。
    # 所以这里必须找"有函数体"的那一份 —— 否则会把调用点当实现，然后判"切不出来"（假红）。
    impl_path = impl_body = fn = None
    for cand, cand_body in impl:
        b = _fn_body(cand_body, sym)
        if b is not None:
            impl_path, impl_body, fn = cand, cand_body, b
            break
    if impl_path is None:
        where = [c.relative_to(root).as_posix() for c, _ in impl]
        return False, (f"R9 未落地：`{sym}` 只有调用、没有**定义**（.c 里切不出函数体；"
                       f"提到它的文件={where[:3]}）⇒ 如实红")
    impl_rel = impl_path.relative_to(root).as_posix()

    probs = []
    if "format_minor" not in fn and "STFS_DISK_FORMAT_MINOR_REVERSE_PTR" not in fn:
        probs.append("旧卷门控缺失（函数体里既无 format_minor 也无 STFS_DISK_FORMAT_MINOR_REVERSE_PTR）")
    if "STFS_ERR_NOT_SUPPORTED" not in fn:
        probs.append("没有 STFS_ERR_NOT_SUPPORTED 路径（旧卷必须如实报「这个卷查不了」）")
    if "STFS_ERR_NOT_FOUND" not in fn:
        probs.append("没有 STFS_ERR_NOT_FOUND 路径（「没有这个文件」与「这个卷查不了」不许混成一个码）")

    lay = root / "40-元数据引擎" / "stfs_meta_layout.h"
    if not lay.exists():
        probs.append("40 的 stfs_meta_layout.h 不在（行结构无从核）")
    else:
        t = _strip(lay.read_text(encoding="utf-8", errors="replace"))
        blocks = []
        for m in re.finditer(r"(?m)^(typedef\s+)?struct\b[^;{]*\{", t):
            i = m.end() - 1
            depth = 0
            j = i
            while j < len(t):
                if t[j] == "{":
                    depth += 1
                elif t[j] == "}":
                    depth -= 1
                    if depth == 0:
                        break
                j += 1
            blocks.append(t[i:j + 1])
        same = [b for b in blocks if "parent_folder_id" in b and "attrs_slot" in b]
        if not same:
            probs.append("行结构未改名：parent_folder_id 与 attrs_slot 不在**同一结构体**内")
        elif any(re.search(r"\breserved[01]\b", b) for b in same):
            probs.append("改名不彻底：该结构体里仍有 reserved0 / reserved1 成员")

    sites = call_sites(root, sym)
    bad_sites = [s for s in sites
                 if s.split("/")[0] not in ("05-API装配层", "40-元数据引擎")
                 and not s.startswith(impl_rel)]
    if bad_sites:
        probs.append(f"调用点跑到 05 之外：{bad_sites[:3]}（R9 要求 05 只做结构转换）")

    if probs:
        return False, "R9 部分落地但硬要求未满足：" + "；".join(probs)
    return True, (f"唯一入口 `{sym}`（声明 {decl[0]} / 实现 {impl_rel}）；"
                  f"旧卷门控=format_minor；NOT_FOUND 与 NOT_SUPPORTED 分列；"
                  f"行结构 parent_folder_id/attrs_slot 同结构体且无 reserved0/1"
                  f"（静态必要条件；N=8 端到端不在本条内）")


CHECKS = [("R1 删除回收（生产路径）", r1),
          ("R1s 删除回收·充分性（端到端）", r1_suff), ("R2 SMART 周期触发", r2),
          ("R3 跨文件区 durable", r3), ("R4 断电修复（两驱动分开）", r4),
          ("R5 128 闸门=债务 D-4", r5), ("R6 508 作废（仓内主锚）", r6),
          ("R7 不做检测唯一读法", r7), ("R8 多进程 L2", r8),
          ("R9 file_query 版本门控", r9)]


def judge(root: Path = REPO) -> int:
    rulings = root / "STFS-RULINGS.md"
    if not rulings.exists():
        print(f"=== 判据载体缺失：{rulings} —— 裁定依据不在仓内 ⇒ 红 ===")
        return 1
    print(f"=== {len(CHECKS)} 条裁定的机械判据（依据 {rulings.name}；fail-closed）===")
    print("    PARTIAL = 静态判据只证必要条件，充分性未验证 ⇒ 不算绿")
    bad = part = 0
    for name, fn in CHECKS:
        try:
            ok, ev = fn(root)
        except Exception as e:
            ok, ev = False, f"判据异常：{type(e).__name__}: {e}"
        if ok and name in PARTIAL_CHECKS:
            print(f"  PART {name:<24} {ev[:150]}")
            print("        └ 充分性未验证（运行期/真机证据缺）")
            part += 1
            bad += 1
            continue
        print(f"  {'OK  ' if ok else 'FAIL'} {name:<24} {ev[:150]}")
        bad += 0 if ok else 1
    print(f"\n==== ruling_gates：通过 {len(CHECKS) - bad}，PARTIAL {part}，失败 {bad - part} ====")
    return 0 if bad == 0 else 1


def self_test() -> int:
    """**五种假绿形态**必须被抓（audit 第四轮 B9 点名）：
    ① 定义当调用 ② 无关 API 当证据 ③ 散文提到当有人跑 ④ 锚错对象 ⑤ 判据改成能过。"""
    import tempfile
    ok_n, bad_n = 0, 0

    def chk(cond, label, detail=""):
        nonlocal ok_n, bad_n
        if cond:
            ok_n += 1
            print(f"  OK    {label}")
        else:
            bad_n += 1
            print(f"  FAIL  {label}  —— {detail}")

    with _tmpdir.tmpdir() as td:
        root = Path(td)
        (root / "60-跨文件区").mkdir(parents=True)
        # ① 定义当调用：只有定义、没有调用
        (root / "60-跨文件区" / "a.c").write_text(
            "stfs_status_t stfs_xf_commit_durable(stfs_xf_write_fn w, void *c)\n{\n  (void)w;\n  return 0;\n}\n",
            encoding="utf-8")
        ok, ev = r3(root)
        chk(not ok, "① 定义当调用（函数体里没调 write_fn）⇒ 红", ev)
        (root / "60-跨文件区" / "a.c").write_text(
            "stfs_status_t stfs_xf_commit_durable(stfs_xf_write_fn write_fn, void *c)\n"
            "{\n  return write_fn(c, 0, 0);\n}\n",
            encoding="utf-8")
        ok, ev = r3(root)
        chk(ok, "①正例 真的调 write_fn ⇒ 绿", ev)

        # ② 无关 API 当证据：文件里有定时器但 poll 不在同一函数
        (root / "windows-driver").mkdir()
        # 多行函数体（单行写法会让"函数起点"启发式失效 ⇒ 那是夹具的错，不是判据的错）
        (root / "windows-driver" / "w.c").write_text(
            "void timer_a(void)\n{\n  KeSetTimer(0, 0, 0);\n}\n\n"
            "void smart(void)\n{\n  stfs_st_smart_poll(0, 0);\n}\n",
            encoding="utf-8")
        ok, ev = r2(root)
        chk(not ok, "② 无关 API 当证据（定时器与 poll 不同函数）⇒ 红", ev)

        # ③ 散文提到当有人跑 / ④ 锚错对象：由 orphan_criteria 与本文件各管一段，这里验 ④
        (root / "40-元数据引擎").mkdir()
        (root / "40-元数据引擎" / "ledger.c").write_text(
            "static void t(void){ (void)stfs_meta_lease_acquire; }\n", encoding="utf-8")
        ok, ev = r8(root)
        chk(not ok, "④ 锚错对象（只有名字没有调用）⇒ 红", ev)

        # ⑤ 判据改成能过：主锚缺失时必须红
        ok, ev = r6(root)
        chk(not ok, "⑤ 判据改成能过（主锚 STFS-RULINGS.md 缺失）⇒ 红", ev)

        # ⑥ 探针前置缺失 ⇒ R1s 必须红（fail-closed；不许"没探针就算过"）
        ok, ev = r1_suff(root)
        chk(not ok, "⑥ R1s 探针构建脚本缺失 ⇒ 红（fail-closed，不拿旧 exe 判绿）", ev)

        # ⑦⑧ R9：双向都要有牙（Lead 2026-11-13：R9 之前只活在文档里）
        #    ⑦ 负对照：实现缺失 ⇒ 必须**红**（不许当成"还没做所以跳过"）
        ok, ev = r9(root)
        chk(not ok, "⑦ R9 实现缺失 ⇒ 红（裁定不许只活在文档里）", ev)
        #    ⑧ 正例：四条硬要求都满足的合成夹具 ⇒ 必须**绿**（防"修成恒红"）
        (root / "40-元数据引擎").mkdir(exist_ok=True)
        (root / "05-API装配层").mkdir(exist_ok=True)
        (root / "40-元数据引擎" / "meta.h").write_text(
            "stfs_status_t stfs_meta_file_query_by_id(stfs_meta_context_t *c, uint64_t id,\n"
            "                                        uint64_t *out_parent, void *out_dirent,\n"
            "                                        void *out_attrs);\n", encoding="utf-8")
        (root / "40-元数据引擎" / "file.c").write_text(
            "stfs_status_t stfs_meta_file_query_by_id(stfs_meta_context_t *c, uint64_t id,\n"
            "                                        uint64_t *out_parent, void *out_dirent,\n"
            "                                        void *out_attrs)\n{\n"
            "    if (c->volume_format_minor < STFS_FORMAT_MINOR_REVERSE_PTR) {\n"
            "        return STFS_ERR_NOT_SUPPORTED;   /* 旧卷：这个卷查不了 */\n"
            "    }\n"
            "    if (!row_exists(c, id)) {\n"
            "        return STFS_ERR_NOT_FOUND;       /* 没有这个文件 */\n"
            "    }\n"
            "    return STFS_OK;\n}\n", encoding="utf-8")
        (root / "40-元数据引擎" / "stfs_meta_layout.h").write_text(
            "typedef struct {\n"
            "    uint32_t obj_cluster;\n"
            "    uint32_t parent_folder_id;   /* R9：反向指针（仅 format_minor 置位时有效） */\n"
            "    uint32_t attrs_slot;\n"
            "} stfs_meta_row_t;\n", encoding="utf-8")
        (root / "05-API装配层" / "assembly.c").write_text(
            "stfs_status_t stfs_file_query_by_id(stfs_volume_t v, uint64_t id, void *o)\n{\n"
            "    return stfs_meta_file_query_by_id(v->mctx, id, NULL, NULL, o);\n}\n",
            encoding="utf-8")
        ok, ev = r9(root)
        chk(ok, "⑧ R9 四条硬要求齐备 ⇒ 绿（不误伤）", ev)

    print(f"  —— ruling_gates 判据自检：通过 {ok_n}，失败 {bad_n}")
    return 0 if bad_n == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    return self_test() if a.self_test else judge()


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())