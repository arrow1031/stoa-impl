#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""anchor_check.py —— 判据「取证锚点可验」：登记表「取证」列里的每个 file:line 必须解析得开。

为什么要有（Lead 2026-11-11 裁定）
----------------------------------
锚点是"取证可验"的唯一凭据。指错了比没有更坏：读者会按错的锚点去核、核完得出错误结论。
40 的 7 组 assembly.c 锚点就是这么漂过去的（状态对、证据指错地方）。而 api_coverage 的
判据②b 只验"实现符号 token 出现在归属包 test/"，**不验锚点本身**。本判据补这一层。

解析规则（Lead 2026-11-11 23:2x 定死，不自行发挥）
--------------------------------------------------
1. **归属包根相对**：按「归属包」列 + 实现符号前缀（stfs_meta_* → 40-元数据引擎/，依此类推）；
2. **包内相对路径**（test/test_main.c、test/test_host.c）⇒ 拼归属包前缀；
3. **跨包 / 契约文件**（stfs.h、index.d.ts、05-API装配层/assembly.c）⇒ 相对仓库根；
4. **解析不了 ⇒ 判红**（不是跳过）。写了 file:line 却解析不开 = 取证不可验。

用法
----
    python verify/anchor_check.py               # 正式判定（门禁用）
    python verify/anchor_check.py --self-test   # 判据自检（合成夹具；改坏必须红）
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import api_coverage as ac   # noqa: E402  同一目录：登记表解析口径的唯一来源
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

REPO = Path(__file__).resolve().parent.parent

#: 符号前缀 → 归属包（规则 1 的落地；顺序即优先级）
PKG_PREFIX: tuple[tuple[str, str], ...] = (
    ("stfs_meta_", "40-元数据引擎"),
    ("stfs_st_", "30-存储抽象层"),
    ("stfs_sp_", "20-兼容层与安全路径"),
    ("stfs_safepath", "20-兼容层与安全路径"),
    ("stfs_journal_", "50-日志体系与恢复"),
    ("stfs_checkpoint", "50-日志体系与恢复"),
    ("stfs_xf_", "60-跨文件区"),
    ("stfs_blk_", "70-文件块与分配"),
    ("stfs_alloc_", "70-文件块与分配"),
    ("stfs_defrag_", "70-文件块与分配"),
    ("stfs_free_", "70-文件块与分配"),
    ("stfs_reclaim_", "70-文件块与分配"),
    ("stfs_delete_", "70-文件块与分配"),
    ("stfs_delayed_", "70-文件块与分配"),
    ("stfs_grow_", "70-文件块与分配"),
    ("stfs_reserve_", "70-文件块与分配"),
    ("stfs_tl_", "80-翻译层与热缓存"),
    ("stfs_prog_", "90-程序文件夹优化"),
    ("stfs_win_", "A0-Windows集成层"),
    ("stfs_b0_", "B0-EFI只读驱动"),
    ("stfs_efi_", "B0-EFI只读驱动"),
    ("stfs_d0_", "D0-卷与分区管理"),
    ("stfs_ea_", "05-API装配层"),
    ("stfs_library_", "05-API装配层"),
)

#: 取证列里的锚点形态：**相对路径:行[-止]**（行号是必须的，见 2026-11-13 修正）
#:
#: 为什么行号必须：锚点的判据是「写了 file:line 就要解析得开」。行号可选时，
#: 散文里的字段引用会被误当成锚点 —— 实例：「40 的 stats.clusters 头注释」里的
#: stats.c 被解析成文件名，判据于是报「stats.c 解析不开」，**红的是一条不存在的锚点**。
#: 判据越界（红在不存在的锚点上）比漏判更坏：它会训练人「看见红就绕过」。
ANCHOR_RE = re.compile(
    r"([A-Za-z0-9_\u4e00-\u9fa5][A-Za-z0-9_\u4e00-\u9fa5./\-]*\.(?:c|h|ts|py|md|txt))"
    r":(\d+)(?:-(\d+))?")


def owner_pkgs(row: dict, pkg_names: list[str]) -> list[str]:
    """规则 1：由「归属包」列 + 实现符号前缀推出候选包目录（顺序即优先级）。"""
    out: list[str] = []
    cell = row.get("归属包") or ""
    for name in pkg_names:
        if name in cell:
            out.append(name)
    sym = (row.get("实现符号") or "").strip("（）()")
    for pre, pkg in PKG_PREFIX:
        if sym.startswith(pre) and pkg not in out:
            out.append(pkg)
    return out


_BASENAME: dict[str, list[Path]] = {}


def by_basename(root: Path, name: str) -> list[Path]:
    """全仓按文件名找（**唯一命中**才算解析成功；多个同名 ⇒ 不猜）。"""
    if not _BASENAME:
        for p in root.rglob("*"):
            if p.is_file() and p.suffix in (".c", ".h", ".ts", ".py", ".md", ".txt"):
                if "build" in p.parts or ".git" in p.parts:
                    continue
                _BASENAME.setdefault(p.name, []).append(p)
    return _BASENAME.get(name, [])


def resolve_anchor(rel: str, owners: list[str], root: Path) -> Path | None:
    """按规则 2/3 解析一个锚点路径；解析不了返回 None（**不猜、不跳过**）。"""
    if rel.startswith("./"):
        rel = rel[2:]
    for c in [root / rel] + [root / o / rel for o in owners]:
        if c.is_file():
            return c
    hits = by_basename(root, Path(rel).name)
    return hits[0] if len(hits) == 1 else None


def line_count(p: Path) -> int:
    try:
        return len(p.read_text(encoding="utf-8", errors="replace").splitlines())
    except OSError:
        return -1


