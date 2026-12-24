#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_io.py — 驱动同步 I/O 层的真编译 + 真运行故障注入回归。

被测代码不是复写的：生成 TU 按**函数名 + 花括号配平**从
windows-driver/stfs_win.c 机械抽取 STFS_WIN_SIO / StfsWinSioRelease /
StfsWinSioDone / StfsWinSioInit / StfsWinSioWait / WinIoctlSync /
WinXferPriv / WinXferCaller / WinRawIo，带 #line 指回原文件行号。生产代码一改，
测试跟着变；抽取失败（函数/结构体缺失、切片截断）直接硬红。

判据来源：verify/mock_win_driver_io.h 按"显式 IoAllocateIrp 模型"记账
（IRP/MDL 归驱动释放、池块不得在仍被 IRP 引用时释放、ObReference 必须配平）；
场景见 verify/test_driver_io.inc.c。mock 不模拟并发/真实下层时序，这一点在
mock 头里写明，不冒充"等价全部 Windows 契约"。

用法：
  python verify/selftest_driver_io.py             # 跑全部场景
  python verify/selftest_driver_io.py --self-test # 追加"判据有牙"变异自证
  python verify/selftest_driver_io.py --keep      # 保留生成物并打印目录
工具链：STFS_ZIG → ZIG → verify/stfs_pkg.find_zig → PATH；找不到即硬红退出。
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

REPO = Path(__file__).resolve().parent.parent
SRC = REPO / "windows-driver" / "stfs_win.c"
MOCK = REPO / "verify" / "mock_win_driver_io.h"
TEST_INC = REPO / "verify" / "test_driver_io.inc.c"


def find_zig() -> Path | None:
    """与其余验收脚本同源：STFS_ZIG → ZIG → stfs_pkg.find_zig → PATH。"""
    for env in ("STFS_ZIG", "ZIG"):
        v = os.environ.get(env)
        if v and Path(v).exists():
            return Path(v)
    try:
        sys.path.insert(0, str(REPO / "verify"))
        import stfs_pkg  # noqa: E402
        z = stfs_pkg.find_zig(REPO)
        if z:
            return Path(z)
    except Exception:
        pass
    for cand in (REPO / ".tools" / "ziglang" / "zig.exe",
                 REPO.parent / ".tools" / "ziglang" / "zig.exe"):
        if cand.exists():
            return cand
    w = shutil.which("zig")
    return Path(w) if w else None


CONST_NAMES = [
    "STFS_WIN_TAG", "STFS_WIN_IO_CHUNK",
    "STFS_WIN_SYNC_MS_DEFAULT", "STFS_WIN_IOCTL_TIMEOUT_MS",
    "STFS_WIN_CANCEL_GRACE_MS", "STFS_WIN_SIO_IOBUF",
    # ★2026-11-20（Lead 派单）：件 20 新增的三个 tag 常量（驱动里 :158/:159/:163 无条件定义）。
    #   生成器只抽老常量 ⇒ 生成的 TU 里没有它们 ⇒ 编译报 use of undeclared identifier。
    #   这类红的性质是「**测试夹具没跟上产品**」：今天表现为假红（编译不过），
    #   但如果一直只抽老常量，将来产品真加了需要验证的常量，测试会**少测而不报**。
    "STFS_WIN_TAG_NAME", "STFS_WIN_TAG_BOUNCE", "STFS_WIN_TAG_POOLIO",
]
CONST_RE = re.compile(r"(?m)^#define\s+(?:" + "|".join(CONST_NAMES) + r")\b[^\n]*$")

