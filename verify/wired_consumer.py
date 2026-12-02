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
# **自举**（统一写法，2026-11-13 任务安排）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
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
            # **Option A（维护者 2026-11-13）**：`*_internal.h` 不算公开面。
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
    flagged, total, where = scan(root, set(PKGS))
    base = set(load_baseline(args.baseline))
    new = sorted(flagged - base)
    gone = sorted(base - flagged)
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