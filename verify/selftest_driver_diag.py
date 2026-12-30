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
 10. The product's diag write switch is actually ON in this slice: the driver made
     registry writes default-off on 2026-12-16 (`g_diag_reg_on = 0`, product macro
     `STFS_WIN_TEST_DIAG_ON`). A slice compiled in the product default would make
     43 of these judges report "nothing happened" and look like product breakage.
     So the switch is judged twice: STATIC (the product still has the switch, and
     this generator still defines it) + RUNTIME (`t0.diag_switch_on`).
 11. The key registry (`verify/diag-keys.txt`) matches the write points **in both
     directions**. `deep_names()` scans the same source it judges, so deleting a key
     shrinks the expectation along with the reality and nothing goes red; the
     machine-generated registry is what makes "a key disappeared" visible.
     Regenerate with `--emit-registry` (never hand-edit).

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
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir
import _drvslice

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

REPO = Path(__file__).resolve().parent.parent
SRC = REPO / "windows-driver" / "stfs_win.c"
MOCK = REPO / "verify" / "mock_win_driver_diag.h"
TEST_INC = REPO / "verify" / "test_driver_diag.inc.c"
#: 诊断键登记表（**机生成**，`--emit-registry` 重写；判据见 judge_registry）。
REGISTRY = REPO / "verify" / "diag-keys.txt"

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
    """'g_stfs_diag_bad_irql' 那一行 .. end of the StfsWinFnMark body，返回 (start, end) 字节区间。

    为什么返回坐标而不是字符串：#25 之后，切片还要把区域外被引用到的变量原样纳入、
    被引用到的函数打桩（verify/_drvslice.py）。插在区域**之前**就得知道字节位置，
    字符串拼接会把行号与顺序搞错。
    """
    m = re.search(r"(?m)^static\s+volatile\s+LONG\s+g_stfs_diag_bad_irql\s*=", text)
    if not m:
        m = re.search(r"(?m)^#define\s+STFS_WIN_STACK_MIN\b", text)
    if not m:
        raise ExtractError("missing region anchor (g_stfs_diag_bad_irql)")
    body = func_body(text, "StfsWinFnMark")
    end = text.find(body) + len(body) - 1
    if end < m.start():
        raise ExtractError("region 坐标反了：StfsWinFnMark 在锚点之前")
    return m.start(), end


def judge_flushidx_name(src: str) -> list[str]:
    """★件 226：带下标的诊断键名必须按**数值**展开**全部**十进制位。

    病因（实测可核，2026-12-14）：旧实现把下标硬编码成「最多两位十进制」——
        `if (idx > 9u) { nm[i++] = '0' + (idx / 10u); } nm[i++] = '0' + (idx % 10u);`
    idx ≥ 100 时 idx/10 ≥ 10 ⇒ `L'0' + 10 == L':' `，键名静默变成 "TgtLenC:0"（非数字）：
    按 "TgtLenC100" 查不到，按 "TgtLenC:0" 读到的又是**另一个下标**的值
    —— 读的人拿到错值且无从察觉，正是「静默数据错误」。

    判据（三条，缺一即红）：
      ① 单次除法的两位硬编码必须消失；
      ② 必须有「取余存位 + 除法推进」的展开循环（% 10u 与 /= 10u 同时在场）；
      ③ 必须按 STFS_WIN_INTERN_CHARS 做容量护栏（装不下就不写，而不是截断成错名）。

    为什么看整份源码而不是切片：FlushIdx 定义在 :13796，不在 diag 切片区域
    （:222 .. StfsWinFnMark 末尾）内，切片里没有它。
    """
    bad: list[str] = []
    try:
        body = func_body(src, "StfsWinDiagFlushIdx")
    except ExtractError as e:
        return ["FlushIdx: %s" % e]
    if re.search(r"L'0'\s*\+\s*\(\s*idx\s*/\s*10u\s*\)", body):
        bad.append("FlushIdx 仍在硬编码两位十进制（idx>=100 会写出非数字键名）")
    if not (re.search(r"idx\s*%\s*10u", body) and re.search(r"idx\s*/=\s*10u", body)):
        bad.append("FlushIdx 缺「取余存位 + 除法推进」的十进制展开循环")
    if "STFS_WIN_INTERN_CHARS" not in body:
        bad.append("FlushIdx 未按 STFS_WIN_INTERN_CHARS 做容量护栏")
    return bad


