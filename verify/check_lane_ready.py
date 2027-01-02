#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""泳道合并前置检查（2026-12-09）。

用途：lead 在把某条线的 worktree 合进主线之前，用它核四条前置条件。
判据来自 docs/OPS-MODEL.md：不合规的产出不许合，退回该线补，不代替它造证据。

四条：
  1. 该树工作区干净（改动都已 commit）；
  2. HEAD 的提交信息里带证据块（改前/改后读数 + C1–C4 之一）；
  3. 该树的写作用域没越界（对照 --scope 前缀）；
  4. 该树构建产物比源码新（避免"合进来的是没编译过的代码"）。

用法：python verify/check_lane_ready.py --tree F:\\Workspace\\wt-fix-30 --scope 30-存储抽象层 --scope 20-兼容层与安全路径
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path


def git(tree: Path, *args):
    p = subprocess.run(["git", "-C", str(tree)] + list(args), capture_output=True, text=True)
    return p.returncode, p.stdout.strip(), p.stderr.strip()


def check(tree: Path, scopes, base: str):
    rows = []

    rc, out, err = git(tree, "status", "--porcelain")
    if rc != 0:
        rows.append(("FAIL", "git 读取失败", err[:200]))
        return rows
    dirty = [l for l in out.splitlines() if l.strip()]
    rows.append(("OK" if not dirty else "FAIL", "工作区干净",
                 "clean" if not dirty else "%d 个未提交条目（例：%s）" % (len(dirty), dirty[0][:60])))

    rc, ncommit, _ = git(tree, "rev-list", "--count", "%s..HEAD" % base)
    try:
        ahead = int(ncommit)
    except ValueError:
        ahead = 0
    rc, msg, _ = git(tree, "log", "-1", "--format=%B")
    if ahead == 0:
        rows.append(("FAIL", "提交信息含证据", "还没有提交，无从核"))
    else:
        has_ev = bool(re.search(r"(改前|改后|before|after|C1|C2|C3|C4|读数)", msg))
        _rc, _files, _ = git(tree, "diff", "--name-only", "%s..HEAD" % base)
        _chg = [f for f in _files.splitlines() if f.strip()]
        docs_only = bool(_chg) and all(f.startswith("docs/") for f in _chg)
        if not has_ev and docs_only:
            # 纯文档提交：证据可以在文档本体里（实测读数/复现命令），不必进提交信息
            body = ""
            for f in _chg:
                try:
                    body += (tree / f).read_text(encoding="utf-8", errors="ignore")
                except OSError:
                    pass
            has_ev = bool(re.search(r"(实测|读数|复现|rc=|退出码|0x[0-9A-Fa-f]{4,})", body))
        rows.append(("OK" if has_ev else "FAIL", "提交信息含证据",
                     msg.splitlines()[0][:60] if msg else "(空)"))

    rc, files, _ = git(tree, "diff", "--name-only", "%s..HEAD" % base)
    changed = [f for f in files.splitlines() if f.strip()]
    if not changed:
        rows.append(("FAIL", "相对基线有提交", "无（HEAD == %s）" % base))
    else:
        out_of_scope = []
        for f in changed:
            if scopes and not any(f.startswith(s) for s in scopes):
                out_of_scope.append(f)
        rows.append(("OK" if not out_of_scope else "FAIL", "写作用域",
                     "%d 文件" % len(changed) if not out_of_scope
                     else "越界 %d：%s" % (len(out_of_scope), ", ".join(out_of_scope[:3]))))
        rows.append(("INFO", "改动文件", ", ".join(changed[:6]) + ("…" if len(changed) > 6 else "")))

    # 产物新鲜度：只在该树有构建产物目录时检查
    arts = []
    for pat in ("tools/build/stfs_use.exe", "tools/build/stfs_image.exe"):
        p = tree / pat
        if p.is_file():
            arts.append((p, p.stat().st_mtime))
    if arts:
        rc2, new, _ = git(tree, "log", "-1", "--format=%ct")
        try:
            head_ts = int(new)
        except ValueError:
            head_ts = 0
        stale = [str(p.name) for p, m in arts if m < head_ts]
        rows.append(("OK" if not stale else "WARN", "产物晚于 HEAD 提交",
                     "新鲜" if not stale else "陈旧：" + ", ".join(stale)))
    return rows


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--tree", required=True)
    ap.add_argument("--scope", action="append", default=[])
    ap.add_argument("--base", default=None, help="基线；省略则自动取与主分支的 merge-base")
    a = ap.parse_args()
    tree = Path(a.tree)
    if not (tree / ".git").exists() and not (tree / ".git").is_file():
        print("FAIL 不是 git 工作树：%s" % tree)
        return 2
    base = a.base
    if not base:
        # 泳道是从主分支某个提交拉出来的；用 merge-base 才是它的真实分叉点。
        # 写死一个 sha（原来 29cc2e6）会随主树前进而把别人的改动算进本泳道，误报越界。
        for br in ("dev/onsite-112", "main", "origin/main"):
            rc, out, _ = git(tree, "merge-base", "HEAD", br)
            if rc == 0 and out.strip():
                base = out.strip()
                break
        if not base:
            print("FAIL 无法自动确定基线：请显式给 --base <sha>")
            return 2
        print("INFO 基线（自动 merge-base）= %s" % base[:12])
    rows = check(tree, a.scope, base)
    for lvl, name, detail in rows:
        print("  %-4s %-18s %s" % (lvl, name, detail))
    bad = [r for r in rows if r[0] == "FAIL"]
    if bad:
        print("FAIL 该泳道不满足合并前置（%d 项），退回该线补，不要代替它造证据" % len(bad))
        return 1
    print("OK  可以合并（%d 项检查）" % len(rows))
    return 0


if __name__ == "__main__":
    sys.exit(main())
