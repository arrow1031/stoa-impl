#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_bridge_semantics.py —— 双向桥语义收口的**静态判据**（零编译、零 VM，秒级）。

它守的是「一个事实只有一处判定」这几条不可回退的性质：

  ① 未实现的 FileInformationClass ⇒ 四个入口一律 StfsWinUnknownInfoClass()
     （改前三处三个码：INVALID_PARAMETER / INVALID_INFO_CLASS / NOT_IMPLEMENTED）
  ② 无缓冲 ⇒ 读/写 StfsWinNoBufferStatus()（三处查询面由 task-206/bridge-p0 收口，
     本脚本只登记它们的现状，不做二重改动）
  ③ 缓冲不足的两种 Information 口径只经 StfsWinOverflowInfo / StfsWinTooSmallInfo
     （唯一的例外是 SET_INFORMATION：请求方向没有输出缓冲语义，逐字保持）
  ④ MOUNTDEV「卷叫什么」只由 StfsWinProvNamePick 判定（三开关收敛成一格）
  ⑤ 对外报的文件大小只走 StfsWinFcbReportedSize（§4 第 9 条：三来源）
  ⑥ IRP 完成者：I/O handler 一律经 StfsWinComplete；水泥形态下它不完成（P2 判据）
  ⑦ paging 读：延后判定必须在任何库调用之前（P2 正判据的静态那一半）
  ⑧ 「仍为 0」的架构项必须仍为 0（Cc* / lazy-write / FsRtlNotify / verify-volume ...）；
     一旦不再是 0，说明架构变了 —— 必须先改 docs/BRIDGE-SEMANTICS-2026-12-16.md 的登记，
     否则这条会红（不许静默漂移）。

用法： python verify/check_bridge_semantics.py   （rc=0 全绿 / rc=1 有红）
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

REPO = Path(__file__).resolve().parent.parent
SRC = REPO / "windows-driver" / "stfs_win.c"
# 被测源文本（默认从 SRC 读；--self-test 会把它换成"故意改坏"的副本，prove 判据有牙）。
_TEXT: str = ""


def strip_comments(text: str) -> str:
    """去掉 /* */ 与 // 注释但**保留行号**（注释里的符号不算证据）。"""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join(ch if ch == "\n" else " " for ch in text[i:j]))
            i = j
        elif c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def line_of(text: str, idx: int) -> int:
    return text.count("\n", 0, idx) + 1


def func_body(code: str, name: str):
    """按 `name(` 后的花括号配平取出函数体；返回 (start_idx, end_idx, body) 或 None。"""
    m = re.search(r"\b" + re.escape(name) + r"\s*\(", code)
    if not m:
        return None
    b = code.find("{", m.end())
    if b < 0:
        return None
    depth = 0
    i = b
    while i < len(code):
        if code[i] == "{":
            depth += 1
        elif code[i] == "}":
            depth -= 1
            if depth == 0:
                return b, i + 1, code[b:i + 1]
        i += 1
    return None


def statements(code: str, needle: str):
    """把每个 needle 出现处扩展成一条语句：返回 (行号, 语句文本, 语句起点下标)。"""
    out = []
    for m in re.finditer(re.escape(needle), code):
        s = max(code.rfind(";", 0, m.start()), code.rfind("{", 0, m.start())) + 1
        e = code.find(";", m.end())
        e = len(code) if e < 0 else e + 1
        out.append((line_of(code, m.start()), code[s:e], m.start()))
    return out


