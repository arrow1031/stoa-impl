#!/usr/bin/env python3
"""wired_consumer.py —— 「生产消费者」判据（铁则 §17 的补充面）。

判什么：**公开 API 符号在库内有没有真实调用者**。
为什么：交底 L1103「完成 = 生产路径可达 + **真实消费者** + 闸门真的执行到它」；
        交底 L1091 已记同类案 C-44（05 零生产消费者：「符号注册」≠ 真的调用）。
怎么判（机器判据，不用模型 ✓）：
  1. 取在**非测试** .c 里、且在**本仓 12 个包内**定义的 stfs_* 符号；
  2. 与**包根目录公开头**里的声明求交 => 公开符号；
  3. 用**词边界**统计引用面（扣掉定义自身）；
  4. 「库内没有任何非测试引用」= 无生产消费者 => 记一笔。

棘轮（同 §17 缺口棘轮口径）：verify/wired-baseline.txt 登记**已核实的历史存量**；
  - 出现基线之外的 => 红（只减不增）；
  - 基线内已消失 => 提示可删（不算红）。

**权威口径（工单 #5，2026-12-09）**：公开符号「库内零消费者」这条事实在本仓**只有一条判据**
—— 本文件（它有 `verify/wired-baseline.txt` 台账）。`header_surface.py` 判据 B 判的是同一事实，
但扫描面不同（它只把**包根公开头**当声明位；嵌套 `.h` 里的声明会被数成"包内引用"），
两处各出判词就会**互相定罪** —— `header_surface.py:341-349` 记的真现场：它判某行"基线死行"、
本文件判"仍零消费者"，差一点删掉有效证据。自本票起：**本文件出判词**（唯一入口 `authoritative()`），
`header_surface.py` 只转述、不判死。

用法：
  python verify/wired_consumer.py              # 正式判定
  python verify/wired_consumer.py --self-test  # 判据自检（双向：能红 + 不误报）
"""
from __future__ import annotations

import argparse
import re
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

ROOT = Path(__file__).resolve().parent.parent
BASELINE = ROOT / "verify" / "wired-baseline.txt"
PKGS = [
    "05-API装配层", "20-兼容层与安全路径", "30-存储抽象层", "40-元数据引擎",
    "50-日志体系与恢复", "60-跨文件区", "70-文件块与分配", "80-翻译层与热缓存",
    "90-程序文件夹优化", "A0-Windows集成层", "B0-EFI只读驱动", "D0-卷与分区管理",
]
DEF_RE = re.compile(r"(?m)^[A-Za-z_][A-Za-z0-9_ \t\*]*?(stfs_[a-z0-9_]+)[ \t]*\(")


def _is_static(m) -> bool:
    """`static` 定义（含 `static inline`）**不是导出符号**：每个 TU 一份自己的副本，
    根本不存在"跨包消费者"这回事 ⇒ 拿"零消费者"判它是**永久红**，永远清不掉。
    2026-11-13 实测：50 的 `stfs_journal_layout.h` 里两条 `static inline` 被本判据与
    header_surface 互相定罪（一个说死行、一个说零消费者），两边都不对 —— 真因是它不该被扫。"""
    return m.group(0).lstrip().startswith("static")


def _strip_comments(t: str) -> str:
    """去掉 `/* */` 与 `//`：**注释里提到某个名字不算消费者**。

    为什么必须有：旧实现在**原文**上做词边界计数 ⇒ 只要定义文件里有一句注释提到自己，
    残余计数就 ≥1，判据直接判「已接上」。基线 `verify/wired-baseline.txt:21-23` 记的两个
    实例正是这一类（`20-兼容层与安全路径/safepath.h:93`、`tools/stfs_use.c:5817` 都只是注释），
    `stfs_free_footprinted`（`70-文件块与分配/defrag.c:195`）同型。
    """
    t = re.sub(r"/\*.*?\*/", " ", t, flags=re.S)
    return re.sub(r"(?m)//.*$", " ", t)


def _skip(p: Path) -> bool:
    parts = p.parts
    return ".git" in parts or "build" in parts


def _sources(root: Path):
    for p in root.rglob("*"):
        if p.is_file() and p.suffix in (".c", ".h") and not _skip(p):
            yield p


def _is_test(p: Path, root: Path) -> bool:
    rel = p.relative_to(root).as_posix().lower()
    return "/test/" in rel or p.name.startswith("test_")


def _pkg(p: Path, root: Path, pkgs) -> str:
    top = p.relative_to(root).as_posix().split("/")[0]
    return top if top in pkgs else ""


