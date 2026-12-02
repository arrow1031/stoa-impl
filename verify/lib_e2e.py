#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""lib_e2e.py — B6「一个功能块 = 一份源 = 每个系统一份等价库产物」入库验收器具。

为什么需要：B6 已把多系统同库落到**构建面**（verify/stfs_pkg.py 的 [4b/6] ＋ PackageSpec.lib_targets），
但门禁对此一步都没有 ⇒ 库产物一旦回归（漏目标 / 装错平台对象 / 名字对而内容错），前面所有步照样全绿 ✗。
本器具补这个盲区。

判据（**独立于构建自报**：自己解析 ar 归档、自己按成员数据偏移取魔数判断对象格式）：
  1 每个声明了 lib_targets 的包，**每个目标**都有归档落在 <包>/build/lib/（缺 = 红，不静默跳过）；
  2 成员数 == 机制规定的源清单数（**唯一答案来源** stfs_pkg.lib_sources()，与构建共用同一函数）；
  3 每个成员的格式 == 该目标格式（windows / uefi = COFF(0x8664)、linux = ELF(0x3e)）；
  4 成员名 == 源清单的 <stem>.obj 逐条，且与 zig ar t（**独立实现**）逐条一致；
  5 同一包的 windows 与 linux 归档**字节不同**（防「只出了一份、另一份是拷贝」的假两套）；
  6 覆盖面棘轮：12 个包（05/20/30/40/50/60/70/80/90/A0/B0/D0）**一个都不许少**（少 = 红，不静默缩水）。

--self-test：现场用 zig 造一对最小归档（COFF 一个成员 / ELF 一个成员），把判据①~⑥逐条注入
**必须红**的负对照（判据 1~6 逐条 + 判据 5 的假两套），并验证**正例不被过度拒绝**
（判据既不是恒真式、也不是恒假式）。

观测纪律：本器具**只读**归档与源清单 —— 不构建、不写介质（库产物由各包 build.py 的 [4b/6] 产出，
故须在包构建之后跑；缺产物按纪律**视为红**）。
"""
import argparse
import hashlib
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "verify"))
import stfs_pkg as pkg  # noqa: E402
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 任务安排）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

PKG_DIR_RE = re.compile(r"^(?:\d{2}|[A-D]0)-")
# 覆盖面棘轮（只增不减）：库纪律覆盖的包号
EXPECT_IDS = ["05", "20", "30", "40", "50", "60", "70", "80", "90", "a0", "b0", "d0"]


# ------------------------------------------------------------------ 判据核（可注入）

def check_archive(blob, members, want_kind, want_names, ar_t_names=None):
    """单份归档的判据核；返回失败原因列表（空表 = 通过）。"""
    fails = []
    kinds = sorted({pkg.obj_kind(blob[o:o + 4]) for _, o, _ in members})
    if kinds != [want_kind]:
        fails.append("格式 %s（期望 [%s]）" % (kinds, want_kind))
    if len(members) != len(want_names):
        fails.append("成员 %d/%d 个" % (len(members), len(want_names)))
    got = sorted(n for n, _, _ in members)
    if got != sorted(want_names):
        fails.append("成员名 %s != 源清单 %s" % (got, sorted(want_names)))
    if ar_t_names is not None and sorted(ar_t_names) != got:
        fails.append("成员名与 zig ar t 不一致：%s != %s" % (sorted(ar_t_names), got))
    return fails


def tail_tag(name):
    """取产物名尾部的 opt 标签（\"\" 或 \"_o2\"）—— 闸门对每包跑两遍（默认档 + --opt 2）。"""
    m = re.search(r"(_o[^.]*)?\.(?:lib|a)$", name)
    return (m.group(1) or "") if m else ""


def check_two_targets_differ(blobs):
    """同一包的 windows 与 linux 归档（**同一 opt 档**）不许字节相同（否则不是两套产物）。"""
    fails = []
    for n, b in sorted(blobs.items()):
        if "-windows-" not in n:
            continue
        ln = n.replace("-windows-", "-linux-")
        if ln.endswith(".lib"):
            ln = ln[:-4] + ".a"
        if ln in blobs and blobs[ln] == b:
            fails.append("%s 与 %s 字节相同 —— 不是两套产物" % (n, ln))
    return fails


