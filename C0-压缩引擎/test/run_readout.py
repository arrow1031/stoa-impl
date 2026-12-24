"""test/run_readout.py — 构 measure.exe + 生成真实语料 + 跑读数（只读输入）。

产物（build 目录）：corpus.tsv / corpus_meta.json / readout.json；
stdout 打印人读表（measure 的 human 输出）。
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

PKG = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(PKG))
sys.path.insert(0, str(PKG / "test"))
import build as pkg_build  # type: ignore
import make_corpus  # type: ignore


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref", default=None, help="固定 git ref（复跑历史语料时用，例如 e745b3f...）")
    ns = ap.parse_args(argv)
    pkg_build.compile_kernel_object()
    exe = pkg_build.compile_tool()
    entries, meta = make_corpus.build_corpus(ns.ref)
    BUILD = pkg_build.BUILD
    BUILD.mkdir(parents=True, exist_ok=True)
    manifest = "".join(f"{cat}\t{p}\n" for cat, p in entries).encode("utf-8")
    (BUILD / "corpus.tsv").write_bytes(manifest)
    (BUILD / "corpus_meta.json").write_text(json.dumps(meta, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    out_json = "readout.json"
    cmd = [str(exe), "--manifest", "-", "--chunks", "1,2,4,8,16", "--out", out_json]
    proc = pkg_build.run(cmd, cwd=BUILD, input_bytes=manifest, timeout=900)
    (BUILD / "readout.txt").write_bytes(proc.stdout)
    sys.stdout.write(proc.stdout.decode("utf-8", "replace"))
    if proc.stderr:
        sys.stderr.write(proc.stderr.decode("utf-8", "replace"))
    if proc.returncode != 0:
        print(f"measure failed rc={proc.returncode}", file=sys.stderr)
        return proc.returncode or 1
    data = json.loads((BUILD / out_json).read_text(encoding="utf-8"))
    print(f"readout.json written: {BUILD / out_json}  (files={data['file_count']}, bytes={data['corpus_bytes']})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))