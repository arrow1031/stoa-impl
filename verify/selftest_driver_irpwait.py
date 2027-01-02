#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""selftest_driver_irpwait.py -- 同步 IRP 等待纪律回归（IRP 到点未完成时不许带着栈对象返回）。

事故（2026-12-09 带符号崩溃，0xA IRQL_NOT_LESS_OR_EQUAL / 0x4E PFN_LIST_CORRUPT）：
  stfs!StfsWinFsdControl+0xdfb（挂载路径「等 ready」50ms×10 轮询）
  → KeDelayExecutionThread → KiDeliverApc → IopCompleteRequest+0x890 → KeSetEvent+0xa5
  页错误地址 0xfffffffffff00008 @ IRQL 2；现场 StFSDiag\SynPoison=3 / SynLeak=3。

代码形状：WinFsdSync2 把**栈上**的 `KEVENT ev` / `IO_STATUS_BLOCK iosb` 交给
IoBuildSynchronousFsdRequest（IRP->UserEvent/UserIosb）。120ms 预算到点就 return STATUS_IO_TIMEOUT，
IRP 仍 pending ⇒ 帧消失后被复用 ⇒ 迟到的完成在别人的帧里 KeSetEvent ⇒ 解引用垃圾链指针。

判据分三层（缺一层就会「看起来对」）：
  A. STATIC 全仓普查：每一个 IoBuildSynchronousFsdRequest / IoBuildDeviceIoControlRequest 调用点，
     只要窗口里有**有界**等待，就必须在窗口里下发 IoCancelIrp —— 这是「同类点清单」的可执行形式；
  B. STATIC 修复形状：WinFsdSync2 的超时分支必须是「取消 → 无超时等待」且不再碰 poison/leak 记账；
  C. RUNTIME 负对照（本文件的主体）：把生产 WinFsdSync2 机械抽出、接到可编排的较低驱动 mock 上，
     让低层**故意拖过预算**，然后断言「返回时 IRP 必然已完成」「迟到完成不落到已离开作用域的 KEVENT 上」
     「不再走 abandon 分支（SynPoison/SynLeak 恒 0）」。修前这些断言必须红，修后必须绿。

用法：
  python verify/selftest_driver_irpwait.py
  python verify/selftest_driver_irpwait.py --self-test   # 变异自证：去掉取消/改成有界等待，必须被抓住
  · 抓住 = 该变异的期望 CHECK FAIL 命中；或变异体**异常终止**（非 0/1 退出，如 0xC0000005）——
    基线（同一可执行形状）已验 rc=0，变异后崩了同样是判据拒了它，不能因崩在打印前就判「没抓住」。
产物落系统 temp 并删除；--workdir 可保留。
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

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
TEST_INC = REPO / "verify" / "test_driver_irpwait.inc.c"

EXIT_OK = 0
EXIT_RED = 1
EXIT_INFRA = 2
EXIT_COMPILE = 3

# 进 TU 的生产切片。它们就是判据的对象本身（不是第二实现）。顺序 = 源码里的依赖顺序
# （辅助函数在前，被测函数在后；反过来 C 会以「隐式声明」报错）。
FUNCS = ["StfsWinIoNote", "StfsWinAllPoison", "WinFsdSync2"]
TARGET = "WinFsdSync2"

# 切片用到的宏/文件级变量：**原样照抄源码那一行**（不许在测试里重写数值）。
PRELUDE = [
    r"(?m)^#define\s+STFS_WIN_TAG_BOUNCE\s+.*$",
    # ★task-214：源文件里 STFS_WIN_IO_CHUNK 被写在多行注释同一行（`*/#define ...`），
    #   行首正则抓不到；原样取宏定义那一行（不重写数值）。
    r"#define\s+STFS_WIN_IO_CHUNK\s+.*",
    r"(?m)^static\s+volatile\s+LONG\s+g_stfs_io_seq\s*=\s*0\s*;.*$",
    # ★task-214：WinFsdSync2 Durable 分支写 FUA 计数（task-203 新增文件级 static）。
    r"(?m)^static\s+volatile\s+LONG\s+g_fua_wr_n\s*=\s*0\s*;.*$",
    r"(?m)^static\s+volatile\s+LONG64\s+g_fua_wr_lba\s*=\s*0\s*;.*$",
    # ★2026-12-14（gate-sweep）：WinFsdSync2 自 2026-12-10 起用 P9 通道开关与打印宏
    #   （stfs_win.c:3585/3587/3592）。切片只取 no-op 分支 —— 测试不该真往 0xE9 写。
    r"(?m)^static\s+volatile\s+LONG\s+g_port9_trace\s*;.*$",
    r"(?m)^#define\s+STFS_WIN_P9_PUT\(ch\)\s+do\s*\{\s*\(void\)\(ch\);\s*\}\s*while\s*\(0\)$",
]

