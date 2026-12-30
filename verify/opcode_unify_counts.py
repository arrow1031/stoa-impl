#!/usr/bin/env python3
"""操作码平面三面比较的只读计数（工单 #16 的后续判据，2026-12-09）。

为什么单独一个脚本：docs/OPCODE-PLANE-DECISION-2026-12-09.md 的结论是拿下面这些数字比出来的，
结论必须能被别人用同一条命令复算。脚本只做静态计数（正则 + 去注释），不构建、不跑用例、
不写任何文件。

口径：
  A 契约面   = fs-api-design/stfs.h 的 stfs_opcode_t（74）与 stfs_envelope_t 的消费者数
  B 装配面   = 05-API装配层/assembly.c 的 g_op_entries（74 行）与 EA_API_MEMBER_LIST（76 成员）
  C 驱动面   = windows-driver/stfs_win.c 的 FSCTL 分支数、api-> 成员数、库调用数
  D 其它消费 = linux-driver / tools 的 api-> 成员
  E 库内面   = 40 的 stfs_meta_* / 30 的 stfs_st_* 导出定义与调用者
  F 40 互调  = 40 包内 stfs_meta_* 调用点
  G 错误码   = 契约 #define 数 + 生产 .c 里出现的契约外码

跑法（仓库根）：
    python verify/opcode_unify_counts.py
    python verify/opcode_unify_counts.py --contract F:/Workspace/<检出>/fs-api-design/stfs.h

子模块未初始化时 --contract 指向任一同版本检出的 fs-api-design/stfs.h 即可（基线 6333145）。
"""

import argparse
import re
import sys
from pathlib import Path

OP_RE = re.compile(r"\bSTFS_OP_[A-Z0-9_]+\b")
API_CALL_RE = re.compile(r"api->([A-Za-z_]\w*)\s*\(")
LINUX_LIB_RE = re.compile(r"STFS_LIB\(\s*\w+\s*,\s*([a-z_][a-z0-9_]*)\s*\(")
META_CALL_RE = re.compile(r"\b(stfs_meta_[A-Za-z0-9_]+|stfs_sp_[A-Za-z0-9_]+)\s*\(")