def check_package(spec, pkg_root, zig, ar_t=True):
    """一个包的整包验收；返回 (失败原因列表, 通过项计数, 检查项计数, 明细行)。"""
    libdir = pathlib.Path(pkg_root) / "build" / "lib"
    pid = pkg.lib_pkg_id(spec.name)
    fails, rows, blobs, ok, total = [], [], {}, 0, 1
    for target in spec.lib_targets:
        cfg = pkg.LIB_TARGETS.get(target)
        if cfg is None:
            fails.append("未知目标名 %s（可选：%s）" % (target, ", ".join(pkg.LIB_TARGETS)))
            continue
        base = "%s-%s%s" % (pid, target, cfg["ext"])
        pat = re.compile(r"^%s-%s(_o[^.]*)?%s$" % (re.escape(pid), re.escape(target), re.escape(cfg["ext"])))
        found = sorted(f for f in libdir.iterdir()
                       if f.is_file() and pat.match(f.name)) if libdir.is_dir() else []
        if not found:
            fails.append("缺库产物 %s" % base)
            rows.append("MISS %-30s %s" % (base, "缺失"))
            total += 1
            continue
        if base not in [f.name for f in found]:
            fails.append("缺默认档库产物 %s（只有 %s）" % (base, [f.name for f in found]))
            total += 1
        want = sorted(pathlib.Path(s).stem + ".obj" for s in pkg.lib_sources(spec, target))
        for f in found:
            blob = f.read_bytes()
            blobs[f.name] = blob
            members = pkg.ar_members(f)
            zt = None
            if ar_t and zig:
                zt = subprocess.run([zig, "ar", "t", str(f)], capture_output=True, text=True,
                                    errors="replace").stdout.split()
            sub = check_archive(blob, members, cfg["kind"], want, zt)
            rows.append("%s %-30s %8d B  %3d 成员  %s  sha256=%s"
                        % ("OK  " if not sub else "FAIL", f.name, len(blob), len(members),
                           cfg["kind"], hashlib.sha256(blob).hexdigest()[:16]))
            total += 1
            if sub:
                fails.extend("%s: %s" % (f.name, x) for x in sub)
            else:
                ok += 1
    diff = check_two_targets_differ(blobs)
    fails.extend(diff)
    return fails, ok + (0 if diff else 1), total, rows


def discover():
    """按 run_all.py / gate_all.py 同一套包发现规则收集 SPEC。"""
    out = []
    for p in sorted(REPO.iterdir()):
        if not (p.is_dir() and PKG_DIR_RE.match(p.name) and (p / "build.py").exists()):
            continue
        spec, err = pkg.load_spec(p)
        out.append((p.name, spec, err))
    return out


# ------------------------------------------------------------------ 正式电池

def battery(zig):
    print("== B6 多系统库产物入库验收（一块对一库、多系统同库）==")
    print("判据：目标齐全 / 成员数=唯一源清单 / 成员格式=目标格式 / 成员名对源清单与 zig ar t / 两目标字节不同")
    print()
    passed = failed = 0
    all_fails = []
    covered = set()
    for name, spec, err in discover():
        if err or spec is None:
            all_fails.append("%s: SPEC 载入失败 %s" % (name, err))
            failed += 1
            continue
        if not spec.lib_targets:
            continue
        covered.add(pkg.lib_pkg_id(name))
        f, ok, total, rows = check_package(spec, REPO / name, zig)
        print("[%s] %s（lib_targets=%d）" % ("PASS" if not f else "FAIL", name, len(spec.lib_targets)))
        for r in rows:
            print("      " + r)
        for x in f:
            print("      !! " + x)
        passed += ok
        failed += (total - ok)
        all_fails.extend("%s: %s" % (name, x) for x in f)
    print()
    missing = [i for i in EXPECT_IDS if i not in covered]
    if missing:
        failed += len(missing)
        all_fails.append("覆盖面缩水：以下包号未纳入库纪律 %s" % missing)
        print("覆盖面：已纳入 %d 个（%s）" % (len(covered), ", ".join(sorted(covered))))
        print("        **缺**：%s" % ", ".join(missing))
    else:
        passed += 1
        print("覆盖面：%d 个包号全部纳入（%s）OK" % (len(EXPECT_IDS), ", ".join(EXPECT_IDS)))
    print()
    for x in all_fails:
        print("FAIL " + x)
    print("==== lib_e2e：通过 %d 项，失败 %d 项 ====" % (passed, failed))
    return 1 if failed else 0


# ------------------------------------------------------------------ 有牙自检