BUILD_CALL = re.compile(r"\b(IoBuildSynchronousFsdRequest|IoBuildDeviceIoControlRequest)\s*\(")
BOUNDED_WAIT = re.compile(r"KeWaitForSingleObject\s*\([^;]*?,\s*&([A-Za-z_][A-Za-z0-9_]*)\s*\)")


class ExtractError(RuntimeError):
    pass


def find_zig() -> Path | None:
    for env in ("STFS_ZIG", "ZIG"):
        v = os.environ.get(env)
        if v and Path(v).exists():
            return Path(v)
    try:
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


def _skip_trivia(text: str, i: int) -> int:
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
    i, depth, n = open_idx, 0, len(text)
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
        if c in "'\"":
            q = c
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                elif text[i] == q:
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


def line_of(text: str, idx: int) -> int:
    return text.count("\n", 0, idx) + 1


def slice_function(text: str, name: str) -> tuple[str, int]:
    """返回 (函数体文本, 起始行号)。找不到定义 ⇒ ExtractError（判据不许静默缩水）。"""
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
            continue   # 原型声明，不是定义
        end = _brace_end(text, i)
        return text[m.start():end + 1], line_of(text, m.start())
    raise ExtractError("no definition of %s" % name)


def prelude_lines(src: str) -> tuple[list[str], list[str]]:
    """从源码**原样**取切片需要的宏/变量；取不到就判红（判据不许静默缩水）。"""
    found: list[str] = []
    missing: list[str] = []
    for pat in PRELUDE:
        m = re.search(pat, src)
        if m:
            found.append(m.group(0).rstrip())
        else:
            missing.append(pat)
    return found, missing


def build_tu(slices: list[tuple[str, str, int]], out: Path, tag: str,
             prelude: list[str] | None = None) -> None:
    parts = ["/* GENERATED by verify/selftest_driver_irpwait.py (%s) -- do not edit. */\n" % tag,
             '#include "%s"\n' % MOCK.as_posix()]
    for ln in (prelude or []):
        parts.append(ln + "\n")
    parts.append("")
    for _name, body, line in slices:
        parts.append('\n#line %d "%s"\n%s\n' % (line, SRC.as_posix(), body))
    parts.append('\n#include "%s"\n' % TEST_INC.as_posix())
    out.write_text("".join(parts), encoding="utf-8")


def compile_tu(tu: Path, exe: Path, zig: Path) -> tuple[int, str]:
    if exe.exists():
        exe.unlink()
    cmd = [str(zig), "cc", "-std=c11", "-w", "-target", "x86_64-windows-gnu",
           str(tu), "-o", str(exe)]
    c = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    return c.returncode, (c.stdout or "") + (c.stderr or "")


def run_exe(exe: Path) -> tuple[int, str]:
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace", timeout=300)
    return r.returncode, (r.stdout or "") + (r.stderr or "")


def parse(out: str) -> tuple[int, int, int, int, int, int]:
    fails = checks = pends = 0
    dead = bad = cancels = -1
    for line in out.splitlines():
        if line.startswith("CHECK FAIL"):
            fails += 1
        elif line.startswith("CHECK PASS"):
            checks += 1
        elif line.startswith("CHECK PEND"):
            pends += 1
        elif line.startswith("SUMMARY slice_irpwait"):
            m = re.search(r"dead_setevents=(\d+) bad_event_sets=(\d+) cancels=(\d+)", line)
            if m:
                dead, bad, cancels = int(m.group(1)), int(m.group(2)), int(m.group(3))
    return checks, fails, pends, dead, bad, cancels