def deep_names(text: str) -> set[str]:
    """Every name that can enter the table: direct literals + ring key arrays."""
    names = set(re.findall(r'StfsWinDiag(?:Deep|Mount|Flush)?\(\s*L"([A-Za-z0-9_]+)"', text))
    # b225: FlushKey-only 名字也经 FlushKey->Flush->Diag->DeepStore 占槽，必须计入
    names |= set(re.findall(r'StfsWinDiagFlushKey\(\s*L"([A-Za-z0-9_]+)"', text))
    for m in re.finditer(r"g_stfs_[qv]_ring_keys\[8\]\s*=\s*\{(.*?)\}", text, re.S):
        names |= set(re.findall(r'L"([A-Za-z0-9_]+)"', m.group(1)))
    # b240: static const WCHAR *const name[8] = { L"..." } 的静态槽键也进深表
    for m in re.finditer(r"static const WCHAR \*const \w+\[[^\]]*\]\s*=\s*\{(.*?)\};", text, re.S):
        names |= set(re.findall(r'L"([A-Za-z0-9_]+)"', m.group(1)))
    for m in re.finditer(r"StfsWinRingLog\((.*?)\);", text, re.S):
        names |= set(re.findall(r'L"([A-Za-z0-9_]+)"', m.group(1)))
    return names


def judge_diag_switch(src: str) -> list[str]:
    """STATIC judge: 产品侧的「诊断落盘总开关」必须还在，测试侧必须按产品口径打开它。

    2026-12-16（37e7327）：驱动把 StFSDiag 的写注册表改成**默认关** ——
    `#ifdef STFS_WIN_TEST_DIAG_ON` 才置 `g_diag_reg_on = 1`，否则 0。
    切片按产品默认档编时，本文件 43 条判据会集体报「worker 起不来 / 值没落盘」，
    外观与「产品坏了」一模一样，而真相是**量具关着**（2026-12-16 那 43 红就是这么来的）。
    所以两个方向都要判：
      · 产品侧开关消失/改名 ⇒ 生成物那句 #define 失去依据 ⇒ 红；
      · 产品侧默认值被翻成「开」 ⇒ 本判据与 windows-driver/README 的说法过期 ⇒ 红，
        让人来改口径，而不是让文档静默撒谎。
    """
    bad: list[str] = []
    if "#ifdef STFS_WIN_TEST_DIAG_ON" not in src:
        bad.append("产品侧找不到 #ifdef STFS_WIN_TEST_DIAG_ON（默认关的开关被删/改名 ⇒ "
                   "生成物里的 #define 失去依据）")
    if "g_diag_reg_on = 0;" not in src:
        bad.append("产品侧找不到默认档 g_diag_reg_on = 0;（若默认值已改成开，请同步本判据与 "
                   "windows-driver/README 的验证章节）")
    return bad


def registry_read(path: Path) -> list[str]:
    """读登记表（一行一个键名；# 开头是注释）。缺失返回空列表，由判据报红。"""
    if not path.exists():
        return []
    out: list[str] = []
    for ln in path.read_text(encoding="utf-8", errors="replace").splitlines():
        ln = ln.strip()
        if ln and not ln.startswith("#"):
            out.append(ln)
    return out


def judge_registry(names: set, reg: list) -> list[str]:
    """登记表 ↔ 源码写点，**两个方向**都必须一一对应。

    为什么这条非有不可（2026-12-16）：`deep_names()` 扫描的正是被判的那份源码，
    所以「源码删掉一个诊断键」时**期望值跟着一起缩水** ⇒ 少一个键永远没人发现
    （GATE-ROSTER.md:4618 记的就是这件事）。
      · 写了没登记 ⇒ 红（新增键没重生成登记表）
      · 登记了没写 ⇒ 红（删了写点没重生成登记表；那一行删除因此**必须**在 PR 里可见）
    """
    bad: list[str] = []
    known = set(reg)
    if not known:
        return ["登记表缺失/为空（%s）：先跑 --emit-registry 再把结果随本轮提交"
                % REGISTRY.relative_to(REPO)]
    unregistered = sorted(names - known)
    stale = sorted(known - names)
    if unregistered:
        bad.append("未登记 %d 个键（源码有写点、登记表没有）：%s"
                   % (len(unregistered), ", ".join(unregistered[:6])))
    if stale:
        bad.append("登记表里 %d 个键已无写点（删了键却没重生成登记表）：%s"
                   % (len(stale), ", ".join(stale[:6])))
    return bad


