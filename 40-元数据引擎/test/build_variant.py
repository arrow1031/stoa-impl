"""build_variant.py — 40 包的**测试变体**构建入口（影子对照 / 变异负对照）

为什么要有它：README §R-20 告诉你"打开 -DSTFS_DIR_IDX_SHADOW 跑影子对照"、
"打开 -DSTFS_DIR_IDX_MUT_XXX 跑变异负对照"，但手写 
"zig cc ... test_main.c <13 源> <6 链接源>" 这种占位符**照着敲跑不起来**
（源清单、include 路径、zig 缓存目录三处都要对）。本脚本把这些收成一处，
与 build.py 共用**同一份 SPEC**（源/头/测试/链接闭包都从那里取，不维护第二份清单）。

用法：
    python test/build_variant.py list                 # 列出可用变体
    python test/build_variant.py shadow               # 影子对照（索引默认开 + 每次索引后再全链对拍）
    python test/build_variant.py mut REMOVE           # 变异负对照：跳过 remove 的失效 ⇒ 必须红
    python test/build_variant.py plain --run          # 默认档，无额外定义

退出码：编译失败 ⇒ 2；跑完返回测试进程的退出码（变体**应该**非 0 时，非 0 才是通过，
由调用者按下面的"期望"判断——脚本只如实转交退出码，不替你判红绿）。
"""

from __future__ import annotations

import io
import os
import subprocess
import sys
from pathlib import Path

PKG = Path(__file__).resolve().parent.parent
REPO = PKG.parent
MUTATIONS = ("CREATE", "FILE_CREATE", "LINK", "RENAME", "REMOVE", "UNDELETE")


def _load_spec():
    sys.path.insert(0, str(PKG))
    import build as pkg_build  # noqa: E402  （build.py 只在 __main__ 下才会真的构建）

    return pkg_build.SPEC


def _find_tools():
    sys.path.insert(0, str(REPO / "verify"))
    import stfs_pkg  # noqa: E402

    zig = stfs_pkg.find_zig(REPO)
    api = stfs_pkg.find_api_dir(PKG)
    return zig, api


def build(defines, out):
    spec = _load_spec()
    zig, api = _find_tools()
    if not zig:
        print("找不到 zig：设 ZIG 环境变量 / 放进 PATH / 放 <仓库根>/.tools/ziglang/")
        return None
    if not api:
        print("找不到 stfs.h：初始化 fs-api-design 子模块，或设 STFS_API_DIR")
        return None
    build_dir = PKG / "build"
    build_dir.mkdir(parents=True, exist_ok=True)
    tmp = build_dir / "zig-tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    for k in ("TMP", "TEMP", "TMPDIR"):
        os.environ[k] = str(tmp)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(build_dir / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]
    inc = ["-I", str(PKG), "-I", api]
    for dep in spec.includes:
        inc += ["-I", str((REPO / dep).resolve())]
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", *inc, *defines, "-o", str(out),
           *[str(PKG / s) for s in spec.tests],
           *[str(PKG / s) for s in spec.sources],
           *[str((REPO / s).resolve()) for s in spec.link_only]]
    print("=== 构建变体 " + " ".join(defines) + " -> " + str(out) + " ===")
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8",
                          errors="replace")
    if proc.returncode != 0:
        print((proc.stdout or "") + (proc.stderr or ""))
        print("  FAIL  变体编译/链接失败")
        return None
    return out


def main(argv):
    exe_suffix = ".exe" if os.name == "nt" else ""
    if not argv or argv[0] == "list":
        print("可用变体：")
        print("  shadow            影子对照（-DSTFS_DIR_IDX_SHADOW + -DSTFS_DIR_IDX_DEFAULT=1）")
        print("  plain             默认档（不带任何额外定义）")
        print("  nogate            能力闸门关（-DSTFS_META_CAP_GATE=0）——**期望红**：")
        print("                    I3「压缩=1 的假属性」用例必须红（I4 自 2026-12-15 洞引擎落地 + 位 26")
        print("                    宣称后闸门自动放行 ⇒ I4 不再靠 nogate 变异）")
        print("  usn_noemit        USN 变更点不记（-DSTFS_USN_MUT_NO_EMIT）——**期望红**：test_usn_change_stream 必红")
        print("  nodetect          稀疏判零关（-DSTFS_META_SPARSE_DETECT=0）——**期望红**：")
        print("                    判零恒假 ⇒ 永不产生洞 ⇒ 用例 sparse：alloc_bytes = 0（洞不占簇）必红")
        for m in MUTATIONS:
            print("  mut " + m.ljust(12) + "  变异负对照（-DSTFS_DIR_IDX_MUT_" + m + " + DEFAULT=1）——**期望红**")
        return 0
    run = "--run" in argv
    argv = [a for a in argv if not a.startswith("--")]
    kind = argv[0]
    if kind == "shadow":
        defines = ["-DSTFS_DIR_IDX_SHADOW", "-DSTFS_DIR_IDX_DEFAULT=1",
                   "-DSTFS_DIR_SUBJ_IDX_DEFAULT=1"]
        tag = "shadow"
    elif kind == "plain":
        defines = []
        tag = "plain"
    elif kind == "nogate":
        # ★负对照（2026-12-14）：把 40 的能力闸门整体关掉 ⇒ 逐字回到加闸门之前的行为。
        #   用法：python test/build_variant.py nogate --run（**期望非 0**：成对用例抓假属性）。
        defines = ["-DSTFS_META_CAP_GATE=0"]
        tag = "nogate"
    elif kind == "usn_noemit":
        # ★变异负对照（2026-12-15，I7 USN）：变更点一条都不记（stfs_meta_usn_note 空实现）
        #   ⇒ test_usn_change_stream 的 count/next_usn/读回必须红（证明挂点真的在记，不是装饰）。
        defines = ["-DSTFS_USN_MUT_NO_EMIT"]
        tag = "usn_noemit"
    elif kind == "nodetect":
        # ★变异负对照（2026-12-15，I4 稀疏）：判零恒假（file_buf_all_zero 恒 0）⇒ 永不产生洞。
        #   用法：python test/build_variant.py nodetect --run（**期望非 0**：test_write_sparse_holes 的
        #   「alloc_bytes = 0（洞不占簇）」必红 —— 证明判零这一条真的在起作用，不是死代码）。
        defines = ["-DSTFS_META_SPARSE_DETECT=0"]
        tag = "nodetect"
    elif kind == "mut":
        if len(argv) < 2 or argv[1].upper() not in MUTATIONS:
            print("mut 需要一个名字：" + " ".join(MUTATIONS))
            return 2
        name = argv[1].upper()
        defines = ["-DSTFS_DIR_IDX_MUT_" + name, "-DSTFS_DIR_IDX_DEFAULT=1",
                   "-DSTFS_DIR_SUBJ_IDX_DEFAULT=1"]
        tag = "mut_" + name
    else:
        print("未知变体：" + kind + "（先跑 python test/build_variant.py list）")
        return 2
    exe = build(defines, PKG / "build" / ("variant_" + tag + exe_suffix))
    if exe is None:
        return 2
    if not run:
        print("  OK    已构建：" + str(exe) + "（加 --run 直接运行）")
        return 0
    print("=== 运行 " + str(exe) + " ===")
    proc = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                          errors="replace")
    out = (proc.stdout or "") + (proc.stderr or "")
    sys.stdout.write(out)
    return proc.returncode


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))