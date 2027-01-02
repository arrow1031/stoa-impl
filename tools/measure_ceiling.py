#!/usr/bin/env python3
"""measure_ceiling.py — 量「该位置的最高速度」CEILING（判据③b/③c 的参照系）。

用法（宿主或客机都能跑；客机里跑得到的就是该客机位置的 CEILING）：
    python tools/measure_ceiling.py --dir <目录> [--mb 64] [--runs 3] [--json out.json]

两档：
  ceiling_cached   普通写（依赖系统缓存吸收）
  ceiling_durable  O_SYNC / WriteThrough + fsync（无缓冲持久写）⇒ **判据③b 用的就是这一档**

判据（目标原文）：StFS 达到 ≈CEILING_DURABLE；差距必须解释是 C1 必须付的代价还是没做到。
换机器 ⇒ 重跑本脚本，判据自动跟随新机器的 CEILING，不改目标本身（③c）。
"""
import argparse, json, os, statistics, sys, time

def one_write(path, mb, durable):
    buf = os.urandom(1024 * 1024)
    flags = os.O_WRONLY | os.O_CREAT | os.O_TRUNC
    if durable and hasattr(os, "O_SYNC"):
        flags |= os.O_SYNC
    t0 = time.perf_counter()
    fd = os.open(path, flags, 0o644)
    try:
        for _ in range(mb):
            os.write(fd, buf)
        if durable:
            os.fsync(fd)
    finally:
        os.close(fd)
    return time.perf_counter() - t0

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", required=True)
    ap.add_argument("--mb", type=int, default=64)
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--json")
    a = ap.parse_args()
    os.makedirs(a.dir, exist_ok=True)
    out = {"dir": os.path.abspath(a.dir), "mb": a.mb, "runs": a.runs, "samples": {}}
    for tag, durable in (("cached", False), ("durable", True)):
        speeds = []
        for i in range(a.runs):
            p = os.path.join(a.dir, "ceiling_%s_%d.tmp" % (tag, i))
            try:
                dt = one_write(p, a.mb, durable)
            finally:
                try:
                    os.remove(p)
                except OSError:
                    pass
            mbps = a.mb / dt
            speeds.append(round(mbps, 1))
            print("  %-8s run%d  %.3f s  =>  %.1f MB/s" % (tag, i + 1, dt, mbps))
        out["samples"][tag] = speeds
        out["ceiling_" + tag] = round(statistics.median(speeds), 1)
    print("-" * 60)
    print("CEILING_CACHED  = %.1f MB/s (median of %s)" % (out["ceiling_cached"], out["samples"]["cached"]))
    print("CEILING_DURABLE = %.1f MB/s (median of %s)   <= 判据③b 用这一档" % (out["ceiling_durable"], out["samples"]["durable"]))
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(out, f, ensure_ascii=False, indent=2)
        print("写出 " + a.json)
    return 0

if __name__ == "__main__":
    sys.exit(main())