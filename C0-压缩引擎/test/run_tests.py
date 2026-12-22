"""test/run_tests.py — 独立测试 + 变异自证（含 freestanding 符号检查）

判据：
  · plain 变体：退出码 0，`SUMMARY ... failed=0`；
  · 4 个变异变体：退出码非 0 且出现指定 `FAIL <test_name>:`（证明判据是活的）。

任何一条不满足 ⇒ 本脚本退出码 1。
"""
from __future__ import annotations

import sys
from pathlib import Path

PKG = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(PKG))
import build as pkg_build  # type: ignore

MUTANTS = [
    ("mut_corrupt", ["-DSTFS_LZ4_MUT_CORRUPT=1"], "test_roundtrip_shapes"),
    ("mut_literal_only", ["-DSTFS_LZ4_MUT_LITERAL_ONLY=1"], "test_ratio_live"),
    ("mut_accept_bad_offset", ["-DSTFS_LZ4_MUT_ACCEPT_BAD_OFFSET=1"], "test_reject_malformed"),
    ("mut_skip_end_rules", ["-DSTFS_LZ4_MUT_SKIP_END_RULES=1"], "test_reject_malformed"),
]

INDEX_MUTANTS = [
    ("mut_whole_chunk", ["-DSTFS_CI_MUT_WHOLE_CHUNK=1"], "test_index_read_amp"),
    ("mut_skip_crc", ["-DSTFS_CI_MUT_SKIP_CRC=1"], "test_index_reject_corrupt"),
]

# 解压读路径的变异：拿掉解压 / 改 K=1 / 索引缺失当 raw 读，各自必须让对应用例变红。
CR_MUTANTS = [
    ("mut_skip_decompress", ["-DSTFS_CR_MUT_SKIP_DECOMPRESS=1"], "test_cr_roundtrip"),
    ("mut_k_one", ["-DSTFS_CR_MUT_K_ONE=1"], "test_cr_roundtrip"),
    ("mut_missing_as_raw", ["-DSTFS_CR_MUT_MISSING_AS_RAW=1"], "test_cr_reject_corrupt"),
]

# 压缩写侧的变异：拿掉读回校验 / 不压缩也产块 / 省掉对齐 padding。
# ★task-200：卷闸门的变异（忽略 incompat）随闸门一起迁到包 20 的 7 格用例，见 test_volhead.c。
# 各自必须让对应用例变红（判据的反面）。
CW_MUTANTS = [
    ("mut_skip_verify", ["-DSTFS_CW_MUT_SKIP_VERIFY=1"], "test_cw_roundtrip"),
    ("mut_write_incompressible", ["-DSTFS_CW_MUT_WRITE_INCOMPRESSIBLE=1"],
     "test_cw_incompressible_skip"),
    ("mut_no_padding", ["-DSTFS_CW_MUT_NO_PADDING=1"], "test_cw_padding_invariant"),
]

# 空闲调度（task-201）：忽略机械盘门 / 忽略空闲门 —— 各自必须让对应用例变红。
CSG_MUTANTS = [
    ("mut_csg_ignore_media", ["-DSTFS_CSG_MUT_IGNORE_MEDIA=1"], "test_csg_media_gate"),
    ("mut_csg_ignore_idle", ["-DSTFS_CSG_MUT_IGNORE_IDLE=1"], "test_csg_idle_gate"),
]

# 移交协议（task-201）：跳过批准闸门 / 回滚不释放 staging 簇 —— 各自必须让对应用例变红。
CH_MUTANTS = [
    ("mut_ch_skip_approval", ["-DSTFS_CH_MUT_SKIP_APPROVAL=1"], "test_ch_requires_approval"),
    ("mut_ch_skip_rollback", ["-DSTFS_CH_MUT_SKIP_ROLLBACK=1"], "test_ch_rollback_before_commit"),
]


