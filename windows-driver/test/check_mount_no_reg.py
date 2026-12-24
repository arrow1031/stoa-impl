#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""静态闸门：**热路径零注册表直读**（task-192；task-191 的挂载期判据在此升级）。

为什么升级（两条，都是实测坐实的）：
  ① 驱动读 Parameters → WdFilter 的注册表回调 → 扩栈 double fault(0x7F/8)（2026-12-15 坐实）；
  ② task-191 的闸门只查「直读的参数名是否属于运行期白名单」。于是 14 个运行期开关**名字全合法**，
     却可以各自躺在一个私有小函数里被 read / write / CREATE 热路径调用 —— 名字对、路径错，闸门是绿的。
     本闸门改成判「**读点所在函数的路径等级**」，名字白名单退化为二级约束。

判据（全部可静态判定；每条都能被一次改坏动作打红，见 --selftest）：
  R1 分级完整：每个含注册表读点 / 缓存填点的函数都必须在 GRADE 里标出路径等级
     （io 每次读写 / create 每次打开 / mount 挂载一次 / load 装载一次 / diag 诊断面 /
       worker 后台泵 / control 控制面）。出现未分级函数 ⇒ FAIL（强制先回答「它在哪条路径上」）。
  R2 热路径零直读：io / create 级函数里，**注册表读点 = 0**（R2a），**缓存填点 = 0**（R2b）。
     热路径只许 StfsWinCfgDword（纯内存查表）。
  R3 具名覆盖：StfsWinCfgDword / StfsWinMountCfgDword 用到的开关名必须在
     StfsWinMountCfgPrewarm 的预热表里；例外 DIAG_ONLY（只在诊断总闸开时才读）。
  R4 上限棘轮：冷路径函数里的读点数不得超过 BASELINE（想新增读点必须在同一改动里报账）。
  R5 生效时机表：SWITCHES 里每个开关都要有「生效时机 + 诊断键 + 消费者」，
     并且 docs/SWITCH-TIMING-2026-12-16.md 的表里必须有同名行（防文档漂移）。
  R6 热开关解出处：DeferEof / UseSection / DrvFileLog 必须在 StfsWinMountCfgResolve 里被解出。

用法：
  python check_mount_no_reg.py                  # 用默认可执行文件与文档路径
  python check_mount_no_reg.py --selftest       # 变异自证：把缓存读改回直读 ⇒ 必须红