GLOBAL_RES = [
    re.compile(r"(?m)^static volatile LONG g_stfs_io_seq\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_stfs_cre_wr_n\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_stfs_abandon_n\s*=\s*0;[^\n]*$"),
    # B5 之后容量安全闸（WinRawIo 的越界拒绝）改用 StfsWinRawOobMark 记账，
    # 而该函数读的计数器是文件级 static —— 不抽它，切片里 &g_stfs_raw_oob_n 无处可绑。
    re.compile(r"(?m)^static volatile LONG g_stfs_raw_oob_n\s*=\s*0;[^\n]*$"),
    # ★task-203 FUA：WinFsdSync2 在真置位时累加这三格（不抽 ⇒ 切片 undeclared）。
    re.compile(r"(?m)^static volatile LONG\s+g_fua_wr_n\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG\s+g_fua_skip_n\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG64 g_fua_wr_lba\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG\s+g_fua_commit_on\s*=\s*0;[^\n]*$"),
    # ★2026-12-14（红门修复，与 cut-4 无关）：2026-12-10 起 StfsWinSioWait / WinXferPriv 开始用
    #   这 6 个 SioWait 分段实测计数器、P9 通道开关与 P9 打印宏，而切片只声明了上面 4 个全局
    #   ⇒ 生成的 TU 里 17 个 undeclared。这条门在 gate_all.py:762 是 mandatory，
    #   从 12-10 起一直是红的（假红：夹具没跟上产品，不是产品坏了）。
    re.compile(r"(?m)^static volatile LONG g_sio_n\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_sio_ton\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_sio_first_last\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_sio_first_max\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_sio_grace_last\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_sio_grace_max\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_port9_trace;[^\n]*$"),
    # P9 打印宏有两个分支（#ifdef STFS_WIN_PORT9 -> WRITE_PORT_UCHAR / #else -> no-op）；
    # 切片只取 no-op 那支：测试里不该真往 0xE9 写。
    re.compile(r"(?m)^#define STFS_WIN_P9_PUT\(ch\) do \{ \(void\)\(ch\); \} while \(0\)$"),
    # ★task-214：WinXferPriv 自 task-85/88 起在询问并发队列时记 call/skip；切片不抽
    #   queue engine 定义（mock 给 handled=FALSE 替身），因此这 4 个文件级计数器必须进 TU。
    re.compile(r"(?m)^static volatile LONG g_rd_queue_call_n\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_rd_queue_skip_n\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_wr_queue_call_n\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_wr_queue_skip_n\s*=\s*0;[^\n]*$"),
]

# Every function below is MANDATORY. The refcounted ownership model lives in these
# exact symbols; if production renames/drops one, extraction must go hard red rather
# than silently test less (a silently shrinking test is a false green).
FUNCS = [
    "StfsWinSioInit", "StfsWinSioDone", "StfsWinSioWait", "StfsWinSioRelease",
    "WinFsdSync2", "StfsWinAllPoison", "StfsWinIoNote",   "WinIoctlSync", "WinXferPriv", "WinXferCaller", "WinRawIo",
    # WinRawIo 的越界分支委托 StfsWinRawOobMark()：不一起抽，WinRawIo 切片里就是
    # 「call to undeclared function」。它是判据的观察点（RawOobN/Lba/Cnt/Max），必须进 TU。
    "StfsWinRawOobMark",
    # ★task-255（2026-12-20）：WinRawIo 的前置参数门改走 StfsWinRawPlan（094d121 新增；不抽则切片
    #   「call to undeclared function 'StfsWinRawPlan'」）。
    "StfsWinRawPlan",
    # ★task-214：WinRawIo 自 2026-12-16 S4 接线起调用这两个 geo_ops 包装；
    #   它们是介质相关的薄包装，切片只把声明放进 TU，由 mock 的 geo_ops 提供语义。
]
MANDATORY = list(FUNCS)


class ExtractError(RuntimeError):
    pass


def _skip_trivia(text: str, i: int) -> int:
    """跳过空白/注释/字符串/字符常量，返回下一个有效字符下标。"""
    n = len(text)
    while i < n:
        c = text[i]
        if c in " \t\r\n":
            i += 1
        elif c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            i = n if j < 0 else j + 1
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            if j < 0:
                raise ExtractError("unterminated block comment")
            i = j + 2
        elif c == '"':
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                elif text[i] == '"':
                    i += 1
                    break
                else:
                    i += 1
        elif c == "'":
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                elif text[i] == "'":
                    i += 1
                    break
                else:
                    i += 1
        else:
            return i
    return n


def _brace_end(text: str, open_idx: int) -> int:
    """text[open_idx] == '{'，返回配平的 '}' 下标（跳过注释/字符串）。"""
    i = open_idx
    depth = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            i = n if j < 0 else j + 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            if j < 0:
                raise ExtractError("unterminated block comment")
            i = j + 2
            continue
        if c == '"':
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                elif text[i] == '"':
                    i += 1
                    break
                else:
                    i += 1
            continue
        if c == "'":
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                elif text[i] == "'":
                    i += 1
                    break
                else:
                    i += 1
            continue
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    raise ExtractError("unbalanced braces")


@dataclass
class Slice:
    name: str
    text: str
    line: int
    end_line: int


