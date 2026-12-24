#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""run_errcode_test.py —— #14 错误码映射的判据（跑生产原文 + 判定表 + 事件日志还原）。

判据来源：stfs_win.c 里 `@slice:begin errcode` … `@slice:end errcode` 之间的**生产代码原文**
（gen_slice.py errcode 机械抽取），以及 docs/ERRCODE-MAP-2026-12-09.md 的 52 行判定表。

接口约定（供闸门接入）:
  exit code : 0 = PASS ｜ 1 = FAIL（含缺工具链 / 编译失败 / 变异未被抓住）｜ 2 = 用法错误
  stdout    : 每条判据一行 `  [OK] ...` / `  [FAIL] ...`；**最后一行**固定
              `SUMMARY slice_errcode verdict=PASS|FAIL checks=<n> failed=<m> selftest=<p>/<t> '
              ` default_before=<b> default_after=<a> rows=<r> specific=<s> keep=<k> unknown_seen=<u>`
              （unknown_seen **不判 0**：未知码是永久报警器，只要求「看得见」；见判定表 §5）
  --json-out: 写 {"suite":"slice_errcode", ...} 供闸门直接读

用法：
  python windows-driver/test/run_errcode_test.py              # 普通回归 + 变异自证
  python windows-driver/test/run_errcode_test.py --no-self-test
  python windows-driver/test/run_errcode_test.py --keep        # 保留临时产物
"""
import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys

# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见该文件头）
_root = pathlib.Path(__file__).resolve()
while not (_root / "verify" / "_tmpdir.py").exists() and _root.parent != _root:
    _root = _root.parent
sys.path.insert(0, str(_root / "verify"))
import _tmpdir  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
DRV = HERE.parent / "stfs_win.c"
API = HERE.parent.parent / "fs-api-design" / "stfs.h"
DOC = HERE.parent.parent / "docs" / "ERRCODE-MAP-2026-12-09.md"
#: task-198（2026-12-16）：三列表（库码 / NTSTATUS / 区分键）+ 归族族表 + 原码通道。
#: 本文与生产映射**双向核对**：改一处不改另一处 ⇒ 红（文档漂移是本仓最常见的假绿来源）。
STATUS_DOC = HERE.parent.parent / "docs" / "STATUS-MAP-2026-12-16.md"
REPO = HERE.parent.parent
VERIFY = REPO / "verify"

#: 改前走 default 的码数（2026-12-09 实测：52 个错误码里只有 24 个有显式 case）。
#: 这个数字**冻结在这里**：它是本票的起点证据（see docs/ERRCODE-MAP-2026-12-09.md §0）。
DEFAULT_BEFORE = 28
ROWS_EXPECT = 55   # v1.31.1（任务 158）：+NOT_LOCKED(-48) / LOCK_WOULD_BLOCK(-83) / LOCK_CONFLICT(-84)

#: 变异自证：(名字, 期望被抓的判据子串, (生产原文片段, 变异后片段))
MUTANTS = [
    # 2026-12-09：锚点随本票改判同步（-135 现在回 SHARING_VIOLATION；-90 回 LOG_FILE_FULL）。
    ("m1_drop_case", "55 个码都不走 default",
     ("    case STFS_ERR_VOLUME_LEASED:            return STATUS_SHARING_VIOLATION;\n", "")),
    ("m2_change_preexisting", "改前已映射的 24 个：除本票改判的 2 个外逐字不变",
     ("    case STFS_ERR_RECOVERY_REQUIRED: return STATUS_VOLUME_DIRTY;",
      "    case STFS_ERR_RECOVERY_REQUIRED: return STATUS_SUCCESS;")),
    ("m3_drop_dump_rc", "事件日志能读回原始库码",
     ("    pkt->DumpData[2] = (ULONG)(uint32_t)lib_rc;", "    pkt->DumpData[2] = 0u;")),
    ("m4_keep_flag", "keep 与对外码共用一致",
     ("{ STFS_ERR_DEVICE_WRITE_PROTECTED,     STFS_WIN_SGRP_RO,       1u }",
      "{ STFS_ERR_DEVICE_WRITE_PROTECTED,     STFS_WIN_SGRP_RO,       0u }")),
    ("m5_retry_done_as_error", "-130（写已成功）按成功回",
     ("    case STFS_ERR_SAFEPATH_QUICK_RETRY_DONE: return STATUS_SUCCESS;",
      "    case STFS_ERR_SAFEPATH_QUICK_RETRY_DONE: return STATUS_INTERNAL_ERROR;")),
    ("m6_no_unknown_count", "域外码仍回 UNSUCCESSFUL",
     ("    (VOID)InterlockedIncrement(&g_errb_unk_pend);", "    (VOID)0;  /* 变异：不计数 */")),
    # m7 改判后方向反过来：把 -90 又塞回零线索码 ⇒ 零线索码禁令必须红。
    ("m7_journal_full_zero_clue", "已知码零线索码行数 = 0",
     ("    case STFS_ERR_JOURNAL_FULL:             return STATUS_LOG_FILE_FULL;",
      "    case STFS_ERR_JOURNAL_FULL:             return STATUS_UNSUCCESSFUL;")),
    ("m8_new_case_wrong", "本票新增 31 个码的对外码与判定表一致",
     ("    case STFS_ERR_IS_CONTAINED:             return STATUS_ACCESS_DENIED;",
      "    case STFS_ERR_IS_CONTAINED:             return STATUS_INVALID_PARAMETER;")),
    ("m9_no_irql_guard", "IRQL 护栏：非 PASSIVE 不写日志",
     ("    if (KeGetCurrentIrql() != PASSIVE_LEVEL) { return; }",
      "    if (0) { return; }   /* 变异：去掉 IRQL 护栏 */")),
    # 本票新增 4 条：具体码退回共用 / 具体码退回 0xC0000001 / UNMAPPED 位丢 / 来源指纹丢。
    ("m10_specific_to_merged", "本票新增 31 个码的对外码与判定表一致",
     ("    case STFS_ERR_NOT_MOUNTED:              return STATUS_VOLUME_DISMOUNTED;",
      "    case STFS_ERR_NOT_MOUNTED:              return STATUS_VOLUME_DIRTY;")),
    ("m11_specific_to_zero_clue", "已知码零线索码行数 = 0",
     ("    case STFS_ERR_NAME_INVALID:    return STATUS_OBJECT_NAME_INVALID;",
      "    case STFS_ERR_NAME_INVALID:    return STATUS_UNSUCCESSFUL;")),
    ("m12_no_unmapped_bit", "表外码的事件日志带 UNMAPPED 标记位（DumpData[1] bit7）",
     ("                       ((unmapped != 0u) ? STFS_WIN_ERRB_UNMAPPED : 0u) | (grp & 0xFFu);",
      "                       ((unmapped & 0u) ? STFS_WIN_ERRB_UNMAPPED : 0u) | (grp & 0xFFu);")),
    ("m13_no_fingerprint", "来源指纹：事件日志带入口(WRITE=4) + 函数(Write=8)",
     ("    pkt->DumpData[5] = (ULONG)InterlockedCompareExchange(&g_errb_unk_entry, 0, 0);",
      "    pkt->DumpData[5] = 0u;   /* 变异：丢掉入口指纹 */")),
    # ── task-198（2026-12-16）：状态语义 + 原码通道 ────────────────────────────
    # 卡面四条变异：删一条专属映射 / 加一个 default 兜底 / 删一条环记录点 / 开关默认打开。
    ("m14_drop_specific_case", "55 个码都不走 default",
     ("    case STFS_ERR_NOT_LOCKED:                return STATUS_NOT_LOCKED;\n", "")),
    ("m15_default_swallow", "已知码零线索码行数 = 0",
     ("    case STFS_ERR_LOCK_WOULD_BLOCK:          return STATUS_RETRY;",
      "    case STFS_ERR_LOCK_WOULD_BLOCK:          return STATUS_UNSUCCESSFUL;")),
    ("m16_drop_record_point", "表外码也进环（记录点②）",
     ("    StfsWinFailRingRecord(rc, STFS_WIN_SGRP_UNKNOWN, STFS_WIN_FRING_KIND_UNMAPPED, st);\n", "")),
    ("m17_ring_default_on", "开关初始值是 0（默认关）",
     ("static volatile LONG g_fring_on = 0;", "static volatile LONG g_fring_on = 1;")),
]

#: 消费者判据变异（不编译，直接改 stfs_win.c 的文本后跑 check_consumers）：
#: 目的：证明「映射改了、判据没跟着改」会红（本轮最容易静默弄坏自己的一处）。
CONSUMER_MUTANTS = [
    ("c1_consumer_stale", "消费者判据认 STATUS_UNSUCCESSFUL",
     ("c.Status == STATUS_LOG_FILE_FULL &&\n        g_status_map_last_rc == "
      "(LONG)(int32_t)STFS_ERR_JOURNAL_FULL",
      "c.Status == STATUS_UNSUCCESSFUL &&\n        g_status_map_last_rc == "
      "(LONG)(int32_t)STFS_ERR_JOURNAL_FULL")),
]


def find_zig(explicit):
    for c in [explicit, os.environ.get("STFS_ZIG"), os.environ.get("ZIG")]:
        if c and pathlib.Path(c).is_file():
            return c
    try:
        sys.path.insert(0, str(VERIFY))
        import stfs_pkg  # type: ignore

        z = stfs_pkg.find_zig(REPO)
        if z:
            return z
    except Exception:  # noqa: BLE001
        pass
    return shutil.which("zig")


def gen_codes(api_path, out_path):
    """从 fs-api-design/stfs.h **机械生成**码值定义（不手抄 ⇒ 不会漂）。"""
    text = api_path.read_text(encoding="utf-8")
    pairs = re.findall(r"^#define\s+(STFS_OK|STFS_ERR_\w+)\s+\(?(-?\d+)\)?", text, re.M)
    if not pairs:
        raise SystemExit("[FAIL] stfs.h 里找不到任何 STFS_ERR_* 定义")
    seen = []
    lines = ["/* 由 run_errcode_test.py 机械生成（勿手改）：码值来自 fs-api-design/stfs.h */"]
    for name, val in pairs:
        if name in [s[0] for s in seen]:
            continue
        seen.append((name, int(val)))
        lines.append("#define %s (%s)" % (name, val))
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return dict(seen)


def check_doc(text, codes):
    """判定表必须**一行一码**且覆盖 52 个码；不许留「未定」。"""
    problems = []
    rows = [ln for ln in text.splitlines() if ln.strip().startswith("| `STFS_ERR_")]
    names = []
    for ln in rows:
        m = re.match(r"\|\s*`(STFS_ERR_\w+)`", ln.strip())
        if m:
            names.append(m.group(1))
    if len(names) != ROWS_EXPECT:
        problems.append("判定表行数 %d != %d" % (len(names), ROWS_EXPECT))
    dup = sorted({n for n in names if names.count(n) > 1})
    if dup:
        problems.append("判定表重复行：%s" % ", ".join(dup))
    miss = sorted(set(codes) - set(names))
    extra = sorted(set(names) - set(codes))
    if miss:
        problems.append("判定表缺码：%s" % ", ".join(miss))
    if extra:
        problems.append("判定表有多余码：%s" % ", ".join(extra))
    if "未定" in text:
        problems.append("判定表里出现「未定」（本票不允许留未定）")
    # 判据 1（人类 03:43）：**每一行都要有「为什么选这个全局码」**＋ 判据 2（03:44）的「线索」。
    # 表格 7 列：| 码 | 值 | 组 | 对外码 | 线索 | 依据 | 结论 |  ⇒ split('|') 得 9 段。
    for ln in rows:
        cells = [c.strip() for c in ln.strip().split("|")]
        name = cells[1].strip("`") if len(cells) > 1 else "?"
        if len(cells) != 9:
            problems.append("%s 行有 %d 列（要求 7 列）" % (name, max(0, len(cells) - 2)))
            continue
        clue, why, concl = cells[5], cells[6], cells[7]
        if len(clue) < 4:
            problems.append("%s 缺「线索」列（看到它去查什么）" % name)
        if len(why) < 10:
            problems.append("%s 缺「依据」列（为什么选这个全局码）" % name)
        if not (concl.startswith("具体码") or concl.startswith("合并") or concl.startswith("特例")):
            problems.append("%s 的结论必须以 具体码/合并/特例 开头" % name)
    return (len(problems) == 0), problems


