"""test/run_index_readout.py — 构 measure_index.exe + 生成语料 + 跑 v4 页级索引读数。

产物：build/index-readout.json / build/index-readout.txt；stdout 打印表。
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
    ap.add_argument("--ref", default=None)
    ns = ap.parse_args(argv)
    pkg_build.compile_kernel_object()
    pkg_build.compile_chunk_index_object()
    exe = pkg_build.compile_index_tool()
    entries, meta = make_corpus.build_corpus(ns.ref)
    BUILD = pkg_build.BUILD
    BUILD.mkdir(parents=True, exist_ok=True)
    manifest = "".join(f"{cat}\t{p}\n" for cat, p in entries).encode("utf-8")
    (BUILD / "corpus_index.tsv").write_bytes(manifest)
    (BUILD / "corpus_index_meta.json").write_text(json.dumps(meta, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    out_json = "index-readout.json"
    cmd = [str(exe), "--manifest", "-", "--chunks", "1,2,4,8", "--out", out_json]
    proc = pkg_build.run(cmd, cwd=BUILD, input_bytes=manifest, timeout=900)
    (BUILD / "index-readout.txt").write_bytes(proc.stdout)
    sys.stdout.write(proc.stdout.decode("utf-8", "replace"))
    if proc.stderr:
        sys.stderr.write(proc.stderr.decode("utf-8", "replace"))
    if proc.returncode != 0:
        print(f"measure_index failed rc={proc.returncode}", file=sys.stderr)
        return proc.returncode or 1
    data = json.loads((BUILD / out_json).read_text(encoding="utf-8"))
    print(f"index-readout.json written: {BUILD / out_json}  (files={data['file_count']}, bytes={data['corpus_bytes']})")
    for row in data["results"]:
        if row["chunk_pages"] == 4:
            print(f"K=4 pages: saved_pct_data={row['saved_pct_data']:.2f}% saved_pct_total={row['saved_pct_total']:.2f}% "
                  f"aligned_amp_max={row['read_amp_max']} frac_le_2x={row['read_frac_le_2x']:.3f} "
                  f"space_ok={row['space_ok_25pct']} amp_ok={row['read_ok_2x']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))