def anchor_problems(rows: dict, root: Path | None = None,
                    pkg_names: list[str] | None = None) -> list[str]:
    """判据本体：返回所有解析不开 / 行号越界的锚点（空列表 = 全绿）。"""
    root = root or REPO
    pkg_names = pkg_names or [p.name for p in ac.pkg_dirs()]
    bad: list[str] = []
    for face, r in rows.items():
        txt = r.get("取证") or ""
        owners = owner_pkgs(r, pkg_names)
        for m in ANCHOR_RE.finditer(txt):
            rel, line, end = m.group(1), m.group(2), m.group(3)
            p = resolve_anchor(rel, owners, root)
            if p is None:
                bad.append(f"{face} -> {rel}（三路解析皆空：仓库根 / 归属包根 / 全仓唯一文件名）")
                continue
            if line:
                cnt = line_count(p)
                if cnt >= 0 and int(line) > cnt:
                    bad.append(f"{face} -> {rel}:{line}（行号超范围，该文件仅 {cnt} 行）")
                if end and cnt >= 0 and int(end) > cnt:
                    bad.append(f"{face} -> {rel}:{line}-{end}（区间末端超范围，该文件仅 {cnt} 行）")
    return bad


def self_test() -> int:
    """判据自检：合成夹具，**负例必红、正例不误伤**（零仓库依赖）。"""
    import tempfile
    ok_n, bad_n = 0, 0

    def chk(cond: bool, label: str, detail: str = "") -> None:
        nonlocal ok_n, bad_n
        if cond:
            ok_n += 1
            print(f"  OK    {label}")
        else:
            bad_n += 1
            print(f"  FAIL  {label}" + (f"  —— {detail}" if detail else ""))

    with _tmpdir.tmpdir() as td:
        root = Path(td)
        pk = "40-元数据引擎"
        (root / pk / "test").mkdir(parents=True)
        (root / pk / "meta.c").write_text("int a;\nint b;\nint c;\n", encoding="utf-8")
        (root / pk / "test" / "test_main.c").write_text("int t;\n", encoding="utf-8")
        (root / "05-API装配层").mkdir()
        (root / "05-API装配层" / "assembly.c").write_text("int x;\n" * 10, encoding="utf-8")
        names = [pk, "05-API装配层"]

        def row(pkg: str, sym: str, note: str) -> dict:
            return {"归属包": pkg, "实现符号": sym, "取证": note}

        # 正例①：归属包根相对
        bad = anchor_problems({"F1": row(pk, "stfs_meta_x", "见 meta.c:2")}, root, names)
        chk(not bad, "自检①：归属包根相对路径 + 合法行号 ⇒ 不报（正例）", str(bad))
        # 正例②：包内相对路径（test/…）拼归属包前缀
        bad = anchor_problems({"F2": row(pk, "stfs_meta_x", "见 test/test_main.c:1")}, root, names)
        chk(not bad, "自检②：包内相对路径 test/… ⇒ 拼归属包前缀后解析（正例）", str(bad))
        # 正例③：跨包文件按仓库根解析（归属包是 40，但锚点在 05）
        bad = anchor_problems({"F3": row(pk, "stfs_meta_x", "见 05-API装配层/assembly.c:9")},
                              root, names)
        chk(not bad, "自检③：跨包路径相对仓库根解析（正例）", str(bad))
        # 负例①：行号超范围
        bad = anchor_problems({"F4": row(pk, "stfs_meta_x", "见 meta.c:999")}, root, names)
        chk(bool(bad) and "超范围" in bad[0], "自检④：行号超范围 ⇒ 判红（负例）", str(bad))
        # 负例②：文件根本不存在
        bad = anchor_problems({"F5": row(pk, "stfs_meta_x", "见 no_such_file.c:3")}, root, names)
        chk(bool(bad) and "解析皆空" in bad[0], "自检⑤：文件不存在 ⇒ 判红（负例）", str(bad))
        # 负例③：区间末端超范围
        bad = anchor_problems({"F6": row(pk, "stfs_meta_x", "见 meta.c:1-999")}, root, names)
        chk(bool(bad) and "区间末端" in bad[0], "自检⑥：区间末端超范围 ⇒ 判红（负例）", str(bad))
        # 正例④：裸文件名但全仓唯一
        bad = anchor_problems({"F7": row(pk, "stfs_meta_x", "见 assembly.c:5")}, root, names)
        chk(not bad, "自检⑦：裸文件名但全仓唯一 ⇒ 解析成功（正例）", str(bad))
        # 负例④（2026-11-13）：散文里的字段引用**不是**锚点（无行号 ⇒ 不参与判定）
        #   真现场：alloc_walk 那行写着「40 的 stats.clusters 头注释」，旧正则把 stats.c
        #   当成锚点 ⇒ 报「stats.c 解析不开」，红在一条不存在的锚点上。
        bad = anchor_problems({"F8": row(pk, "stfs_meta_x", "见 40 的 stats.clusters 头注释")},
                              root, names)
        chk(not bad, "自检⑧：无行号的散文引用 ⇒ 不当锚点（不误红）", str(bad))

    print(f"  —— anchor_check 判据自检：通过 {ok_n}，失败 {bad_n}")
    return 0 if bad_n == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    rows, _edges = ac.parse_registry()
    bad = anchor_problems(rows)
    print(f"=== 取证锚点可验（判据②d）=== 登记行 {len(rows)}，解析不开/越界的锚点 {len(bad)} 个")
    for b in bad[:20]:
        print("  RED " + b)
    if len(bad) > 20:
        print(f"  … 另有 {len(bad) - 20} 个")
    print("OK: 全部锚点解析得开" if not bad else "RED: 锚点不可验（写了 file:line 却解析不开）")
    return 0 if not bad else 1


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())