def self_test(zig):
    if not zig:
        print("==== lib_e2e --self-test：找不到 zig（设环境变量 ZIG 或放进 <仓库根>/.tools/ziglang/）⇒ 按纪律判红 ====")
        return 2
    tmp = pathlib.Path(_tmpdir.mk_tmpdir(prefix="lib_e2e_st_"))
    try:
        src = tmp / "a.c"
        src.write_text("int stfs_lib_probe_a(void) { return 1; }\n", encoding="utf-8")
        win = tmp / "a_win.lib"
        lin = tmp / "a_lin.a"
        for out, cflags in ((tmp / "a_win.obj", ["-target", "x86_64-windows-msvc"]),
                            (tmp / "a_lin.obj", ["-target", "x86_64-linux-musl"])):
            p = subprocess.run([zig, "cc", *cflags, "-c", str(src), "-o", str(out)],
                               capture_output=True, text=True, errors="replace")
            if p.returncode != 0:
                print("==== lib_e2e --self-test：造夹具失败（zig cc）====")
                print((p.stdout or "") + (p.stderr or ""))
                return 2
        for lib, obj in ((win, tmp / "a_win.obj"), (lin, tmp / "a_lin.obj")):
            p = subprocess.run([zig, "ar", "rcs", str(lib), str(obj)],
                               capture_output=True, text=True, errors="replace")
            if p.returncode != 0:
                print("==== lib_e2e --self-test：造夹具失败（zig ar）====")
                return 2
        wb, lb = win.read_bytes(), lin.read_bytes()
        wm, lm = pkg.ar_members(win), pkg.ar_members(lin)
        empty = tmp / "empty"
        empty.mkdir()
        stub_ok = pkg.PackageSpec(name="99-假包", sources=["a.c"], headers=[], tests=[],
                                  uefi_sources=["a.c"], lib_targets=["windows-x86_64"])
        stub_bad = pkg.PackageSpec(name="99-假包", sources=["a.c"], headers=[], tests=[],
                                   uefi_sources=["a.c"], lib_targets=["plan9-x86_64"])
        f_missing = check_package(stub_ok, empty, zig, ar_t=False)[0]
        f_unknown = check_package(stub_bad, empty, zig, ar_t=False)[0]
        negs = [
            ("1 错格式期望（COFF 归档当 ELF）", check_archive(wb, wm, "ELF", ["a.obj"], ["a.obj"])),
            ("2 成员数多算（期望 2 个、实际 1 个）", check_archive(wb, wm, "COFF", ["a.obj", "b.obj"], ["a.obj"])),
            ("3 成员名错（期望 zzz.obj）", check_archive(wb, wm, "COFF", ["zzz.obj"], ["zzz.obj"])),
            ("4 zig ar t 与成员名不一致", check_archive(wb, wm, "COFF", ["a.obj"], ["other.obj"])),
            ("5 缺库产物", f_missing),
            ("6 未知目标名", f_unknown),
            ("7 两目标字节相同（假两套）", check_two_targets_differ({"x-windows-x86_64.lib": b"A", "x-linux-x86_64.a": b"A"})),
        ]
        pos = [
            ("正例 COFF 归档期望 COFF", check_archive(wb, wm, "COFF", ["a_win.obj"], ["a_win.obj"])),
            ("正例 ELF 归档期望 ELF", check_archive(lb, lm, "ELF", ["a_lin.obj"], ["a_lin.obj"])),
            ("正例 两目标字节不同", check_two_targets_differ({"x-windows-x86_64.lib": b"A", "x-linux-x86_64.a": b"B"})),
        ]
        print("== lib_e2e --self-test：判据有牙（七条负对照 + 正例防过度拒绝）==")
        not_red = 0
        for title, fails in negs:
            red = bool(fails)
            not_red += 0 if red else 1
            print("  %s  %s" % ("有牙OK" if red else "**恒真!**", title))
        over = 0
        for title, fails in pos:
            good = not fails
            over += 0 if good else 1
            print("  %s  %s" % ("未被拒OK" if good else "**过度拒绝!**", title))
        verdict = (not_red == 0 and over == 0)
        print("==== lib_e2e --self-test：七条负对照有牙 = %s（未红 %d 条 / 过度拒绝 %d 条）===="
              % (verdict, not_red, over))
        return 0 if verdict else 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description="B6 多系统库产物入库验收")
    ap.add_argument("--self-test", action="store_true", help="判据有牙自检（造夹具 + 负对照）")
    a = ap.parse_args()
    zig = pkg.find_zig(REPO)
    if a.self_test:
        return self_test(zig)
    return battery(zig)


if __name__ == "__main__":
    sys.exit(main())