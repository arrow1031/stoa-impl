#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""StFS Linux 薄层 —— 可编判据（在 Linux 上一键跑；含**两段式负对照**）

设计口径（AUDIT-LINUX.md:271 L8）：
  1. 环境不具备 => exit 2。**不许**把"没跑"当 PASS。
  2. 正向编译成功还不够：必须再做负对照 —— 副本未注入时**必须**编过（2a），
     注入语法错误后**必须**编不过（2b）。2a 不成立 => 不给 PASS（否则是"因为找不到头文件"
     造成的假有牙）。
  3. 每一层都打印它证明了什么 / 没证明什么。

用法：
  python3 verify/build_check.py
  KDIR=/usr/src/linux-headers-6.1.0-13-amd64 python3 verify/build_check.py

退出码：0 = 全绿；1 = 有红；2 = 环境不具备（既不是绿也不是红）。

⚠️ **2026-11-12 起本脚本不再给结论**（T20 打通后）：模块必须带库对象才能链
（`libsrc.mk` + `lib_p*.c` 由 `verify/t20_build.sh` 生成并拷进模块目录），而本脚本不拷库源
⇒ 它的 `make modules` 段按构造只会停在 undefined 符号上，给出的红/绿**都是假的**。
⇒ 检测到 `libsrc.manifest` 有条目就明确 `exit 2` 并指路：
   正向 = `verify/t20_build.sh`；负对照 = `verify/negctl_kernel_hdr.sh`（打承重环）。
