#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""gen_surface_owners.py —— 生成「内部面债务台账」**骨架**（verify/header-surface-internal.txt）。

⚠️⚠️ **生成物是骨架，不是真相。合并时必须保留已有行的 `时点` / `理由`。**

为什么要把这句写死在头部（Lead 2026-11-12，lib-80-90-d0 提出、Lead 确认成立）：
本脚本**从零生成**骨架（`时点` 一律 `待定（接线即删行）`）。如果有人拿它的输出**直接覆盖**台账，
那么已经被 owner 判成「长期内部面 + 理由」的行会**全部退回待定** —— 判据会立刻红（C 债务弹回去），
但**理由本身丢了**，而理由是这个台账里最贵的部分（它承载了 owner 做过的判断）。

因此本脚本的做法是**合并而不是覆盖**：
  · 已有行 ⇒ **逐字保留**其 `#` 之后的整段（owner / 类别 / 时点 / 理由 / 声明 全部不动）；
  · 新出现的符号 ⇒ 生成骨架行（时点=待定）；
  · 已消失的符号 ⇒ 不出现在输出里，但**在 stderr 打印**，提醒人确认它是"接线后删掉"还是"被误删"。

用法：
    python verify/gen_surface_owners.py                 # 合并写回 verify/header-surface-internal.txt
    python verify/gen_surface_owners.py --out X.txt     # 写到别处（复核/对比用）
    python verify/gen_surface_owners.py --dry-run       # 只打印差异，不写文件
"""
import sys
from pathlib import Path

# **不许写死绝对路径**（2026-11-12 verify 实测）：原来这里写死本机工作树路径，
# 于是任何别的 checkout / 副本里跑它都会去改**那份工作树** —— 本次在 `_vprobe/repo` 副本里跑
# `--check` 直接 PermissionError（差点把源树写脏）。路径一律从脚本自身推。
ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "verify"))
import wired_consumer as wc
import header_surface as hs

TARGET = ROOT / "verify" / "header-surface-internal.txt"
HEADER = [
    "# ============================================================================",
    "# 「公开头函数 · 仅包内引用」内部面**债务台账**（header_surface.py 判据 C）",
    "# 格式（与 api-coverage 同口径，具名白名单）：",
    "#   符号  # owner=<包> | 类别=<机械类别> | 时点=<何时清> | 声明=<file:line>",
    "# 纪律：**登记 ≠ 已接上**。本表是债务台账 —— 只要还有一行未接线/未判长期内部面，判据 C 就**红**。",
    "# 清账两条路：① 补真实跨包消费者 ⇒ 删这一行；② 确属内部面 ⇒ owner 把「时点」改成「长期内部面」并写理由。",
    "# 生成：python verify/gen_surface_owners.py（**合并**生成：已有行的时点/理由一律保留）",
    "# ⚠️ 生成物是骨架：覆盖已有行的 `时点`/`理由` = 把别人做的判断静默作废。",
    "# ============================================================================",
]


def load_existing(path: Path) -> dict[str, str]:
    """读已有台账 ⇒ {符号: `#` 之后的整段（含 #）}。**整段保留**，不解析字段。"""
    out: dict[str, str] = {}
    if not path.exists():
        return out
    for ln in path.read_text(encoding="utf-8", errors="replace").splitlines():
        s = ln.lstrip(chr(0xFEFF)).strip()
        if not s or s.startswith("#"):
            continue
        sym, sep, tail = s.partition("#")
        sym = sym.strip()
        if sym:
            out[sym] = ("#" + tail) if sep else ""
    return out


def main() -> int:
    args = sys.argv[1:]
    out_path = TARGET
    dry = False
    if "--out" in args:
        out_path = Path(args[args.index("--out") + 1])
    if "--dry-run" in args:
        dry = True
    check = "--check" in args      # 门禁用：台账与真实面不一致就红（见下）
    if check:
        dry = True                 # **判据绝不写文件**：只读比对，写回是人的动作

    facts = hs.collect(ROOT, wc.PKGS)
    pub = facts["pub"]; defs = facts["defs"]; refs = facts["refs"]; hdr = facts["hdr_def"]

    decl = {}
    for pk in wc.PKGS:
        d = ROOT / pk
        if not d.is_dir():
            continue
        for h in sorted(d.glob("*.h")):
            t = h.read_text(encoding="utf-8", errors="replace")
            for m in wc.DEF_RE.finditer(t):
                ln = t.count("\n", 0, m.start()) + 1
                decl.setdefault(m.group(1), h.relative_to(ROOT).as_posix() + ":" + str(ln))

    def pkg_of(sym):
        for pk, s in pub:
            if s == sym:
                return pk
        return "?"

    allsyms = {x for _p, x in pub}
    inner = sorted(s for s in allsyms if s in defs and refs[s]["same"] > 0 and refs[s]["cross"] == 0)
    old = load_existing(TARGET)

    kept, fresh = 0, 0
    lines = list(HEADER)
    for s in inner:
        if s in old and old[s].strip() not in ("", "#"):
            lines.append(s + "  " + old[s])      # **整段保留**：时点/理由一个字都不动
            kept += 1
            continue
        d = decl.get(s, "")
        if "_internal.h" in d:
            cat = "包内SPI(_internal.h)"
        elif s in hdr:
            cat = "头内联工具"
        else:
            cat = "仅包内调用"
        lines.append(s + "  # owner=" + pkg_of(s) + " | 类别=" + cat
                     + " | 时点=待定（接线即删行） | 声明=" + d)
        fresh += 1

    gone = sorted(set(old) - set(inner))
    print("台账：保留已有判断 %d 行 / 新增骨架 %d 行 / 已有但已消失 %d 行" % (kept, fresh, len(gone)))
    for g in gone:
        sys.stderr.write("[gone] %s —— 已不在 C 档（接线后删行？还是被误删？请确认）\n" % g)
    # **门禁口径**（`--check`，2026-11-12 verify）：台账与真实面**不一致就红**。
    # 为什么要红：这张台账是 191 笔 C 档债务的**唯一登记处**；新增的内部面若悄悄出现、
    # 消失的行若没人确认，台账就开始骗人（"登记 ≠ 已接上"的反面同样是债）。
    # **填理由不能让它变绿**：本判据只认"这一行在不在台账里"，不认行里写了什么。
    if check and (fresh or gone):
        sys.stderr.write(
            "**台账漂了**：新增 %d 行未登记 / 消失 %d 行未确认 ⇒ 跑 "
            "`python verify/gen_surface_owners.py` 合并写回，并给每行补 `时点`/`理由`"
            "（注意：填理由不能让本判据变绿）。\n" % (fresh, len(gone)))
        return 1
    if dry:
        print("--dry-run：不写文件")
        return 0
    out_path.write_text(chr(10).join(lines) + chr(10), encoding="utf-8")
    print("已写出 %s" % out_path)
    return 0


if __name__ == "__main__":
    sys.exit(main())