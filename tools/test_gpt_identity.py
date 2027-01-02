#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""test_gpt_identity.py -- F2/R6 GPT identity policy (2026-12-31).

Asserts d0_mkfs --whole-disk --table gpt writes:
  default: Microsoft basic data GUID + name UTF-16 "StFS:<label>" (or "StFS" when label empty),
           decoded from UTF-8 (surrogate pairs kept, max 35 code units, NUL at index 35), and a
           deterministic unique GUID from namespace stfs-gpt-partition:<label>:<start>:<count>;
  --gpt-type stfs: legacy private STFS GUID (13073c46-...), name/unique still StFS-marked.
"""
import os, struct, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
EXE = ROOT / "build" / "d0_mkfs.exe"
BASIC = "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7"
STFS = "13073c46-c0da-4696-817f-6d12902515e3"

def guid(b):
    return "%08x-%04x-%04x-%s-%s" % (struct.unpack_from("<I", b, 0)[0], struct.unpack_from("<H", b, 4)[0],
        struct.unpack_from("<H", b, 6)[0], b[8:10].hex(), b[10:16].hex())

def run_img(extra, label, count="131072"):
    with tempfile.TemporaryDirectory() as td:
        img = Path(td) / "v.raw"
        with open(img, "wb") as f: f.truncate(128 * 1024 * 1024)
        env = dict(os.environ); env["STFS_DESTRUCTIVE_OK"] = "1"
        args = [str(EXE), "--whole-disk", "--image", str(img), "--table", "gpt", "--count-sectors", count,
                "--i-know-this-erases-the-disk"] + extra
        if label is not None: args += ["--label", label]
        r = subprocess.run(args, capture_output=True, env=env)
        d = img.read_bytes()[:4096]
        e = d[1024:1024 + 128]
        units = list(struct.unpack_from("<36H", e, 56))
        return dict(type=guid(e[0:16]), uniq=guid(e[16:32]), units=units,
                    name=bytes(e[56:128]).decode("utf-16-le", errors="surrogatepass").split("\x00")[0],
                    start=struct.unpack_from("<Q", e, 32)[0], rc=r.returncode)

def main():
    fails = []
    def chk(c, m):
        if not c: fails.append(m)
    a = run_img([], "VOL1")
    b = run_img([], "VOL1")
    c2 = run_img([], "VOL1", count="130000")
    s = run_img(["--gpt-type", "stfs"], "VOL2")
    e = run_img([], None)
    ee = run_img([], "")
    u = run_img([], "数据")
    em = run_img([], "😀")
    longl = run_img([], "0123456789" * 5)
    splitp = run_img([], "a" * 30 + "😀")  # 5 + 30 = 35 units; emoji surrogate pair must not be split
    chk(a["type"] == BASIC, "default GPT type must be Microsoft basic data: " + a["type"])
    chk(a["name"] == "StFS:VOL1", "default name must be StFS:<label>: " + repr(a["name"]))
    chk(a["uniq"] == b["uniq"], "unique GUID must be deterministic for same label/start/count")
    chk(a["uniq"] != c2["uniq"], "unique GUID must differ when count differs")
    chk(a["uniq"] != s["uniq"], "different labels/partitions must not collide")
    chk(s["type"] == STFS, "explicit --gpt-type stfs must keep legacy STFS GUID: " + s["type"])
    chk(s["name"] == "StFS:VOL2", "legacy option still writes StFS: name: " + repr(s["name"]))
    chk(e["name"] == "StFS:StFS-VOL", "absent label keeps d0_mkfs default label StFS-VOL: " + repr(e["name"]))
    chk(ee["name"] == "StFS", "empty --label name must be StFS: " + repr(ee["name"]))
    chk(u["name"] == "StFS:数据", "UTF-8 label must decode to proper UTF-16: " + repr(u["name"]))
    chk(em["name"] == "StFS:😀", "4-byte UTF-8 label must become surrogate pair: " + repr(em["name"]))
    chk(a["units"][35] == 0, "name slot 36 must be NUL")
    chk(longl["name"] == "StFS:" + ("0123456789" * 5)[:30] and longl["units"][35] == 0,
        "overlong label truncates to 35 code units + NUL: " + repr(longl["name"]))
    chk(splitp["name"] == "StFS:" + "a" * 30 and splitp["units"][35] == 0,
        "truncation must not split a surrogate pair: " + repr(splitp["name"]))
    chk(a["type"] != STFS and s["type"] != BASIC, "default and legacy types must differ")
    for m in fails: print("FAIL", m)
    print("gpt-identity: %s (%d fails)" % ("OK" if not fails else "FAIL", len(fails)))
    return 1 if fails else 0

if __name__ == "__main__":
    sys.exit(main())