def main(argv: list[str]) -> int:
    ok = True
    print("=== [1/8] freestanding kernel object check ===")
    try:
        pkg_build.compile_kernel_object()
    except SystemExit as e:
        print("FAIL freestanding:", e)
        return 1

    print("=== [2/8] plain test ===")
    exe = pkg_build.compile_test("plain", [])
    proc = pkg_build.run([str(exe)])
    out = proc.stdout.decode("utf-8", "replace")
    err = proc.stderr.decode("utf-8", "replace")
    print(out, end="")
    if err:
        print(err, end="", file=sys.stderr)
    if proc.returncode != 0 or "failed=0" not in out or "FAIL " in out:
        print(f"FAIL plain: rc={proc.returncode}")
        ok = False
    else:
        print(f"PLAIN OK: rc=0, {out.strip().splitlines()[-1]}")

    print("=== [3/8] LZ4 mutation self-proof (each mutant MUST be RED) ===")
    for tag, defines, expected_fail in MUTANTS:
        mex = pkg_build.compile_test(tag, defines)
        mproc = pkg_build.run([str(mex)])
        mout = mproc.stdout.decode("utf-8", "replace")
        marker = f"FAIL {expected_fail}:"
        if mproc.returncode == 0:
            print(f"FAIL mutation {tag}: rc=0 (mutant unexpectedly GREEN) defines={defines}")
            ok = False
        elif marker not in mout:
            print(f"FAIL mutation {tag}: rc={mproc.returncode} but missing {marker!r}")
            print(mout)
            ok = False
        else:
            first_fail = next(ln for ln in mout.splitlines() if ln.startswith(marker))
            print(f"MUTATION OK {tag}: rc={mproc.returncode} -> {first_fail}")

    print("=== [4/8] v4 chunk index tests + mutation self-proof ===")
    pkg_build.compile_chunk_index_object()
    iex = pkg_build.compile_index_test("plain", [])
    iproc = pkg_build.run([str(iex)])
    iout = iproc.stdout.decode("utf-8", "replace")
    print(iout, end="")
    if iproc.returncode != 0 or "failed=0" not in iout or "FAIL " in iout:
        print(f"FAIL index plain: rc={iproc.returncode}")
        ok = False
    else:
        print("INDEX PLAIN OK:", iout.strip().splitlines()[-1])
    for tag, defines, expected_fail in INDEX_MUTANTS:
        m = pkg_build.compile_index_test(tag, defines)
        mp = pkg_build.run([str(m)])
        mo = mp.stdout.decode("utf-8", "replace")
        marker = f"FAIL {expected_fail}:"
        if mp.returncode == 0:
            print(f"FAIL index mutation {tag}: rc=0 (mutant unexpectedly GREEN)")
            ok = False
        elif marker not in mo:
            print(f"FAIL index mutation {tag}: rc={mp.returncode} but missing {marker!r}")
            print(mo)
            ok = False
        else:
            first_fail = next(ln for ln in mo.splitlines() if ln.startswith(marker))
            print(f"INDEX MUTATION OK {tag}: rc={mp.returncode} -> {first_fail}")
    print("=== [5/8] v4 解压读路径（chunk_read）测试 + 变异自证 ===")
    try:
        pkg_build.compile_chunk_read_object()
    except SystemExit as e:
        print("FAIL freestanding chunk_read:", e)
        return 1
    cex = pkg_build.compile_cr_test("plain", [])
    cproc = pkg_build.run([str(cex)])
    cout = cproc.stdout.decode("utf-8", "replace")
    print(cout, end="")
    if cproc.returncode != 0 or "failed=0" not in cout or "FAIL " in cout:
        print(f"FAIL cr plain: rc={cproc.returncode}")
        ok = False
    else:
        print("CR PLAIN OK:", cout.strip().splitlines()[-1])
    for tag, defines, expected_fail in CR_MUTANTS:
        m = pkg_build.compile_cr_test(tag, defines)
        mp = pkg_build.run([str(m)])
        mo = mp.stdout.decode("utf-8", "replace")
        marker = f"FAIL {expected_fail}:"
        if mp.returncode == 0:
            print(f"FAIL cr mutation {tag}: rc=0 (mutant unexpectedly GREEN)")
            ok = False
        elif marker not in mo:
            print(f"FAIL cr mutation {tag}: rc={mp.returncode} but missing {marker!r}")
            print(mo)
            ok = False
        else:
            first_fail = next(ln for ln in mo.splitlines() if ln.startswith(marker))
            print(f"CR MUTATION OK {tag}: rc={mp.returncode} -> {first_fail}")
    print("=== [6/8] v4 压缩写侧（chunk_write）测试 + 变异自证 ===")
    try:
        pkg_build.compile_chunk_write_object()
    except SystemExit as e:
        print("FAIL freestanding chunk_write:", e)
        return 1
    wex = pkg_build.compile_cw_test("plain", [])
    wproc = pkg_build.run([str(wex)])
    wout = wproc.stdout.decode("utf-8", "replace")
    print(wout, end="")
    if wproc.returncode != 0 or "failed=0" not in wout or "FAIL " in wout:
        print(f"FAIL cw plain: rc={wproc.returncode}")
        ok = False
    else:
        print("CW PLAIN OK:", wout.strip().splitlines()[-1])
    for tag, defines, expected_fail in CW_MUTANTS:
        m = pkg_build.compile_cw_test(tag, defines)
        mp = pkg_build.run([str(m)])
        mo = mp.stdout.decode("utf-8", "replace")
        marker = f"FAIL {expected_fail}:"
        if mp.returncode == 0:
            print(f"FAIL cw mutation {tag}: rc=0 (mutant unexpectedly GREEN) defines={defines}")
            ok = False
        elif marker not in mo:
            print(f"FAIL cw mutation {tag}: rc={mp.returncode} but missing {marker!r}")
            print(mo)
            ok = False
        else:
            first_fail = next(ln for ln in mo.splitlines() if ln.startswith(marker))
            print(f"CW MUTATION OK {tag}: rc={mp.returncode} -> {first_fail}")
    print("=== [7/8] 空闲作业调度（chunk_sched）测试 + 变异自证 ===")
    try:
        pkg_build.compile_chunk_sched_object()
    except SystemExit as e:
        print("FAIL freestanding chunk_sched:", e)
        return 1
    sexe = pkg_build.compile_csg_test("plain", [])
    sproc = pkg_build.run([str(sexe)])
    sout = sproc.stdout.decode("utf-8", "replace")
    print(sout, end="")
    if sproc.returncode != 0 or "failed=0" not in sout or "FAIL " in sout:
        print(f"FAIL csg plain: rc={sproc.returncode}")
        ok = False
    else:
        print("CSG PLAIN OK:", sout.strip().splitlines()[-1])
    for tag, defines, expected_fail in CSG_MUTANTS:
        m = pkg_build.compile_csg_test(tag, defines)
        mp = pkg_build.run([str(m)])
        mo = mp.stdout.decode("utf-8", "replace")
        marker = f"FAIL {expected_fail}:"
        if mp.returncode == 0:
            print(f"FAIL csg mutation {tag}: rc=0 (mutant unexpectedly GREEN) defines={defines}")
            ok = False
        elif marker not in mo:
            print(f"FAIL csg mutation {tag}: rc={mp.returncode} but missing {marker!r}")
            print(mo)
            ok = False
        else:
            first_fail = next(ln for ln in mo.splitlines() if ln.startswith(marker))
            print(f"CSG MUTATION OK {tag}: rc={mp.returncode} -> {first_fail}")
    print("=== [8/8] 移交协议（chunk_handoff）测试 + 变异自证 ===")
    try:
        pkg_build.compile_chunk_handoff_object()
    except SystemExit as e:
        print("FAIL freestanding chunk_handoff:", e)
        return 1
    hexe = pkg_build.compile_ch_test("plain", [])
    hproc = pkg_build.run([str(hexe)])
    hout = hproc.stdout.decode("utf-8", "replace")
    print(hout, end="")
    if hproc.returncode != 0 or "failed=0" not in hout or "FAIL " in hout:
        print(f"FAIL ch plain: rc={hproc.returncode}")
        ok = False
    else:
        print("CH PLAIN OK:", hout.strip().splitlines()[-1])
    for tag, defines, expected_fail in CH_MUTANTS:
        m = pkg_build.compile_ch_test(tag, defines)
        mp = pkg_build.run([str(m)])
        mo = mp.stdout.decode("utf-8", "replace")
        marker = f"FAIL {expected_fail}:"
        if mp.returncode == 0:
            print(f"FAIL ch mutation {tag}: rc=0 (mutant unexpectedly GREEN) defines={defines}")
            ok = False
        elif marker not in mo:
            print(f"FAIL ch mutation {tag}: rc={mp.returncode} but missing {marker!r}")
            print(mo)
            ok = False
        else:
            first_fail = next(ln for ln in mo.splitlines() if ln.startswith(marker))
            print(f"CH MUTATION OK {tag}: rc={mp.returncode} -> {first_fail}")
    print("ALL TESTS PASS" if ok else "TEST SUITE FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))