def check_consumers(src):
    """**消费者判据**必须与映射一致（本票最容易静默弄坏自己的一处）。

    stfs_win.c 的 CREATE 侧有一段日志回收启发式：
        if (NT_SUCCESS(st) && c.Status == <对外码> && g_status_map_last_rc == -90 && ...)
    它把「CREATE 返回的 NTSTATUS」当**输入**用。本票把 -90 的对外码从 0xC0000001 换成
    STATUS_LOG_FILE_FULL ⇒ 这一处必须同步改；改一处不改另一处，回收会**静默失效**（谁都看不出来）。
    这里把两处都解析出来比对：映射值 != 判据值 ⇒ 红。"""
    problems = []
    m = re.search(r"case\s+STFS_ERR_JOURNAL_FULL:\s*return\s+(STATUS_\w+);", src)
    if not m:
        problems.append("找不到 -90 的映射 case（STFS_ERR_JOURNAL_FULL）")
        return False, problems
    mapped = m.group(1)
    c = re.search(r"c\.Status\s*==\s*(STATUS_\w+)\s*&&\s*\n\s*g_status_map_last_rc\s*==\s*"
                  r"\(LONG\)\(int32_t\)STFS_ERR_JOURNAL_FULL", src)
    if not c:
        problems.append("CREATE 侧回收判据的形态变了（找不到 c.Status == <码> && last_rc == -90）")
        return False, problems
    if c.group(1) != mapped:
        problems.append("消费者判据认 %s，但 -90 映射成 %s（改一处不改另一处 ⇒ 回收静默失效）"
                        % (c.group(1), mapped))
    return (len(problems) == 0), problems