def judge_fix_shape(body: str) -> list[str]:
    """STATIC：修复形状必须在**源码**里，而不是只活在 mock 里。"""
    bad: list[str] = []
    i_wait = body.find("KeWaitForSingleObject(&ev")
    i_cancel = body.find("IoCancelIrp(irp)")
    i_block = body.find("KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL)")
    if i_cancel < 0:
        bad.append("WinFsdSync2 的超时分支没有 IoCancelIrp(irp)（取消是请求，不是完成）")
    if i_block < 0:
        bad.append("WinFsdSync2 取消之后没有无超时等待（KeWaitForSingleObject(..., NULL)）")
    if i_wait >= 0 and i_cancel >= 0 and i_block >= 0 and not (i_wait < i_cancel < i_block):
        bad.append("顺序不对：必须是「有界等待 → 取消 → 无超时等待」")
    for tok, why in (("g_fsd_poison_n", "放弃缓冲记账（poison）"),
                     ("g_fsd_leak_n", "泄漏记账（leak）")):
        if tok in body:
            bad.append("WinFsdSync2 仍在用 %s（%s）—— 完成之后缓冲可以释放" % (tok, why))
    return bad


def _top_level_blocks(src: str) -> list[tuple[int, int]]:
    """所有**顶层块**的 [start, end] 字符区间（花括号深度 0→1→0）。

    顶层块就是函数定义（以及文件级聚合初始化）。用它当"查找范围"代替旧的固定 60 行
    窗口：窗口是**行数**，代码一长就漏（2026-12-14 实测 WinFsdSync2 的取消在第 69 行，
    窗口只看到前 60 行 ⇒ 判据把**正确代码**判红，还顺带掩盖了真正的同类点）。
    """
    blocks: list[tuple[int, int]] = []
    depth = 0
    start = -1
    i = 0
    n = len(src)
    while i < n:
        c = src[i]
        if c == "/" and i + 1 < n and src[i + 1] == "/":
            j = src.find("\n", i)
            i = n if j < 0 else j + 1
            continue
        if c == "/" and i + 1 < n and src[i + 1] == "*":
            j = src.find("*/", i + 2)
            i = n if j < 0 else j + 2
            continue
        if c in "'\"":
            q = c
            i += 1
            while i < n:
                if src[i] == "\\":
                    i += 2
                elif src[i] == q:
                    i += 1
                    break
                else:
                    i += 1
            continue
        if c == "{":
            if depth == 0:
                start = i
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0 and start >= 0:
                blocks.append((start, i))
                start = -1
        i += 1
    return blocks


def _call_args(text: str, open_idx: int) -> tuple[list[str], int]:
    """从 '(' 起切出顶层实参（跳过嵌套括号/注释/字符串）。返回 (args, close_idx)。"""
    depth = 0
    i = open_idx
    start = i + 1
    out: list[str] = []
    n = len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            i = n if j < 0 else j + 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
            continue
        if c in "'\"":
            q = c
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                elif text[i] == q:
                    i += 1
                    break
                else:
                    i += 1
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth == 0:
                out.append(text[start:i])
                return out, i
        elif c == "," and depth == 1:
            out.append(text[start:i])
            start = i + 1
        i += 1
    return out, -1


def _irp_event_arg(text: str, open_idx: int) -> str | None:
    """取 IRP 构造调用里的 UserEvent 实参名（两种构造的 event 都是倒数第二个实参）。

    IoBuildSynchronousFsdRequest(major, dev, buf, len, off, event, iosb)
    IoBuildDeviceIoControlRequest(code, dev, in, inlen, out, outlen, internal, event, iosb)
    """
    args, _ = _call_args(text, open_idx)
    if len(args) < 3:
        return None
    ev = args[-2].strip()
    if ev.startswith("&"):
        ev = ev[1:].strip()
    if ev in ("NULL", "0"):
        return None
    if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", ev):
        return None
    return ev


def _wait_is_bounded(text: str, open_idx: int) -> bool:
    """KeWaitForSingleObject(..., Timeout) 的第 5 个实参不是 NULL ⇒ 有界等待。"""
    args, _ = _call_args(text, open_idx)
    if len(args) < 5:
        return False
    return args[4].strip() not in ("NULL", "0", "nullptr")