"""
import pathlib as _pl
import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "verify"))
import _tmpdir  # noqa: E402 临时目录唯一实现

HERE = Path(__file__).resolve()
DRIVER = HERE.parents[1] / "stfs_win.c"
DOC = HERE.parents[2] / "docs" / "SWITCH-TIMING-2026-12-16.md"

# ---------------------------------------------------------------- 分级表
# io     = 每个 IRP_MJ_READ 都过；create = 每个 IRP_MJ_CREATE/打开都过
# mount  = 每个 MOUNT_VOLUME 过一次（挂载可反复发生：现场见过一轮 286 次尝试）
# load   = DriverEntry 一次；diag = 诊断面（受 g_diag_reg_on 门）；worker = 后台泵；control = 控制面 FSCTL
GRADE = {
    # —— 热路径（这些行里读注册表就是事故）——
    "StfsWinDeferEofOn": "io",          # 每次写判 defer
    "StfsWinUseSectionOn": "create",    # 每次打开判 S1
    "StfsWinFileLog": "io",             # 每条文件日志
    "StfsWinRead": "io",
    "StfsWinWrite": "io",
    "StfsWinWriteCore": "io",
    "StfsWinPagingDefer": "io",
    "StfsWinPagingWorker": "io",
    "StfsWinCreate": "create",
    "StfsWinCreateBody": "create",
    "StfsWinCreateLeaf": "create",
    "StfsWinCleanup": "create",
    "StfsWinClose": "create",
    "StfsWinFlush": "io",
    "StfsWinSetInfo": "io",
    "StfsWinQueryInfo": "io",
    "StfsWinQueryInfoImpl": "io",
    "StfsWinQueryVolInfo": "io",
    "StfsWinQueryVolInfoImpl": "io",
    "StfsWinDirControl": "io",
    "StfsWinLockControl": "io",
    "StfsWinDispatch": "io",
    "StfsWinDispatchImpl": "io",
    # —— 冷路径：允许读，但每一个都要在 R4 里报账 ——
    "StfsWinMountCfgDword": "mount",    # 唯一的填缓存入口（查不到才读）
    "StfsWinReadParamDword": "mount",   # Parameters\<name> 读实现
    "StfsWinReadValueAtKey": "mount",   # 任意键读实现
    "StfsWinReadRootSelfReportValue": "load",
    "StfsWinReadRwOptin": "mount",      # 只读挂载 opt-in（装载时读一次）
    "StfsWinReportedVolInitIfNeeded": "mount",
    "StfsWinWorkerReleaseCheck": "worker",
    # 2026-12-16: 写合并初始化（WrCoalesce/Ms/Win 三个开关）—— 装载/挂载期读一次，属 mount 级
    "StfsWinWcoalInit": "mount",
    "StfsWinDiagReadDword": "diag",
    "StfsWinDiagDrainOnce": "diag",
    "StfsWinDiagMirror": "diag",
    "StfsWinDiagKeyOpenOnce": "diag",
    "StfsWinDiagFlushStr": "diag",
    "StfsWinDiagFlushStrTry": "diag",  # 2026-12-21 基线补账：字符串诊断落盘（仅 worker 调用，1 处 ZwCreateKey）
    "StfsWinDiagPreset": "diag",
    "StfsWinTraceWriteSnapTo": "diag",
    "StfsWinProvMark": "diag",
    "StfsWinTrcFlushAll2": "diag",
    "StfsWinAllocRebuild": "mount",     # OpenVolume 里重建分配表（AllocWalkMaxEntries）
    "StfsWinCapProbe": "mount",         # 容量探针（CapProbe*）
    "StfsWinOpenVolumeBody": "mount",   # 打开卷（读写深度 / 批次 / 日志重建）
    "StfsWinMountCfgResolve": "mount",  # 挂载期解出三个热开关
    "StfsWinMountMgrCreatePoint": "mount",
    "StfsWinMountPtPublish": "mount",
    "StfsWinMountPtQueue": "mount",
    "StfsWinFsControl": "control",      # 挂载 + FSCTL 派发（内部分支见注释）
    "StfsWinFormatVolIoctl": "control",
    "StfsWinFormatByPathIoctl": "control",
    "DriverEntry": "load",
}
HOT = {"io", "create"}

# 冷路径读点上限（改小可以随时改，改大必须报账）。
BASELINE = {
    "StfsWinMountCfgDword": 1,
    "StfsWinReadParamDword": 1,
    "StfsWinReadValueAtKey": 2,
    "StfsWinReadRootSelfReportValue": 2,
    # 2026-12-20（task-251 报账）：17→19 —— task-227 CompressJob 与 task-232/239 UsedBitmapSnap 在
    # StfsWinReadRwOptin 同一挂载期 Parameters 段各 +1 次注册表读值（只读开关；BYPASS-LEDGER
    # 2026-12-20 复核已同步记 56→58）。两键默认 0 = 关、关时零行为。
    "StfsWinReadRwOptin": 19,
    "StfsWinReportedVolInitIfNeeded": 1,
    "StfsWinWorkerReleaseCheck": 3,
    "StfsWinDiagReadDword": 2,
    "StfsWinDiagDrainOnce": 2,
    "StfsWinDiagMirror": 1,
    "StfsWinDiagKeyOpenOnce": 1,
    "StfsWinDiagFlushStr": 1,
    "StfsWinDiagFlushStrTry": 1,
    "StfsWinTraceWriteSnapTo": 1,
    "StfsWinProvMark": 1,
    "StfsWinTrcFlushAll2": 2,
}

# 诊断面专用开关：默认**零读**（总闸 g_diag_reg_on=0 时连注册表都不碰）。
DIAG_ONLY = {"DiagBatch", "DiagStrDefer"}

# 生效时机表（R5）：name -> (生效时机, 诊断键, 消费者)
SWITCHES = {
    "DeferEof": ("装载/挂载期一次（StfsWinMountCfgResolve）", "CfgEffectiveAt", "StfsWinDeferEofOn"),
    "UseSection": ("装载/挂载期一次（StfsWinMountCfgResolve）", "CfgEffectiveAt", "StfsWinUseSectionOn"),
    "DrvFileLog": ("装载/挂载期一次（StfsWinMountCfgResolve）", "CfgEffectiveAt", "StfsWinFileLog"),
    "DriverFormat": ("装载期一次（预热）；改值需重载驱动", "CfgEffectiveAt", "StfsWinFormatVolIoctl"),
    "ReadTmoNoRetry": ("装载期一次（预热）；改值需重载驱动", "CfgEffectiveAt", "StfsWinFsControl"),
    "WireAtPublish": ("装载期一次（预热）；改值需重载驱动", "CfgEffectiveAt", "StfsWinFsControl"),
    "NoFwd": ("装载期一次（预热）；改值需重载驱动", "CfgEffectiveAt", "StfsWinFsControl"),
    "FwdTypeGate": ("装载期一次（预热）；改值需重载驱动", "CfgEffectiveAt", "StfsWinFsControl"),
    "FsdoAttach": ("装载期一次（预热）；改值需重载驱动", "CfgEffectiveAt", "StfsWinFsControl"),
    "AttachPhase": ("装载期一次（预热）；改值需重载驱动", "CfgEffectiveAt", "StfsWinFsControl"),
    "RawOobSelfTest": ("装载期一次（预热）；改值需重载驱动", "CfgEffectiveAt", "StfsWinFsControl"),
    "RootReportEarly": ("装载期一次（预热）", "CfgEffectiveAt", "DriverEntry"),
    "DiagBatch": ("装载期一次，且仅当诊断总闸开（默认关=零读）", "CfgEffectiveAt", "DriverEntry"),
    "DiagStrDefer": ("装载期一次，且仅当诊断总闸开（默认关=零读）", "CfgEffectiveAt", "DriverEntry"),
}

# 读点形态：这些是「真的碰注册表」的调用。
REG_READ = [
    ("StfsWinReadParamDword", re.compile(r"StfsWinReadParamDword\(")),
    ("StfsWinReadValueAtKey", re.compile(r"StfsWinReadValueAtKey\(")),
    ("ZwOpenKey", re.compile(r"\bZwOpenKey\(")),
    ("ZwCreateKey", re.compile(r"\bZwCreateKey\(")),
    ("ZwQueryValueKey", re.compile(r"\bZwQueryValueKey\(")),
]
FILL = re.compile(r"StfsWinMountCfgDword\(\s*L\"([A-Za-z0-9_]+)\"")
LOOKUP = re.compile(r"StfsWinCfgDword\(\s*L\"([A-Za-z0-9_]+)\"")
HEADER = re.compile(r"^([A-Za-z_][A-Za-z0-9_ \t\*]*?)\b([A-Za-z_][A-Za-z0-9_]*)[ \t]*\(")


def strip_code(text: str) -> str:
    """去注释与字符串字面量（保留换行，行号不变）。"""
    out, i, n = list(text), 0, len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out[i:j] = [x if x == "\n" else " " for x in out[i:j]]
            i = j
        elif c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            j = n if j < 0 else j
            out[i:j] = [" "] * (j - i)
            i = j
        elif c in "\"'":
            q, j = c, i + 1
            while j < n:
                if text[j] == "\\":
                    j += 2
                    continue
                if text[j] == q:
                    j += 1
                    break
                j += 1
            out[i:j] = [x if x == "\n" else " " for x in out[i:j]]
            i = j
        else:
            i += 1
    return "".join(out)


def strip_comments_only(text: str) -> str:
    """只去注释、**保留字符串字面量**（开关名是 L"X"，去掉字符串就什么都匹配不到）。"""
    out, i, n = list(text), 0, len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out[i:j] = [x if x == "\n" else " " for x in out[i:j]]
            i = j
        elif c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            j = n if j < 0 else j
            out[i:j] = [" "] * (j - i)
            i = j
        else:
            i += 1
    return "".join(out)


def enclosing(lines, idx):
    """读点所在函数：向上找最近一个顶格、含括号、不以分号结尾的声明行。"""
    for j in range(idx - 1, 0, -1):
        line = lines[j]
        if not line or line[0] in " \t#{}/*":
            continue
        if "(" not in line or line.rstrip().endswith(";"):
            continue
        m = HEADER.match(line)
        if m:
            return m.group(2)
    return "?"


def DEFHDR(token: str):
    """定义头（不是调用）：类型词 + 函数名 + 左括号，且不在 ';' 结尾的语句里。"""
    return re.compile(r"^(static\s+|extern\s+|inline\s+)?[A-Za-z_][A-Za-z0-9_ \t\*]*\b"
                      + re.escape(token) + r"\s*\(")


DECL = re.compile(r"^(static\s+|extern\s+)?(NTSTATUS|ULONG|ULONG64|VOID|BOOLEAN|LONG|"
                  r"uint32_t|uint64_t|stfs_status_t|HANDLE|PVOID|PUNICODE_STRING)\b")


def is_declaration(line: str) -> bool:
    """原型声明（不是调用）：以类型词开头、以分号收尾。"""
    s = line.strip()
    return s.endswith(";") and bool(DECL.match(s))


def analyse(path: Path):
    text = path.read_text(encoding="utf-8", errors="replace")
    clean = strip_code(text)
    nocomment = strip_comments_only(text)
    lines = [""] + clean.split("\n")
    nlines = [""] + nocomment.split("\n")
    reads, fills, lookups = [], [], []
    for k in range(1, len(lines)):
        line = lines[k]
        for token, pat in REG_READ:
            if not pat.search(line):
                continue
            if is_declaration(line):
                continue
            if DEFHDR(token).match(line):
                continue          # 函数定义头本身（不是调用）
            reads.append((k, enclosing(lines, k), token))
        for m in FILL.finditer(nlines[k]):
            fills.append((k, enclosing(nlines, k), m.group(1)))
        for m in LOOKUP.finditer(nlines[k]):
            lookups.append((k, enclosing(nlines, k), m.group(1)))
    return clean, nocomment, reads, fills, lookups


def prewarm_names(clean: str):
    m = re.search(r"static void StfsWinMountCfgPrewarm\(void\)\s*\{(.*?)\n\}", clean, re.S)
    if not m:
        return set()
    return set(re.findall(r"\{\s*L\"([A-Za-z0-9_]+)\"\s*,", m.group(1)))


def check(path: Path, doc: Path):
    failures = []
    clean, nocomment, reads, fills, lookups = analyse(path)

    # R1 / R2a：读点的分级与热路径零直读
    hot_reads = {}
    for line, fn, token in reads:
        grade = GRADE.get(fn)
        if grade is None:
            failures.append("R1 未分级函数里的注册表读点：%s（stfs_win.c:%d, %s）—— 先回答它在哪条路径上"
                            % (fn, line, token))
        elif grade in HOT:
            hot_reads.setdefault(fn, []).append("%s@%d" % (token, line))
    for fn, sites in hot_reads.items():
        failures.append("R2a 热路径直读注册表：%s（%s）%d 处 %s —— 只能读缓存（StfsWinCfgDword）"
                        % (fn, GRADE[fn], len(sites), sites[:4]))

    # R2b：热路径不得填缓存（填缓存会读注册表）
    for line, fn, name in fills:
        grade = GRADE.get(fn)
        if grade is None:
            failures.append("R1 未分级函数里的缓存填点：%s（stfs_win.c:%d, %s）" % (fn, line, name))
        elif grade in HOT:
            failures.append("R2b 热路径填缓存：%s（%s）%s@%d —— 热路径只能查缓存" % (fn, GRADE[fn], name, line))

    # R3：具名覆盖（每个用到的名字都要被预热；诊断面两个例外）
    pre = prewarm_names(nocomment)
    used = {n for _, _, n in fills} | {n for _, _, n in lookups}
    for n in sorted(n for n in used if n not in pre and n not in DIAG_ONLY):
        failures.append("R3 开关 %s 没进 StfsWinMountCfgPrewarm 预热表 —— 运行期查不到会退回编译默认值" % n)
    if not pre:
        failures.append("R3 找不到 StfsWinMountCfgPrewarm 的预热表（解析失败或被删）")

    # R4：冷路径读点上限棘轮
    counts = {}
    for _, fn, _ in reads:
        counts[fn] = counts.get(fn, 0) + 1
    for fn, cnt in sorted(counts.items()):
        base = BASELINE.get(fn)
        if base is None:
            failures.append("R4 %s 是冷路径读点函数但不在 BASELINE 里（实际 %d 处）—— 新增读点必须在同一改动里报账"
                            % (fn, cnt))
        elif cnt > base:
            failures.append("R4 %s 读点从基线 %d 涨到 %d —— 挂载/装载路径新增注册表读必须先报账" % (fn, base, cnt))

    # R5：生效时机表 + 文档行
    doc_text = doc.read_text(encoding="utf-8", errors="replace") if doc.exists() else ""
    if not doc_text:
        failures.append("R5 文档缺失：%s —— 生效时机表必须有可读的落点" % doc)
    for name, (when, key, consumer) in sorted(SWITCHES.items()):
        if name not in pre and name not in DIAG_ONLY:
            failures.append("R5 生效时机表里的开关 %s 不在预热表里（表与代码不符）" % name)
        if consumer not in clean:
            failures.append("R5 %s 声明的消费者 %s 在 stfs_win.c 里不存在" % (name, consumer))
        if doc_text and not re.search(r"\|\s*%s\s*\|" % re.escape(name), doc_text):
            failures.append("R5 文档 %s 缺 %s 那一行（防文档漂移）" % (doc.name, name))

    # R6：三个热开关必须在挂载期解出
    m = re.search(r"static void StfsWinMountCfgResolve\(void\)\s*\{(.*?)\n\}", nocomment, re.S)
    if not m:
        failures.append("R6 找不到 StfsWinMountCfgResolve（热开关解出点）")
    else:
        body = m.group(1)
        for name, glob in (("DeferEof", "g_defer_eof"), ("UseSection", "g_use_section"), ("DrvFileLog", "g_drvfl")):
            if not re.search(r"%s\s*,\s*\(LONG\)StfsWinMountCfgDword\(L\"%s\"" % (glob, name), body):
                failures.append("R6 %s 没在 StfsWinMountCfgResolve 里解出（%s）" % (name, glob))
    return failures, reads, fills, lookups, counts


def summarise(reads, fills, lookups, counts):
    print("读点 %d 处 / 缓存填点 %d 处 / 缓存查表 %d 处" % (len(reads), len(fills), len(lookups)))
    by_grade = {}
    for _, fn, _ in reads:
        by_grade.setdefault(GRADE.get(fn, "?"), []).append(fn)
    for g in ("io", "create", "mount", "load", "diag", "worker", "control"):
        fns = sorted(set(by_grade.get(g, [])))
        if fns:
            print("  %-8s 级读点函数：%s" % (g, ", ".join("%s×%d" % (f, counts[f]) for f in fns)))
    if by_grade.get("?"):
        print("  未分级：%s" % sorted(set(by_grade["?"])))


def selftest(path: Path):
    """变异自证：两条必红。"""
    text = path.read_text(encoding="utf-8", errors="replace")
    cases = [
        ("变异①：把 DeferEof 的缓存读改回热路径直读",
         "    /* -1（未解出；正常不会出现 —— 挂载一定先于写）= 关，与默认值同义。 */\n"
         "    return (InterlockedCompareExchange(&g_defer_eof, 0, 0) > 0) ? 1 : 0;",
         "    if (InterlockedCompareExchange(&g_defer_eof, 0, 0) < 0) {\n"
         "        (VOID)InterlockedExchange(&g_defer_eof,\n"
         "            (LONG)StfsWinReadParamDword(&g_stfs_reg_path, L\"DeferEof\", 0u));\n"
         "    }\n"
         "    return (InterlockedCompareExchange(&g_defer_eof, 0, 0) > 0) ? 1 : 0;"),
        ("变异②：把 DrvFileLog 的查缓存改成热路径填缓存",
         'StfsWinCfgDword(L"DrvFileLog", 0u)',
         'StfsWinMountCfgDword(L"DrvFileLog", 0u)'),
    ]
    ok = True
    for title, old, new in cases:
        if old not in text:
            print("[selftest] 无法注入：%s（锚点没找到）" % title)
            ok = False
            continue
        with _tmpdir.tmpdir("stfs-drvchk-") as td:
            mutated = Path(td) / "stfs_win.c"
            if title.startswith("变异②"):
                # 只改**最后一个**出现点（StfsWinFileLog 里的那处），第一个在挂载分支（control 级，允许）
                at = text.rfind(old)
                mutated_text = text[:at] + new + text[at + len(old):] if at >= 0 else text
            else:
                mutated_text = text.replace(old, new, 1)
            mutated.write_text(mutated_text, encoding="utf-8")
            failures, *_ = check(mutated, DOC)
            red = bool(failures)
            print("[selftest] %s ⇒ %s" % (title, "红（符合预期）" if red else "绿（闸门失效！）"))
            if red:
                for f in failures[:2]:
                    print("           " + f)
            ok = ok and red
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("source", nargs="?", default=str(DRIVER))
    ap.add_argument("--doc", default=str(DOC))
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    path = Path(args.source)
    if args.selftest:
        return selftest(path)

    failures, reads, fills, lookups, counts = check(path, Path(args.doc))
    summarise(reads, fills, lookups, counts)
    if failures:
        for f in failures:
            print("FAIL " + f)
        return 1
    print("OK 热路径（io/create）注册表直读 = 0；缓存填点只在冷路径；%d 个开关的生效时机与文档一致"
          % len(SWITCHES))
    return 0


if __name__ == "__main__":
    sys.exit(main())