#: 环形记录点个数（已知码 / 表外码 各一个）。少一个 ⇒ 有一类错误进不了原码通道。
RING_RECORD_POINTS = 2


def parse_rows(slice_text):
    """从生产切片抽出 g_errrows 的 (码, 组, keep)：纯文本解析，不猜。"""
    return [(m.group(1), m.group(2), int(m.group(3)))
            for m in re.finditer(r"\{\s*(STFS_ERR_\w+),\s*(STFS_WIN_SGRP_\w+),\s*(\d)u\s*\}",
                                 slice_text)]


def parse_map(slice_text):
    """从生产切片抽出 StfsWinStatusMap 的 case → return STATUS_xxx（含叠写的 case）。"""
    a = slice_text.find("static NTSTATUS StfsWinStatusMap")
    b = slice_text.find("/* 外层：先得到对外码", a)
    if a < 0 or b < 0:
        return {}
    out, pending = {}, []
    for ln in slice_text[a:b].splitlines():
        pending.extend(re.findall(r"case\s+(STFS_\w+)\s*:", ln))
        r = re.search(r"return\s+(STATUS_\w+);", ln)
        if r:
            for name in pending:
                if name.startswith("STFS_ERR_"):
                    out[name] = r.group(1)
            pending = []
    return out


def check_status_doc(text, src, codes):
    """三列表 + 族表 必须与生产映射**逐行一致**（task-198 判据 ②：文档有归属表，且表是真的）。

    判四件事（任一不符就红）：
      ① 55 行 / 一码一行 / 无重复 / 无缺失；
      ② 值 = stfs.h 宏值；NTSTATUS = StfsWinStatusMap 的实际返回；
      ③ 归类 = 生产事实（专属 / 归族:FAM-x / 特例），FAM-x 必须出现在族表且对得上那个 NTSTATUS；
      ④ 族表成员数 = 该 NTSTATUS 的实际成员数（生产里每个多成员 NTSTATUS 都必须有族名）。
    """
    problems = []
    rows = parse_rows(src)
    mp = parse_map(src)
    if len(rows) != ROWS_EXPECT or len(mp) != ROWS_EXPECT:
        problems.append("生产切片解析不全（rows=%d map=%d，期望 %d）"
                        % (len(rows), len(mp), ROWS_EXPECT))
        return False, problems
    fam_of = {}
    for name, _grp, _keep in rows:
        fam_of.setdefault(mp[name], []).append(name)

    fam_tbl = {}
    for m in re.finditer(r"^\|\s*(FAM-[A-Z-]+)\s*\|\s*`(STATUS_\w+)`\s*\|\s*(\d+)\s*\|",
                         text, re.M):
        fam_tbl[m.group(1)] = (m.group(2), int(m.group(3)))
    if not fam_tbl:
        problems.append("族表一行都没解析到（表头或列序变了）")
    fam_by_st = {st: nm for nm, (st, _n) in fam_tbl.items()}

    seen = []
    for m in re.finditer(r"^\|\s*`(STFS_ERR_\w+)`\s*\|\s*(-?\d+)\s*\|\s*`(STATUS_\w+)`\s*\|"
                         r"\s*(专属|特例|归族:(?:FAM-[A-Z-]+))\s*\|", text, re.M):
        name, val, st, kind = m.group(1), int(m.group(2)), m.group(3), m.group(4)
        seen.append(name)
        if name not in codes:
            problems.append("%s 不在 stfs.h 的错误码表里" % name)
            continue
        if val != codes[name]:
            problems.append("%s 文档值 %d != stfs.h 的 %d" % (name, val, codes[name]))
        if name not in mp:
            problems.append("%s 在生产映射里没有归宿（文档说有）" % name)
            continue
        if st != mp[name]:
            problems.append("%s 文档 NTSTATUS %s != 生产 %s" % (name, st, mp[name]))
        members = fam_of.get(mp[name], [])
        if mp[name] == "STATUS_SUCCESS":
            want = "特例"
        elif len(members) > 1:
            want = "归族:" + fam_by_st.get(mp[name], "?")
        else:
            want = "专属"
        if kind != want:
            problems.append("%s 文档归类 %s != 生产事实 %s" % (name, kind, want))

    if len(seen) != ROWS_EXPECT:
        problems.append("三列表行数 %d != %d" % (len(seen), ROWS_EXPECT))
    dup = sorted({n for n in seen if seen.count(n) > 1})
    if dup:
        problems.append("三列表重复行：%s" % ", ".join(dup))
    miss = sorted(set(mp) - set(seen))
    extra = sorted(set(seen) - set(mp))
    if miss:
        problems.append("三列表缺码：%s" % ", ".join(miss))
    if extra:
        problems.append("三列表有多余码：%s" % ", ".join(extra))

    for nm, (st, n) in fam_tbl.items():
        members = fam_of.get(st, [])
        if len(members) != n:
            problems.append("族 %s 文档成员数 %d != 生产 %d" % (nm, n, len(members)))
        if len(members) < 2:
            problems.append("族 %s 只有 %d 个成员（少于两个就不是族）" % (nm, len(members)))
    named = {st for st, _n in fam_tbl.values()}
    for st, members in fam_of.items():
        if len(members) > 1 and st not in named:
            problems.append("族表漏了 %s（%d 个码共用同一个对外码）" % (st, len(members)))
    return (len(problems) == 0), problems


