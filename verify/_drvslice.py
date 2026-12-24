#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""_drvslice.py —— 驱动切片生成器：按引用闭包纳入定义、未纳入的函数自动打桩。

为什么存在（私有仓 #25）
------------------------
selftest_driver_diag.py 用「行号区域」、selftest_driver_pnp.py 用「函数名单」从
windows-driver/stfs_win.c 抽生产代码。被抽到的代码一旦引用区域外的 static 辅助函数
或文件级变量，生成物就编译不过 —— 而脚本当时把「编译失败」折叠成「没跑到」，
门禁再报成「缺证据=...」，于是两条判据长期假红。

两次真实现场（2026-12-09 实测的原始错误）：
  * diag：:1240 调 StfsWinErrBeaconDrain（定义在 :8555，区域 217-1470 之外）
          ⇒ lld-link: error: undefined symbol: StfsWinErrBeaconDrain
  * pnp ：StfsWinDispatch 写 g_errb_cur_major（定义在 :1458）
          ⇒ error: use of undeclared identifier g_errb_cur_major

本模块把「切片需要什么」交给引用闭包，而不是人手维护行号/名单：
  * 文件级变量 / 类型 / 唯一的 #define ⇒ 原样纳入（值、初值、布局与生产一致）；
  * 被引用但未纳入的 static 函数 ⇒ 生成零值桩（return (类型)0;），
    并逐条打印真实定义行号 —— 桩是显式的，不静默；
  * 名字在源文件里找不到 ⇒ 记入 unresolved（来自头文件 / mock，属正常）；
  * #if/#elif 有多份定义的宏/类型 ⇒ 不猜（记入 ambiguous）：挑错变体会把常量
    悄悄换掉（例：STFS_DIAG_KEY 有 3 份，默认键是第 3 份）。这类名字由脚本自带的
    preamble 定义，或让编译失败原样暴露出来。

★为什么函数用桩而不是「把真实定义也拉进来」：真实定义会继续拉依赖，最终把整条
错误码映射链 / trace 链 / SMART 链拖进 diag 切片（实测闭包 61 KB → 132 KB），
而这些代码本来就不在本回归的契约里，且 mock 没提供它们需要的内核面。桩把边界
画清楚：切片测的是种子函数的契约，边界外的调用只是符号。