本脚本保留的价值：2a/2b 工装罐（证明「构建真的会失败」）+ 用户态 gcc -Werror 段。
"""
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见该文件头与 verify/check_selftest_tmp.py）
import sys as _sys
import pathlib as _pl
_root = _pl.Path(__file__).resolve()
while not (_root / "verify" / "_tmpdir.py").exists() and _root.parent != _root:
    _root = _root.parent
_sys.path.insert(0, str(_root / "verify"))
import _tmpdir

HERE = Path(__file__).resolve().parents[1]          # linux-driver/
REPO = HERE.parent
# 债务 D1 现为**四包**（20/30/40 + 50 的 journal.h，经 stfs_linux_health.c 进来）
DEPS = ["fs-api-design", "20-兼容层与安全路径", "30-存储抽象层", "40-元数据引擎", "50-日志体系与恢复"]

fail = 0


def ok(msg):
    print("  ok   " + msg)


def bad(msg):
    print("  FAIL " + msg)
    global fail
    fail += 1


def run(cmd, cwd=None, timeout=900):
    try:
        p = subprocess.run(cmd, cwd=str(cwd) if cwd else None,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=timeout)
        return p.returncode, p.stdout.decode("utf-8", "replace")
    except (OSError, subprocess.SubprocessError) as e:
        return 127, str(e)


def kdir_default():
    env = os.environ.get("KDIR")
    if env:
        return Path(env)
    return Path("/lib/modules/%s/build" % platform.release())


def main():
    kdir = kdir_default()
    print("==== 0. 环境探测 ====")
    if os.name != "posix":
        print("  SKIP: 当前不是 POSIX 宿主（%s）—— 本判据只能在 Linux 上跑" % os.name)
        print("  => 环境不具备，exit 2（这不是 PASS，也不是 FAIL）")
        return 2
    print("  KDIR = %s" % kdir)
    if not (kdir / "Makefile").exists():
        print("  SKIP: 没有内核树（%s/Makefile 不存在）" % kdir)
        print("  => 环境不具备，exit 2（这不是 PASS，也不是 FAIL）")
        return 2
    if not (REPO / "fs-api-design" / "stfs.h").exists():
        print("  SKIP: 找不到 fs-api-design/stfs.h（子模块没拉？）")
        return 2
    ok("内核树与公开 API 头都在")

    # T20 之后模块必须带库对象（libsrc.mk + lib_p*.c 由 t20_build.sh 生成）。
    # 本脚本不拷库源 ⇒ 下面的 make 段只会停在 undefined 符号上，红/绿都是假的。
    # 与其给假结论，不如明确拒绝并指路（口径见模块 docstring）。
    manifest = HERE / "libsrc.manifest"
    if manifest.exists():
        n_src = sum(1 for ln in manifest.read_text(encoding="utf-8").splitlines()
                    if ln.strip() and not ln.strip().startswith("#"))
        if n_src:
            print("  SKIP: libsrc.manifest 有 %d 条库源 ⇒ 模块必须带库对象才能链" % n_src)
            print("        本脚本不拷库源，make 段按构造只会停在 undefined 符号上。")
            print("  => 正向用 verify/t20_build.sh；负对照用 verify/negctl_kernel_hdr.sh")
            print("  => 环境/口径不具备，exit 2（这不是 PASS，也不是 FAIL）")
            return 2

    work = Path(_tmpdir.mk_tmpdir(prefix="stfs-buildcheck-"))
    print("  工作目录 %s" % work)

    print("==== 1. 正向编译 ====")
    rc, out = run(["make", "-C", str(kdir), "M=" + str(HERE), "modules"])
    if rc == 0:
        ok("make modules 成功")
    else:
        bad("make modules 失败（rc=%d），最后 20 行：" % rc)
        print("\n".join(out.splitlines()[-20:]))
    if (HERE / "stfs_linux.ko").exists():
        ok("产出 stfs_linux.ko")
    else:
        bad("没有 stfs_linux.ko")

    print("==== 2. 两段式负对照 ====")
    neg = work / "neg"
    neg.mkdir(parents=True, exist_ok=True)
    # Makefile 里的 -I 是相对 $src 的 ../<dep>：副本必须按同一布局解析得到依赖
    for d in DEPS:
        link = work / d
        if link.exists() or link.is_symlink():
            continue
        try:
            link.symlink_to(REPO / d, target_is_directory=True)
        except OSError as e:
            bad("无法建立依赖链接 %s: %s" % (d, e))
    shutil.copytree(HERE, neg, dirs_exist_ok=True,
                    ignore=shutil.ignore_patterns("*.o", "*.ko", "*.mod*", "build"))

    rc_a, out_a = run(["make", "-C", str(kdir), "M=" + str(neg), "modules"])
    if rc_a != 0:
        bad("2a 副本（未注入）编译失败 => 负对照无法成立，本次不给 PASS")
        print("\n".join(out_a.splitlines()[-15:]))
    else:
        ok("2a 副本（未注入）编译成功 —— 布局可用")
        with open(neg / "stfs_linux_dev.c", "a", encoding="utf-8") as f:
            f.write("\nint stfs_neg_control( = 0;\n")
        rc_b, out_b = run(["make", "-C", str(kdir), "M=" + str(neg), "modules"])
        if rc_b != 0:
            ok("2b 负对照：注入错误后编译失败（判据有区分力）")
        else:
            bad("2b 负对照：注入语法错误竟然编过 => 本脚本无牙，结果不可信")

    print("==== 3. 用户态转译表（gcc 版，等价于 MSVC 那一轮）====")
    if shutil.which("gcc"):
        exe = work / "test_errno_map"
        rc, out = run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                       "-I", str(REPO / "fs-api-design"), "-I", str(HERE / "usermode"),
                       str(HERE / "usermode" / "stfs_errno_map.c"),
                       str(HERE / "usermode" / "test_errno_map.c"),
                       "-o", str(exe)])
        if rc == 0:
            ok("用户态转译表编译通过（-Werror）")
            rc2, out2 = run([str(exe)])
            if rc2 == 0:
                ok("用户态判据运行 PASS")
            else:
                bad("用户态判据运行 FAILED")
                print("\n".join(out2.splitlines()[-15:]))
        else:
            bad("用户态转译表编译失败")
            print("\n".join(out.splitlines()[-20:]))
    else:
        print("  SKIP: 没有 gcc")

    print("==== 4. 静态判据 ====")
    if shutil.which("python3") or shutil.which("python"):
        py = shutil.which("python3") or shutil.which("python")
        rc, out = run([py, str(HERE / "verify" / "static_check.py"), "--self-test"], cwd=HERE)
        if rc == 0:
            ok("static_check --self-test 通过")
        else:
            bad("static_check --self-test 失败")
            print("\n".join(out.splitlines()[-20:]))
    else:
        print("  SKIP: 没有 python")

    # 收尾：清掉工作树里的构建产物（别把 .ko/.o 留在仓库里）
    run(["make", "-C", str(kdir), "M=" + str(HERE), "clean"])

    print("")
    print("结果：%s（fails=%d）" % ("PASS" if fail == 0 else "FAILED", fail))
    print("注：本脚本证明「能编 + 判据有牙」，**不证明**能挂载（挂载判据见 verify/selftest.sh）。")
    return 0 if fail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())