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
  7 同一成员的**内容段 sha** 在两个目标之间必须不同 —— 补 ③/④ 的盲区：③ 只看魔数、④ 只看名字，
    成员内容是空的（本文件开头自己点名的「名字对而内容错」就是这么漏的）。

**为什么必须是「内容段 sha」而不是整文件 sha**（2026-12-10 判据口径修正）：
  COFF .obj / ELF .o 里带符号表、字符串表与调试段，同一份源码换个 TMP/路径重编一次，整文件 sha 就变。
  拿整文件 sha 判「产物没变」只能得到假红，假红多了判据就会被习惯性忽略（比没判据更坏）。
  verify/pe_text_sha.py:30-34 早就为 **PE** 这么干过（full 与 .text 两读并存）；本文件把同一口径落到
  COFF/ELF 的**对象成员**上：只对「节名 + 尺寸 + 节内容」求 sha，剥掉符号表/字符串表/调试段。
  两条方向各自都要有牙（--self-test 里各一条）：同内容换路径重编 ⇒ 内容段 sha **判同**；
  改了代码 ⇒ 内容段 sha **判不同**。只验前者会放过「恒同」的退化，只验后者会放过「恒异」的退化。

--self-test：现场用 zig 造一对最小归档（COFF 一个成员 / ELF 一个成员），把判据①~⑥逐条注入
**必须红**的负对照（判据 1~6 逐条 + 判据 5 的假两套），并验证**正例不被过度拒绝**
（判据既不是恒真式、也不是恒假式）。