def check_ring_wiring(src):
    """原码通道的**接线**：开关默认关 / 记录点齐 / FSCTL 码与分派在册 / 两种读出都接了。

    为什么用静态判据：环本体与读出在切片里已被行为判据盯死，但「接线」这一层（FSCTL 定义 +
    分派 + 适配层）不在切片里，没有它，判据再绿也没人能读到环。
    """
    problems = []
    if "static volatile LONG g_fring_on = 0;" not in src:
        problems.append("环开关的默认值不是 0（人类 07:15：默认关 ⇒ 零足迹）")
    n = len(re.findall(r"^[ \t]+StfsWinFailRingRecord\(", src, re.M))
    if n != RING_RECORD_POINTS:
        problems.append("环形记录点 %d 个 != %d（少一个 ⇒ 有一类错误进不了原码通道）"
                        % (n, RING_RECORD_POINTS))
    if "STFS_FSCTL_ERR_RING    0x00092294u" not in src:
        problems.append("FSCTL 码 STFS_FSCTL_ERR_RING 0x00092294 不见了（查询面没了）")
    if "code == STFS_FSCTL_ERR_RING" not in src:
        problems.append("StfsWinFsControl 没有分派 STFS_FSCTL_ERR_RING（查询面没接线）")
    h = src.find("static NTSTATUS StfsWinErrRingFsctl")
    if h < 0:
        problems.append("找不到 StfsWinErrRingFsctl（FSCTL 适配层）")
    else:
        body = src[h:h + 4000]
        if "StfsWinFailRingFillBinary(" not in body or "StfsWinFailRingFillText(" not in body:
            problems.append("FSCTL 适配层没有同时接两种读出模式（定长二进制 / 可机读文本）")
        if "StfsWinFailRingSet(" not in body:
            problems.append("FSCTL 适配层绕过了开关单点写（StfsWinFailRingSet）")
    if "stfs_win_fring_ent_size_check[" not in src:
        problems.append("线格式尺寸没有编译期钉死（结构加字段会静默破坏用户态解码）")
    return (len(problems) == 0), problems