def main(quiet: bool = False) -> int:
    raw = _TEXT
    if not raw:
        print(f"[bridge-sem-check] 硬红：产品源为空（{SRC}）")
        return 2
    code = strip_comments(raw)
    fails: list[str] = []
    notes: list[str] = []

    def bad(msg: str) -> None:
        fails.append(msg)

    # ---------------- ① 未知信息类：四个入口一个码 ----------------
    owners = ["StfsWinQueryInfoImpl", "StfsWinDirRowFill", "StfsWinSetInfo",
              "StfsWinQueryVolInfoImpl"]
    for fn in owners:
        fb = func_body(code, fn)
        if fb is None:
            bad(f"① 找不到函数 {fn}（改名了？判据必须跟着改）")
            continue
        body = fb[2]
        ln = line_of(code, fb[0])
        if "StfsWinUnknownInfoClass" not in body:
            bad(f"① {fn}（:{ln}）没有走 StfsWinUnknownInfoClass() ⇒ 未知类的码会再次分裂")
        for m in re.finditer(r"default\s*:", body):
            seg = body[m.end():m.end() + 400]
            if re.search(r"STATUS_INVALID_PARAMETER|STATUS_NOT_IMPLEMENTED", seg):
                bad(f"① {fn} 的 default: 仍直接回 INVALID_PARAMETER/NOT_IMPLEMENTED"
                    f"（约 :{line_of(code, fb[0] + m.start())}）")

    # ---------------- ② 无缓冲：读/写 ----------------
    for fn in ("StfsWinRead", "StfsWinWriteCore"):
        fb = func_body(code, fn)
        if fb is None:
            bad(f"② 找不到函数 {fn}")
            continue
        if "StfsWinNoBufferStatus" not in fb[2]:
            bad(f"② {fn}（:{line_of(code, fb[0])}）取不到缓冲时没走 StfsWinNoBufferStatus()")
        if "StfsWinBufFormStatus" not in fb[2]:
            bad(f"②/⑥ {fn}（:{line_of(code, fb[0])}）缓冲形态没有走 StfsWinBufFormStatus（三形态矩阵会重新散开）")
        if "StfsWinBufSpanCheck" not in fb[2]:
            bad(f"⑤ {fn}（:{line_of(code, fb[0])}）没有 MDL 跨度复检（StfsWinBufSpanCheck）")

    # 三处查询面：登记现状（P0 线收口；这里只要求「不是各写各的字面量」这类新债不再出现）
    for fn in ("StfsWinQueryInfoImpl", "StfsWinDirControl", "StfsWinQueryVolInfoImpl"):
        fb = func_body(code, fn)
        if fb and "StfsWinNoBufferStatus" not in fb[2]:
            notes.append(f"② {fn} 的无缓冲码仍由 task-206/bridge-p0 收口（本线不重复改）")

    # ---------------- ③ 两种 Information 口径 ----------------
    zero_ok = ("StfsWinProvComplete",)
    for line, stmt, at in statements(code, "STATUS_BUFFER_OVERFLOW"):
        if not re.search(r"StfsWinComplete\s*\(|StfsWinProvComplete\s*\(", stmt):
            continue   # 比较/返回码传递，不是输出完成点
        # provider 面是「先 IoStatus.Information = StfsWinOverflowInfo(..)，再 ProvComplete」两步
        # （ProvComplete 只写 Status）⇒ 判据必须连同紧邻上文一起看，否则正好漏掉那一半。
        ctx = code[max(0, at - 260):at + len(stmt)]
        if "StfsWinOverflowInfo" not in ctx:
            bad(f"③ :{line} BUFFER_OVERFLOW 完成点绕过 StfsWinOverflowInfo：{' '.join(stmt.split())[:90]}")
    bodies = {}
    for fn in ("StfsWinSetInfo", "StfsWinQueryInfoImpl", "StfsWinDirControl",
               "StfsWinQueryVolInfoImpl", "StfsWinRead", "StfsWinWriteCore",
               "StfsWinDirRowFill"):
        fb = func_body(code, fn)
        if fb:
            bodies[fn] = (fb[0], fb[1])
    for line, stmt, at in statements(code, "STATUS_BUFFER_TOO_SMALL"):
        if not re.search(r"StfsWinComplete\s*\(", stmt):
            continue
        if "StfsWinTooSmallInfo" in stmt:
            continue
        # 唯一登记例外：SET_INFORMATION 请求缓冲不足 —— 请求方向没有输出缓冲语义（逐字保持）
        host = None
        for fn, (b0, b1) in bodies.items():
            if b0 <= at < b1:
                host = fn
                break
        if host != "StfsWinSetInfo":
            bad(f"③ :{line} BUFFER_TOO_SMALL 完成点没有走 StfsWinTooSmallInfo"
                f"（宿主={host}）：{' '.join(stmt.split())[:90]}")

    # ---------------- ④ 卷名来源唯一 ----------------
    for pat, why in ((r"qdn\s*=\s*p->ArriveName", "到达名"),
                     (r"qdn\s*=\s*pv->volname", "卷名")):
        cnt = len(re.findall(pat, code))
        if cnt != 1:
            bad(f"④ {why}的赋值点应恰有 1 处（实得 {cnt}）⇒ 卷名判定又散开了")
    if len(re.findall(r"StfsWinProvNamePick\s*\(", code)) != 2:
        bad("④ StfsWinProvNamePick 应恰有 1 处定义 + 1 处调用（实得 "
            + str(len(re.findall(r"StfsWinProvNamePick\s*\(", code))) + "）")

    # ---------------- ⑤ 大小三来源 ----------------
    size_bodies = {}
    for fn in ("StfsWinFcbReportedSize", "StfsWinCleanupBody"):   # 后者 = CLEANUP 的落定闸门
        fb = func_body(code, fn)
        if fb:
            size_bodies[fn] = (fb[0], fb[1])
    for m in re.finditer(r"declared_size\s*>\s*f->size", code):
        host = next((fn for fn, (b0, b1) in size_bodies.items() if b0 <= m.start() < b1), None)
        if host is None:
            bad(f"⑤ :{line_of(code, m.start())} 「declared_size > f->size」出现在**报大小**之外的地方"
                "（只允许在 StfsWinFcbReportedSize 与 CLEANUP 的落定闸门 StfsWinCleanupBody 里）")
    # ★2026-12-30：对外报大小统一经 StfsWinEofFromAttr(d, f, at.size_bytes)（定义 + 三处
    #   QueryInfo 调用）或 StfsWinFcbReportedSize；EofFromAttr 至少 4 处、合计 >=5 处。
    n_sz = len(re.findall(r"StfsWinFcbReportedSize\s*\(", code)) + len(re.findall(r"StfsWinEofFromAttr\s*\(", code))
    if len(re.findall(r"StfsWinEofFromAttr\s*\(", code)) < 4 or n_sz < 5:
        bad("⑤ 对外报大小的消费者不足（需 EofFromAttr 定义+3 处调用，合计 >=5 处）⇒ 有人又自己算了一遍")

    # ---------------- ⑥ 完成者（普通 vs 水泥） ----------------
    fb = func_body(code, "StfsWinComplete")
    if fb is None:
        bad("⑥ 找不到 StfsWinComplete")
    else:
        body = fb[2]
        m = re.search(r"#ifdef\s+STFS_WIN_USE_CEMENT(.*?)#endif", body, re.S)
        if m is None:
            bad("⑥ StfsWinComplete 里的水泥分支没了（编译形态一变，完成者就又没人守着）")
        else:
            if "IoCompleteRequest" in m.group(1):
                bad("⑥ 水泥分支里出现 IoCompleteRequest ⇒ 同一条路径两个完成者")
            if "return st;" not in m.group(1):
                bad("⑥ 水泥分支没有「只写状态、返回给水泥统一完成」的出口")
    for fn in ("StfsWinRead", "StfsWinWriteCore", "StfsWinQueryInfoImpl", "StfsWinDirControl",
               "StfsWinSetInfo", "StfsWinQueryVolInfoImpl", "StfsWinFlush", "StfsWinCleanup"):
        fb = func_body(code, fn)
        if fb and "IoCompleteRequest" in fb[2]:
            bad(f"⑥ {fn} 直接 IoCompleteRequest ⇒ 绕过了 StfsWinComplete（完成者分裂）")

    # ---------------- ⑦ paging 读延后必须早于库调用 ----------------
    fb = func_body(code, "StfsWinRead")
    if fb:
        body = fb[2]
        d = body.find("STFS_WIN_MMAP_PAGING_DEFER")
        l = body.find("file_read")
        if d < 0:
            bad("⑦ StfsWinRead 里找不到 paging 延后判定")
        elif l >= 0 and d > l:
            bad("⑦ paging 延后判定排在库调用之后 ⇒ 非 PASSIVE 时会先撞 INVALID_DEVICE_STATE")
    if "IoMarkIrpPending" not in code:
        bad("⑦ IoMarkIrpPending 不见了（延后路径没有挂起语义）")

    # ---------------- ⑧ 「仍为 0」的架构项 ----------------
    # 2026-12-16（task-204 S2 Cc 只读缓存）：Cc 只读缓存**已按设计落地**（UseCc 默认 0）
    #   ⇒ CcPurgeCacheSection / AcquireForCcFlush 不再是 0 —— 登记已改（docs/BRIDGE-SEMANTICS-2026-12-16.md §6），
    #   这两个从「仍为 0」名单里移出；其余 Cc 符号（写缓存 CcCopyWrite / CcMdlRead / CcPrepareMdlWrite）仍为 0。
    zero_symbols = ["CcCopyWrite",
                    "CcMdlRead", "CcPrepareMdlWrite",
                    "AcquireForLazyWrite", "AcquireForModWrite",
                    "ReadFilePaging", "PrepareMdlWrite", "FsRtlNotify",
                    "IoReportTargetDeviceChange", "IoVerifyVolume", "IoSetDeviceToVerify",
                    "IoSetHardErrorOrVerifyDevice", "IoSetCancelRoutine"]
    for sym in zero_symbols:
        hits = [m.start() for m in re.finditer(r"\b" + sym, code)]
        if hits:
            bad(f"⑧ {sym} 不再是 0（{len(hits)} 处，首见 :{line_of(code, hits[0])}）"
                "⇒ 架构变了：先改 docs/BRIDGE-SEMANTICS-2026-12-16.md 的登记再改这里")

    # ---------------- 报告 ----------------
    if not quiet:
        for n in notes:
            print(f"  [登记] {n}")
        for f in fails:
            print(f"  [红] {f}")
        print(f"[bridge-sem-check] 红={len(fails)} 登记项={len(notes)} 源={SRC.name}")
        print("[bridge-sem-check] VERDICT=" + ("PASS" if not fails else "FAIL"))
    return 0 if not fails else 1


