"""gen_surface_debt.py —— 生成「**按包的欠账分布**」报表（`verify/SURFACE-DEBT-BY-PACKAGE.md`）。

与 `gen_surface_owners.py` 的分工（2026-11-12 verify 核过，**不是重复实现**）：
  · `gen_surface_owners.py` ⇒ **逐符号**的内部面台账（`header-surface-internal.txt`，C 档一行一笔）；
  · 本脚本 ⇒ **按包汇总**（B 未登记 + C 债务 = 每包欠几笔），给 owner 直接划账用。
    两者输出粒度不同、不能一一对上 ⇒ 谁也不能取代谁。

用法：
    python verify/gen_surface_debt.py                 # 写 verify/SURFACE-DEBT-BY-PACKAGE.md
    python verify/gen_surface_debt.py --out X.md      # 写到别处
    python verify/gen_surface_debt.py --dry-run       # 只打印计数，不写文件

口径：**按需报表生成器**（人清账时跑），不进门禁 —— 登记见 `verify/orphan-exempt.txt`。
"""
import sys
from pathlib import Path

# 路径一律从脚本自身推（原来写死本机绝对路径 ⇒ 换 checkout 就改错树；2026-11-12 修）。
ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "verify"))
import wired_consumer as wc
import header_surface as hs

facts = hs.collect(ROOT, wc.PKGS)
pub = facts["pub"]; defs = facts["defs"]; refs = facts["refs"]
flagged, total, where = wc.scan(ROOT, wc.PKGS)
base = set(wc.load_baseline(ROOT / "verify" / "wired-baseline.txt"))
b_unreg = sorted(flagged - base)
allsyms = {x for _p, x in pub}
inner = sorted(s for s in allsyms if s in defs and refs[s]["same"] > 0 and refs[s]["cross"] == 0)

def pkg_of(sym, default="?"):
    for pk, s in pub:
        if s == sym:
            return pk
    return default

B = {}
for s in b_unreg:
    B.setdefault(pkg_of(s, where.get(s, "?")), []).append(s)
C = {}
for s in inner:
    C.setdefault(pkg_of(s), []).append(s)
pkgs = sorted(set(B) | set(C))

L = [
  "# 第三层覆盖网 · 按包的欠账分布（`python verify/gen_surface_debt.py` 机械生成，勿手改）",
  "",
  "> 口径：**B = 公开但库内零消费者、且未登记进 wired-baseline.txt**（棘轮外新增）；",
  "> **C = 公开但只有包内引用的债务**（台账 verify/header-surface-internal.txt，登记≠已接上）。",
  "> 本表只做**分配**，verify 线不改别人的包；每包一行「你欠几笔」。",
  "> 生成命令 `python verify/gen_surface_debt.py --dry-run`（先看计数）/`python verify/gen_surface_debt.py`（写本文件）。",
  "",
  "| 包 | B 未登记 | C 债务 | 合计 | 台账位置 |",
  "| :--- | --: | --: | --: | :--- |",
]
tot_b = tot_c = 0
for pk in pkgs:
    nb, nc = len(B.get(pk, [])), len(C.get(pk, []))
    tot_b += nb; tot_c += nc
    L.append("| %s | %d | %d | **%d** | `verify/header-surface-internal.txt`（C）/ `wired-baseline.txt`（B） |" % (pk, nb, nc, nb + nc))
L.append("| **合计** | **%d** | **%d** | **%d** | — |" % (tot_b, tot_c, tot_b + tot_c))
L += ["", "## 逐包清单（供 owner 直接划）", ""]
for pk in pkgs:
    L.append("### %s —— 欠 %d 笔" % (pk, len(B.get(pk, [])) + len(C.get(pk, []))))
    L.append("")
    if B.get(pk):
        L.append("- **B（零消费者，未登记）**：" + "、".join("`%s`" % s for s in B[pk]))
    if C.get(pk):
        L.append("- **C（仅包内引用，债务）**：" + "、".join("`%s`" % s for s in C[pk]))
    L.append("")
L += ["## 清账规则（与 api_coverage 同口径）", ""]
L += ["- B：补真实跨包消费者 ⇒ 从名单消失；或登记进 `wired-baseline.txt` **并写明理由**。",
      "- C：补真实跨包消费者 ⇒ 从台账删行；或 owner 判「长期内部面」并在行内写理由（判据认这两个词）。",
      "- **登记/填理由不会让门禁变绿**：判据 C 是债务台账，行还在就红。"]
args = sys.argv[1:]
out = ROOT / "verify" / "SURFACE-DEBT-BY-PACKAGE.md"
if "--out" in args:
    out = Path(args[args.index("--out") + 1])
dry = "--dry-run" in args
print("pkgs", len(pkgs), "B", tot_b, "C", tot_c)
if dry:
    print("--dry-run：不写文件（目标 %s）" % out)
else:
    out.write_text(chr(10).join(L) + chr(10), encoding="utf-8")
    print("已写出 %s" % out)