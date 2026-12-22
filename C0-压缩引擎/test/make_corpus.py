"""test/make_corpus.py — 生成真实语料清单（manifest.tsv）与语料元数据。

语料（只读）三类：
  · src   = git 树里固定 ref 的代码文件（.c/.h/.py/.ts/.ps1/...；排除脏工作树文件与 C0-压缩引擎/）
  · docs  = git 树里固定 ref 的文档（.md/.txt）
  · bin   = 本机 Windows 真实 PE 二进制（notepad/kernel32/shell32/ntfs.sys）
  · media = 本机 Windows 真实 JPEG（高熵样本，检验熵探测跳过）

manifest 每行 `category<TAB>绝对路径`（UTF-8）。所有文件只读打开；不写盘上格式。
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

PKG = Path(__file__).resolve().parent.parent
REPO = PKG.parent
sys.path.insert(0, str(PKG))
import build as pkg_build  # type: ignore

CODE_EXTS = {".c", ".h", ".py", ".ps1", ".ts", ".s", ".inc", ".cmd", ".bat", ".sh", ".json", ".js"}
DOC_EXTS = {".md", ".txt"}

SYSTEM_FILES = [
    ("bin", r"C:\Windows\System32\notepad.exe"),
    ("bin", r"C:\Windows\System32\kernel32.dll"),
    ("bin", r"C:\Windows\System32\shell32.dll"),
    ("bin", r"C:\Windows\System32\drivers\ntfs.sys"),
    ("media", r"C:\Windows\Web\Wallpaper\Windows\img0.jpg"),
    ("media", r"C:\Windows\Web\Screen\img100.jpg"),
]


def _git(args: list[str]) -> bytes:
    return subprocess.check_output(["git", *args], cwd=str(REPO))


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def build_corpus(ref: str | None = None):
    if ref is None:
        ref = _git(["rev-parse", "HEAD"]).decode().strip()
    raw = _git(["ls-tree", "-r", "-z", "--name-only", ref])
    names = [n for n in raw.decode("utf-8", "replace").split("\0") if n]
    dirty = set()
    for ln in _git(["status", "--porcelain"]).decode("utf-8", "replace").splitlines():
        if len(ln) >= 4:
            p = ln[3:]
            if " -> " in p:
                p = p.split(" -> ", 1)[1]
            dirty.add(p.strip('"'))
    entries: list[tuple[str, Path]] = []
    excluded_dirty: list[str] = []
    cat_stats = {"src": [0, 0], "docs": [0, 0], "bin": [0, 0], "media": [0, 0]}
    repo_hash = hashlib.sha256()
    repo_file_count = 0
    for rel in sorted(names):
        if rel.startswith("C0-压缩引擎/"):
            continue
        p = REPO / rel
        if not p.is_file():
            continue
        ext = os.path.splitext(rel)[1].lower()
        if ext in CODE_EXTS:
            cat = "src"
        elif ext in DOC_EXTS:
            cat = "docs"
        else:
            continue
        if rel in dirty:
            # 快照纪律：语料读的是**工作树**内容；脏工作树（其他流未提交改动）不掺进来。
            # 复跑前先保证工作树对 ref 干净；meta 会记录被排除的路径。
            excluded_dirty.append(rel)
            continue
        sz = p.stat().st_size
        sha = _sha256_file(p)
        entries.append((cat, p.resolve()))
        cat_stats[cat][0] += 1
        cat_stats[cat][1] += sz
        repo_file_count += 1
        repo_hash.update(f"{rel}\0{sz}\0{sha}\n".encode("utf-8"))
    system_meta = []
    for cat, sp in SYSTEM_FILES:
        p = Path(sp)
        if not p.is_file():
            raise SystemExit(f"missing system corpus file: {sp}")
        sz = p.stat().st_size
        sha = _sha256_file(p)
        entries.append((cat, p))
        cat_stats[cat][0] += 1
        cat_stats[cat][1] += sz
        system_meta.append({"category": cat, "path": sp, "size": sz, "sha256": sha})
    meta = {
        "date": "2026-12-15",
        "git_ref": ref,
        "workspace": str(REPO),
        "selection": {
            "src_exts": sorted(CODE_EXTS),
            "docs_exts": sorted(DOC_EXTS),
            "excluded_prefixes": ["C0-压缩引擎/"],
            "excluded_dirty": sorted(excluded_dirty),
            "repo_file_count": repo_file_count,
            "repo_digest_sha256": repo_hash.hexdigest(),
        },
        "categories": {k: {"files": v[0], "bytes": v[1]} for k, v in cat_stats.items()},
        "system_files": system_meta,
        "total_files": len(entries),
        "total_bytes": sum(v[1] for v in cat_stats.values()),
    }
    return entries, meta


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=str(pkg_build.BUILD / "corpus.tsv"))
    ap.add_argument("--meta", default=str(pkg_build.BUILD / "corpus_meta.json"))
    ap.add_argument("--ref", default=None)
    ns = ap.parse_args(argv)
    entries, meta = build_corpus(ns.ref)
    out = Path(ns.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        for cat, p in entries:
            f.write(f"{cat}\t{p}\n")
    Path(ns.meta).write_text(json.dumps(meta, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"corpus: {meta['total_files']} files, {meta['total_bytes']} bytes, ref={meta['git_ref'][:12]}")
    for k, v in meta["categories"].items():
        print(f"  {k}: {v['files']} files, {v['bytes']} bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))