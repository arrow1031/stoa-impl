#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_tool_freshness.py —— 门禁用的**预编译工具**是否比源码新（"我测的是哪份代码"）。

为什么必须有（Lead 2026-11-13 实测）：`verify/pack_e2e.py` 跑 `tools/build/stfs_use.exe`，
而那个 exe 是 **11-10 22:46** 编的、`40-元数据引擎/file.c` 是 **11-13 01:30** ⇒ **旧 3 天**，
**这条门禁从来没测过当前源码**。一条"测旧二进制"的门禁比没有门禁更坏（给人"我验过了"的错觉）。

口径：产物 mtime 必须晚于它**链接闭包**里每个源文件（闭包取自工具自己的构建脚本 `--print-sources`）。
不满足 ⇒ **红**（不是跳过、不是警告）。判据只读：**重编由人做**。

补一条（2026-12-14）：**门禁引用了、但登记表里没有的产物 ⇒ 红**。原来这里有一档
`UNBUILT`（"已知没有任何脚本产出它"）—— 那正是 fail-closed 不了的洞：条目本身让一个
没人产出、没人能判新鲜的产物**静默存在**（实例 `tools/build/stfs_physdisk.exe`：查实
无产出脚本、也无任何消费者，已连条目一起删）。现在没有"已知未登记"档：门禁引用到未
登记产物就红，要么登记 `TOOLS`（带 `script`+`rebuild`），要么删掉那个引用。

用法：
    python verify/check_tool_freshness.py               # 全部门禁工具的陈旧普查（有陈旧 ⇒ rc=1）
    python verify/check_tool_freshness.py --self-test    # 判据自检（造陈旧必须被抓）