def slice_function(text: str, name: str) -> Slice | None:
    pat = re.compile(r"(?m)^static\s+[A-Za-z_][A-Za-z0-9_\s\*]*?\b" + re.escape(name) + r"\s*\(")
    for m in pat.finditer(text):
        i = m.end()
        depth = 1
        n = len(text)
        while i < n and depth > 0:
            i = _skip_trivia(text, i)
            if i >= n:
                break
            if text[i] == "(":
                depth += 1
            elif text[i] == ")":
                depth -= 1
            i += 1
        i = _skip_trivia(text, i)
        if i >= n or text[i] != "{":
            continue  # 原型声明，不是定义
        end = _brace_end(text, i)
        return Slice(name, text[m.start():end + 1],
                     text.count("\n", 0, m.start()) + 1,
                     text.count("\n", 0, end) + 1)
    return None


def slice_struct(text: str, tag: str) -> Slice | None:
    pat = re.compile(r"(?m)^typedef\s+struct\s+" + re.escape(tag) + r"\b")
    m = pat.search(text)
    if not m:
        return None
    i = _skip_trivia(text, m.end())
    if text[i] != "{":
        return None
    end = _brace_end(text, i)
    j = end + 1
    while j < len(text) and text[j] in " \t\r\n":
        j += 1
    semi = text.find(";", j)
    if semi < 0:
        raise ExtractError("struct %s: no trailing semicolon" % tag)
    return Slice(tag, text[m.start():semi + 1],
                 text.count("\n", 0, m.start()) + 1,
                 text.count("\n", 0, semi) + 1)


def extract(src_text: str):
    consts = [Slice("const", m.group(0),
                    src_text.count("\n", 0, m.start()) + 1,
                    src_text.count("\n", 0, m.end()) + 1)
              for m in CONST_RE.finditer(src_text)]
    # ★task-203：源文件里有常量被写在与注释同一行（`*/#define STFS_WIN_IO_CHUNK ...`），
    #   ^#define 的行首正则抓不到 ⇒ 对缺失的名字做一次不限行首的逐名兜底（只取 #define 起的本行）。
    for _nm in CONST_NAMES:
        if any(_nm in s.text for s in consts):
            continue
        _m2 = re.search(r"(?m)#define\s+" + re.escape(_nm) + r"\b[^\n]*$", src_text)
        if _m2:
            consts.append(Slice("const", _m2.group(0),
                                src_text.count("\n", 0, _m2.start()) + 1,
                                src_text.count("\n", 0, _m2.end()) + 1))
    missing_consts = [c for c in CONST_NAMES if not any(c in s.text for s in consts)]
    if missing_consts:
        raise ExtractError("missing constants: %s" % ", ".join(missing_consts))

    globals_ = []
    for rgx in GLOBAL_RES:
        m = rgx.search(src_text)
        if not m:
            raise ExtractError("missing global matching %s" % rgx.pattern)
        globals_.append(Slice("global", m.group(0),
                              src_text.count("\n", 0, m.start()) + 1,
                              src_text.count("\n", 0, m.end()) + 1))

    st = slice_struct(src_text, "STFS_WIN_SIO")
    if st is None:
        raise ExtractError("missing typedef struct STFS_WIN_SIO")
    for fld in ("ev", "iosb", "abandoned", "refs"):
        if fld not in st.text:
            raise ExtractError("STFS_WIN_SIO slice lost field %r (wrong slice?)" % fld)

    funcs = []
    missing = []
    for name in MANDATORY:
        s = slice_function(src_text, name)
        if s is None:
            missing.append(name)
            continue
        if "{" not in s.text or not s.text.rstrip().endswith("}"):
            raise ExtractError("function %s slice looks truncated" % name)
        funcs.append(s)
    if missing:
        raise ExtractError("missing mandatory functions: %s" % ", ".join(missing))
    funcs.sort(key=lambda s: s.line)
    return consts, globals_ + [st], funcs


def build_tu(slices, out: Path) -> None:
    parts = ["/* GENERATED by verify/selftest_driver_io.py -- do not edit.\n"
             " * Production driver code is sliced mechanically from the real\n"
             " * windows-driver/stfs_win.c; there is no second implementation. */\n",
             '#include "%s"\n' % MOCK.as_posix()]
    for s in slices:
        parts.append('\n#line %d "%s"\n%s\n' % (s.line, SRC.as_posix(), s.text))
    parts.append('\n#include "%s"\n' % TEST_INC.as_posix())
    out.write_text("".join(parts), encoding="utf-8")