def emit_registry(path: Path, names: set, slots: int) -> None:
    """重写登记表（机生成）。抬头写明来源与读数，避免有人把它当手抄单。"""
    head = [
        "# 诊断键登记表 —— **机生成，不要手改**。",
        "# 生成：python verify/selftest_driver_diag.py --emit-registry",
        "# 权威来源：windows-driver/stfs_win.c 的写点（StfsWinDiag / StfsWinDiagDeep /",
        "# StfsWinDiagMount / StfsWinDiagFlush / StfsWinRingLog / g_stfs_[qv]_ring_keys[]）",
        "# 判据：verify/selftest_driver_diag.py 的 judge_registry —— 写了没登记 / 登记了没写 都红。",
        "# 为什么要有它：deep_names() 扫的是同一份源码，「删掉一个键」会让期望值与现实一起缩水，",
        "#   于是少一个诊断键永远不会有人发现；登记表把期望钉在提交里。",
        "# 生成时读数：names=%d slots=%d" % (len(names), slots),
    ]
    # 显式 newline="\n"：`Path.write_text` 在 Windows 会把 \n 翻成 \r\n，
    # 于是每次重生成都产生一份「全文件 diff」（换行符抖动），登记表就没人敢看了。
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(head) + "\n" + "\n".join(sorted(names)) + "\n")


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


# ★task-128（判据③ 新墙 / F 的归因）：**数据热路径**不许有同步注册表动作。
#   为什么单独一条（judge_no_zw_bodies 只看 diag 入口**本体**）：写路径的注册表动作是
#   **间接**的 —— 它调 StfsWinDiagFlushKey（或默认关时的 StfsWinDiagBatch*），Zw* 在那一层。
#   「函数体里有没有 Zw*(」抓不到，必须连「调了哪一个」一起判。
#   本判据的来源是一次实测：每条写 IRP 都在这里付一次 ZwOpenKey+ZwFlushKey+ZwClose，
#   而那条路径**一个值都不写**（值进深表，落键是 worker 的事）⇒ 纯热路径成本。
HOT_PATH_NO_REG = ("StfsWinWriteCore",)


def _strip_c_comments(s: str) -> str:
    """去注释：判据只看代码。注释里写着「不再调 ZwFlushKey」不能被当成违规。"""
    s = re.sub(r"/\*.*?\*/", " ", s, flags=re.S)
    return re.sub(r"//[^\n]*", " ", s)


def judge_hot_path_no_reg(text: str) -> list[str]:
    """STATIC judge: 写 IRP 入口的函数体里不得有任何同步注册表动作（直接或间接）。"""
    bad = []
    for name in HOT_PATH_NO_REG:
        try:
            body = _strip_c_comments(func_body(text, name))
        except ExtractError as e:
            bad.append("%s: %s" % (name, e))
            continue
        for pat, why in (
                (r"\bZw[A-Za-z]+\s*\(", "Zw* 调用"),
                (r"\bStfsWinDiagFlushKey\s*\(", "StfsWinDiagFlushKey（一值一次开键+flush）"),
                (r"\bStfsWinDiagBatch(?:Init|Value|End)\s*\(",
                 "StfsWinDiagBatch*（DiagBatch 默认 0 ⇒ 逐值开键+flush）")):
            if re.search(pat, body):
                bad.append("%s 仍在数据热路径上走 %s" % (name, why))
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