def count_old_cases():
    """从 git HEAD 取改前源码，数出「有显式 case 的码数」以交叉核对 DEFAULT_BEFORE。

    只作**交叉核对**：HEAD 一旦包含本次提交（合并之后），这里会数到 52 ⇒ 打印"已是改后版本"。
    """
    try:
        src = subprocess.run(["git", "-C", str(REPO), "show", "HEAD:windows-driver/stfs_win.c"],
                             capture_output=True, text=True, encoding="utf-8",
                             errors="replace", timeout=120)
    except Exception as e:  # noqa: BLE001
        return None, "git 不可用：%s" % e
    if src.returncode != 0 or not src.stdout:
        return None, "git show 失败（rc=%d）" % src.returncode
    text = src.stdout
    # 改前的函数名是 StfsWinStatus；改后是 StfsWinStatusMap（外层 StfsWinStatus 只剩记账）
    m = re.search(r"static\s+NTSTATUS\s+StfsWinStatus\s*\(stfs_status_t\s+rc\)\s*\{", text)
    if not m:
        return None, "HEAD 里没有改前的 StfsWinStatus 形态（可能已是改后版本）"
    depth, i = 0, m.end() - 1
    while i < len(text):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                break
        i += 1
    body = text[m.end():i]
    # 改后版本里 StfsWinStatus 只剩一层记账壳（真正的 switch 叫 StfsWinStatusMap）⇒
    # HEAD 已经包含本提交时这里数到的是**壳**，必须认出来并跳过，否则会把 52 当成「改前」证据。
    if "StfsWinStatusMap" in body:
        return None, "HEAD 已是改后版本（StfsWinStatus 只剩记账壳，case 在 StfsWinStatusMap 里）"
    labels = sorted(set(re.findall(r"case\s+(STFS_ERR_\w+)\s*:", body)))
    return len(labels), "HEAD 里显式 case 的库错误码 = %d 个" % len(labels)


def apply_mutation(text, old, new):
    n = text.count(old)
    if n != 1:
        raise ValueError("变异锚点出现 %d 次（必须恰好 1 次）：%r" % (n, old[:60]))
    return text.replace(old, new)


def build(zig, out_dir, inc_name, codes_name):
    exe = out_dir / ("errcode_test" + (".exe" if os.name == "nt" else ""))
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           "-I", str(out_dir), "-I", str(HERE),
           '-DSLICE_INC_FILE="%s"' % inc_name, '-DCODES_INC_FILE="%s"' % codes_name,
           str(HERE / "slice_errcode_test.c"), "-o", str(exe)]
    print("  $ " + " ".join(cmd))
    if subprocess.run(cmd).returncode != 0:
        return None
    return exe


def run_exe(exe):
    p = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    return p.returncode, (p.stdout or "") + (p.stderr or "")