MUTATIONS = [
    ("未知类回退成 INVALID_PARAMETER",
     "return StfsWinUnknownInfoClass();",
     "return STATUS_INVALID_PARAMETER;"),
    ("查询的 TOO_SMALL 绕过封装",
     "STATUS_BUFFER_TOO_SMALL, StfsWinTooSmallInfo(need));",
     "STATUS_BUFFER_TOO_SMALL, need);"),
    ("provider 溢出回填丢了封装",
     "Irp->IoStatus.Information = StfsWinOverflowInfo(sizeof(USHORT));\n            return StfsWinProvComplete(Irp, STATUS_BUFFER_OVERFLOW);",
     "Irp->IoStatus.Information = sizeof(USHORT);\n            return StfsWinProvComplete(Irp, STATUS_BUFFER_OVERFLOW);"),
    ("卷名赋值多出一处（判定散开）",
     "qdn = pv->volname;",
     "qdn = pv->volname; qdn = pv->volname;"),
    ("报大小又自己算一遍",
     "o->StandardInformation.EndOfFile.QuadPart      = StfsWinEofFromAttr(d, f, at.size_bytes);",
     "o->StandardInformation.EndOfFile.QuadPart      = (f != NULL && f->declared_size > f->size) ? f->declared_size : at.size_bytes;"),
    ("水泥分支里出现第二个完成者",
     "        StfsWinUmDone(Irp, st);\n        Irp->IoStatus.Status = st;",
     "        IoCompleteRequest(Irp, IO_NO_INCREMENT);\n        Irp->IoStatus.Status = st;"),
]


