#!/usr/bin/env python3
"""check_4kn_sector_model.py -- B-10 4Kn 容量换算的纯函数判据 + 接线静态判据。

判据（与 Solve: Get-Volume 容量换算同式）：
  SectorsPerAllocationUnit × BytesPerSector == cluster_size
  512e: (cluster=4096, sector=512) -> 8（与改前逐字相同）
  4Kn : (cluster=4096, sector=4096) -> 1（改前用 簇/512=8 ⇒ 容量报 8×）
  非整除/簇小于扇区 -> 0（不编造整数）。

从 windows-driver/stfs_win.c 机械抽出 StfsWinSectorsPerAllocUnit 编译执行（真实函数体），
并断言 FileFsSizeInformation / FileFsFullSizeInformation 两处都调用它、FmtPath 临时卷用设备扇区。
用法：python verify/check_4kn_sector_model.py [--self-test]
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = ROOT / "windows-driver" / "stfs_win.c"
ZIG = os.environ.get("STFS_ZIG", r"F:\Workspace\.tools\ziglang\zig.exe")

CASES = [
    ("512e-4K簇", 4096, 512, 8),
    ("4Kn-4K簇", 4096, 4096, 1),
    ("4Kn-16K簇", 16384, 4096, 4),
    ("4Kn-64K簇", 65536, 4096, 16),
    ("512e-64K簇", 65536, 512, 128),
    ("sector0回退512", 4096, 0, 8),
    ("簇<sector", 2048, 4096, 0),
    ("非整除", 6144, 4096, 0),
    ("簇0", 0, 4096, 0),
]


def extract_helper(text):
    m = re.search(r"static ULONG StfsWinSectorsPerAllocUnit\([^)]*\)\s*\{.*?\n\}", text, re.S)
    if not m:
        raise SystemExit("FAIL: StfsWinSectorsPerAllocUnit helper not found")
    return m.group(0)


def build_and_run(body, td, tag):
    src = pathlib.Path(td) / (tag + ".c")
    exe = pathlib.Path(td) / (tag + ".exe")
    lines = [
        "#include <stdint.h>",
        "#include <stdio.h>",
        "typedef unsigned int ULONG;",
        "#define STFS_SECTOR_BYTES 512u",
        body,
        "int main(void) {",
        "    int bad = 0; int n = 0;",
    ]
    for name, cs, bps, want in CASES:
        lines.append(
            f'    {{ ULONG g = StfsWinSectorsPerAllocUnit({cs}u, {bps}u); n++; '
            f'if (g != {want}u) {{ printf("FAIL {name} got=%u want=%u ", g, {want}u); bad++; }} }}'
        )
    lines += [
        '    printf("4kn-sector-model: %d/%d PASS\\n", n-bad, n);',
        "    return bad ? 1 : 0;",
        "}",
    ]
    src.write_text("\n".join(lines) + "\n", encoding="utf-8")
    env = dict(os.environ)
    env.setdefault("ZIG_GLOBAL_CACHE_DIR", str(pathlib.Path(td) / "zigcache"))
    env.setdefault("ZIG_LOCAL_CACHE_DIR", str(pathlib.Path(td) / "zigcache"))
    cp = subprocess.run([ZIG, "cc", "-O0", "-o", str(exe), str(src)],
                        capture_output=True, text=True, env=env)
    if cp.returncode != 0:
        raise SystemExit("FAIL: zig cc failed: " + cp.stderr[-1000:])
    rp = subprocess.run([str(exe)], capture_output=True, text=True)
    sys.stdout.write(rp.stdout)
    return rp.returncode


def main():
    text = SRC.read_text(encoding="utf-8")
    helper = extract_helper(text)
    wires = text.count("StfsWinSectorsPerAllocUnit(cs, bps)")
    if wires != 2:
        raise SystemExit("FAIL: expected exactly 2 size-info call sites, got %d" % wires)
    if "WinDeviceSectorSize(devio)" not in text:
        raise SystemExit("FAIL: FmtPath temp volume must use WinDeviceSectorSize(devio)")
    with tempfile.TemporaryDirectory(prefix="chk4kn_") as td:
        rc = build_and_run(helper, td, "real")
        if rc != 0:
            raise SystemExit("FAIL: real helper failed cases")
        if "--self-test" in sys.argv:
            mut = helper.replace("return (ULONG)(cluster_size / bytes_per_sector);",
                                 "return (ULONG)(cluster_size / 512u);")
            if mut == helper:
                raise SystemExit("FAIL: mutation anchor not found")
            mrc = build_and_run(mut, td, "mutant")
            if mrc == 0:
                raise SystemExit("FAIL: mutant (old /512) was not caught")
            print("self-test: mutant old 512 divisor RED as expected")
    print("OK 4Kn sector model + wiring")


if __name__ == "__main__":
    main()