def strip_c_comments(text):
    """去掉 // 与 /* */ 注释（保留换行，行号不变）。"""
    out = []
    i, n = 0, len(text)
    while i < n:
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("\n" * text.count("\n", i, j))
            i = j
        elif text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            i = j
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def block(text, start_pat, end_pat):
    lines = text.splitlines()
    s = next((i for i, l in enumerate(lines) if re.search(start_pat, l)), None)
    if s is None:
        return ""
    e = next((j for j in range(s + 1, len(lines)) if re.match(end_pat, lines[j])), len(lines) - 1)
    return "\n".join(lines[s:e + 1])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", default=str(Path(__file__).resolve().parents[1]))
    ap.add_argument("--contract", default=None)
    args = ap.parse_args()
    root = Path(args.repo)
    contract = Path(args.contract) if args.contract else root / "fs-api-design" / "stfs.h"

    if not contract.exists():
        print("[FAIL] 契约头不在：%s（子模块未初始化？用 --contract 指一份同版本检出）" % contract)
        return 2

    ctext = contract.read_text(encoding="utf-8", errors="replace")
    asm_path = root / "05-API装配层" / "assembly.c"
    atext = asm_path.read_text(encoding="utf-8", errors="replace")
    drv_path = root / "windows-driver" / "stfs_win.c"
    dtext = drv_path.read_text(encoding="utf-8", errors="replace")

    tbl = block(atext, r"g_op_entries\[\]\s*=\s*\{", r"^};")

    print("repo     = %s" % root)
    print("contract = %s" % contract)

    # ---- A. 契约面 ----
    op_block = block(ctext, r"typedef enum stfs_opcode", r"}\s*stfs_opcode_t\s*;")
    ops = re.findall(r"(STFS_OP_[A-Z0-9_]+)\s*=", op_block)
    print()
    print("[A] 契约面")
    print("  A1 操作码枚举值            = %d" % len(ops))

    env_files = []
    for p in root.rglob("*.c"):
        if "fs-api-design" in p.parts:
            continue
        if "stfs_envelope_t" in p.read_text(encoding="utf-8", errors="replace"):
            env_files.append(str(p.relative_to(root)))
    print("  A2 stfs_envelope_t 的 .c 消费者 = %d" % len(env_files))

    ref_total, ref_files = 0, {}
    for p in root.rglob("*.c"):
        if "fs-api-design" in p.parts or "test" in p.parts:
            continue
        code = strip_c_comments(p.read_text(encoding="utf-8", errors="replace"))
        hits = OP_RE.findall(code)
        if hits:
            ref_total += len(hits)
            ref_files[str(p.relative_to(root))] = len(hits)
    table_refs = len(OP_RE.findall(tbl))
    print("  A3 生产 .c（非 test）STFS_OP_ 引用 = %d 处 / %d 文件（派发表 %d + out->opcode 标签 %d）"
          % (ref_total, len(ref_files), table_refs, ref_total - table_refs))
    for k in sorted(ref_files):
        print("       %-40s %d" % (k, ref_files[k]))

    # ---- B. 装配面 ----
    wired_via = len(re.findall(r"EA_OP_WIRED_VIA\(", tbl))
    wired = len(re.findall(r"EA_OP_WIRED\(", tbl))
    stub = len(re.findall(r"EA_OP_STUB\(", tbl))
    sentinel = len(re.findall(r"EA_OP_SENTINEL\(", tbl))
    rows = wired + wired_via + stub + sentinel
    ml = block(atext, r"#define EA_API_MEMBER_LIST\(X\)", r"^$")
    members = re.findall(r"X\(([a-z_0-9]+)\)", ml)
    gap_block = block(atext, r"static const stfs_api_v1_t g_api", r"^};")
    gaps = len(re.findall(r"^\s*\.\w+\s*=\s*ea_stub_", gap_block, re.M))
    print()
    print("[B] 装配面（05）")
    print("  B1 派发表行数              = %d  (WIRED %d + WIRED_VIA %d + STUB %d + SENTINEL %d)"
          % (rows, wired, wired_via, stub, sentinel))
    print("  B2 编译期闸门              = STFS_STATIC_ASSERT(rows == 74)（assembly.c:2834）")
    print("  B3 空位自检                = stfs_ea_opcode_holes()（assembly.c:2866）；fail-closed 派发 :2940")
    print("  B4 函数表成员（契约 77，v1.27.0 +recycle_sweep） = %d" % len(members))
    print("  B5 g_api 指向桩的成员       = %d（#15 止血后；txn_commit/abort 已换真适配器）" % gaps)

    # ---- C. 驱动面 ----
    dcode = strip_c_comments(dtext)
    fsctls = sorted(set(re.findall(r"code\s*==\s*(FSCTL_[A-Z0-9_]+)", dcode)))
    used = sorted(set(m.group(1) for m in API_CALL_RE.finditer(dcode)))
    calls = META_CALL_RE.findall(dcode)
    print()
    print("[C] 驱动面（stfs_win.c）")
    print("  C1 处理的标准 FSCTL 码      = %d  (%s)" % (len(fsctls), ", ".join(fsctls)))
    print("  C2 api-> 函数成员（去重）    = %d / 77  (%s)" % (len(used), ", ".join(used)))
    print("  C3 stfs_meta_/stfs_sp_ 直接调用 = %d 处（去注释后）；api-> 调用点 = %d 处"
          % (len(calls), len(API_CALL_RE.findall(dcode))))
    print("  C4 驱动里的 STFS_OP_ 引用   = %d" % len(OP_RE.findall(dcode)))

    # ---- D. 其它调用者 ----
    print()
    print("[D] 其它调用者（api-> 函数成员，去重）")
    for sub in ("linux-driver", "tools"):
        seen = set()
        for p in (root / sub).rglob("*.c"):
            code = strip_c_comments(p.read_text(encoding="utf-8", errors="replace"))
            seen.update(m.group(1) for m in API_CALL_RE.finditer(code))
            seen.update(m.group(1) for m in LINUX_LIB_RE.finditer(code))
        print("  D %-12s = %d 个成员%s" % (sub, len(seen), (": " + ", ".join(sorted(seen))) if seen else ""))

    # ---- E. 库内面（40/30 的导出定义）----
    def defs_and_callers(pkg, prefix):
        pat = re.compile(r"^\s*(?:[A-Za-z_][\w\s\*]*?)\b(" + prefix + r"[a-z0-9_]+)\s*\(", re.M)
        names = set()
        for p in (root / pkg).rglob("*.c"):
            names.update(m.group(1) for m in pat.finditer(
                strip_c_comments(p.read_text(encoding="utf-8", errors="replace"))))
        callers = {}
        for p in root.rglob("*.c"):
            code = strip_c_comments(p.read_text(encoding="utf-8", errors="replace"))
            hits = [n for n in re.findall(r"\b(" + prefix + r"[a-z0-9_]+)\s*\(", code) if n in names]
            if hits:
                callers[str(p.relative_to(root))] = len(hits)
        return names, callers

    print()
    print("[E] 库内面（导出定义与调用者）")
    for pkg, prefix, tag in (("40-元数据引擎", "stfs_meta_", "E1"), ("30-存储抽象层", "stfs_st_", "E2")):
        names, callers = defs_and_callers(pkg, prefix)
        print("  %s %s 导出定义 = %d 个（%s）" % (tag, prefix, len(names), pkg))
        top = sorted(callers.items(), key=lambda kv: -kv[1])[:5]
        print("       调用文件 = %d 个；最密：%s"
              % (len(callers), ", ".join("%s:%d" % (k, v) for k, v in top)))
    for sub in ("05-API装配层", "tools"):
        n = 0
        for p in (root / sub).rglob("*.c"):
            code = strip_c_comments(p.read_text(encoding="utf-8", errors="replace"))
            n += len(re.findall(r"\bstfs_meta_[a-z0-9_]+\s*\(", code))
        print("  E3 %s 的 stfs_meta_* 调用点 = %d" % (sub, n))

    # ---- F. 40 包内互调 ----
    intra, ifiles = 0, 0
    for p in (root / "40-元数据引擎").rglob("*.c"):
        code = strip_c_comments(p.read_text(encoding="utf-8", errors="replace"))
        h = len(re.findall(r"\bstfs_meta_[a-z0-9_]+\s*\(", code))
        if h:
            intra += h
            ifiles += 1
    print()
    print("[F] 40 包内直接调用（stfs_meta_*）= %d 处 / %d 文件" % (intra, ifiles))

    # ---- G. 错误码 ----
    err_def = re.findall(r"#define\s+(STFS_ERR_[A-Z0-9_]+)", ctext)
    err_used = set()
    for p in root.rglob("*.c"):
        rel = str(p.relative_to(root))
        if "test" in rel or "fs-api-design" in rel:
            continue
        err_used.update(re.findall(r"\b(STFS_ERR_[A-Z0-9_]+)\b",
                                   strip_c_comments(p.read_text(encoding="utf-8", errors="replace"))))
    extra = sorted(err_used - set(err_def))
    print()
    print("[G] 错误码")
    print("  G1 契约 #define STFS_ERR_* = %d 个（stfs.h:328-428）" % len(err_def))
    print("  G2 生产 .c 出现但契约未定义的码 = %d 个：%s"
          % (len(extra), ", ".join(extra) if extra else "无"))

    # ---- 判据读数 ----
    print()
    print("[判据读数]")
    print("  R1 契约定义 %d / 装配登记 %d / 生产 .c 零分发" % (len(ops), rows))
    print("  R2 驱动能承载的成员 = %d / 76；标准 FSCTL 码 = %d 个，无自有操作码命名空间" % (len(used), len(fsctls)))
    print("  R3 函数表同时被 Windows 驱动 / Linux 驱动 / tools 消费（B4 与 D 段）")
    print("  R4 反证入口：A2、C2、C4 任一非零 ⇒ 文档的“契约零消费者 / 驱动未接”前提被推翻")
    return 0


if __name__ == "__main__":
    sys.exit(main())