def build_tu(parts: list[tuple[str, int]], out: Path, has_init: bool, has_counters: bool,
             diag_on: bool = True) -> None:
    """parts = [(源码文本, 源行号)]，已按编译顺序排好（额外定义 → 桩 → 区域）。

    diag_on=False 只给 --self-test 用：造一个「没打开产品测试口径」的生成物，
    证明 t0.diag_switch_on 那条判据真的会红（判据的判据）。
    """
    text = ["/* GENERATED by verify/selftest_driver_diag.py -- do not edit. */\n",
            '/* ★2026-12-16：驱动把「诊断注册表写入」改成默认关（g_diag_reg_on=0，'
            '见 stfs_win.c 的 #ifdef STFS_WIN_TEST_DIAG_ON）。\n'
            ' *   本自检判的正是那条落盘通道（DrainOnce/Pump/worker 健康面），开关关着时\n'
            ' *   每个判据都只是「什么都没发生」的假绿/假红 —— 所以切片必须按**产品自己的\n'
            ' *   测试口径**打开它，而不是靠测试侧另抄一个常量。\n'
            ' *   这条宏名与语义的唯一权威是产品源码；测试只引用、不重定义。 */\n'
            + ('#define STFS_WIN_TEST_DIAG_ON 1\n' if diag_on else
               '/* mutation: 故意不打开产品测试口径（模拟「量具关着」） */\n'),
            '#include "%s"\n' % MOCK.as_posix(),
            "#define MOCK_HAS_INIT %d\n#define MOCK_HAS_COUNTERS %d\n"
            % (1 if has_init else 0, 1 if has_counters else 0),
            '/* the driver defines this in its header; the slice only uses it */\n'
            '#define STFS_DIAG_KEY L"\\\\Registry\\\\Machine\\\\System\\\\'
            'CurrentControlSet\\\\Control\\\\StFSDiag"\n',
            '']
    for body, line in parts:
        text.append('\n#line %d "%s"\n%s\n' % (line, SRC.as_posix(), body))
    text.append('\n#include "%s"\n' % TEST_INC.as_posix())
    out.write_text("".join(text), encoding="utf-8")


EXIT_COMPILE_FAILED = 3


def compile_tu(tu: Path, exe: Path, zig: Path) -> tuple[int, str]:
    """编译一个 TU；返回 (rc, 编译器输出全文)。rc=0 才算编译通过。"""
    if exe.exists():
        exe.unlink()
    cmd = [str(zig), "cc", "-std=c11", "-w", "-target", "x86_64-windows-gnu",
           str(tu), "-o", str(exe)]
    print("[compile] " + " ".join(cmd))
    c = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    return c.returncode, (c.stdout or "") + (c.stderr or "")


def run_exe(exe: Path) -> tuple[int, str]:
    print("[run] %s" % exe)
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace", timeout=600)
    return r.returncode, (r.stdout or "") + (r.stderr or "")


def compile_failure_report(rc: int, cout: str) -> tuple[int, list[str]]:
    """编译失败的**统一诊断**（#25）：必须原样带出编译器第一条错误。

    旧行为：编译失败 ⇒ rc=2、没有 [result] 行 ⇒ 门禁报「缺证据='[result] checks='
    （该模式没真执行到）」。这句话把人引向"判据没跑到"，而真相是"生成物编译不过"。
    现在这条诊断里既有「编译失败」也有编译器原文，自检直接断言它。
    """
    raw = _drvslice.first_compiler_error(cout)
    lines = [
        "[compile] FAIL 编译失败 rc=%d —— 生成物编译不过 ⇒ 判据没执行（这不是「缺证据」）" % rc,
        "[compile] FAIL 原始错误：%s" % (raw or "（编译器没有输出可识别的 error 行）"),
    ]
    return EXIT_COMPILE_FAILED, lines