★为什么索引是「行首候选 + 按需配平」而不是「从文件头顺序扫描」：stfs_win.c 里有
#ifdef 分支各写一半花括号（只有一支被预处理保留），所以**原始文本的花括号本来就不
配平**（实测全文 3555 个左花括号 vs 3554 个右花括号，缺口就落在 :12910 的
StfsWinMountPtPublish 里）。顺序扫描一旦撞上它就是整段失联（实测 :12910 之后的
1 万多行全被吞掉，连 StfsWinClaimDispatch 都索引不到）。现在只按行首关键字登记候选、
**真正要用的那个定义才去配平**：既不被远处的不配平拖累，也仍然只取真实源码。
"""
from __future__ import annotations

import re

ID_RE = re.compile(r"[A-Za-z_]\w*")

# 桩的返回类型里要剥掉的存储类/调用约定修饰（其余原样当类型用）。
STORAGE_TOKENS = frozenset((
    "static", "inline", "__inline", "__forceinline", "FORCEINLINE", "extern",
    "__stdcall", "__cdecl", "__fastcall", "NTAPI", "STDNTCALL", "WINAPI",
))

# 声明里的关键字（不能当作变量名/类型名登记）。
KEYWORDS = frozenset((
    "static", "extern", "typedef", "struct", "union", "enum", "void", "const",
    "volatile", "unsigned", "signed", "int", "long", "short", "char", "float",
    "double", "return",
))

# 自检注入：故意制造一次编译错误，用来证明「编译失败」不会被报成「缺证据」。
INJECT_COMPILE_ERROR = (
    "static ULONG stfs_slice_injected_fn(void) { return stfs_slice_injected_symbol_zz; }"
)
INJECT_SYMBOL = "stfs_slice_injected_symbol_zz"


class SliceError(RuntimeError):
    pass


class Unit(object):
    """源文件里一个顶层定义：名字、种类、字节区间、起始行号。"""

    __slots__ = ("name", "kind", "start", "end", "line", "brace")

    def __init__(self, name, kind, start, end, line, brace=-1):
        self.name = name
        self.kind = kind          # macro / type / func / var / seed
        self.start = start
        self.end = end
        self.line = line
        self.brace = brace        # func：函数体左花括号的位置（签名结束处）

    def __repr__(self):
        return "<%s %s @:%d>" % (self.kind, self.name, self.line)


def mask_source(src: str) -> str:
    """注释与字符串/字符字面量替换成空格（保留换行与长度）—— 之后按位置切片仍对齐。"""
    out = list(src)
    n = len(src)
    i = 0
    while i < n:
        c = src[i]
        if c == "/" and i + 1 < n and src[i + 1] == "*":
            j = src.find("*/", i + 2)
            j = n - 2 if j < 0 else j
            for k in range(i, min(j + 2, n)):
                if out[k] != "\n":
                    out[k] = " "
            i = j + 2
        elif c == "/" and i + 1 < n and src[i + 1] == "/":
            j = src.find("\n", i)
            j = n if j < 0 else j
            for k in range(i, j):
                if out[k] != "\n":
                    out[k] = " "
            i = j
        elif c in "\"'":
            q = c
            j = i + 1
            while j < n:
                if src[j] == "\\":
                    j += 2
                    continue
                if src[j] == q:
                    j += 1
                    break
                if src[j] == "\n":
                    break
                j += 1
            for k in range(i, min(j, n)):
                if out[k] != "\n":
                    out[k] = " "
            i = j
        else:
            i += 1
    return "".join(out)


def line_of(text: str, pos: int) -> int:
    return text.count("\n", 0, pos) + 1


def brace_end(masked: str, open_idx: int) -> int:
    """masked[open_idx] 是左花括号，返回配对右花括号的位置。"""
    depth = 0
    i = open_idx
    n = len(masked)
    while i < n:
        c = masked[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    raise SliceError("花括号不配平（偏移 %d，行 %d）—— 多半是 #if/#else 各写了一半花括号"
                     % (open_idx, line_of(masked, open_idx)))


def _skip_directive(masked: str, i: int) -> int:
    """从井号起跳到指令结束（含反斜杠续行）。"""
    n = len(masked)
    while i < n:
        j = masked.find("\n", i)
        if j < 0:
            return n
        if j > 0 and masked[j - 1] == "\\":
            i = j + 1
            continue
        return j + 1
    return n


def _split_top_commas(text: str) -> list[str]:
    parts = []
    depth = 0
    cur = []
    for ch in text:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    parts.append("".join(cur))
    return parts


def _declarator_names(masked_decl: str) -> list[str]:
    """声明里的名字（多声明符 / 数组 / 位域 / 初值都处理）。"""
    body = masked_decl.strip().rstrip(";").strip()
    names = []
    for part in _split_top_commas(body):
        part = part.split("=")[0]
        cleaned = []
        depth = 0
        for ch in part:
            if ch == "[":
                depth += 1
                continue
            if ch == "]":
                depth -= 1
                continue
            if ch == ":" and depth == 0:
                break
            if depth == 0:
                cleaned.append(ch)
        ids = ID_RE.findall("".join(cleaned))
        if not ids:
            continue
        nm = ids[-1]
        if nm in KEYWORDS:
            continue
        names.append(nm)
    return names


def stmt_boundary(masked: str, start: int) -> tuple[str, int]:
    """一条顶层语句的边界：("semi", 分号位置) 或 ("brace", 左花括号位置)。

    初值里的花括号（数组/结构体）按配平跳过，不算语句体。
    """
    n = len(masked)
    k = start
    pd = bd = 0
    saw_eq = False
    while k < n:
        c = masked[k]
        if c == "(":
            pd += 1
        elif c == ")":
            pd = pd - 1 if pd else 0
        elif c == "[":
            bd += 1
        elif c == "]":
            bd = bd - 1 if bd else 0
        elif pd == 0 and bd == 0:
            if c == "=":
                saw_eq = True
            elif c == ";":
                return "semi", k
            elif c == "{":
                if saw_eq:
                    k = brace_end(masked, k)
                else:
                    return "brace", k
            elif c == "}":
                return "semi", k
        k += 1
    raise SliceError("语句没有边界（偏移 %d，行 %d）" % (start, line_of(masked, start)))


class SourceIndex(object):
    """顶层定义索引：行首候选（不配平）+ 按需配平（只配真正要用的那个定义）。"""

    def __init__(self, src: str):
        self.src = src
        self.masked = mask_source(src)
        self.candidates: dict[str, list[tuple[str, int]]] = {}
        self._resolved = {}
        self._build_candidates()

    # ---- 候选登记（只看行首，不做花括号配平）-----------------------------
    def _add(self, name: str, kind: str, pos: int) -> None:
        if not name or name in KEYWORDS:
            return
        self.candidates.setdefault(name, []).append((kind, pos))

    def _build_candidates(self) -> None:
        masked = self.masked
        pos = 0
        pending_typedef = -1
        for line in masked.split("\n"):
            if line.startswith("#"):
                mm = re.match(r"#\s*define\s+([A-Za-z_]\w*)", line)
                if mm:
                    self._add(mm.group(1), "macro", pos)
            elif line.startswith("typedef"):
                if "(" not in line:
                    for nm in _declarator_names(line):
                        self._add(nm, "type", pos)
                else:
                    mm = re.search(r"\(\s*\*\s*([A-Za-z_]\w*)\s*\)", line)
                    if mm:
                        self._add(mm.group(1), "type", pos)
                pending_typedef = pos
            elif line.startswith(("struct ", "union ", "enum ")):
                mm = re.match(r"(?:struct|union|enum)\s+([A-Za-z_]\w*)", line)
                if mm:
                    self._add(mm.group(1), "type", pos)
            elif line.startswith("}"):
                if pending_typedef >= 0:
                    mm = re.match(r"\}\s*([A-Za-z_]\w*)", line)
                    if mm:
                        self._add(mm.group(1), "type", pending_typedef)
                    for nm in _declarator_names(line):
                        self._add(nm, "type", pending_typedef)
                    pending_typedef = -1
            elif line.startswith("static"):
                paren = line.find("(")
                if paren > 0 and "=" not in line[:paren] and ";" not in line[:paren]:
                    mm = re.search(r"([A-Za-z_]\w*)\s*$", line[:paren])
                    if mm:
                        self._add(mm.group(1), "func", pos)
                if "(" not in line:
                    # 变量（可能带初值；名字在首行就够，跨度按需配平）
                    if ";" in line or line.rstrip().endswith(("{", "=", ",")):
                        for nm in _declarator_names(line):
                            self._add(nm, "var", pos)
            pos += len(line) + 1

    # ---- 按需配平 ---------------------------------------------------------
    def _materialize(self, name: str, kind: str, start: int):
        masked = self.masked
        line = line_of(masked, start)
        if kind == "macro":
            j = _skip_directive(masked, start)
            return Unit(name, "macro", start, j - 1, line)
        if kind == "func":
            bound, pos = stmt_boundary(masked, start)
            if bound != "brace":
                return None                      # 前置声明 ⇒ 换下一个候选
            close = brace_end(masked, pos)
            return Unit(name, "func", start, close, line, brace=pos)
        if kind == "var":
            bound, pos = stmt_boundary(masked, start)
            if bound != "semi":
                return None
            return Unit(name, "var", start, pos, line)
        if kind == "type":
            bound, pos = stmt_boundary(masked, start)
            if bound == "semi":
                return Unit(name, "type", start, pos, line)
            close = brace_end(masked, pos)
            j = close
            n = len(masked)
            while j < n and masked[j] != ";":
                if masked[j] == "{":
                    j = brace_end(masked, j)
                j += 1
            return Unit(name, "type", start, j, line)
        return None

    # ---- 查询 -------------------------------------------------------------
    def resolve(self, name: str):
        """唯一可用的定义 ⇒ (Unit, None)；多份不同定义 ⇒ (ambiguous, 候选)；
        找不到 ⇒ (None, None)。结果缓存（闭包里同名会被反复问到）。"""
        if name in self._resolved:
            return self._resolved[name]
        cands = self.candidates.get(name)
        if not cands:
            self._resolved[name] = (None, None)
            return self._resolved[name]
        defs = []
        for kind, start in cands:
            try:
                u = self._materialize(name, kind, start)
            except SliceError:
                continue
            if u is not None:
                defs.append(u)
        if not defs:
            got = (None, None)
        elif len(set(self.text(u) for u in defs)) > 1:
            got = ("ambiguous", defs)
        else:
            got = (defs[0], None)
        self._resolved[name] = got
        return got

    def text(self, u: Unit) -> str:
        return self.src[u.start:u.end + 1]


class Slice(object):
    """种子 + 编译驱动的最小闭包：编译器说缺谁就补谁。"""

    def __init__(self, index: SourceIndex):
        self.idx = index
        self.seeds: list[Unit] = []
        self.extras: list[Unit] = []
        self.stubs: list[Unit] = []
        self.ambiguous: set[str] = set()
        self.unresolved: set[str] = set()

    # ---- 种子 -------------------------------------------------------------
    def add_seed_span(self, name: str, start: int, end: int) -> Unit:
        u = Unit(name, "seed", start, end, line_of(self.idx.masked, start))
        self.seeds.append(u)
        return u

    def add_seed_name(self, name: str) -> Unit:
        unit, _cands = self.idx.resolve(name)
        if unit is None:
            raise SliceError("找不到函数 %s" % name)
        if unit == "ambiguous":
            raise SliceError("函数 %s 在源文件里有多份不同定义（#if 变体）" % name)
        if unit.kind != "func":
            raise SliceError("%s 不是函数定义（kind=%s）" % (name, unit.kind))
        self.seeds.append(unit)
        return unit

    # ---- 补片 -------------------------------------------------------------
    @staticmethod
    def _inside_any(u: Unit, spans) -> bool:
        for s in spans:
            if u.start >= s.start and u.end <= s.end:
                return True
        return False

    def add_for_missing(self, names) -> list[tuple[str, str, int]]:
        """编译器说缺谁就补谁：变量/类型/宏原样纳入，函数打桩。

        返回 [(kind, name, line)]（本次新补的），供调用方打印在输出里。
        """
        added = []
        for name in names:
            unit, _cands = self.idx.resolve(name)
            if unit is None:
                self.unresolved.add(name)
                continue
            if unit == "ambiguous":
                self.ambiguous.add(name)
                continue
            if self._inside_any(unit, self.seeds) or self._inside_any(unit, self.extras) \
                    or self._inside_any(unit, self.stubs):
                continue
            if unit.kind == "func":
                self.stubs.append(unit)
            elif unit.kind in ("var", "type", "macro"):
                self.extras.append(unit)
            else:
                continue
            added.append((unit.kind, unit.name, unit.line))
        self.extras.sort(key=lambda u: u.start)
        self.stubs.sort(key=lambda u: u.start)
        return added

    # ---- 渲染 -------------------------------------------------------------
    def stub_text(self, u: Unit) -> str:
        """签名 + 零值返回的桩体。真实定义行号写在注释里。

        ★返回写法用**复合字面量** return (类型){0}; 而不是 (类型)0：
        结构体/联合体也能零值返回（(类型)0 对结构体不是合法 C），所以「下次有人加一个
        返回结构体的 static 辅助函数」也不会因为桩本身编译不过而断判据。
        void 类型没有复合字面量 ⇒ 只写 return;。
        """
        head = self.idx.masked[u.start:u.brace].strip()
        mm = re.search(r"([A-Za-z_]\w*)\s*\(", head)
        if not mm:
            raise SliceError("桩：解析不出函数名（行 %d）" % u.line)
        ret_tokens = [t for t in head[:mm.start()].split() if t not in STORAGE_TOKENS]
        ret = " ".join(ret_tokens)
        body = "    return;" if ret in ("", "void", "VOID") else "    return (%s){0};" % ret
        return ("%s\n{   /* slice stub：不在本回归的切片内（真实实现 @:%d）；"
                "零值返回，调用它只证明符号在 */\n%s\n}"
                % (head, u.line, body))

    def emit_split(self):
        """(前置片段, 种子片段)。前置次序：宏/类型 → 桩 → 变量。

        为什么是这个次序：桩的签名里可能出现类型（类型必须先于桩）；种子会用到变量；
        变量初值只能是常量，所以变量与桩之间没有依赖。
        """
        idx = self.idx
        head = [(idx.text(u), u.line) for u in self.extras if u.kind in ("macro", "type")]
        stubs = [(self.stub_text(u), u.line) for u in self.stubs]
        vars_ = [(idx.text(u), u.line) for u in self.extras if u.kind == "var"]
        seeds = [(idx.text(u), u.line) for u in self.seeds]
        return head + stubs + vars_, seeds

    def emit(self) -> list[tuple[str, int]]:
        """按编译顺序返回 [(源码文本, 源行号)]。"""
        prefix, seeds = self.emit_split()
        return prefix + seeds

    def report(self) -> list[str]:
        lines = []
        for u in self.extras:
            lines.append("[slice] 纳入     %-6s %-34s @:%d" % (u.kind, u.name, u.line))
        for u in self.stubs:
            lines.append("[slice] 打桩     func   %-34s @:%d（切片外，零值桩）" % (u.name, u.line))
        if self.ambiguous:
            lines.append("[slice] WARN 多份定义的宏/类型（#if 变体，未猜）：%s"
                         % ", ".join(sorted(self.ambiguous)))
        if self.unresolved:
            lines.append("[slice] WARN 源文件里找不到的符号（应由头文件 / mock 提供）：%s"
                         % ", ".join(sorted(self.unresolved)))
        return lines


# ---------------------------------------------------------------------------
# 编译驱动的最小闭包：缺什么补什么（不猜、不预拉）
# ---------------------------------------------------------------------------
MISSING_PATTERNS = (
    re.compile(r"error: use of undeclared identifier '([A-Za-z_]\w*)'"),
    re.compile(r"error: unknown type name '([A-Za-z_]\w*)'"),
    re.compile(r"error: (?:implicit declaration of function|call to undeclared function) "
               r"'([A-Za-z_]\w*)'"),
    re.compile(r"(?:lld-link|ld): error: undefined symbol: ([A-Za-z_]\w*)"),
)


def missing_symbols(output: str) -> list[str]:
    """编译器输出里的缺失符号（去重、保持出现顺序）。"""
    got: list[str] = []
    for ln in (output or "").splitlines():
        for pat in MISSING_PATTERNS:
            mm = pat.search(ln)
            if mm:
                nm = mm.group(1)
                if nm not in got:
                    got.append(nm)
    return got


def compile_closure(sl, build, compile_once, max_rounds: int = 6, log=print):
    """编译驱动的最小闭包：编译 → 解析缺失符号 → 补片/打桩 → 重编译。

    返回 (ok, rc, out, prefix, seed_parts)；ok=False 时 out 是最后一轮的编译器输出原文。

    ★为什么不做「先按源码引用闭包」：实测那会把错误码映射链 / trace 链 / 结构体一路
    拖进来（61 KB → 132 KB、202 个定义），而它们的字段类型来自真实头文件、mock 里没有，
    于是冒出 20+ 个 unknown type name —— 补得越多越编译不过。以编译器为准只补真正缺的
    符号，边界最小；编译器没说缺的东西一个都不加。
    """
    out = ""
    rc = 0
    prefix: list[tuple[str, int]] = []
    seed_parts: list[tuple[str, int]] = []
    for _round in range(max_rounds):
        prefix, seed_parts = sl.emit_split()
        build(prefix, seed_parts)
        rc, out = compile_once()
        if rc == 0:
            return True, rc, out, prefix, seed_parts
        added = sl.add_for_missing(missing_symbols(out))
        for kind, name, line in added:
            log("[slice] 编译驱动补片 %-6s %-32s @:%d" % (kind, name, line))
        if not added:
            return False, rc, out, prefix, seed_parts
    return False, rc, out, prefix, seed_parts


# ---------------------------------------------------------------------------
# 诊断：编译失败必须原样报出编译器第一条错误（不许折叠成「缺证据」）
# ---------------------------------------------------------------------------
_ERR_PATTERNS = (
    re.compile(r"^.*?:\d+:\d+: (?:fatal )?error: .*$"),
    re.compile(r"^(?:lld-link|ld|clang|zig): (?:error: )?.*$"),
    re.compile(r"^.*?undefined (?:symbol|reference|identifier).*$"),
    re.compile(r"^.*?: error: .*$"),
)


def first_compiler_error(output: str) -> str:
    """编译器输出里的第一条错误（含 lld 的 referenced-by 行）。找不到返回空串。"""
    lines = (output or "").splitlines()
    for i, ln in enumerate(lines):
        if any(p.match(ln) for p in _ERR_PATTERNS):
            got = [ln.strip()]
            for follow in lines[i + 1:i + 3]:
                if follow.lstrip().startswith(">>>"):
                    got.append(follow.strip())
                else:
                    break
            return " | ".join(got)
    return ""