def self_test() -> int:
    """变异自证：把源故意改坏，每条都必须让判据变红；再加一条正对照必须绿。"""
    global _TEXT
    _TEXT = SRC.read_text(encoding="utf-8", errors="replace")
    base = main(quiet=True)
    print(f"  [{'绿' if base == 0 else '红'}] 正对照（未变异） ⇒ 期望绿={True} 实得绿={base == 0}")
    bad = 0 if base == 0 else 1
    for name, old, new in MUTATIONS:
        if old not in _TEXT:
            print(f"  [红] 变异点不在源里（产品又重构了？）：{name}")
            bad += 1
            continue
        _TEXT = SRC.read_text(encoding="utf-8", errors="replace").replace(old, new, 1)
        rc = main(quiet=True)
        red = (rc != 0)
        print(f"  [{'绿' if red else '红'}] {name} ⇒ 期望红={True} 实得红={red}")
        if not red:
            bad += 1
    _TEXT = SRC.read_text(encoding="utf-8", errors="replace")
    print(f"=== check_bridge_semantics --self-test：{len(MUTATIONS) + 1 - bad}/{len(MUTATIONS) + 1} 符合期望 ===")
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    if "--self-test" in sys.argv:
        sys.exit(self_test())
    if not SRC.exists():
        print(f"[bridge-sem-check] 硬红：缺产品源 {SRC}")
        sys.exit(2)
    _TEXT = SRC.read_text(encoding="utf-8", errors="replace")
    sys.exit(main())