"""
from __future__ import annotations

import argparse
import os
import re
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
# **自举**（与全仓同一写法，判据 `check_selftest_tmp.py` 强制）：
import pathlib as _pl
sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _fresh  # noqa: E402
import _tmpdir  # noqa: E402

#: 门禁会跑的预编译产物。**每项显式带构建脚本**（不许"猜 `build_<名字>.py`"）。
#:
#: 为什么必须显式（Lead 2026-11-13 抓到的实例）：`stfs_image.exe` 的构建脚本是**通用的** `tools/build.py`
#: （`tools/build.py:17` 用法注释 / `:107` 产出该产物），而 `tools/build_stfs_image.py` **根本不存在**。
#: 旧登记表靠"名字 → 猜脚本"生成判词，于是判据让人去跑一个**不存在的命令** ——
#: "把人卡在门口，还告诉他钥匙在抽屉里"。⇒ 判词里的命令**必须可执行**，由自检强制。
TOOLS = [
    {"exe": "tools/build/stfs_use.exe", "script": "tools/build_stfs_use.py",
     "rebuild": "python tools/build_stfs_use.py"},
    {"exe": "tools/build/d0_mkfs.exe", "script": "tools/build_d0_mkfs.py",
     "rebuild": "python tools/build_d0_mkfs.py"},
    # **注意**：通用脚本，不是 `build_stfs_image.py`（后者不存在）。
    {"exe": "tools/build/stfs_image.exe", "script": "tools/build.py",
     "rebuild": "python tools/build.py"},
    {"exe": "tools/build/api_write_probe.exe", "script": "tools/build_api_write_probe.py",
     "rebuild": "python tools/build_api_write_probe.py"},
    # 被 selftest_driver_rddedup.py 引用（真实 r4k 读序列的采集器）；脚本 tools/build_io_trace.py 存在。
    {"exe": "tools/build/stfs_io_trace.exe", "script": "tools/build_io_trace.py",
     "rebuild": "python tools/build_io_trace.py"},
]

#: 门禁脚本里对产物的引用形态（只扫 `verify/*.py`；`.md` 文档与自检样本不算引用）。
_REF_RE = re.compile(r"tools/build/([A-Za-z0-9_]+\.exe)")
SELF_NAME = "check_tool_freshness.py"


def referenced_but_unregistered(root: Path, registry=None) -> list[str]:
    """门禁引用了、但登记表没有的产物。

    为什么是这条（2026-12-14 现场）：门禁要跑某个 exe，就必须有人回答"它测的是哪份代码"。
    原来的答案是手写一行"未登记"——**写了也等于没判**。这里改成机械对账：门禁源码里出现
    的每个 `tools/build/*.exe` 都必须在 `TOOLS` 里，否则红。
    """
    reg = TOOLS if registry is None else registry
    registered = {item.get("exe") for item in reg}
    vdir = root / "verify"
    if not vdir.is_dir():
        return []
    probs: list[str] = []
    for py in sorted(vdir.glob("*.py")):
        if py.name == SELF_NAME:
            continue                     # 本文件里的路径是自检样本，不是真引用
        try:
            text = py.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for name in sorted({m.group(1) for m in _REF_RE.finditer(text)}):
            rel = f"tools/build/{name}"
            if rel not in registered:
                probs.append(f"{rel}：门禁 {py.name} 引用了它，但登记表没有（没有构建脚本登记 "
                             f"⇒ '它测的是哪份代码'没人回答；要么登记 TOOLS，要么删引用）")
    return probs


def registry_problems(root: Path, registry=None) -> list[str]:
    """登记表自身的毛病：**判词里出现的构建脚本必须存在**（否则判据给了错指令）。

    这是"判据测错对象"的另一面：不是测错代码，而是**给错命令** —— 一样会让人白跑。
    """
    reg = TOOLS if registry is None else registry
    probs: list[str] = []
    for item in reg:
        exe = item.get("exe", "?")
        script = item.get("script") or ""
        rebuild = item.get("rebuild") or ""
        if not script:
            probs.append(f"{exe}：登记缺 `script`（判词会给出无源命令）")
            continue
        if not (root / script).is_file():
            probs.append(f"{exe}：登记的构建脚本不存在：{script} ⇒ 判词会让人去跑不存在的命令")
        if not rebuild:
            probs.append(f"{exe}：登记缺 `rebuild`（判词里没有可执行命令）")
    return probs


def check_all(root: Path, verbose: bool = True) -> list[str]:
    bad: list[str] = []
    # ① 登记表自身的毛病（构建脚本不存在 ⇒ 判词会给出不可执行的命令）
    for msg in registry_problems(root):
        bad.append(msg)
        if verbose:
            print("  [红] 登记表：" + msg)
    # ② 门禁引用了、但没人登记的产物（"未登记"不再是可接受状态）
    for msg in referenced_but_unregistered(root):
        bad.append(msg)
        if verbose:
            print("  [红] " + msg)
    # ③ 逐个判新鲜度
    for item in TOOLS:
        tool_rel, script_rel, hint = item["exe"], item["script"], item["rebuild"]
        tool = root / tool_rel
        script = root / script_rel
        if not tool.exists():
            # 产物缺失**不**由本条判红（各门禁自己会 fail-closed 报"工具不存在"），
            # 这里只如实打印，避免"没构建过"被这条判据重复计红。
            if verbose:
                print(f"  --   {tool_rel}：产物不存在（请先 {hint}；使用它的门禁会自己 fail-closed）")
            continue
        why = _fresh.stale_reason_for_tool(tool, script, root, hint)
        if why:
            bad.append(why)
            if verbose:
                print("  [红] " + why)
        elif verbose:
            print(f"  OK   {tool_rel}：产物不早于链接闭包里的任何源文件")
    return bad


def self_test() -> int:
    ok_n = bad_n = 0

    def chk(cond: bool, label: str, detail: str = "") -> None:
        nonlocal ok_n, bad_n
        if cond:
            ok_n += 1
            print(f"  OK    {label}")
        else:
            bad_n += 1
            print(f"  FAIL  {label}  —— {detail}")

    d, why = _tmpdir.try_mk_tmpdir("fresh-check-")
    if d is None:
        return _tmpdir.report_unavailable("check_tool_freshness 自检", why)
    try:
        tool = d / "tool.exe"
        src = d / "src.c"
        tool.write_bytes(b"x")
        src.write_text("int x;\n", encoding="utf-8")
        # 源比产物**新** ⇒ 必须红（这就是 pack_e2e 现场）
        os.utime(tool, (time.time() - 3 * 86400, time.time() - 3 * 86400))
        msg = _fresh.stale_reason(tool, [src], "python tools/build_stfs_use.py", d)
        chk(msg is not None and "工具产物陈旧" in msg and "请先 python tools/build_stfs_use.py" in msg,
            "负对照：产物比源码旧 3 天 ⇒ 判红，判词带两边时间与重编命令", str(msg))
        # 产物比源**新** ⇒ 不红
        os.utime(tool, None)
        chk(_fresh.stale_reason(tool, [src], "hint", d) is None,
            "正例：产物不早于源码 ⇒ 不红（不误伤）")
        # 链接闭包里**有一个**源更新 ⇒ 也必须红（不是看"最新那个包"）
        src2 = d / "src2.c"
        src2.write_text("int y;\n", encoding="utf-8")
        future = time.time() + 60
        os.utime(src2, (future, future))
        chk(_fresh.stale_reason(tool, [src, src2], "hint", d) is not None,
            "负对照：闭包里**任一**源更新 ⇒ 红（不只看「最新那个包」）")
        # 产物缺失 ⇒ 判词说"缺失"，且本判据的普查不因此计红（由使用方 fail-closed）
        chk("缺失" in (_fresh.stale_reason(d / "nope.exe", [src], "hint", d) or ""),
            "负对照：产物缺失 ⇒ 判词明说缺失（不许静默当绿）")
        # ---- 登记表自检（Lead 2026-11-13）：判词里的构建脚本**必须存在** ----
        # 实例：`stfs_image` 的脚本是通用 `tools/build.py`，而旧登记表猜成 `build_stfs_image.py`
        # （不存在）⇒ 判词让人去跑一个不存在的命令。这条自检就是防"判据给错指令"。
        (d / "tools").mkdir()
        (d / "tools" / "build_real.py").write_text("print(1)\n", encoding="utf-8")
        good = [{"exe": "tools/build/x.exe", "script": "tools/build_real.py", "rebuild": "python tools/build_real.py"}]
        chk(registry_problems(d, good) == [],
            "正例：登记的构建脚本存在 ⇒ 登记表无毛病", str(registry_problems(d, good)))
        bad_reg = [{"exe": "tools/build/x.exe", "script": "tools/build_ghost.py",
                    "rebuild": "python tools/build_ghost.py"}]
        probs = registry_problems(d, bad_reg)
        chk(any("不存在" in x for x in probs),
            "负对照：登记的构建脚本不存在 ⇒ 红（判词不许给不可执行的命令）", str(probs))
        chk(any("缺 `rebuild`" in x for x in registry_problems(
                    d, [{"exe": "e", "script": "tools/build_real.py"}])),
            "负对照：登记缺 rebuild ⇒ 红（判词里没有可执行命令）")
        # ---- 门禁引用 vs 登记表（2026-12-14：`stfs_physdisk.exe` 那个"未登记"洞）----
        # 原来的答案是手写一行"未登记"——写了也等于没判。现在门禁源码里出现的每个
        # `tools/build/*.exe` 都必须在 TOOLS 里，否则红。
        (d / "verify").mkdir()
        (d / "verify" / "gate_x.py").write_text("EXE = 'tools/build/known.exe'\n", encoding="utf-8")
        reg = [{"exe": "tools/build/known.exe", "script": "tools/build_real.py",
                "rebuild": "python tools/build_real.py"}]
        chk(referenced_but_unregistered(d, reg) == [],
            "正例：门禁引用的产物都已登记 ⇒ 无问题", str(referenced_but_unregistered(d, reg)))
        (d / "verify" / "gate_y.py").write_text("EXE = 'tools/build/ghost.exe'\n", encoding="utf-8")
        got = referenced_but_unregistered(d, reg)
        chk(any("tools/build/ghost.exe" in x for x in got),
            "负对照：门禁引用了未登记产物 ⇒ 红（不许有'已知未登记'档）", str(got))
        (d / "verify" / SELF_NAME).write_text("X = 'tools/build/x.exe'\n", encoding="utf-8")
        chk(not any("x.exe" in x for x in referenced_but_unregistered(d, reg)),
            "正例：本文件里的自检样本路径不算门禁引用")
    finally:
        import shutil
        shutil.rmtree(d, ignore_errors=True)
    print(f"  —— check_tool_freshness 判据自检：通过 {ok_n}，失败 {bad_n}")
    return 0 if bad_n == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--root", default=str(REPO))
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    print("=== 门禁工具新鲜度（产物必须晚于它链接的每个源）===")
    bad = check_all(Path(a.root).resolve())
    if bad:
        print(f"\n=== 陈旧 {len(bad)} 项：请先重编（**重编由人做**，判据只读）===")
        return 1
    print("=== 全部新鲜：这一跑测的就是当前源码 ===")
    return 0


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())
