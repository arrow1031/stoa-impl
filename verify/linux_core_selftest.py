#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""linux_core_selftest.py — 在 Linux 上用原生 gcc/g++ 跑共享核心包 20/30/40/50/70 的
构建与单测（不依赖 zig、不跑 wine、不写 repo 内部）。

为什么需要它：
  verify/stfs_pkg.py 的六阶段全部调用 zig cc（阶段 1/2/4/4b/6）。Linux runner 上通常没有
  zig，所以 build.py 无法原样执行。本脚本复用各包 build.py 声明的 SPEC，用 gcc/g++ 复刻
  阶段 1/2/3/5/6，并显式跳过需要 zig 的阶段 4/4b（UEFI freestanding、交叉目标、跨系统库
  产物）—— 跳过会打印 SKIP，绝不冒充"通过"，也不声称跑完了整门。

范围纪律：
  · 只读包源码与 build.py 的 SPEC；不修改核心、不写 repo 内部；
  · 产物只写 --outdir（默认 /tmp/stfs-linux-core）；outdir 落在 repo 内直接拒绝；
  · 缺工具链 / 编译器不可用 ⇒ 退出码 2（硬红，不静默跳过）。

判据（与 zig 版同口径）：
  1. 每个实现源 gcc -std=c11 -Wall -Wextra -Werror 编译成功；
  2. 测试二进制链接成功；
  3. 测试 rc==0；ac_markers_required 的包逐条核对 AC-x.n 标记；
  4. 实现 obj 不得含 malloc/calloc/realloc/operator new 符号；源码不得含大小写敏感
     assert；SPEC 声明的文件必须落盘；
  5. 头文件 C11 与 C++17 双编译成功；
  6. UEFI freestanding 源的"不得包含系统头"机械前置检查（纯文本，可无 zig）。

用法：
  python3 verify/linux_core_selftest.py                 # 默认 --plan：只解析与校验
  python3 verify/linux_core_selftest.py --run           # 真编译 + 链接 + 跑测试
  python3 verify/linux_core_selftest.py --self-test     # 证明失败必红

日志：完整 stdout/stderr 同时写入 --logdir（默认 /mnt/f/Workspace/.tools/linux-core-check/logs，
可留存、在 repo 外）下的时间戳文件；构建产物仍默认 /tmp（drvfs 上编译慢）。