观测纪律：本器具**只读**归档与源清单 —— 不构建、不写介质（库产物由各包 build.py 的 [4b/6] 产出，
故须在包构建之后跑；缺产物按纪律**视为红**）。
"""
import argparse
import hashlib
import struct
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
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

# 覆盖面棘轮（只增不减）：库纪律覆盖的包号
EXPECT_IDS = ["05", "20", "30", "40", "50", "60", "70", "80", "90", "a0", "b0", "d0"]


# ---------------------------------------------------- 内容段 sha（判据⑦的读数源）
# 口径：只对「节名 + 尺寸 + 节内容」求 sha；符号表/字符串表/调试段一律不进哈希。
# 理由见文件头「为什么必须是内容段 sha」——整文件 sha 会随 TMP/路径漂，只能得到假红。

def _u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def _u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def _u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def _coff_sections(b):
    """COFF 目标文件里**有内容**的节：[(节名, 字节)]，按文件内顺序。

    跳过 .debug*：实测 zig cc 默认就写 .debug$S / .debug$T（不给 -g 也有），里面嵌源码路径，
    两个不同目录编同一份源码时它们尺寸都不同（368 vs 372 B）—— 那正是「整文件 sha 会假红」的来源。
    这一条是自检「方向一」当场抓出来的：不跳过就该判不同了。"""
    nsec, optsz = _u16(b, 2), _u16(b, 16)
    off = 20 + optsz
    out = []
    for i in range(nsec):
        h = b[off + 40 * i: off + 40 * i + 40]
        if len(h) < 40:
            break
        name = h[:8].rstrip(b"\x00").decode("latin-1")
        size, ptr = _u32(h, 16), _u32(h, 20)
        if size and ptr and not name.startswith(".debug"):
            out.append((name, b[ptr:ptr + size]))
    return out


def _elf_sections(b):
    """ELF 目标文件里**SHF_ALLOC** 的节（代码/数据/只读）。

    只要 ALLOC 是刻意的：.symtab/.strtab/.comment/.debug_* 都不是 ALLOC，而它们正是
    「换路径/换 TMP 就变」的来源 —— 把它们排除掉，同一份源码重编才能判同。"""
    e_shoff, e_shentsize = _u64(b, 0x28), _u16(b, 0x3A)
    e_shnum, e_shstrndx = _u16(b, 0x3C), _u16(b, 0x3E)
    shs = []
    for i in range(e_shnum):
        o = e_shoff + i * e_shentsize
        shs.append((_u32(b, o), _u64(b, o + 8), _u64(b, o + 0x18), _u64(b, o + 0x20)))
    if not shs or e_shstrndx >= len(shs):
        return []
    stroff, strsize = shs[e_shstrndx][2], shs[e_shstrndx][3]
    strtab = b[stroff:stroff + strsize]
    out = []
    for name_off, flags, off, size in shs:
        if not (flags & 0x2) or not size or not off:
            continue
        end = strtab.find(b"\x00", name_off)
        nm = strtab[name_off:end if end >= 0 else len(strtab)].decode("latin-1")
        if nm.startswith(".debug"):
            continue
        out.append((nm, b[off:off + size]))
    return out


def obj_content_sha(b):
    """内容段 sha（COFF/ELF 通用）；**认不出的对象返回 None**，由判据判红，不许静默放行。"""
    secs = _elf_sections(b) if b[:4] == b"\x7fELF" else _coff_sections(b)
    if not secs:
        return None
    h = hashlib.sha256()
    for name, data in secs:
        h.update(name.encode("latin-1") + b"\x00" + struct.pack("<Q", len(data)))
        h.update(data)
    return h.hexdigest()


def member_content_shas(blob, members):
    """归档内每个成员的内容段 sha：{成员名: sha 或 None}。"""
    return {n: obj_content_sha(blob[o:o + sz]) for n, o, sz in members}


def check_member_content(per_target):
    """判据⑦：不同平台的**同名成员**，内容段 sha 必须不同。

    per_target: {target: {成员名: content_sha}}。只比 windows 与 linux —— 两者对象格式
    （COFF/ELF）不同，内容段 sha 还相同就只能解释成「拿一份糊两处」（判据⑤ 的成员级版本）。
    取不到内容段（None）也算红：判据自己没读到东西，不许当通过。
    """
    fails = []
    for tgt, ms in sorted(per_target.items()):
        for name, sha in sorted(ms.items()):
            if sha is None:
                fails.append("%s/%s 取不到内容段（对象格式不认识）" % (tgt, name))
    win = per_target.get("windows-x86_64") or {}
    lin = per_target.get("linux-x86_64") or {}
    for name in sorted(set(win) & set(lin)):
        if win[name] and win[name] == lin.get(name):
            fails.append("成员 %s 在 windows 与 linux 的内容段 sha 相同（%s）⇒ 有一份不是该目标的对象"
                         % (name, win[name][:16]))
    return fails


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
    content = {}      # {(target, opt 标签): {成员名: 内容段 sha}} —— 判据⑦ 的读数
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
            ms = member_content_shas(blob, members)
            content[(target, tail_tag(f.name))] = ms
            rows.append("     内容段 sha：%s"
                        % "  ".join("%s=%s" % (n, (s or "-")[:8]) for n, s in sorted(ms.items())))
            total += 1
            if sub:
                fails.extend("%s: %s" % (f.name, x) for x in sub)
            else:
                ok += 1
    diff = check_two_targets_differ(blobs)
    fails.extend(diff)
    # 判据⑦：只在**同一 opt 档**里比（默认档比默认档、_o2 比 _o2），跨档比没有意义。
    by_tag = {}
    for (tgt, tag), ms in content.items():
        by_tag.setdefault(tag, {})[tgt] = ms
    content_fails = [x for tag in sorted(by_tag) for x in check_member_content(by_tag[tag])]
    fails.extend(content_fails)
    total += 1
    if not content_fails:
        ok += 1
    return fails, ok + (0 if diff else 1), total, rows


def discover():
    """按 run_all.py / gate_all.py 同一套包发现规则（唯一权威 stfs_pkg.iter_pkg_dirs）收集 SPEC。"""
    out = []
    for p in pkg.iter_pkg_dirs(REPO):
        if not (p / "build.py").exists():
            continue
        spec, err = pkg.load_spec(p)
        out.append((p.name, spec, err))
    return out


# ------------------------------------------------------------------ 正式电池

def battery(zig):
    print("== B6 多系统库产物入库验收（一块对一库、多系统同库）==")
    print("判据：目标齐全 / 成员数=唯一源清单 / 成员格式=目标格式 / 成员名对源清单与 zig ar t / 两目标字节不同")
    print("      + 成员内容段 sha 跨目标必须不同（判据⑦：只看魔数与名字会漏「名字对而内容错」）")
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
        # ---- 内容段 sha 的两条方向（判据⑦ 的立身之本）+ 三条有牙控制 ----
        # 只验「同则同」会放过「恒同」的退化；只验「不同则不同」会放过「恒异」的退化 ⇒ 两条都要。
        sub = tmp / "sub"
        sub.mkdir()
        same = sub / "a_same.c"
        same.write_text(src.read_text(encoding="utf-8"), encoding="utf-8")
        other = tmp / "b.c"
        other.write_text("int stfs_lib_probe_a(void) { return 2; }\n", encoding="utf-8")
        objs = {}
        for tag, csrc in (("a", src), ("same", same), ("b", other)):
            o = tmp / (tag + ".obj")
            p = subprocess.run([zig, "cc", "-target", "x86_64-windows-msvc", "-c", str(csrc), "-o", str(o)],
                               capture_output=True, text=True, errors="replace")
            if p.returncode != 0:
                print("==== lib_e2e --self-test：造内容段夹具失败（zig cc %s）====" % tag)
                print((p.stdout or "") + (p.stderr or ""))
                return 2
            objs[tag] = o.read_bytes()
        c_a, c_same, c_b = (obj_content_sha(objs[k]) for k in ("a", "same", "b"))
        w_a = hashlib.sha256(objs["a"]).hexdigest()
        w_same = hashlib.sha256(objs["same"]).hexdigest()
        c_lin = obj_content_sha((tmp / "a_lin.obj").read_bytes())
        dirs = [
            ("方向一 同内容换路径重编 ⇒ 内容段 sha 判同",
             c_a is not None and c_a == c_same,
             "整文件 sha %s" % ("不同（正因为整文件 sha 不能当判据）" if w_a != w_same else "偶然相同")),
            ("方向二 改了代码 ⇒ 内容段 sha 判不同",
             c_a is not None and c_b is not None and c_a != c_b, ""),
            ("跨目标 COFF vs ELF 内容段 sha 不同（判据⑦ 的正例形态）",
             c_a is not None and c_lin is not None and c_a != c_lin, ""),
        ]
        teeth = [
            ("判据⑦ 有牙：两目标同名成员内容段相同 ⇒ 必须红",
             bool(check_member_content({"windows-x86_64": {"a.obj": "deadbeef"},
                                        "linux-x86_64": {"a.obj": "deadbeef"}}))),
            ("判据⑦ 不冤枉：内容段不同 ⇒ 不许红",
             not check_member_content({"windows-x86_64": {"a.obj": "deadbeef"},
                                       "linux-x86_64": {"a.obj": "00ff00ff"}})),
            ("判据⑦ 取不到内容段 ⇒ 必须红（判据没读到东西不许当通过）",
             bool(check_member_content({"windows-x86_64": {"a.obj": None}}))),
        ]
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
        d_bad = 0
        for title, good, note in dirs:
            d_bad += 0 if good else 1
            print("  %s  %s%s" % ("方向OK" if good else "**方向不成立!**", title,
                                  ("  [" + note + "]") if note else ""))
        t_bad = 0
        for title, good in teeth:
            t_bad += 0 if good else 1
            print("  %s  %s" % ("有牙OK" if good else "**恒真/假红!**", title))
        verdict = (not_red == 0 and over == 0 and d_bad == 0 and t_bad == 0)
        print("==== lib_e2e --self-test：七条负对照有牙 = %s（未红 %d / 过度拒绝 %d / 方向不成立 %d / 判据⑦有牙 %d）===="
              % (verdict, not_red, over, d_bad, t_bad))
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
