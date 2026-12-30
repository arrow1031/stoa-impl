#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
run_all.py — 实现侧聚合验收入口
============================================================================
先做**跨包前置校验**（`verify/check_deps.py`：每源一个所有者、link_only 合法、
聚合去重后无重复符号），再遍历仓库根下的实现包目录（命名：`<包号>-<名称>`，
包号如 `20` / `A0` / `B0`），逐个运行该包自己的 `build.py`，最后汇总。

顺序是有意的：包级测试各自成二进制，**永远看不出**两个包重复编译同一个源
（聚合时才会炸成 `multiple definition`）。所以依赖权属必须先过，再谈逐包。

用法：
    python verify/run_all.py [--skip-tests] [--no-clean] [--no-link-smoke]

新增一个实现包时**不需要改本文件**：目录名匹配即自动纳入。
"""

import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import stfs_pkg as _pkg  # noqa: E402  —— 实现包发现的唯一权威（iter_pkg_dirs / is_pkg_dir）

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:  # pragma: no cover
    pass


def dep_check(link_smoke: bool) -> int:
    """前置阶段：跨包依赖权属与重复编译封口校验。"""
    script = Path(__file__).resolve().parent / "check_deps.py"
    if not script.exists():
        print("!! 找不到 verify/check_deps.py —— 跳过往返校验")
        return 0
    cmd = [sys.executable, str(script)]
    if link_smoke:
        cmd.append("--link-smoke")
    print("########## 前置：依赖权属与重复编译校验 ##########")
    return subprocess.run(cmd).returncode


def joint_exercise(skip_tests: bool) -> int:
    """
    末置阶段：环节1 合练（20+30+40）。

    为什么放在逐包之后：包级测试各自成二进制，**永远看不出**"40 读到的 != 20 写下的"
    这类跨包事实；合练把三个包链进同一个二进制、在同一份夹具镜像上断言。
    `--skip-tests` 时仍做合练的**构建**（编译链接一次），只跳过运行。
    """
    script = Path(__file__).resolve().parent / "joint" / "run_joint.py"
    if not script.exists():
        # 与 check_deps.py D 段同一条纪律：**要求了却没做，不许静默跳过**
        # （合练是环节1 的验收面之一；缺基座等于验收缺失，必须红）
        # 见 COORDINATION.md §7 #5（30 流请求底层落地）
        print("!! 找不到 verify/joint/run_joint.py —— 合练基座缺失，视为验收失败")
        return 1
    cmd = [sys.executable, str(script), "--clean"]
    print("\n########## 合练：环节1（20+30+40） ##########")
    if skip_tests:
        # 合练目前只有"构建+运行"一条路径；--skip-tests 时不做，避免误报
        print("（--skip-tests：跳过合练运行）")
        return 0
    return subprocess.run(cmd).returncode


def image_e2e(skip_tests: bool) -> int:
    """
    末置阶段：L1 —— **真实镜像文件**上的端到端（`verify/image_e2e.py`）。

    为什么在合练之后再跑一遍同类链路：合练跑的是**内存夹具**，
    本阶段把它换成**真实常规文件**（20 的用户态文件设备 → 30 → 40 格式化/只读挂载 → 50 定位），
    并额外证明"只读路径零写"（镜像 SHA-256 前后相同）——这是虚拟机测试（L2）的直接前置。
    缺脚本即失败（同合练一条纪律：**要求了却没做，不许静默跳过**）。
    """
    script = Path(__file__).resolve().parent / "image_e2e.py"
    if not script.exists():
        print("!! 找不到 verify/image_e2e.py —— L1 真实镜像端到端缺失，视为验收失败")
        return 1
    print("\n########## L1：真实镜像端到端（20+30+40+50） ##########")
    if skip_tests:
        print("（--skip-tests：跳过 L1 运行）")
        return 0
    return subprocess.run([sys.executable, str(script)], cwd=str(ROOT)).returncode


def guard_checks() -> int:
    """前置：机械判据（硬红四条 + 变异自测）。

    为什么把 --selftest 也放进门禁：判据本身也要被判据验 —— 删掉判据/锚点漂移时必须红。
    为什么 memcpy 也升级为硬红（2026-11-10）：两处假红已由**本地判据**消掉
    （`verify/joint/joint_main.c` 的 `case_j6a_object_crc_reported` 加了
     `cluster_size <= sizeof(g_j6a_cluster)` 的入口先决条件），全仓命中 0；
    假红的成因也已在脚本里做成回归自测（0x08 控制字节 / 下标误当声明 / 跨行 / 弱判据窗口）。
    `selftest_memcpy_bounds.py` 是 memcpy 判据的变异自测（无判据必红、有判据必绿）。
    """
    print("########## 前置：机械判据（三元同值 / close 返回值 / 统一出口 / memcpy 边界） ##########")
    rc = 0
    hard = [
        "check_ternary_same_literals.py",
        "check_void_close.py",
        "check_vol_release_single_exit.py",
        "check_comment_hazards.py",
        # task-113：旁路形状判据。每条命中都必须有归属与理由（verify/bypass-whitelist.txt），
        # 白名单条数与实测不等、或互译条目没写 os-nav 注释，同样红 —— 台账写进 docs 不算数，
        # 判据必须跟着代码走。变异自证见 --selftest（六条变异必须红/绿如预期）。
        "bypass_shapes.py",
    ]
    # 旁路判据的盲区必须**可见**（Lead 2026-12-16 裁定）：它不扫 verify/，于是 verify/ 里
    # 新增的设备路径/盘上魔数不会被判据抓住 —— 那件事只能由评审的人来兜。印在门禁输出里，
    # 是为了让「盲区」出现在每个人眼前，而不是留在脚本头里当注释。
    BYPASS_BLIND_SPOT = ("  [盲区] 旁路判据不扫 verify/（检测器与变异自测本身就写着设备路径/魔数）："
                         "verify/ 里新增的设备路径或盘上魔数，必须由评审时人工确认")
    for name in hard:
        script = Path(__file__).resolve().parent / name
        print(f"--- {name}（硬红）---")
        if not script.exists():
            print(f"!! 找不到 {name} —— 判据缺失，视为失败")
            rc = 1
            continue
        if subprocess.run([sys.executable, str(script)]).returncode != 0:
            rc = 1
        print(f"--- {name} --selftest（变异必须命中）---")
        if subprocess.run([sys.executable, str(script), "--selftest"], cwd=str(ROOT)).returncode != 0:
            rc = 1
        if name == "bypass_shapes.py":
            print(BYPASS_BLIND_SPOT)
    # memcpy 边界：硬红 + 控制字节自检 + 变异自测（三样缺一即红）。
    # 三段分开跑而不是塞进 hard：本脚本的 --selftest 只做控制字节自检，
    # 变异自测在独立文件 selftest_memcpy_bounds.py 里（两者都要跑）。
    memcpy_pairs = [
        ("check_memcpy_bounds.py", []),
        ("check_memcpy_bounds.py", ["--selfcheck"]),
        ("selftest_memcpy_bounds.py", []),
    ]
    for name, extra in memcpy_pairs:
        script = Path(__file__).resolve().parent / name
        label = name + (" " + " ".join(extra) if extra else "")
        print(f"--- {label}（硬红）---")
        if not script.exists():
            print(f"!! 找不到 {label} —— 判据缺失，视为失败")
            rc = 1
            continue
        if subprocess.run([sys.executable, str(script), *extra], cwd=str(ROOT)).returncode != 0:
            rc = 1
    return rc


def main() -> int:
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--skip-tests", action="store_true",
                    help="只编译与静态检查，不运行验收测试")
    ap.add_argument("--no-clean", action="store_true",
                    help="不清理包内 build/ 目录")
    ap.add_argument("--skip-freeze", action="store_true",
                    help="跳过逐包冻结前核验（调试用；CI 不得使用）")
    ap.add_argument("--no-link-smoke", action="store_true",
                    help="跳过合并链接冒烟（前置校验仍做静态部分）")
    args = ap.parse_args()

    rc = dep_check(link_smoke=not args.no_link_smoke)
    if rc != 0:
        print("\n前置校验失败：依赖权属/重复编译存在问题，先修它再逐包构建。")
        return rc

    rc = guard_checks()
    if rc != 0:
        print("\n机械判据失败（三元同值 / close 返回值 / 统一出口 或它们的变异自测）—— 先修它再谈构建。")
        return rc

    pkgs = _pkg.iter_pkg_dirs(ROOT)
    if not pkgs:
        print(f"未在 {ROOT} 发现实现包目录（命名应为 `<包号>-<名称>`）")
        return 1

    # ★L5（RETRO-PROJECT §7）：README 推荐的入口 run_all.py **压根不调 verify_freeze.py**
    #   —— 于是"冻结前机械核验"这条闸门在推荐路径上形同不存在。这里逐包先跑冻结核验，
    #   它失败就当成该包失败（不静默跳过；缺脚本同样视为失败）。
    freeze_results: list[tuple[str, str]] = []
    if not getattr(args, "skip_freeze", False):
        for pkg in pkgs:
            fz = pkg / "verify_freeze.py"
            print()
            print(f"########## {pkg.name}：冻结前核验 ##########")
            if not fz.exists():
                print("!! 缺少 verify_freeze.py —— 冻结核验缺失，视为失败")
                freeze_results.append((pkg.name, "fail(no-freeze)"))
                continue
            rc = subprocess.run([sys.executable, str(fz)]).returncode
            freeze_results.append((pkg.name, "pass" if rc == 0 else f"fail({rc})"))

    results: list[tuple[str, str]] = []
    for pkg in pkgs:
        script = pkg / "build.py"
        if not script.exists():
            print(f"\n########## {pkg.name}：无 build.py，跳过 ##########")
            results.append((pkg.name, "skip"))
            continue
        cmd = [sys.executable, str(script)]
        if not args.no_clean:
            cmd.append("--clean")
        if args.skip_tests:
            cmd.append("--skip-tests")
        print(f"\n########## {pkg.name} ##########")
        rc = subprocess.run(cmd).returncode
        results.append((pkg.name, "pass" if rc == 0 else f"fail({rc})"))

    # ★容量上限覆盖：把"零引用常量"（= 从没被执行过的代码路径）列在闸门输出里。
    #   今晚真盘崩溃就出自这里（MAP_MAX_RUNS 128 段边界全仓无 >4 MiB 用例）。
    #   暂不判红（那是制造假红），先让它**每次可见**；--strict 模式留给未来接门禁。
    try:
        _cc = subprocess.run([sys.executable, str(Path(__file__).parent / "capacity_coverage.py")],
                             capture_output=True, text=True)
        _lines = [ln for ln in (_cc.stdout or "").splitlines() if "零引用清单" in ln or ln.strip().startswith("- ")]
        print("\n================ 容量上限覆盖（零引用 = 从未被执行过的路径）================")
        for _ln in _lines[-40:]:
            print("  " + _ln.strip())
    except Exception as _e:
        print("\n（容量上限覆盖扫描跳过：%s）" % _e)

    # ★L5：把"没有逐条 AC 证据"的包**显式列在闸门输出里**（不改红、也不留默认关的白洞）。
    _not_covered = []
    for pkg in pkgs:
        _b = pkg / "build.py"
        if not _b.exists():
            continue
        try:
            _ns = {"__name__": "_spec_only", "__file__": str(_b)}
            exec(compile(_b.read_text(encoding="utf-8"), str(_b), "exec"), _ns)
            _spec = _ns.get("SPEC")
            if _spec is not None and not getattr(_spec, "ac_markers_required", False):
                _not_covered.append(pkg.name)
        except Exception:
            _not_covered.append(pkg.name + "(spec-读不出)")
    print("\n================ 逐条 AC 证据覆盖 ================")
    for _n in _not_covered:
        print("  [not-covered] %s：ac_markers_required=false"
              "（测试未逐条打印 AC 标记 ⇒ 缺逐条 AC 证据，属已知缺口）" % _n)
    if not _not_covered:
        print("  （全部包都已开启逐条 AC 标记核对）")
    if freeze_results:
        print("\n================ 冻结前核验汇总 ================")
        for name, status in freeze_results:
            print(f"  {name:<24} {status}")
        _fz_bad = [n for n, s in freeze_results if s.startswith("fail")]
        if _fz_bad:
            print(f"\n{len(_fz_bad)} 个包冻结前核验失败：" + ", ".join(_fz_bad))
            return 1
    print("\n================ 汇总 ================")
    for name, status in results:
        print(f"  {name:<24} {status}")
    failed = [n for n, s in results if s.startswith("fail")]
    if failed:
        print(f"\n{len(failed)} 个包失败：" + ", ".join(failed))
        return 1
    print("\n全部包通过")

    rc = joint_exercise(args.skip_tests)
    if rc != 0:
        print("\n合练未通过（跨包不变量或异常路径）")
        return rc
    print("合练通过")

    rc = image_e2e(args.skip_tests)
    if rc != 0:
        print("\nL1 真实镜像端到端未通过")
        return rc
    print("L1 真实镜像端到端通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