def parse_kv(out):
    d = {}
    for ln in out.splitlines():
        if "=" in ln and not ln.lstrip().startswith("["):
            k, v = ln.split("=", 1)
            d[k.strip()] = v.strip()
    for ln in reversed(out.strip().splitlines()):
        if ln.startswith("RESULT: "):
            parts = ln.split()
            d["verdict"] = parts[1] if len(parts) > 1 else "UNKNOWN"
            for p in parts[2:]:
                if "=" in p:
                    k, v = p.split("=", 1)
                    d[k] = v
            break
    return d


def main():
    ap = argparse.ArgumentParser(description="#14 错误码映射判据")
    ap.add_argument("--zig", default=None)
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--self-test", dest="self_test", action="store_true", default=True)
    ap.add_argument("--no-self-test", dest="self_test", action="store_false")
    ap.add_argument("--json-out", default=None)
    args = ap.parse_args()

    zig = find_zig(args.zig)
    if not zig:
        print("  [FAIL] 找不到 zig：--zig / $STFS_ZIG / $ZIG / verify/stfs_pkg.find_zig / PATH 全未命中")
        print("SUMMARY slice_errcode verdict=FAIL checks=0 failed=1 selftest=0/0 "
              "default_before=%d default_after=-1 rows=0" % DEFAULT_BEFORE)
        return 1
    if not DRV.is_file() or not API.is_file() or not DOC.is_file():
        print("  [FAIL] 缺文件：%s / %s / %s" % (DRV, API, DOC))
        print("SUMMARY slice_errcode verdict=FAIL checks=0 failed=1 selftest=0/0 "
              "default_before=%d default_after=-1 rows=0" % DEFAULT_BEFORE)
        return 1

    tmp = pathlib.Path(args.out_dir) if args.out_dir else pathlib.Path(
        _tmpdir.mk_tmpdir(prefix="stfs-errcode-"))
    tmp.mkdir(parents=True, exist_ok=True)
    print("  zig = %s" % zig)
    print("  产物 = %s" % tmp)

    # ---- 生成两份机械产物：生产切片 + 码值定义 ----
    inc_name = "errcode_slice.inc"
    codes_name = "errcode_codes.inc"
    rc = subprocess.run([sys.executable, str(HERE / "gen_slice.py"), "errcode",
                         str(tmp / inc_name)]).returncode
    if rc != 0:
        print("  [FAIL] 切片抽取失败（gen_slice.py errcode）")
        print("SUMMARY slice_errcode verdict=FAIL checks=0 failed=1 selftest=0/0 "
              "default_before=%d default_after=-1 rows=0" % DEFAULT_BEFORE)
        return 1
    codes = gen_codes(API, tmp / codes_name)
    err_codes = sorted(k for k in codes if k.startswith("STFS_ERR_"))
    if len(err_codes) != ROWS_EXPECT:
        print("  [FAIL] stfs.h 里错误码 %d 个，判定表要求 %d 个" % (len(err_codes), ROWS_EXPECT))

    # ---- 判定表（文档）判据 ----
    doc_ok, doc_problems = check_doc(DOC.read_text(encoding="utf-8"), err_codes)
    print("\n== 判定表 docs/ERRCODE-MAP-2026-12-09.md ==")
    if doc_ok:
        print("  [OK]   判定表 52 行、覆盖 52 个码、无重复、无「未定」、每行有线索+依据")
    else:
        for pb in doc_problems:
            print("  [FAIL] " + pb)

    # ---- 消费者判据（映射的**输入方**必须跟着改）----
    src = DRV.read_text(encoding="utf-8", errors="replace")
    con_ok, con_problems = check_consumers(src)
    print("\n== 消费者判据（CREATE 侧日志回收：c.Status 是输入） ==")
    if con_ok:
        print("  [OK]   回收判据认的码与 -90 的映射一致（改一处不改另一处 ⇒ 这里红）")
    else:
        for pb in con_problems:
            print("  [FAIL] " + pb)

    # ---- task-198：状态归属表（三列表 + 族表）与生产映射逐行一致 ----
    sdoc_ok, sdoc_problems = (False, ["缺文件 %s" % STATUS_DOC])
    if STATUS_DOC.is_file():
        sdoc_ok, sdoc_problems = check_status_doc(
            STATUS_DOC.read_text(encoding="utf-8"), src, codes)
    print("\n== 状态归属表 docs/STATUS-MAP-2026-12-16.md（三列表 + 归族族表） ==")
    if sdoc_ok:
        print("  [OK]   55 行三列表 + 11 族与生产映射逐行一致（值/NTSTATUS/归类/成员数）")
    else:
        for pb in sdoc_problems:
            print("  [FAIL] " + pb)

    # ---- task-198：原码通道的接线（FSCTL / 记录点 / 开关默认关）----
    ring_ok, ring_problems = check_ring_wiring(src)
    print("\n== 原码通道接线（失败环：开关默认关 + %d 个记录点 + FSCTL 查询面） ==" % RING_RECORD_POINTS)
    if ring_ok:
        print("  [OK]   开关默认 0；记录点 %d 个；FSCTL 0x92294 在册且接了两种读出" % RING_RECORD_POINTS)
    else:
        for pb in ring_problems:
            print("  [FAIL] " + pb)

    # ---- 编译并跑生产切片 ----
    base = (tmp / inc_name).read_text(encoding="utf-8")
    exe = build(zig, tmp, inc_name, codes_name)
    if exe is None:
        print("  [FAIL] 编译失败（切片与 mock 接口不一致，见上）")
        print("SUMMARY slice_errcode verdict=FAIL checks=0 failed=1 selftest=0/0 "
              "default_before=%d default_after=-1 rows=0" % DEFAULT_BEFORE)
        return 1
    rc_run, out = run_exe(exe)
    print(out.rstrip())
    kv = parse_kv(out)
    checks = int(kv.get("checks", 0) or 0)
    failed = int(kv.get("failed", 0) or 0)
    after = int(kv.get("DEFAULT_COUNT_AFTER", -1) or -1)
    rows = ROWS_EXPECT
    specific_n = int(kv.get("SPECIFIC_ROWS", -1) or -1)
    keep_n = int(kv.get("KEEP_ROWS", -1) or -1)
    unknown_seen = int(kv.get("UNKNOWN_SEEN", -1) or -1)
    # task-198：原码通道的读数（开关默认值 / 开关开后记了几条 / 环容量）
    fring_def = int(kv.get("FRING_DEFAULT_ON", -1) or -1)
    fring_sw = int(kv.get("FRING_RECORDS_SWITCH_ON", -1) or -1)
    fring_cap = int(kv.get("FRING_CAP", -1) or -1)
    # 记录点数（静态数：已知码 / 表外码 各一个）—— 卡面「删一条记录点 ⇒ 红」就是这根钉子。
    fring_rec_n = len(re.findall(r"^[ \t]+StfsWinFailRingRecord\(", src, re.M))
    if not doc_ok:
        failed += 1
        checks += 1
    if not con_ok:
        failed += 1
        checks += 1
    if not sdoc_ok:
        failed += 1
        checks += 1
    if not ring_ok:
        failed += 1
        checks += 1
    if rc_run != 0 or failed != 0 or kv.get("verdict") != "PASS":
        print("SUMMARY slice_errcode verdict=FAIL checks=%d failed=%d selftest=0/0 "
              "default_before=%d default_after=%d rows=%d"
              % (checks, failed or 1, DEFAULT_BEFORE, after, rows))
        if not args.keep and not args.out_dir:
            shutil.rmtree(tmp, ignore_errors=True)
        return 1

    # ---- 交叉核对改前数字（HEAD 已含本提交时跳过）----
    old_n, note = count_old_cases()
    print("\n== 改前/改后 走 default 的数量 ==")
    if old_n is None:
        print("  [INFO] 交叉核对跳过：%s" % note)
    else:
        before = ROWS_EXPECT - old_n
        print("  [INFO] %s ⇒ 改前走 default = %d" % (note, before))
        if before != DEFAULT_BEFORE:
            print("  [FAIL] 改前数字 %d 与冻结值 %d 不一致（起点证据被改动？）"
                  % (before, DEFAULT_BEFORE))
            failed += 1
    print("  [OK]   改后走 default = %d（全部 52 个码都有显式归宿）" % after)

    # ---- 变异自证：证明判据有牙 ----
    st_ok, st_all = 0, 0
    if args.self_test:
        print("\n== --self-test：变异生产原文，确认判据有牙 ==")
        # 判定表变异（内存里改文档文本，不动仓库文件）
        st_all += 1
        doc_text = DOC.read_text(encoding="utf-8")
        lines = doc_text.splitlines()
        idx = next((i for i, ln in enumerate(lines) if ln.strip().startswith("| `STFS_ERR_")), -1)
        mutated = "\n".join(lines[:idx] + lines[idx + 1:]) if idx >= 0 else doc_text
        m_ok, _ = check_doc(mutated, err_codes)
        if not m_ok:
            st_ok += 1
            print("  [OK]   变异 m0_doc_drop_row（判定表少一行）⇒ 被判据抓住")
        else:
            print("  [FAIL] 变异 m0_doc_drop_row 未被抓住")
        # 变异 m0b：把第一行的「线索」列挖空 ⇒ 「每行都要有线索」必须红（判据 2 的牙）
        st_all += 1
        lines2 = DOC.read_text(encoding="utf-8").splitlines()
        idx2 = next((i for i, ln in enumerate(lines2)
                     if ln.strip().startswith("| `STFS_ERR_")), -1)
        if idx2 >= 0:
            cells2 = lines2[idx2].split("|")
            cells2[5] = "   "          # 线索列挖空
            lines2[idx2] = "|".join(cells2)
        m2_ok, _ = check_doc("\n".join(lines2), err_codes)
        if not m2_ok:
            st_ok += 1
            print("  [OK]   变异 m0b_doc_no_clue（某行线索列被挖空）⇒ 被判据抓住")
        else:
            print("  [FAIL] 变异 m0b_doc_no_clue 未被抓住")
        # 变异 c1：**消费者判据没跟着改** ⇒ check_consumers 必须红（本票最容易静默坏的一处）
        st_all += 1
        try:
            mut_con = apply_mutation(src, *CONSUMER_MUTANTS[0][2])
        except ValueError as e:
            print("  [FAIL] 变异 c1 无法施加：%s" % e)
        else:
            c_ok2, c_pb2 = check_consumers(mut_con)
            caught2 = (not c_ok2) and any(CONSUMER_MUTANTS[0][1] in x for x in c_pb2)
            if caught2:
                st_ok += 1
                print("  [OK]   变异 c1_consumer_stale ⇒ 被判据「%s」抓住" % CONSUMER_MUTANTS[0][1])
            else:
                print("  [FAIL] 变异 c1_consumer_stale 未被抓住：%s" % c_pb2)
        # 变异 m18：**文档漂**（三列表某行的 NTSTATUS 被改掉）⇒ 归属表判据必须红。
        # 本票的文档不是说明材料，是**判据的一部分**（人类 07:10 «文档有归属表»）。
        st_all += 1
        lines3 = STATUS_DOC.read_text(encoding="utf-8").splitlines()
        idx3 = next((i for i, ln in enumerate(lines3)
                     if re.match(r"^\| `STFS_ERR_\w+` \| -?\d+ \| `STATUS_\w+` \|", ln)), -1)
        if idx3 >= 0:
            cells3 = lines3[idx3].split("|")
            cells3[3] = " `STATUS_UNSUCCESSFUL` "
            lines3[idx3] = "|".join(cells3)
        m3_ok, _pb3 = check_status_doc("\n".join(lines3), src, codes)
        if not m3_ok:
            st_ok += 1
            print("  [OK]   变异 m18_doc_ntstatus_drift（三列表 NTSTATUS 被改）⇒ 被判据抓住")
        else:
            print("  [FAIL] 变异 m18_doc_ntstatus_drift 未被抓住")

        for name, expect_label, (old, new) in MUTANTS:
            st_all += 1
            try:
                mut = apply_mutation(base, old, new)
            except ValueError as e:
                print("  [FAIL] 变异 %s 无法施加：%s" % (name, e))
                continue
            inc2 = "mut_%s.inc" % name
            (tmp / inc2).write_text(mut, encoding="utf-8")
            exe2 = build(zig, tmp, inc2, codes_name)
            if exe2 is None:
                print("  [FAIL] 变异 %s 编译失败（变异本身不合法）" % name)
                continue
            rc2, out2 = run_exe(exe2)
            caught = (rc2 != 0) and ("[FAIL]" in out2) and (expect_label in out2)
            if caught:
                st_ok += 1
                print("  [OK]   变异 %s ⇒ 被判据「%s」抓住" % (name, expect_label))
            else:
                print("  [FAIL] 变异 %s 未被抓住（rc=%d，期望判据「%s」）"
                      % (name, rc2, expect_label))

    # task-198：判定还要看两件「通道」的事实 —— 归属表与生产一致、接线在册、开关默认关、环定长。
    ring_facts_ok = (ring_ok and sdoc_ok and fring_def == 0 and fring_cap == 32 and
                     fring_sw == 7 and fring_rec_n == RING_RECORD_POINTS)
    verdict = ("PASS" if (st_ok == st_all and doc_ok and con_ok and after == 0 and ring_facts_ok)
               else "FAIL")
    # 摘要行：多两个数字给闸门用 ——
    #   specific/keep：本票的终点证据（25/27），任一漂了都说明判定表被改过；
    #   unknown_seen：**不判 0**（03:52），只要求「看得见」（闸门要这一格存在）。
    print("SUMMARY slice_errcode verdict=%s checks=%d failed=%d selftest=%d/%d "
          "default_before=%d default_after=%d rows=%d specific=%d keep=%d unknown_seen=%d "
          "fring_def=%d fring_cap=%d fring_sw=%d fring_rec=%d"
          % (verdict, checks, failed, st_ok, st_all, DEFAULT_BEFORE, after, rows,
             specific_n, keep_n, unknown_seen, fring_def, fring_cap, fring_sw, fring_rec_n))
    if args.json_out:
        pathlib.Path(args.json_out).write_text(json.dumps(
            {"suite": "slice_errcode", "verdict": verdict, "checks": checks,
             "failed": failed, "selftest": "%d/%d" % (st_ok, st_all),
             "default_before": DEFAULT_BEFORE, "default_after": after, "rows": rows,
             "specific": specific_n, "keep": keep_n, "unknown_seen": unknown_seen,
             "fring_def": fring_def, "fring_cap": fring_cap, "fring_sw": fring_sw,
             "fring_rec": fring_rec_n,
             "rc": 0 if verdict == "PASS" else 1}, ensure_ascii=False, indent=1),
            encoding="utf-8")
    if not args.keep and not args.out_dir:
        shutil.rmtree(tmp, ignore_errors=True)
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())