def scan(root: Path, pkgs):
    texts = {}
    for p in _sources(root):
        try:
            texts[p] = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            pass
    defs = {}
    for p, t in texts.items():
        pk = _pkg(p, root, pkgs)
        if not pk or _is_test(p, root):
            continue
        for m in DEF_RE.finditer(t):
            if _is_static(m):
                continue
            defs.setdefault((pk, m.group(1)), []).append(p)
    pub = set()
    for pk in pkgs:
        d = root / pk
        if not d.is_dir():
            continue
        for h in sorted(d.glob("*.h")):
            # **Option A（Lead 2026-11-13）**：`*_internal.h` 不算公开面。
            # 必须与 `header_surface.collect()` **同一口径** —— 两处不一致会让 B/C 打架（这次就是）。
            if h.name.endswith("_internal.h"):
                continue
            try:
                t = h.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            for m in DEF_RE.finditer(t):
                if _is_static(m):
                    continue
                pub.add((pk, m.group(1)))
    # 计数前**先剥注释**（见 `_strip_comments`）：注释不是消费者。
    texts_nc = {p: _strip_comments(t) for p, t in texts.items()}
    flagged, total, where = set(), 0, {}
    for (pk, sym) in defs:
        if (pk, sym) not in pub:
            continue
        total += 1
        pat = re.compile(r"(?<![A-Za-z0-9_])" + re.escape(sym) + r"(?![A-Za-z0-9_])")
        prod = 0
        for p, t in texts_nc.items():
            n = len(pat.findall(t))
            if not n:
                continue
            if p in defs[(pk, sym)]:
                n -= 1
            if n <= 0 or _is_test(p, root):
                continue
            prod += n
        if prod == 0:
            flagged.add(sym)
            where[sym] = pk
    return flagged, total, where


def load_baseline(path=None):
    out = []
    p = Path(path) if path else BASELINE
    if p.exists():
        for ln in p.read_text(encoding="utf-8", errors="replace").splitlines():
            s = ln.lstrip(chr(0xFEFF)).split("#", 1)[0].strip()
            if s:
                out.append(s)
    return out


def authoritative(root: Path = ROOT, baseline=None, pkgs=None) -> dict:
    """**「公开符号有没有生产消费者」的唯一权威口径**（工单 #5）。

    为什么必须只有一个权威：这条事实此前被两处分别定罪，而两套扫描面在
    「嵌套 `.h` 里的声明算定义位还是算消费者」上**必然不同** ——
    `header_surface.py:341-349` 记的真现场：它判某行"基线死行"，本文件判"仍零消费者"，
    差一点删掉有效证据。裁定：**有 baseline 台账的一方是权威**（本文件）；
    其它判据只能转述本函数，不得另立第二条判据在同一事实上判死（`docs/OPS-MODEL.md`：
    判据口径变更属核心决策，不许各自放宽）。

    返回 dict（键名是**稳定契约**：`header_surface.reconcile_b` 与两边自检按名取）：
      flagged —— 库内零非测试消费者的公开符号（事实）
      total   —— 参与判定的公开符号数
      where   —— 符号 → 归属包
      base    —— 基线登记簿（已去注释/空行）
      new     —— 基线外新增 ⇒ **权威判红**（棘轮只减不增）
      gone    —— 基线内已消失 ⇒ 只提示可删（沿用旧口径，不算红）
    """
    pkgs_set = set(PKGS) if pkgs is None else set(pkgs)
    flagged, total, where = scan(root, pkgs_set)
    base = set(load_baseline(baseline))
    return {"flagged": flagged, "total": total, "where": where, "base": base,
            "new": sorted(flagged - base), "gone": sorted(base - flagged)}