def judge_all_call_sites(src: str) -> list[str]:
    """STATIC 全仓普查：**对同一个事件**先有界等待、却不取消 = 同一类洞。

    判据语义（2026-12-14 收紧）：不是"函数里出现过任何有界等待"，而是
      ① 该 IRP 构造调用把哪个事件交给了 IRP（UserEvent）；
      ② 这个事件上是否存在**有界**等待；
      ③ 若有，该等待之后必须有 IoCancelIrp（在**同一个函数**里找，不是固定行数）。
    这样既不会像旧版那样把"无限等待"的正确代码判红，也不会因为函数里另有一个
    无关的有界等待而误判。
    """
    blocks = _top_level_blocks(src)
    offsets: list[int] = []
    pos = 0
    for line in src.splitlines(True):
        offsets.append(pos)
        pos += len(line)
    bad: list[str] = []
    for i, line in enumerate(src.splitlines()):
        m = BUILD_CALL.search(line)
        if not m:
            continue
        if line.lstrip().startswith("*") or line.lstrip().startswith("/*"):
            continue
        call_pos = offsets[i] + m.start()
        scope = next(((a, b) for a, b in blocks if a <= call_pos <= b), None)
        if scope is None:
            bad.append("%s:%d IRP 构造调用不在任何函数体内 —— 判据无法界定查找范围（不跳过）"
                       % (SRC.name, i + 1))
            continue
        ev = _irp_event_arg(src, offsets[i] + m.end() - 1)
        if ev is None:
            continue
        body = src[scope[0]:scope[1]]
        wait_pat = r"KeWaitForSingleObject\s*(\()\s*&\s*" + re.escape(ev) + r"\b"
        for w in re.finditer(wait_pat, body):
            if not _wait_is_bounded(body, w.start(1)):
                continue
            if "IoCancelIrp" in body[w.start():]:
                continue
            bad.append("%s:%d 对 &%s 有界等待之后没有 IoCancelIrp（同步 IRP 的 UserEvent/IoStatusBlock 还在栈上）"
                       % (SRC.name, i + 1, ev))
            break
    return bad


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--workdir", default="")
    a = ap.parse_args()

    src = SRC.read_text(encoding="utf-8", errors="replace")
    try:
        slices = [(name, *slice_function(src, name)) for name in FUNCS]
    except ExtractError as e:
        print("[extract] FAIL %s" % e)
        return EXIT_INFRA
    prelude, prelude_missing = prelude_lines(src)
    if prelude_missing:
        print("[extract] FAIL 切片所需的宏/变量在源码里找不到（判据不许静默缩水）：%s" % prelude_missing)
        return EXIT_INFRA

    zig = find_zig()
    if zig is None:
        print("[toolchain] FAIL zig not found (set STFS_ZIG)")
        return EXIT_INFRA
    print("[toolchain] zig=%s" % zig)

    body, body_line = next((s[1], s[2]) for s in slices if s[0] == TARGET)
    print("[extract] WinFsdSync2 @ %s:%d (%d bytes) + %s"
          % (SRC.name, body_line, len(body), ", ".join(FUNCS[1:])))

    # ---- STATIC 层 ----
    shape_bad = judge_fix_shape(body)
    sites_bad = judge_all_call_sites(src)
    for msg in shape_bad:
        print("[static] FAIL %s" % msg)
    for msg in sites_bad:
        print("[static] FAIL 同类点 %s" % msg)
    print("[static] WinFsdSync2 timeout branch: cancel-then-unbounded-wait %s"
          % ("OK" if not shape_bad else "FAIL"))
    print("[static] every bounded sync-IRP wait has IoCancelIrp: %s"
          % ("OK" if not sites_bad else "FAIL"))

    workdir = Path(a.workdir) if a.workdir else Path(_tmpdir.mk_tmpdir(prefix="stfs_driver_irpwait_"))
    workdir.mkdir(parents=True, exist_ok=True)
    tu = workdir / "gen_driver_irpwait.c"
    exe = workdir / "gen_driver_irpwait.exe"

    build_tu(slices, tu, "real", prelude)
    crc, cout = compile_tu(tu, exe, zig)
    if crc != 0 or not exe.exists():
        print("[compile] FAIL 编译失败 rc=%d —— 生成物编译不过 ⇒ 判据没执行（这不是「缺证据」）" % crc)
        first = ""
        for ln in cout.splitlines():
            if "error" in ln.lower():
                first = ln.strip()
                break
        print("[compile] FAIL 原始错误：%s" % (first or "（编译器没有输出可识别的 error 行）"))
        print("[workdir] %s" % workdir)
        sys.stderr.write(cout)
        return EXIT_COMPILE

    rc, out = run_exe(exe)
    print(out, end="" if out.endswith("\n") else "\n")
    checks, fails, pends, dead, bad, cancels = parse(out)
    static_fail = len(shape_bad) + len(sites_bad)
    print("[result] checks=%d fails=%d pends=%d static_fail=%d run_rc=%d dead_setevents=%d cancels=%d"
          % (checks, fails, pends, static_fail, rc, dead, cancels))
    red = (fails != 0) or static_fail != 0 or rc != 0 or pends != 0 or dead > 0 or bad > 0
    verdict = EXIT_RED if red else EXIT_OK

    if a.self_test:
        if verdict != EXIT_OK:
            print("[self-test] SKIP 修复本身还是红的 ⇒ 变异自证无意义（先让它绿）")
            return verdict
        muts = []
        if "(VOID)IoCancelIrp(irp);" in body:
            muts.append(("cancel removed", body.replace("(VOID)IoCancelIrp(irp);", "", 1),
                         "i1.cancel_requested"))
        else:
            print("[self-test] SKIP cancel mutation: anchor not found")
        m = re.search(r"KeWaitForSingleObject\(&ev, Executive, KernelMode, FALSE, NULL\)", body)
        if m:
            mutated = body[:m.start()] + "KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, &to)" + body[m.end():]
            muts.append(("unbounded wait -> bounded", mutated, "i1.no_irp_in_flight_after_return"))
        else:
            print("[self-test] SKIP unbounded-wait mutation: anchor not found")
        anchor = "(VOID)IoCancelIrp(irp);"
        if anchor in body:
            muts.append(("abandon branch restored", body.replace(
                anchor, anchor + "\n            (VOID)InterlockedIncrement(&g_fsd_poison_n);", 1),
                "i1.no_poison"))
        else:
            print("[self-test] SKIP poison mutation: anchor not found")

        muts_caught = 0
        for label, mutated_body, must_fail_tag in muts:
            mut_slices = [(s[0], mutated_body if s[0] == TARGET else s[1], s[2]) for s in slices]
            build_tu(mut_slices, tu, "mutant-" + label.replace(" ", "-"), prelude)
            mcrc, mcout = compile_tu(tu, exe, zig)
            if mcrc != 0 or not exe.exists():
                print("[self-test] FAIL 变异体编译失败（%s）⇒ 变异没真跑" % label)
                sys.stderr.write(mcout)
                return EXIT_INFRA
            mrc, mout = run_exe(exe)
            _, mfails, _, _, _, _ = parse(mout)
            hit = [ln for ln in mout.splitlines()
                   if ln.startswith("CHECK FAIL") and must_fail_tag in ln]
            # 非 0/1 退出 = 变异体异常终止（如 0xC0000005）。基线（同一条可执行形状）刚验过
            # rc=0；变异后崩了同样是判据把变异拒了 —— 不能因为崩在 CHECK FAIL 打印前就
            # 当成「没抓住」（2026-12-15 快照：mutated fails=0 rc=3221225477 caught_tag=no）。
            crashed = mrc not in (0, 1)
            tag = "yes" if hit else ("crash" if crashed else "no")
            print("[self-test] %-28s mutated: fails=%d rc=%d caught_tag=%s"
                  % (label, mfails, mrc, tag))
            if (mfails > 0 and hit) or crashed:
                muts_caught += 1
            else:
                print("[self-test] FAIL 变异「%s」没有被判据抓住（期望 %s 变红）" % (label, must_fail_tag))
                print(mout)
                return EXIT_INFRA
        if not muts:
            print("[self-test] SKIP 没有可用的变异锚点 ⇒ 判据有牙这件事没验过")
            return EXIT_INFRA
        print("[self-test] OK %d/%d 变异被判红（去掉取消 / 改回有界等待 / 恢复 abandon 记账）"
              % (muts_caught, len(muts)))

    if not a.keep:
        try:
            _tmpdir.rm_tmpdir(str(workdir))
        except Exception:
            shutil.rmtree(workdir, ignore_errors=True)
    else:
        print("[workdir] %s" % workdir)
    return verdict


if __name__ == "__main__":
    sys.exit(main())