--no-werror 只是**诊断**开关：它会被记录、但该次运行**永不判绿**（退出码 2，汇总标 DIAG）。
验收判据唯一口径是带 -Werror 的原样编译；不允许用它换通过。
"""
from __future__ import annotations

import argparse
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import time
from datetime import datetime
from dataclasses import dataclass
from pathlib import Path

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

REPO = Path(__file__).resolve().parent.parent
API_NAME = "fs-api-design"
DEFAULT_PKGS = ["20", "30", "40", "50", "70"]
ALLOC_SYMS = {"malloc", "calloc", "realloc", "_Znwm", "_Znam", "operator new"}


class HarnessError(RuntimeError):
    pass


def _run(cmd, cwd=None, timeout=600):
    return subprocess.run([str(c) for c in cmd], cwd=str(cwd) if cwd else None,
                          capture_output=True, text=True, encoding="utf-8",
                          errors="replace", timeout=timeout)


def find_api() -> Path | None:
    cands = []
    if os.environ.get("STFS_API_DIR"):
        cands.append(Path(os.environ["STFS_API_DIR"]))
    cands += [REPO / API_NAME, REPO.parent / API_NAME, REPO.parent.parent / API_NAME]
    for c in cands:
        if (c / "stfs.h").is_file():
            return c
    return None


def pkg_dir_for(code: str) -> Path:
    hits = sorted(p for p in REPO.iterdir() if p.is_dir() and p.name.startswith(code + "-"))
    if not hits:
        raise HarnessError("找不到包目录前缀 %r（在 %s 下）" % (code, REPO))
    return hits[0]


def load_spec(pkg_dir: Path):
    build_py = pkg_dir / "build.py"
    if not build_py.is_file():
        raise HarnessError("缺 build.py：%s" % build_py)
    if str(REPO / "verify") not in sys.path:
        sys.path.insert(0, str(REPO / "verify"))
    modname = "stfs_spec_" + re.sub(r"\W+", "_", pkg_dir.name)
    spec = importlib.util.spec_from_file_location(modname, str(build_py))
    if spec is None or spec.loader is None:
        raise HarnessError("无法加载 %s" % build_py)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    sp = getattr(mod, "SPEC", None)
    if sp is None:
        raise HarnessError("%s 没有 SPEC（不是标准包适配器？）" % build_py)
    return sp


@dataclass
class Toolchain:
    cc: str
    cxx: str
    nm: str
    cc_ver: str
    cxx_ver: str


def detect_toolchain(args) -> Toolchain:
    cc = args.cc or os.environ.get("CC") or "gcc"
    cxx = args.cxx or os.environ.get("CXX") or "g++"
    nm = os.environ.get("NM") or "nm"
    for name, path in (("CC", cc), ("CXX", cxx), ("NM", nm)):
        if shutil.which(path) is None:
            raise HarnessError("%s 不可用：%r（Linux 原生验证必须用真实 Linux 编译器；"
                               "本脚本不会用 wine/zig 冒充）" % (name, path))
    cc_ver = (_run([cc, "--version"], timeout=30).stdout or "").splitlines()
    cxx_ver = (_run([cxx, "--version"], timeout=30).stdout or "").splitlines()
    return Toolchain(cc, cxx, nm,
                     cc_ver[0] if cc_ver else "?",
                     cxx_ver[0] if cxx_ver else "?")


def rel(p: Path) -> str:
    try:
        return str(p.relative_to(REPO))
    except ValueError:
        return str(p)


def resolve_outdir(outdir: str | None) -> Path:
    base = Path(outdir) if outdir else Path("/tmp/stfs-linux-core")
    base = base.expanduser()
    if not base.is_absolute():
        base = (REPO / base)
    base = base.resolve()
    repo = REPO.resolve()
    if base == repo or repo in base.parents:
        raise HarnessError("产物目录 %s 落在 repo 内部；Linux 验证产物必须外放"
                           "（/tmp/stfs-linux-core 或 /mnt/f/Workspace/.tools/linux-core-check）" % base)
    return base


def inc_flags(spec, pkg_dir: Path, api: Path) -> list[str]:
    inc = ["-I", str(pkg_dir), "-I", str(api)]
    for dep in spec.includes:
        p = (REPO / dep).resolve()
        if not p.is_dir():
            raise HarnessError("SPEC.includes 指向不存在的目录：%s" % dep)
        inc += ["-I", str(p)]
    return inc


def cflags(werror: bool) -> list[str]:
    out = ["-std=c11", "-Wall", "-Wextra"]
    if werror:
        out.append("-Werror")
    return out


def check_declared_files(spec, pkg_dir: Path, rep) -> None:
    missing = [n for n in [*spec.sources, *spec.headers, *spec.tests]
               if not (pkg_dir / n).is_file()]
    if missing:
        rep.fail("SPEC 声明但未落盘：%s" % ", ".join(missing))


def sys_include_check(spec, pkg_dir: Path, rep) -> None:
    try:
        sys.path.insert(0, str(REPO / "verify"))
        import stfs_pkg as pkg
    except Exception as e:
        rep.note("跳过系统头前置检查（无法导入 stfs_pkg：%s）" % e)
        return
    for name in spec.uefi_sources:
        p = pkg_dir / name
        if not p.is_file():
            rep.fail("UEFI 源不存在：%s" % name)
            continue
        bad = pkg.find_system_includes(p.read_text(encoding="utf-8", errors="replace"))
        if bad:
            rep.fail("%s（freestanding）包含系统头（Linux/UEFI 会 file not found）：\n    %s"
                     % (name, "\n    ".join(bad)))
        else:
            rep.ok("%s 未包含系统头（freestanding 前置）" % name)


class Reporter:
    def __init__(self):
        self.failures: list[str] = []
        self.ok_n = 0

    def ok(self, msg):
        self.ok_n += 1
        print("  OK   %s" % msg)

    def fail(self, msg):
        self.failures.append(msg)
        print("  FAIL %s" % msg)

    def note(self, msg):
        print("  NOTE %s" % msg)

    def skip(self, msg):
        print("  SKIP %s" % msg)


def plan_commands(spec, pkg_dir: Path, api: Path, outdir: Path, tc: Toolchain, werror: bool, verbose: bool) -> None:
    inc = inc_flags(spec, pkg_dir, api)
    cf = cflags(werror)
    bdir = outdir / spec.name
    print("  [plan] 包目录   : %s" % rel(pkg_dir))
    print("  [plan] 实现源   : %s" % ", ".join(spec.sources))
    print("  [plan] 测试源   : %s" % ", ".join(spec.tests))
    if spec.link_only:
        print("  [plan] link_only: %s" % ", ".join(spec.link_only))
    if spec.uefi_sources:
        print("  [plan] uefi 源  : %s（阶段 4：Linux 无 zig ⇒ 跳过编译，只做系统头前置检查）"
              % ", ".join(spec.uefi_sources))
    print("  [plan] 产物目录 : %s" % bdir)
    for s in spec.sources[:3]:
        print("  [plan]   %s %s %s -c %s -o %s" % (
            tc.cc, " ".join(cf), " ".join(inc), rel(pkg_dir / s),
            (bdir / (s.replace(".c", ".o"))).name))
    if len(spec.sources) > 3:
        print("  [plan]   ...（其余 %d 个源同形）" % (len(spec.sources) - 3))
    print("  [plan]   %s %s %s %s -o %s" % (
        tc.cc, " ".join(cf), " ".join(inc),
        " ".join(str(pkg_dir / t) for t in spec.tests) + " <本轮 obj 与 link_only 源>",
        bdir / ("stfs_%s_test" % spec.ac_prefix.lower().replace("-", ""))))


def scan_alloc_symbols(tc: Toolchain, built: dict, rep) -> None:
    """分配器符号扫描：**nm 失败绝不是"没有分配器符号"**。

    fail-open 现场：只取 stdout、不看 returncode。nm 崩了/不存在时 stdout 为空 ⇒ 集合为空 ⇒
    报"未出现分配器符号"的绿。这里改成：对象缺失/为空、nm 非零退出、nm 输出不可解析都算红。
    """
    alloc_hits = 0
    nm_broken = 0
    for name, obj in sorted(built.items()):
        if not obj.is_file() or obj.stat().st_size == 0:
            rep.fail("目标文件缺失或为空，无法判分配器符号：%s" % name)
            nm_broken += 1
            continue
        r = _run([tc.nm, "-u", str(obj)])
        if r.returncode != 0:
            rep.fail("nm 执行失败（rc=%d，nm=%s，对象=%s）：%s"
                     % (r.returncode, tc.nm, name,
                        ((r.stderr or "") + (r.stdout or "")).strip()[:400] or "(无输出)"))
            nm_broken += 1
            continue
        syms = set()
        for line in (r.stdout or "").splitlines():
            tok = line.strip().split()[-1] if line.strip() else ""
            if tok:
                syms.add(tok.split("@")[0])
        bad = sorted(syms & ALLOC_SYMS)
        if bad:
            alloc_hits += 1
            rep.fail("含分配器符号 %s：%s" % (", ".join(bad), name))
    if alloc_hits == 0 and nm_broken == 0:
        rep.ok("%d 个实现目标文件均未出现分配器符号（nm 全部成功）" % len(built))


def build_one(spec, pkg_dir: Path, api: Path, outdir: Path, tc: Toolchain, run_tests: bool,
              werror: bool, rep: Reporter, verbose: bool) -> None:
    inc = inc_flags(spec, pkg_dir, api)
    cf = cflags(werror)
    bdir = outdir / spec.name
    bdir.mkdir(parents=True, exist_ok=True)
    print("\n=== [1/5] 实现源编译（%s %s） ===" % (tc.cc, " ".join(cf)))
    objs: list[Path] = []
    built: dict[str, Path] = {}
    for s in spec.sources:
        obj = bdir / (s.replace("/", "_").replace(".c", ".o"))
        cmd = [tc.cc, *cf, *inc, "-c", str(pkg_dir / s), "-o", str(obj)]
        t0 = time.time()
        r = _run(cmd)
        if r.returncode == 0:
            rep.ok("%s (%.2fs)" % (s, time.time() - t0))
            objs.append(obj)
            built[s] = obj
        else:
            rep.fail("%s\n%s" % (s, (r.stdout or "") + (r.stderr or "")))
            if verbose:
                print("    cmd:", " ".join(cmd))

    print("\n=== [2/5] 测试链接 ===")
    exe = bdir / ("stfs_%s_test" % spec.ac_prefix.lower().replace("-", ""))
    linked_ok = False
    # ★ 先删上一轮遗留的可执行文件：否则本轮链接失败时会跑到"上次的 exe"，
    #   把上一轮的绿冒充成这一轮的结果（典型的 stale-green 洞）。
    try:
        exe.unlink()
    except FileNotFoundError:
        pass
    if not rep.failures:
        link_only = [str((REPO / p).resolve()) for p in spec.link_only]
        cmd = [tc.cc, *cf, *inc, "-o", str(exe),
               *[str(pkg_dir / t) for t in spec.tests], *[str(o) for o in objs], *link_only]
        r = _run(cmd)
        if r.returncode == 0 and exe.exists():
            linked_ok = True
            rep.ok(exe.name)
        else:
            rep.fail("测试链接失败\n%s" % ((r.stdout or "") + (r.stderr or "")))
    else:
        rep.skip("阶段 1 已红 ⇒ 不链接")
        return

    print("\n=== [3/5] 运行验收测试 ===")
    if run_tests and not linked_ok:
        rep.skip("本次链接失败 ⇒ 不运行（旧 exe 已删除，绝不冒充本轮）")
        run_tests = False
    elif run_tests and not exe.exists():
        rep.skip("链接声称成功但 exe 不存在 ⇒ 不运行")
        run_tests = False
    if run_tests:
        r = _run([str(exe)], cwd=bdir, timeout=600)
        out = (r.stdout or "") + (r.stderr or "")
        if out.strip():
            print(out.rstrip())
        if r.returncode != 0:
            rep.fail("测试退出码 %d" % r.returncode)
        else:
            rep.ok("测试 rc=0")
        if spec.ac_markers_required:
            missing = [f"{spec.ac_prefix}.{n}" for n in range(spec.ac_first, spec.ac_last + 1)
                       if not re.search(rf"{re.escape(spec.ac_prefix)}\.{n}\b", out)]
            if missing:
                rep.fail("测试输出缺少逐条 AC 标记：%s" % ", ".join(missing))
            else:
                rep.ok("AC 标记齐全（%s.%d~%d）" % (spec.ac_prefix, spec.ac_first, spec.ac_last))
    elif exe.exists():
        rep.skip("--run 未给 ⇒ 不执行测试二进制")

    print("\n=== [4/5] 静态扫描（分配器符号 / assert / 声明文件） ===")
    scan_alloc_symbols(tc, built, rep)
    skipped = [n for n in spec.sources if n not in built]
    if skipped:
        rep.note("本阶段未扫（阶段 1 已红）：" + ", ".join(skipped))

    hits = []
    for name in [*spec.sources, *spec.headers]:
        p = pkg_dir / name
        if not p.is_file():
            continue
        for lineno, line in enumerate(p.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            if "assert" in line:
                hits.append(f"{name}:{lineno}")
    if hits:
        rep.fail("源码含大小写敏感 assert: " + "; ".join(hits[:20]))
    else:
        rep.ok("实现源码 assert 扫描为空")
    check_declared_files(spec, pkg_dir, rep)
    sys_include_check(spec, pkg_dir, rep)

    print("\n=== [5/5] 头文件 C11 / C++17 双编译 ===")
    body = "".join('#include "%s"\n' % h for h in spec.headers)
    hc = bdir / "hdr_check.c"
    hcpp = bdir / "hdr_check.cpp"
    hc.write_text(body + "int main(void) { return 0; }\n", encoding="ascii")
    hcpp.write_text(body + "int main() { return 0; }\n", encoding="ascii")
    r = _run([tc.cc, *cf, *inc, "-c", str(hc), "-o", str(bdir / "hdr_check_c.o")])
    if r.returncode == 0:
        rep.ok("C11 编译头文件")
    else:
        rep.fail("C11 头文件编译失败\n%s" % ((r.stdout or "") + (r.stderr or "")))
    cxxf = ["-std=c++17", "-Wall", "-Wextra"] + (["-Werror"] if werror else [])
    r = _run([tc.cxx, *cxxf, *inc, "-c", str(hcpp), "-o", str(bdir / "hdr_check_cpp.o")])
    if r.returncode == 0:
        rep.ok("C++17 编译头文件")
    else:
        rep.fail("C++17 头文件编译失败\n%s" % ((r.stdout or "") + (r.stderr or "")))


def self_test(tc: Toolchain, outdir: Path) -> int:
    print("---- self-test：判据必须有牙（合成坏 TU / 坏测试，不碰包源码） ----")
    d = outdir / "_self_test"
    d.mkdir(parents=True, exist_ok=True)
    (d / "ok.c").write_text("int main(void){return 0;}\n", encoding="ascii")
    (d / "bad.c").write_text("int main(void){ return missing_symbol; }\n", encoding="ascii")
    bad_test = d / "bad_test.c"
    bad_test.write_text("int main(void){return 3;}\n", encoding="ascii")
    fails = 0
    r = _run([tc.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", str(d / "ok.c"), "-o", str(d / "ok")])
    if r.returncode != 0:
        print("  FAIL 合成好 TU 竟然编不过\n" + (r.stderr or ""))
        fails += 1
    else:
        print("  OK   合成好 TU 编译通过")
    r = _run([tc.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", str(d / "bad.c"), "-o", str(d / "bad")])
    if r.returncode == 0:
        print("  FAIL 合成坏 TU 竟然编过 ⇒ runner 判据无牙")
        fails += 1
    else:
        print("  OK   合成坏 TU 被判红（编译失败）")
    r = _run([tc.cc, "-std=c11", str(bad_test), "-o", str(d / "bad_test")])
    if r.returncode != 0:
        print("  FAIL 坏测试 TU 编不过，无法验证 rc 判据")
        fails += 1
    else:
        rr = _run([str(d / "bad_test")])
        if rr.returncode != 0:
            print("  OK   非零 rc 被判红（rc=%d）" % rr.returncode)
        else:
            print("  FAIL 非零 rc 竟被当成通过")
            fails += 1
    fails += self_test_nm(tc, outdir)
    fails += self_test_stale_exe(tc, outdir)
    return 1 if fails else 0


def self_test_nm(tc: Toolchain, outdir: Path) -> int:
    """坏 nm：必须红，绝不能因 stdout 为空就报"无分配器符号"。"""
    d = outdir / "_self_test_nm"
    d.mkdir(parents=True, exist_ok=True)
    src = d / "impl.c"
    src.write_text("int stfs_selftest_impl(void){return 0;}\n", encoding="ascii")
    obj = d / "impl.o"
    r = _run([tc.cc, "-std=c11", "-c", str(src), "-o", str(obj)])
    if r.returncode != 0:
        print("  FAIL 坏-nm 用例的前置编译失败")
        return 1
    broken = Toolchain(nm="/bin/false", cc=tc.cc, cxx=tc.cxx, cc_ver="", cxx_ver="")
    rep = Reporter()
    print("  -- 坏 nm 用例（nm=/bin/false，stdout 为空）--")
    scan_alloc_symbols(broken, {"impl.c": obj}, rep)
    if rep.failures:
        print("  OK   nm 失败被判红（%d 条），不再假报无分配器符号" % len(rep.failures))
        return 0
    print("  FAIL nm 失败竟被当成'无分配器符号'绿")
    return 1


def self_test_stale_exe(tc: Toolchain, outdir: Path) -> int:
    """旧 exe：本轮链接失败时，绝不能执行上一轮遗留的可执行文件。"""
    import types
    base = outdir / "_self_test_stale"
    (base / "pkg").mkdir(parents=True, exist_ok=True)
    pkg_dir = base / "pkg"
    (pkg_dir / "impl.c").write_text("int stfs_selftest_impl2(void){return 0;}\n", encoding="ascii")
    (pkg_dir / "test_bad.c").write_text(
        "int stfs_selftest_missing_symbol(void);\n"
        "int main(void){ return stfs_selftest_missing_symbol(); }\n", encoding="ascii")
    spec = types.SimpleNamespace(name="_self_test_stale_pkg", sources=["impl.c"], headers=[],
                                 tests=["test_bad.c"], includes=[], link_only=[],
                                 uefi_sources=[], ac_prefix="AC-99", ac_first=1, ac_last=1,
                                 ac_markers_required=False, lib_targets=[])
    bdir = outdir / spec.name
    bdir.mkdir(parents=True, exist_ok=True)
    exe = bdir / "stfs_ac99_test"
    marker = bdir / "STALE_EXE_RAN"
    try:
        marker.unlink()
    except FileNotFoundError:
        pass
    # 造一个"上一轮"的可执行文件：一跑就会留下 marker（本轮若误跑旧 exe，marker 必然出现）
    stale_src = base / "stale.c"
    stale_src.write_text('#include <stdio.h>\n'
                         'int main(void){ FILE *f=fopen("%s","w"); if(f){fputs("ran",f);fclose(f);} return 0; }\n'
                         % marker.as_posix(), encoding="ascii")
    r = _run([tc.cc, "-std=c11", str(stale_src), "-o", str(exe)])
    if r.returncode != 0:
        print("  FAIL 旧-exe 用例的桩编译失败")
        return 1
    rep = Reporter()
    print("  -- 旧 exe 用例（预置会写 marker 的旧可执行文件 + 本轮测试链接必失败）--")
    build_one(spec, pkg_dir, find_api(), outdir, tc, True, True, rep, False)
    if marker.exists():
        print("  FAIL 链接失败后仍执行了旧 exe（stale-green 洞）")
        return 1
    if not rep.failures:
        print("  FAIL 链接失败竟未报红")
        return 1
    print("  OK   链接失败被判红，且旧 exe 未被运行（无 marker）")
    return 0


class Tee:
    """把 print 同时写进控制台与日志文件（日志必须可留存，不只在终端）。"""

    def __init__(self, *streams):
        self.streams = [s for s in streams if s is not None]

    def write(self, s):
        for st in self.streams:
            st.write(s)
        return len(s)

    def flush(self):
        for st in self.streams:
            st.flush()

    def isatty(self):
        return False


def setup_log(logdir: str | None):
    d = Path(logdir) if logdir else Path("/mnt/f/Workspace/.tools/linux-core-check/logs")
    d = d.expanduser()
    if not d.is_absolute():
        d = REPO / d
    d = d.resolve()
    repo = REPO.resolve()
    if d == repo or repo in d.parents:
        raise HarnessError("日志目录 %s 落在 repo 内部；请给外部目录" % d)
    try:
        d.mkdir(parents=True, exist_ok=True)
        f = (d / ("linux_core_%s.log" % datetime.now().strftime("%Y%m%d_%H%M%S")))
        return f, open(f, "w", encoding="utf-8")
    except OSError as e:
        fallback = Path("/tmp/stfs-linux-core/logs")
        fallback.mkdir(parents=True, exist_ok=True)
        f = fallback / ("linux_core_%s.log" % datetime.now().strftime("%Y%m%d_%H%M%S"))
        return f, open(f, "w", encoding="utf-8")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--run", action="store_true", help="真编译/链接/运行（默认只 plan）")
    ap.add_argument("--packages", default=",".join(DEFAULT_PKGS))
    ap.add_argument("--outdir", default="", help="产物目录（默认 /tmp/stfs-linux-core；禁 repo 内部）")
    ap.add_argument("--cc", default="")
    ap.add_argument("--cxx", default="")
    ap.add_argument("--no-werror", action="store_true",
                    help="仅诊断：去掉 -Werror；该次运行永不判绿（退出码 2）")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--logdir", default="", help="日志目录（默认 /mnt/f/Workspace/.tools/linux-core-check/logs）")
    a = ap.parse_args()

    try:
        log_path, log_f = setup_log(a.logdir or None)
    except (HarnessError, OSError) as e:
        print("[log] FAIL %s" % e)
        return 2
    orig_out, orig_err = sys.stdout, sys.stderr
    sys.stdout = Tee(orig_out, log_f)
    sys.stderr = Tee(orig_err, log_f)
    try:
        rc = _main_body(a)
    finally:
        sys.stdout, sys.stderr = orig_out, orig_err
        log_f.flush()
        log_f.close()
    print("[log] %s" % log_path)
    return rc


def _main_body(a) -> int:
    try:
        tc = detect_toolchain(a)
    except HarnessError as e:
        print("[toolchain] FAIL %s" % e)
        return 2
    print("[toolchain] CC  = %s (%s)" % (tc.cc, tc.cc_ver))
    print("[toolchain] CXX = %s (%s)" % (tc.cxx, tc.cxx_ver))
    print("[toolchain] NM  = %s" % tc.nm)
    print("[host] %s  python=%s" % (os.uname().sysname if hasattr(os, "uname") else "?",
                                    sys.version.split()[0]))

    api = find_api()
    if api is None:
        print("[api] FAIL 找不到 stfs.h（STFS_API_DIR / repo/fs-api-design）")
        return 2
    print("[api] %s" % api)

    try:
        outdir = resolve_outdir(a.outdir)
    except HarnessError as e:
        print("[outdir] FAIL %s" % e)
        return 2
    outdir.mkdir(parents=True, exist_ok=True)
    print("[outdir] %s" % outdir)

    if a.self_test:
        return self_test(tc, outdir)

    codes = [c.strip() for c in a.packages.split(",") if c.strip()]
    results = []
    for code in codes:
        try:
            pkg_dir = pkg_dir_for(code)
            spec = load_spec(pkg_dir)
        except HarnessError as e:
            print("\n===== [%s] FAIL %s" % (code, e))
            results.append((code, 1, 0))
            continue
        print("\n" + "=" * 78)
        print("包 %s   (AC %s.%d~%d%s)" % (spec.name, spec.ac_prefix, spec.ac_first, spec.ac_last,
                                          "，要求逐条标记" if spec.ac_markers_required else ""))
        rep = Reporter()
        try:
            if a.run:
                build_one(spec, pkg_dir, api, outdir, tc, True, not a.no_werror, rep, a.verbose)
            else:
                plan_commands(spec, pkg_dir, api, outdir, tc, not a.no_werror, a.verbose)
                check_declared_files(spec, pkg_dir, rep)
                inc_flags(spec, pkg_dir, api)
                sys_include_check(spec, pkg_dir, rep)
                rep.skip("阶段 1/2/3/5 需 --run；阶段 4/4b（UEFI/交叉/库产物）需 zig，本 runner 不覆盖")
        except HarnessError as e:
            rep.fail(str(e))
        results.append((code, len(rep.failures), rep.ok_n))

    print("\n===== 汇总 =====")
    bad = 0
    for code, nf, nok in results:
        if a.run:
            state = "PASS" if nf == 0 else "FAIL(%d)" % nf
        else:
            state = "PLAN-OK" if nf == 0 else "PLAN-FAIL(%d)" % nf
        bad += 1 if nf else 0
        print("  %-4s %-14s ok=%d" % (code, state, nok))
    if not a.run:
        print("[mode] plan（未编译）；加 --run 执行阶段 1/2/3/5")
        print("[acceptance] plan 通过只表示 SPEC/文件/头文件前置成立，**不是**验收结论")
    print("[scope] 阶段 4/4b（UEFI freestanding / 交叉目标 / 跨系统库产物）需 zig，本 runner 不覆盖，"
          "不等于整门通过")
    if a.keep:
        print("[keep] 产物保留在 %s" % outdir)
    if a.no_werror:
        # 诊断模式：-Werror 被去掉，编译通过不代表验收通过 —— 永不判绿。
        print("[verdict] DIAG  -Werror 已禁用（--no-werror），本次结果**不是验收结论**，退出码 2")
        return 2
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
