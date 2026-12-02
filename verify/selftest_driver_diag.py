#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""selftest_driver_diag.py -- PASSIVE diagnostic-worker regression.

The code under test is the *same* slice of windows-driver/stfs_win.c, extracted
mechanically (brace matching + #line): from "#define STFS_WIN_STACK_MIN" through
the end of StfsWinFnMark. That covers the deep table (DeepStore/Pump/StackOk),
every Diag entry point (Diag/Deep/Mount/Flush/FnMark) and the drain worker
(Signal/DrainOnce/WorkerRoutine/WorkerStart/WorkerStop/DrainWait).

Judges:
  1. Slots >= stored names + 32 (a new diagnostic name without a slot = misname).
  2. STATIC: no Diag entry point body may contain a Zw* call. A synchronous
     registry call inside the data path is the defect this worker removes; a
     regression must be caught even if the mocks were wrong.
  3. Caller threads make ZERO Zw* calls: stores + Flush + FnMark with the worker
     stopped produce no registry traffic at all; once the worker runs, every
     Zw* call carries the worker thread id (per-call tid accounting).
  4. Worker start failure is returned to DriverEntry (and the orphaned thread is
     told to stop); a failed start leaves signal_ready == 0.
  5. Mount-time observations (Mounted/DevSeq) are visible in ONE drain; the
     mount tail has a bounded wait.
  6. Worker health is observable (WorkerRuns/WorkerFail/WorkerLowStack/DeepDeferred)
     and an idle worker performs no registry writes (rate limit).
  7. No lost wakeup: a store that lands during a drain is published by the next
     drain -- both with a direct Pump and with the live worker.
  8. Table overflow counts instead of misnaming; > DISPATCH_LEVEL drops + counts.
  9. No ZwSetValueKey while the deep spin lock is held (mock judges).

Usage:
  python verify/selftest_driver_diag.py
  python verify/selftest_driver_diag.py --self-test   # mutation self-proof
Artifacts go to the system temp dir and are deleted; --workdir keeps them.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 任务安排）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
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
MOCK = REPO / "verify" / "mock_win_driver_diag.h"
TEST_INC = REPO / "verify" / "test_driver_diag.inc.c"

# Every entry point that a caller thread (IRP dispatch, data path, mount) can hit.
# None of them may touch the registry: they only account + signal.
NO_ZW_FUNCS = ("StfsWinDiagDeepStore", "StfsWinDiagSignal", "StfsWinDiag",
               "StfsWinDiagDeep", "StfsWinDiagMount", "StfsWinDiagFlush",
               "StfsWinFnMark")


def find_zig() -> Path | None:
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


class ExtractError(RuntimeError):
    pass


def _skip_trivia(t: str, i: int) -> int:
    n = len(t)
    while i < n:
        c = t[i]
        if c in " \t\r\n":
            i += 1
        elif c == "/" and i + 1 < n and t[i + 1] == "/":
            j = t.find("\n", i)
            i = n if j < 0 else j + 1
        elif c == "/" and i + 1 < n and t[i + 1] == "*":
            j = t.find("*/", i + 2)
            if j < 0:
                raise ExtractError("unterminated block comment")
            i = j + 2
        elif c in "\"'":
            q = c
            i += 1
            while i < n:
                if t[i] == "\\":
                    i += 2
                elif t[i] == q:
                    i += 1
                    break
                else:
                    i += 1
        else:
            return i
    return n


def _brace_end(t: str, open_idx: int) -> int:
    i, depth, n = open_idx, 0, len(t)
    while i < n:
        c = t[i]
        if c == "/" and i + 1 < n and t[i + 1] == "/":
            j = t.find("\n", i)
            i = n if j < 0 else j + 1
            continue
        if c == "/" and i + 1 < n and t[i + 1] == "*":
            j = t.find("*/", i + 2)
            if j < 0:
                raise ExtractError("unterminated block comment")
            i = j + 2
            continue
        if c in "\"'":
            q = c
            i += 1
            while i < n:
                if t[i] == "\\":
                    i += 2
                elif t[i] == q:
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


def func_body(text: str, name: str) -> str:
    """Body of the *definition* of name; forward declarations are skipped."""
    pat = re.compile(r"\b" + re.escape(name) + r"\s*\(")
    for m in pat.finditer(text):
        i = _skip_trivia(text, m.end())
        depth = 1
        while i < len(text) and depth > 0:
            c = text[i]
            if c in "\"'":
                q = c
                i += 1
                while i < len(text):
                    if text[i] == "\\":
                        i += 2
                    elif text[i] == q:
                        i += 1
                        break
                    else:
                        i += 1
                continue
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
            i += 1
        i = _skip_trivia(text, i)
        if i < len(text) and text[i] == "{":
            return text[i:_brace_end(text, i) + 1]
        # prototype ("...);"): keep looking for the definition
    raise ExtractError("no definition body for %s" % name)


def slice_region(text: str):
    """'#define STFS_WIN_STACK_MIN' .. end of the StfsWinFnMark body."""
    m = re.search(r"(?m)^static\s+volatile\s+LONG\s+g_stfs_diag_bad_irql\s*=", text)
    if not m:
        m = re.search(r"(?m)^#define\s+STFS_WIN_STACK_MIN\b", text)
    if not m:
        raise ExtractError("missing region anchor (g_stfs_diag_bad_irql)")
    body = func_body(text, "StfsWinFnMark")
    end = text.find(body) + len(body) - 1
    start_line = text.count("\n", 0, m.start()) + 1
    end_line = text.count("\n", 0, end) + 1
    return text[m.start():end + 1], start_line, end_line


def deep_names(text: str) -> set[str]:
    """Every name that can enter the table: direct literals + ring key arrays."""
    names = set(re.findall(r'StfsWinDiag(?:Deep|Mount|Flush)?\(\s*L"([A-Za-z0-9_]+)"', text))
    for m in re.finditer(r"g_stfs_[qv]_ring_keys\[8\]\s*=\s*\{(.*?)\}", text, re.S):
        names |= set(re.findall(r'L"([A-Za-z0-9_]+)"', m.group(1)))
    for m in re.finditer(r"StfsWinRingLog\((.*?)\);", text, re.S):
        names |= set(re.findall(r'L"([A-Za-z0-9_]+)"', m.group(1)))
    return names


def slots_of(region: str) -> int:
    m = re.search(r"#define\s+STFS_WIN_DEEP_SLOTS\s+(\d+)u?", region)
    if not m:
        raise ExtractError("missing STFS_WIN_DEEP_SLOTS")
    return int(m.group(1))


def judge_no_zw_bodies(region: str) -> list[str]:
    """STATIC judge: no caller-thread entry point may contain a Zw* call."""
    bad = []
    for name in NO_ZW_FUNCS:
        try:
            body = func_body(region, name)
        except ExtractError as e:
            bad.append("%s: %s" % (name, e))
            continue
        if re.search(r"\bZw[A-Za-z]+\s*\(", body):
            hit = re.search(r"\bZw[A-Za-z]+\s*\(", body)
            bad.append("%s still calls %s" % (name, hit.group(0).strip()))
    return bad


def judge_drain_sequence(region: str) -> list[str]:
    """D39 必须保证「请求之后才开始」的那一轮，而不是任意一次 done。"""
    bad = []
    try:
        dw = func_body(region, "StfsWinDiagDrainWait")
        do = func_body(region, "StfsWinDiagDrainOnce")
    except ExtractError as e:
        return ["drain sequence: %s" % e]
    for tok in ("g_stfs_diag_drain_req", "g_stfs_diag_drain_complete"):
        if tok not in dw:
            bad.append("DrainWait 未使用 %s（只等 done 会接受请求之前的完成）" % tok)
    if "g_stfs_diag_drain_req" not in do:
        bad.append("DrainOnce 入口未读请求号")
    if "g_stfs_diag_drain_complete" not in do:
        bad.append("DrainOnce 未发布完成号")
    if "KeClearEvent(&g_stfs_diag_done_evt)" not in dw:
        bad.append("DrainWait 未清 done（陈旧完成会冒充）")
    return bad

def judge_worker_has_zw(region: str) -> list[str]:
    """The worker is the ONLY place allowed to touch the registry: prove it does."""
    bad = []
    for name, want in (("StfsWinDiagDrainOnce", "ZwCreateKey"),
                       ("StfsWinDiagPump", "ZwSetValueKey")):
        try:
            body = func_body(region, name)
        except ExtractError as e:
            bad.append("%s: %s" % (name, e))
            continue
        if want not in body:
            bad.append("%s lost its %s call" % (name, want))
    return bad


def judge_worker_present(region: str) -> list[str]:
    """The worker design must be in the slice: a drain thread + an event signal."""
    need = ("StfsWinDiagWorkerRoutine", "StfsWinDiagWorkerStart", "StfsWinDiagWorkerStop",
            "StfsWinDiagDrainWait", "PsCreateSystemThread")
    return ["missing %s (worker design regressed)" % n
            for n in need if n not in region]


def judge_fail_closed(region: str) -> list[str]:
    """★本次修复的结构判据（与运行期 t17~t21 互补，防止"改了测试没改实现"）。

    三件事必须同时在场：
      ① Pump 判每条 ZwSetValueKey 的返回值，失败 ⇒ 复位 pending + 记 worker_fail；
      ② DrainOnce 失败轮**不**发布完成号；
      ③ WorkerStop / WorkerStart(引用失败) 用 == STATUS_SUCCESS 显式等待线程退出
         （NT_SUCCESS(STATUS_TIMEOUT) 为真，用它是"没等到也当已退出"）。
    """
    bad: list[str] = []
    try:
        pump = func_body(region, "StfsWinDiagPump")
        drain = func_body(region, "StfsWinDiagDrainOnce")
        stop = func_body(region, "StfsWinDiagWorkerStop")
        start = func_body(region, "StfsWinDiagWorkerStart")
    except ExtractError as e:
        return ["fail-closed: %s" % e]
    if "if (!ok) {" not in pump:
        bad.append("Pump 未按返回值判定发布成功（缺 if (!ok)）")
    if "InterlockedExchange(&g_stfs_deep_pending, 1)" not in pump:
        bad.append("Pump 失败后未复位 pending（新账会没人叫醒）")
    # 语义判据：失败分支里必须先 return，不能走到发布完成号那一行（允许先做清理再 return）。
    _fp = drain.find("if (!pub_ok)")
    _done = drain.find("g_stfs_diag_drain_complete")
    if _fp < 0 or _done < 0 or drain.find("return;", _fp, _done) < 0:
        bad.append("DrainOnce 失败轮仍会发布完成号（失败分支未在发布完成号前 return）")
    if "while (wst != STATUS_SUCCESS)" not in stop:
        bad.append("WorkerStop 未显式等到线程退出（NT_SUCCESS(STATUS_TIMEOUT) 为真）")
    if "ZwWaitForSingleObject(h, FALSE, &to) == STATUS_SUCCESS" not in start:
        bad.append("WorkerStart 引用失败分支未用句柄等到线程退出")
    return bad


def build_tu(region: str, line: int, out: Path, has_init: bool, has_counters: bool) -> None:
    text = ["/* GENERATED by verify/selftest_driver_diag.py -- do not edit. */\n",
            '#include "%s"\n' % MOCK.as_posix(),
            "#define MOCK_HAS_INIT %d\n#define MOCK_HAS_COUNTERS %d\n"
            % (1 if has_init else 0, 1 if has_counters else 0),
            '/* the driver defines this in its header; the slice only uses it */\n'
            '#define STFS_DIAG_KEY L"\\\\Registry\\\\Machine\\\\System\\\\'
            'CurrentControlSet\\\\Control\\\\StFSDiag"\n',
            '\n#line %d "%s"\n%s\n' % (line, SRC.as_posix(), region),
            '\n#include "%s"\n' % TEST_INC.as_posix()]
    out.write_text("".join(text), encoding="utf-8")


def compile_and_run(tu: Path, exe: Path, zig: Path):
    if exe.exists():
        exe.unlink()
    cmd = [str(zig), "cc", "-std=c11", "-w", "-target", "x86_64-windows-gnu",
           str(tu), "-o", str(exe)]
    print("[compile] " + " ".join(cmd))
    c = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if c.returncode != 0 or not exe.exists():
        sys.stderr.write(c.stdout or "")
        sys.stderr.write(c.stderr or "")
        raise ExtractError("compile failed rc=%d exe=%s" % (c.returncode, exe.exists()))
    print("[run] %s" % exe)
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace", timeout=600)
    return r.returncode, (r.stdout or "") + (r.stderr or "")


def parse(out: str):
    fails = checks = 0
    for line in out.splitlines():
        if line.startswith("CHECK FAIL"):
            fails += 1
        elif line.startswith("CHECK PASS"):
            checks += 1
    return fails, checks


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--workdir", default="")
    a = ap.parse_args()

    src = SRC.read_text(encoding="utf-8", errors="replace")
    try:
        region, line, end_line = slice_region(src)
    except ExtractError as e:
        print("[extract] FAIL %s" % e)
        return 2
    names = deep_names(src)
    slots = slots_of(region)
    print("[extract] region lines %d-%d (%d bytes), slots=%d, distinct stored names=%d"
          % (line, end_line, len(region), slots, len(names)))
    static_bad = (judge_no_zw_bodies(region) + judge_worker_present(region)
                  + judge_worker_has_zw(region) + judge_drain_sequence(region)
                  + judge_fail_closed(region))
    for msg in static_bad:
        print("[static] FAIL %s" % msg)
    slot_bad = 0 if slots >= len(names) + 32 else 1
    print("[names] slots must be >= names+32 -> %d >= %d : %s"
          % (slots, len(names) + 32, "OK" if slot_bad == 0 else "FAIL"))
    if slot_bad:
        sample = ", ".join(sorted(names)[:8])
        print("[names] FAIL slots too small; sample names: %s" % sample)
    print("[static] caller-thread entry points free of Zw*: %s"
          % ("OK" if not judge_no_zw_bodies(region) else "FAIL"))
    print("[static] worker present: %s"
          % ("OK" if not judge_worker_present(region) else "FAIL"))
    print("[static] worker is the only Zw path: %s"
          % ("OK" if not judge_worker_has_zw(region) else "FAIL"))
    print("[static] DrainWait is request/observe sequenced: %s"
          % ("OK" if not judge_drain_sequence(region) else "FAIL"))
    print("[static] fail-closed publish/lifetime: %s"
          % ("OK" if not judge_fail_closed(region) else "FAIL"))

    has_init = "StfsWinDeepDiagInit" in region
    has_counters = "g_stfs_deep_overflow" in region
    print("[impl] init helper=%s counters=%s" % (has_init, has_counters))

    zig = find_zig()
    if zig is None:
        print("[toolchain] FAIL zig not found (set STFS_ZIG)")
        return 2
    print("[toolchain] zig=%s" % zig)

    workdir = Path(a.workdir) if a.workdir else Path(_tmpdir.mk_tmpdir(prefix="stfs_driver_diag_"))
    workdir.mkdir(parents=True, exist_ok=True)
    tu = workdir / "gen_driver_diag.c"
    exe = workdir / "gen_driver_diag.exe"
    build_tu(region, line, tu, has_init, has_counters)

    try:
        rc, out = compile_and_run(tu, exe, zig)
    except (ExtractError, subprocess.TimeoutExpired) as e:
        print("[build/run] FAIL %s" % e)
        return 2
    print(out, end="" if out.endswith("\n") else "\n")
    fails, checks = parse(out)
    static_fail = slot_bad + len(static_bad)
    print("[result] checks=%d fails=%d static_fail=%d run_rc=%d"
          % (checks, fails, static_fail, rc))
    verdict = 0 if (fails == 0 and static_fail == 0 and rc == 0) else 1

    if a.self_test:
        print("---- self-test: every mutation must be caught ----")
        muts = []
        m1, nsub = re.subn(r"(#define\s+STFS_WIN_DEEP_SLOTS\s+)\d+u?", r"\g<1>24u", region, count=1)
        if nsub:
            muts.append(("slots->24", m1, "t1.all_names_published"))
        else:
            print("[self-test] SKIP slots mutation: anchor not found")
        anchor = "if (KeGetCurrentIrql() > DISPATCH_LEVEL)"
        if anchor in region:
            muts.append(("irql guard removed", region.replace(anchor, "if (0)", 1),
                         "t4.dirql_dropped"))
        else:
            print("[self-test] SKIP irql mutation: anchor not found (fix not present?)")
        pend_anchor = "/* 丢账计数也必须可见（锁外写；值取自本轮锁内快照）。 */"
        if "g_stfs_deep_pending = 0;" in region and pend_anchor in region:
            muts.append(("pending cleared at END", region.replace(
                pend_anchor, "g_stfs_deep_pending = 0;   /* mutation */\n    " + pend_anchor, 1),
                "t5.pending_kept_after_pump"))
        else:
            print("[self-test] SKIP pending mutation: anchor not found")
        # synchronous registry call back inside a caller-thread entry point
        diag_anchor = ('    StfsWinDiagDeepStore(name, value);\n}\n\n'
                       '/* 深层写点（盘 I/O 链）：同样只记账 + signal；落盘由 PASSIVE worker 完成。 */')
        if diag_anchor in region:
            muts.append(("sync Zw in StfsWinDiag", region.replace(
                diag_anchor,
                '    ZwFlushKey((HANDLE)(ULONG_PTR)1);   /* mutation */\n'
                + diag_anchor, 1), "t6a.no_sync_zw_any_entrypoint"))
        else:
            print("[self-test] SKIP sync-Zw mutation: anchor not found")
        # PsCreate 失败却照样报成功（"拉不起线程也让 DriverEntry 成功"）
        ps_fail = ('    if (!NT_SUCCESS(st)) {\n'
                   '        (VOID)InterlockedExchange(&g_stfs_diag_signal_ready, 0);\n'
                   '        return st;\n    }')
        if ps_fail in region:
            muts.append(("PsCreate failure not propagated", region.replace(
                ps_fail,
                '    if (!NT_SUCCESS(st)) {\n'
                '        (VOID)InterlockedExchange(&g_stfs_diag_signal_ready, 0);\n'
                '        return STATUS_SUCCESS;   /* mutation */\n    }', 1),
                "t8.pscreate_failure_fails_start"))
        else:
            print("[self-test] SKIP PsCreate mutation: anchor not found")
        # 引用失败被忽略（线程对象拿不到却继续走成功路径 ⇒ DriverEntry 假成功）
        ob_fail = '    if (!NT_SUCCESS(st)) {\n        LARGE_INTEGER to;'
        if ob_fail in region:
            muts.append(("obref failure ignored", region.replace(
                ob_fail, '    if (0) {\n        LARGE_INTEGER to;', 1),
                "t8.obref_failure_fails_start"))
        else:
            print("[self-test] SKIP obref-failure mutation: anchor not found")
        # DrainWait 丢掉请求/观察序列（只等 done）
        seq_old = ("if ((LONG)InterlockedCompareExchange(&g_stfs_diag_drain_complete, 0, 0)"
                   " >= need) {")
        if seq_old in region:
            muts.append(("drain wait ignores sequence", region.replace(seq_old, "if (1) {", 1),
                         "t16.bailed_round_is_not_a_completion"))
        else:
            print("[self-test] SKIP drain-sequence mutation: anchor not found")

        # ★本次修复的牙齿（失败重排 / 失败轮不发布完成 / urgent 不被吃 / 等待必须真等到）
        if "    if (!ok) {" in region:
            muts.append(("publish failure treated as success", region.replace(
                "    if (!ok) {", "    if (0) {", 1), "t17.failed_round_is_not_complete"))
        else:
            print("[self-test] SKIP publish-failure mutation: anchor not found")
        if "        if (!pub_ok) {" in region:
            muts.append(("failed drain publishes complete", region.replace(
                "        if (!pub_ok) {", "        if (0) {", 1),
                "t18.failed_drain_no_complete"))
        else:
            print("[self-test] SKIP drain-complete mutation: anchor not found")
        urgent_old = ("            (VOID)InterlockedExchange(&g_stfs_diag_urgent, 0);\n"
                      "            if (!NT_SUCCESS(ZwFlushKey(g_stfs_diag_key))) {\n"
                      "                (VOID)InterlockedExchange(&g_stfs_diag_urgent, 1);"
                      "   /* 失败回滚，不丢 */\n"
                      "                pub_ok = FALSE;\n"
                      "            }")
        if urgent_old in region:
            muts.append(("urgent cleared after flush", region.replace(
                urgent_old,
                "            if (NT_SUCCESS(ZwFlushKey(g_stfs_diag_key))) {\n"
                "                (VOID)InterlockedExchange(&g_stfs_diag_urgent, 0);\n"
                "            } else { pub_ok = FALSE; }", 1), "t19.urgent_not_dropped"))
        else:
            print("[self-test] SKIP urgent mutation: anchor not found")
        if "    while (wst != STATUS_SUCCESS) {" in region:
            muts.append(("WorkerStop ignores wait result", region.replace(
                "    while (wst != STATUS_SUCCESS) {", "    while (0) {", 1),
                "t20.thread_exited_before_return"))
        else:
            print("[self-test] SKIP stop-wait mutation: anchor not found")
        if "            if (ZwWaitForSingleObject(h, FALSE, &to) == STATUS_SUCCESS) { break; }" in region:
            muts.append(("WorkerStart does not wait for orphan", region.replace(
                "            if (ZwWaitForSingleObject(h, FALSE, &to) == STATUS_SUCCESS) { break; }",
                "            break;", 1), "t21.orphan_exited_before_return"))
        else:
            print("[self-test] SKIP orphan-wait mutation: anchor not found")

        # ★NT_SUCCESS(STATUS_TIMEOUT) 为真：用 NT_SUCCESS 判断"等到了"就是没等
        if "    while (wst != STATUS_SUCCESS) {" in region:
            muts.append(("WorkerStop uses NT_SUCCESS", region.replace(
                "    while (wst != STATUS_SUCCESS) {", "    while (!NT_SUCCESS(wst)) {", 1),
                "t20.thread_exited_before_return"))
        if "if (ZwWaitForSingleObject(h, FALSE, &to) == STATUS_SUCCESS) { break; }" in region:
            muts.append(("WorkerStart uses NT_SUCCESS", region.replace(
                "if (ZwWaitForSingleObject(h, FALSE, &to) == STATUS_SUCCESS) { break; }",
                "if (NT_SUCCESS(ZwWaitForSingleObject(h, FALSE, &to))) { break; }", 1),
                "t21.orphan_exited_before_return"))

        for label, text, must_fail_tag in muts:
            if text == region:
                print("[self-test] SKIP %s: anchor not applicable" % label)
                continue
            mtu = workdir / ("mut_%s.c" % re.sub(r"\W+", "_", label))
            mexe = mtu.with_suffix(".exe")
            build_tu(text, line, mtu, has_init, has_counters)
            try:
                mrc, mout = compile_and_run(mtu, mexe, zig)
            except (ExtractError, subprocess.TimeoutExpired) as e:
                print("[self-test] FAIL mutation %s build/run: %s" % (label, e))
                return 2
            mfails, _ = parse(mout)
            hit = must_fail_tag in mout and "CHECK FAIL" in mout
            print("[self-test] %-30s fails=%d expected_tag_hit=%s" % (label, mfails, hit))
            if mfails == 0 or not hit:
                print("[self-test] FAIL mutation not detected: %s" % label)
                return 2
        print("[self-test] OK mutations are detected")

    if a.keep or a.workdir:
        print("[workdir] %s" % workdir)
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    return verdict


if __name__ == "__main__":
    sys.exit(main())