def compile_and_run(tu: Path, exe: Path, zig: Path):
    crc, cout = compile_tu(tu, exe, zig)
    if crc != 0 or not exe.exists():
        sys.stderr.write(cout)
        raise ExtractError("compile failed rc=%d exe=%s raw=%s"
                           % (crc, exe.exists(), _drvslice.first_compiler_error(cout)))
    return run_exe(exe)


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
    # ★2026-12-16：登记表只能**机生成**。手写这份 1122 行的表一定会漂，
    #   而漂了的登记表比没有更坏（它会把「漏了一个键」伪装成「已确认」）。
    ap.add_argument("--emit-registry", action="store_true",
                    help="按源码写点重写 verify/diag-keys.txt（机生成；随后随本轮提交）")
    a = ap.parse_args()

    src = SRC.read_text(encoding="utf-8", errors="replace")
    # ★task-81：t22 让 DrainOnce 真的进入周期块；StfsWinBootMs 直接读内核固定映射
    #   0xFFFFF78000000000（用户态会访问违例）。把该表达式**同长度**替换成 mock 的
    #   &g_mock_kt（值 0 ⇒ BootMs=0）—— 偏移/行号不变，切片索引与 #line 全部不受影响；
    #   被判决的 FlushStr/defer/Pump 一行都不改。
    _kt_expr = "&((KUSER_SHARED_DATA *)0xFFFFF78000000000ULL)->InterruptTime"
    if _kt_expr in src:
        _kt_rep = "&g_mock_kt"
        src = src.replace(_kt_expr, _kt_rep + " " * (len(_kt_expr) - len(_kt_rep)))
    try:
        rstart, rend = slice_region(src)
    except ExtractError as e:
        print("[extract] FAIL %s" % e)
        return 2
    line = _drvslice.line_of(src, rstart)
    end_line = _drvslice.line_of(src, rend)
    # ★#25：切片不再只靠行号区域。区域外的依赖由**编译器**点名（缺谁补谁）：
    #   文件级变量/类型/宏原样纳入，static 辅助函数打桩（逐条打印）。
    #   新加一个 static 辅助函数不会再让生成物编译不过。
    try:
        index = _drvslice.SourceIndex(src)
        sl = _drvslice.Slice(index)
        sl.add_seed_span("diag-region", rstart, rend)
        # ★task-81：把字符串落盘通道 StfsWinDiagFlushStr 的**真实实现**纳入切片。
        #   否则闭包会把它自动打桩成空函数（''return;''），defer 窗口门与 tick 的 CM
        #   操作计数判据都无从谈起。它只依赖 mock 的 Zw* / 护栏宏，闭包无需再拉别的东西。
        # ★2026-12-20（83cfa37）把实现拆进 StfsWinDiagFlushStrTry（defer 门 + ZwCreateKey
        #   都在那里），StfsWinDiagFlushStr 只剩 3 行壳 ⇒ 两个都 seed：壳保持真身转发，
        #   实现供下方 FlushStr defer 变异锚点找到。
        sl.add_seed_name("StfsWinDiagFlushStr")
        sl.add_seed_name("StfsWinDiagFlushStrTry")
    except _drvslice.SliceError as e:
        print("[extract] FAIL %s" % e)
        return 2
    region = src[rstart:rend + 1]
    names = deep_names(src)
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

    def _build(prefix, seeds):
        build_tu(prefix + seeds, tu, has_init, has_counters)

    # ★#25：切片 = 区域 + **编译器真正缺的**符号（函数打桩；变量/类型/宏原样纳入）。
    #   不预拉源码闭包：实测那会拖进整条错误码/trace 链（61KB→132KB），它们的字段
    #   类型来自真实头文件、mock 里没有 ⇒ 20+ 个 unknown type name，越补越编译不过。
    ok, crc, cout, prefix, seed_parts = _drvslice.compile_closure(
        sl, _build, lambda: compile_tu(tu, exe, zig))

    slice_text = "".join(t for t, _ln in sl.emit())   # 静态判据看**整片切片**，不只是区域
    slots = slots_of(region)
    if a.emit_registry:
        emit_registry(REGISTRY, names, slots)
        print("[registry] 已重写 %s（names=%d slots=%d）"
              % (REGISTRY.relative_to(REPO).as_posix(), len(names), slots))
        return 0
    print("[extract] region lines %d-%d (%d bytes) + closure(纳入 %d / 打桩 %d, %d bytes), "
          "slots=%d, distinct stored names=%d"
          % (line, end_line, rend - rstart + 1, len(sl.extras), len(sl.stubs),
             len(slice_text), slots, len(names)))
    for sl_line in sl.report():
        print(sl_line)
    reg = registry_read(REGISTRY)
    static_bad = (judge_no_zw_bodies(slice_text) + judge_worker_present(slice_text)
                  + judge_worker_has_zw(slice_text) + judge_drain_sequence(slice_text)
                  + judge_fail_closed(slice_text) + judge_flushidx_name(src)
                  + judge_hot_path_no_reg(src) + judge_diag_switch(src)
                  + judge_registry(names, reg))
    for msg in static_bad:
        print("[static] FAIL %s" % msg)
    slot_bad = 0 if slots >= len(names) + 32 else 1
    print("[names] slots must be >= names+32 -> %d >= %d : %s"
          % (slots, len(names) + 32, "OK" if slot_bad == 0 else "FAIL"))
    if slot_bad:
        sample = ", ".join(sorted(names)[:8])
        print("[names] FAIL slots too small; sample names: %s" % sample)
    print("[static] caller-thread entry points free of Zw*: %s"
          % ("OK" if not judge_no_zw_bodies(slice_text) else "FAIL"))
    print("[static] worker present: %s"
          % ("OK" if not judge_worker_present(slice_text) else "FAIL"))
    print("[static] worker is the only Zw path: %s"
          % ("OK" if not judge_worker_has_zw(slice_text) else "FAIL"))
    print("[static] DrainWait is request/observe sequenced: %s"
          % ("OK" if not judge_drain_sequence(slice_text) else "FAIL"))
    print("[static] fail-closed publish/lifetime: %s"
          % ("OK" if not judge_fail_closed(slice_text) else "FAIL"))
    print("[static] indexed diag key names expand every decimal digit: %s"
          % ("OK" if not judge_flushidx_name(src) else "FAIL"))
    print("[static] hot path (write IRP entry) free of registry calls: %s"
          % ("OK" if not judge_hot_path_no_reg(src) else "FAIL"))
    print("[static] diag write switch present & opened by this generator: %s"
          % ("OK" if not judge_diag_switch(src) else "FAIL"))
    print("[registry] %s: 登记 %d / 源码 %d %s"
          % (REGISTRY.relative_to(REPO).as_posix(), len(reg), len(names),
             "OK" if not judge_registry(names, reg) else "FAIL"))

    if not ok:
        code, lines = compile_failure_report(crc, cout)
        for ln in lines:
            print(ln)
        print("[workdir] %s（编译失败的生成物留在这里，便于取证）" % workdir)
        sys.stderr.write(cout)
        return code
    rc, out = run_exe(exe)
    print(out, end="" if out.endswith("\n") else "\n")
    fails, checks = parse(out)
    static_fail = slot_bad + len(static_bad)
    print("[result] checks=%d fails=%d static_fail=%d run_rc=%d"
          % (checks, fails, static_fail, rc))
    verdict = 0 if (fails == 0 and static_fail == 0 and rc == 0) else 1

    if a.self_test:
        # ★#25 自检：**故意注入一次编译错误** ⇒ 诊断必须报「编译失败 + 原始错误」。
        #   这是「判据的判据」：没有它，"编译失败被折叠成没跑到"这件事不会有人发现。
        bad_tu = workdir / "inject_compile_error.c"
        bad_tu.write_text(tu.read_text(encoding="utf-8") + "\n"
                          + _drvslice.INJECT_COMPILE_ERROR + "\n", encoding="utf-8")
        brc, bout = compile_tu(bad_tu, workdir / "inject_compile_error.exe", zig)
        bcode, blines = compile_failure_report(brc, bout)
        braw = _drvslice.first_compiler_error(bout)
        print("[self-test] %-30s rc=%d 原始错误=%s"
              % ("injected compile error", brc, (braw or "")[:110]))
        if brc == 0 or bcode != EXIT_COMPILE_FAILED or _drvslice.INJECT_SYMBOL not in braw:
            print("[self-test] FAIL 注入编译错误后诊断不自洽：期望 rc≠0 / exit=%d / "
                  "原始错误含 %s，实得 rc=%d exit=%d raw=%r"
                  % (EXIT_COMPILE_FAILED, _drvslice.INJECT_SYMBOL, brc, bcode, braw))
            return 2
        if any("缺证据" in x for x in blines[1:]) or "编译失败" not in blines[0]:
            print("[self-test] FAIL 编译失败被报成了别的东西：%r" % (blines,))
            return 2
        print("[self-test] OK 编译失败被报成「编译失败 + 原始错误」，不是「缺证据」")

        # ★2026-12-16：**量具开关**的判据（判据的判据）。
        #   不打开产品测试口径 ⇒ 切片回到「诊断默认关」⇒ t0.diag_switch_on 必须红。
        #   这条比其它变异更重要：它证明「开关关着」这件事**不会**再被误读成 43 条产品缺陷。
        sw_tu = workdir / "mut_switch_off.c"
        sw_exe = sw_tu.with_suffix(".exe")
        build_tu(prefix + seed_parts, sw_tu, has_init, has_counters, diag_on=False)
        try:
            _sw_rc, sw_out = compile_and_run(sw_tu, sw_exe, zig)
        except (ExtractError, subprocess.TimeoutExpired) as e:
            print("[self-test] FAIL mutation diag switch off build/run: %s" % e)
            return 2
        sw_fails, _sw_checks = parse(sw_out)
        sw_hit = ("t0.diag_switch_on" in sw_out) and ("CHECK FAIL" in sw_out)
        print("[self-test] %-30s fails=%d expected_tag_hit=%s"
              % ("diag switch off (量具关着)", sw_fails, sw_hit))
        if sw_fails == 0 or not sw_hit:
            print("[self-test] FAIL 开关关着却没被判据抓到 ⇒ 43 条假红会原样重现")
            return 2

        # ★2026-12-16：**登记表**两个方向都要有牙（纯 Python，不编译）。
        reg_now = registry_read(REGISTRY)
        if not reg_now:
            print("[self-test] FAIL 登记表为空 ⇒ 无法自证（先跑 --emit-registry）")
            return 2
        dropped = sorted(set(reg_now) - {reg_now[0]})
        if not judge_registry(names, dropped):
            print("[self-test] FAIL 从登记表删掉键 %r 后判据没红" % reg_now[0])
            return 2
        print("[self-test] %-30s fails>=1 expected_tag_hit=True" % "registry minus one key")
        if not judge_registry(names, list(reg_now) + ["ZZNotARealDiagKey"]):
            print("[self-test] FAIL 登记表多出一个源码没有的键后判据没红")
            return 2
        print("[self-test] %-30s fails>=1 expected_tag_hit=True" % "registry plus a ghost key")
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
            # ★task-81：seed_parts[0] 是 region，其余是额外种子（FlushStr）——变异必须保留它们。
            build_tu(prefix + [(text, line)] + list(seed_parts[1:]), mtu, has_init, has_counters)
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
        # ★task-81 牙齿：FlushStr 不尊重 defer 窗口（窗口门去掉）⇒ tick 的 CM 次数判据必须红。
        fs_anchor = ("    if (InterlockedCompareExchange(&g_diag_str_defer, 0, 0) > 0 &&\n"
                     "        InterlockedCompareExchange(&g_diag_defer, 0, 0) > 0) {")
        fs_idx = -1
        for _i, (_t, _ln) in enumerate(seed_parts):
            if "StfsWinDiagFlushStr" in _t and "ZwCreateKey" in _t:
                fs_idx = _i
        if fs_idx >= 0 and fs_anchor in seed_parts[fs_idx][0]:
            mp = list(seed_parts)
            _mt, _mln = mp[fs_idx]
            mp[fs_idx] = (_mt.replace(fs_anchor,
                                      "    if (0) {   /* mutation: FlushStr ignores defer */", 1), _mln)
            mtu = workdir / "mut_flushstr_no_defer.c"
            mexe = mtu.with_suffix(".exe")
            build_tu(prefix + mp, mtu, has_init, has_counters)
            try:
                mrc, mout = compile_and_run(mtu, mexe, zig)
            except (ExtractError, subprocess.TimeoutExpired) as e:
                print("[self-test] FAIL mutation FlushStr ignores defer build/run: %s" % e)
                return 2
            mfails, _ = parse(mout)
            hit = "t22.tick_no_str_cm_ops" in mout and "CHECK FAIL" in mout
            print("[self-test] %-30s fails=%d expected_tag_hit=%s"
                  % ("FlushStr ignores defer", mfails, hit))
            if mfails == 0 or not hit:
                print("[self-test] FAIL mutation not detected: FlushStr ignores defer")
                return 2
            print("[self-test] OK FlushStr defer mutation is detected")
        else:
            print("[self-test] SKIP FlushStr defer mutation: anchor not found")

    if a.keep or a.workdir:
        print("[workdir] %s" % workdir)
    else:
        shutil.rmtree(workdir, ignore_errors=True)
    return verdict


if __name__ == "__main__":
    sys.exit(main())