def self_test() -> int:
    """双向自检：①『公开但没人调用』必须被抓到 ②『有人调用』不许误报。"""
    with _tmpdir.tmpdir() as td:
        root = Path(td)
        pk = "99-测试包"
        (root / pk / "test").mkdir(parents=True)
        (root / pk / "stfs_t.h").write_text(
            "stfs_status_t stfs_t_wired(void);" + chr(10) +
            "stfs_status_t stfs_t_uncalled(void);" + chr(10), encoding="utf-8")
        (root / pk / "a.c").write_text(
            "stfs_status_t stfs_t_wired(void) { return 0; }" + chr(10) +
            "stfs_status_t stfs_t_uncalled(void) { return 0; }" + chr(10), encoding="utf-8")
        (root / pk / "b.c").write_text(
            "stfs_status_t stfs_t_wired(void);" + chr(10) +
            "int use(void) { return (int)stfs_t_wired(); }" + chr(10), encoding="utf-8")
        (root / pk / "test" / "t.c").write_text(
            "stfs_status_t stfs_t_uncalled(void);" + chr(10) +
            "int t(void) { return (int)stfs_t_uncalled(); }" + chr(10), encoding="utf-8")
        flagged, total, _ = scan(root, {pk})
        ok = (flagged == {"stfs_t_uncalled"})
        print("  self-test: 公开符号=%d 被抓=%s => %s" % (total, sorted(flagged), "PASS" if ok else "FAIL"))
        if not ok:
            print("  FAIL: 判据没牙或有误报（期望恰好抓到 stfs_t_uncalled）")
            return 1
        print("  OK: 判据双向成立（能抓『公开但没人调用』，且不误报『有人调用』）")

    # ---- 交叉断言（工单 #5）：同一事实、两条口径，结论必须一致 -------------------------
    # 夹具专门构造**只被一方认作死行**的符号：
    #   符号在「包根公开头 + 嵌套头(`sub/*.h`)」各声明一次、只在 .c 里定义、无任何消费者。
    #   本文件把**任何** .h 里的那一处当"定义位"扣掉 ⇒ 判零消费者（权威结论）；
    #   `header_surface` 只把**包根公开头**算 own ⇒ 嵌套头那处被数成"包内引用" ⇒ 它判"有消费者"，
    #   于是基线里这一行在旧实现下会被它判成"死行"—— 与权威相反（`header_surface.py:341-349` 真现场）。
    #   降级后它只报告分歧、保留基线行 ⇒ 两方结论一致：**都不判死**。
    import header_surface as hs          # 延迟导入：模块级互引会循环导入
    with _tmpdir.tmpdir() as td2:
        root2 = Path(td2)
        pk2, other2 = "99-测试包", "98-别的包"
        (root2 / pk2 / "sub").mkdir(parents=True)
        (root2 / other2).mkdir()
        (root2 / pk2 / "pub.h").write_text(
            "int stfs_cross_dead(void);" + chr(10), encoding="utf-8")
        (root2 / pk2 / "sub" / "inner.h").write_text(
            "int stfs_cross_dead(void);" + chr(10), encoding="utf-8")
        (root2 / pk2 / "def.c").write_text(
            "int stfs_cross_dead(void) { return 0; }" + chr(10), encoding="utf-8")
        bl = root2 / "baseline.txt"
        bl.write_text("stfs_cross_dead" + chr(10), encoding="utf-8")
        auth = authoritative(root2, bl, pkgs=[pk2, other2])
        rec = hs.reconcile_b(hs.collect(root2, [pk2, other2]), auth)
        ok = (auth["flagged"] == {"stfs_cross_dead"}      # 权威：仍零消费者
              and not auth["new"] and not auth["gone"]    # 权威：不判红、也不提示可删
              and "stfs_cross_dead" in rec["diverged"]    # 旧口径确实给出相反分类 ⇒ 分歧真实存在
              and not rec["auth_new"]                     # 降级方：不另立判据判红
              and "stfs_cross_dead" not in rec["auth_gone"])
        print("  交叉断言（#5）：权威判零消费者=%s；旧口径分歧=%s；两方结论一致=%s"
              % (sorted(auth["flagged"]), rec["diverged"], "PASS" if ok else "FAIL"))
        if not ok:
            print("  FAIL: 两口径对同一事实给出了相反判词（工单 #5 的回归）")
            return 1
    print("  OK: 交叉断言成立（权威=wired_consumer；header_surface 只转述、不判死）")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--root", default=str(ROOT))
    ap.add_argument("--baseline", default=None, help="基线文件（默认 verify/wired-baseline.txt；有牙测试用）")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    root = Path(args.root).resolve()
    # 唯一权威口径（工单 #5）：`header_surface.py` 判据 B 转述本函数的结果，两边不许各判一套。
    auth = authoritative(root, args.baseline)
    flagged, base, total, where = auth["flagged"], auth["base"], auth["total"], auth["where"]
    new, gone = auth["new"], auth["gone"]
    print("公开符号 %d 个；库内无生产消费者 %d 个（基线 %d 个）" % (total, len(flagged), len(base)))
    if gone:
        print("提示：基线里这 %d 个已不再被标记，可从 verify/wired-baseline.txt 删除：" % len(gone))
        for s in gone:
            print("   - " + s)
    if new:
        print("RED: 新增『公开但库内没有生产消费者』的符号 %d 个（棘轮只减不增）：" % len(new))
        for s in new:
            print("   RED " + s.ljust(40) + " " + where.get(s, ""))
        print("  处置：补真实生产调用点；确属已声明批次时，登记进基线并写明理由。")
        return 1
    print("OK: 无新增（棘轮成立）")
    return 0


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8")
    except Exception:
        pass
    sys.exit(main())