def compile_and_run(tu: Path, exe: Path, zig: Path, timeout: int = 180):
    cmd = [str(zig), "cc", "-std=c11", "-w", "-target", "x86_64-windows-gnu",
           str(tu), "-o", str(exe)]
    print("[compile] " + " ".join(cmd))
    c = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if c.returncode != 0:
        sys.stderr.write(c.stdout or "")
        sys.stderr.write(c.stderr or "")
        raise ExtractError("compile failed rc=%d" % c.returncode)
    print("[run] %s" % exe)
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace", timeout=timeout)
    return r.returncode, (r.stdout or "") + (r.stderr or "")


def parse(out: str):
    fails = pends = checks = 0
    for line in out.splitlines():
        if line.startswith("CHECK FAIL"):
            fails += 1
        elif line.startswith("CHECK PEND"):
            pends += 1
        elif line.startswith("CHECK PASS"):
            checks += 1
    return fails, pends, checks


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true", help="变异自证：判据必须有牙")
    ap.add_argument("--keep", action="store_true", help="保留生成物并打印目录")
    ap.add_argument("--workdir", default="", help="生成物目录（默认系统 temp；工件不落 repo）")
    a = ap.parse_args()

    src_text = SRC.read_text(encoding="utf-8", errors="replace")
    try:
        consts, head, funcs = extract(src_text)
    except ExtractError as e:
        print("[extract] FAIL   %s" % e)
        return 2

    print("[extract] %d constants, %d declarations, %d functions"
          % (len(consts), len(head), len(funcs)))
    for s in head + funcs:
        print("  - %-18s lines %d-%d (%d lines)"
              % (s.name, s.line, s.end_line, s.end_line - s.line + 1))
    print("[impl] refcounted ownership stage: StfsWinSioRelease present (mandatory)")

    zig = find_zig()
    if zig is None:
        print("[toolchain] FAIL zig not found (set STFS_ZIG or install .tools/ziglang/zig.exe)")
        return 2
    print("[toolchain] zig=%s" % zig)

    workdir = Path(a.workdir) if a.workdir else Path(_tmpdir.mk_tmpdir(prefix="stfs_driver_io_"))
    workdir.mkdir(parents=True, exist_ok=True)
    tu = workdir / "gen_driver_io.c"
    exe = workdir / "gen_driver_io.exe"
    build_tu(consts + head + funcs, tu)
    print("[gen] %s (%d bytes)" % (tu, tu.stat().st_size))

    try:
        rc, out = compile_and_run(tu, exe, zig)
    except (ExtractError, subprocess.TimeoutExpired) as e:
        print("[build/run] FAIL %s" % e)
        return 2
    print(out, end="" if out.endswith("\n") else "\n")
    fails, pends, checks = parse(out)
    print("[result] checks=%d fails=%d pends=%d run_rc=%d" % (checks, fails, pends, rc))
    verdict = 0 if fails == 0 else 1

    if a.self_test:
        print("---- self-test: mutation must be detected (judge has teeth) ----")
        mutated = []
        for s in consts + head + funcs:
            t = s.text
            if s.name in ("WinXferPriv", "WinXferCaller", "WinRawIo",
                          "StfsWinSioRelease", "StfsWinSioDone"):
                t = t.replace("ExFreePoolWithTag(", "mock_noop_free(")
            mutated.append(Slice(s.name, t, s.line, s.end_line))
        mtu = workdir / "gen_driver_io_mut.c"
        mexe = workdir / "gen_driver_io_mut.exe"
        build_tu(mutated, mtu)
        try:
            mrc, mout = compile_and_run(mtu, mexe, zig)
        except (ExtractError, subprocess.TimeoutExpired) as e:
            print("[self-test] FAIL 变异体编译/运行失败: %s" % e)
            return 2
        mfails, _, mchecks = parse(mout)
        print("[self-test] mutated run: checks=%d fails=%d rc=%d" % (mchecks, mfails, mrc))
        if mfails == 0:
            print("[self-test] FAIL 变异体（禁用所有 ExFreePoolWithTag）竟然全绿 => 判据无牙")
            return 2
        print("[self-test] OK 变异体被判红（%d 条），资源泄漏判据确实有牙" % mfails)

    if a.keep or a.workdir:
        print("[workdir] %s" % workdir)
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    return verdict


if __name__ == "__main__":
    sys.exit(main())