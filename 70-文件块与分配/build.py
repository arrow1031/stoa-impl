#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 动作 70（文件块与分配）构建 / 测试 / 静态检查
============================================================================
本文件只是**适配器**：六阶段构建与静态检查的实现在共享库
`verify/stfs_pkg.py`（实现仓基础设施，所有实现包复用）。**新包不写构建逻辑。**

批 70-E 已开批：窗口推到 13 ⇒ 构建必须看到 `AC-70.11` / `AC-70.12` / `AC-70.13` 标记。
批 70-F 已开批：窗口推到 16 ⇒ 构建必须看到 `AC-70.15` / `AC-70.16` 标记
（有状态空闲空间分配器；AC-70.14 是批 70-D 的封块判定，窗口内同样必须出现）。

用法：
    python build.py                 # 阶段 0（同机相对口径）+ 构建 + 跑全部测试与检查
    python build.py --clean         # 先清 build/ 再构建
    python build.py --skip-tests    # 只编译与静态检查
    python build.py --rel-attr-check [--root DIR]   # 只跑阶段 0（可指向副本做负对照）
    python build.py --self-test     # 用**合成违规**验证阶段 0 的检测器**有牙**

────────────────────────────────────────────────────────────────────────────
阶段 0：**同机相对口径的机器化**（`W4`，见 `FREEZE.md` §8）
────────────────────────────────────────────────────────────────────────────
两条 AC 的判据是**同机相对**的，**不可跨机比较**：
  · `AC-70.6` 的计时（`T_del * 10 <= T_trav`，且 `T_del` 不随规模增长）；
  · `AC-70.10` 的碎片率（`mig_frag <= base_frag / 5`，`base_frag` 是同轮基线）。

**裁定（`W4` 取②）**：保留同机相对口径，但把口径做成**机器可见**，防止将来被当成绝对值：
  R1 **禁止绝对时间阈值**：测试源里不得出现"时间量与常数比较"的形态
     （`ms/us` 与 `<`/`>`/`<=`/`>=` 相邻、或 `*_ms` 变量与常数比较）。
     把毫秒值当**入参**（`r->idle_ms = 10000u`）或**打印**是允许的——被禁的是
     "拿一个机器相关的常数当判据上界"。
  R2 **口径在场**：`FREEZE.md` 必须显式写出「同机相对」「不可跨机比较」两条口径。

**判据只增不减**：本阶段只**新增**机器判据，不改 `AC-70.6` / `AC-70.10` 的任何阈值。
"""

import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

SPEC = pkg.PackageSpec(
    name="70-文件块与分配",
    sources=[
        "reserve.c",
        "grow.c",
        "free.c",
        "alloc.c",
        "block.c",
        "defrag.c",
        "reclaim.c",
        "alloc_state.c",
        "alloc_run.c",
        "cooling_sweep.c",
    ],
    headers=["stfs_block_alloc.h", "alloc_internal.h"],
      internal_headers=["alloc_internal.h"],
    tests=[
        "test/test_reserve_grow.c",
        "test/test_block.c",
        "test/test_defrag_reclaim.c",
        "test/test_allocator.c",
        "test/test_cooling_sweep.c",
    ],
    uefi_sources=[
        "reserve.c",
        "grow.c",
        "free.c",
        "alloc.c",
        "block.c",
        "defrag.c",
        "reclaim.c",
        "alloc_state.c",
        "alloc_run.c",
        "cooling_sweep.c",
    ],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    includes=[],
    link_only=[],
    ac_prefix="AC-70",
    ac_first=1,
    ac_last=16,
    ac_markers_required=True,
    format_header=None,
    format_constants={},
    struct_sizes=[],
    size_anchor=None,
    stale_tokens=(),
    meta_doc="70-文件块与分配/开发包.md",
)

# ═══════════════════════════════════════════════════════════════════════════
# 阶段 0：同机相对口径的机器化（机械判据）
# ═══════════════════════════════════════════════════════════════════════════

#: 绝对时间阈值的三类写法（都是"把机器相关常数当判据上界"）
ABS_TIME_PATTERNS = (
    # ① `ms <= 60` / `us > 100`（单位在前）
    re.compile(r"(?:^|[^A-Za-z0-9_])(?:ms|us|µs)\s*(?:<=|>=|<|>)"),
    # ② `elapsed_ms <= 60` / `idle_threshold_ms < 500`（`*_ms` 变量在前）
    re.compile(r"[A-Za-z_][A-Za-z0-9_]*_(?:ms|us|µs)\s*(?:<=|>=|<|>)"),
    # ③ `<= 60ms` / `> 100us`（单位在后）
    re.compile(r"(?:<=|>=|<|>)\s*\d+\s*(?:ms|us|µs)\b"),
)

REQUIRED_FREEZE_PHRASES = ("同机相对", "不可跨机比较")


def find_absolute_time_thresholds(src_text: str) -> list[str]:
    out: list[str] = []
    for i, line in enumerate(src_text.splitlines(), 1):
        body = line.split("//", 1)[0]
        for pat in ABS_TIME_PATTERNS:
            m = pat.search(body)
            if m:
                out.append(f"{i}: {line.strip()}")
                break
    return out


def check_relative_attribution(root: Path, quiet: bool = False) -> int:
    """返回 0 = 同机相对口径成立（无绝对时间阈值 + FREEZE 口径在场）；1 = 违例。"""
    if not quiet:
        print("=== [0/6] 阶段 0：同机相对口径（AC-70.6 计时 / AC-70.10 碎片率） ===")
    bad = 0

    test_dir = root / "test"
    hits: list[str] = []
    files = sorted(test_dir.glob("*.c")) if test_dir.is_dir() else []
    for f in files:
        for h in find_absolute_time_thresholds(f.read_text(encoding="utf-8", errors="replace")):
            hits.append(f"{f.name}:{h}")
    if hits:
        bad += 1
        print(f"  FAIL  测试源里出现**绝对时间阈值**（判据必须是同机相对量：比值/倍数/同轮基线）：")
        for h in hits:
            print(f"         {h}")
    elif not quiet:
        print(f"  OK    {len(files)} 个测试源里无绝对时间阈值（R1）")

    freeze = root / "FREEZE.md"
    text = freeze.read_text(encoding="utf-8", errors="replace") if freeze.is_file() else ""
    missing = [p for p in REQUIRED_FREEZE_PHRASES if p not in text]
    if missing:
        bad += 1
        print(f"  FAIL  FREEZE.md 未写明口径：缺 {', '.join(missing)}"
              f"（R2：口径必须留痕，否则将来会被当成跨机绝对值）")
    elif not quiet:
        print(f"  OK    FREEZE.md 已写明「{' / '.join(REQUIRED_FREEZE_PHRASES)}」（R2）")
    return 1 if bad else 0


# 自检用例：(说明, 测试源文本, FREEZE 文本, 期望 rc)
_SELF_TEST_CASES = [
    ("干净：入参与打印毫秒值不算阈值",
     "r->idle_ms = 10000u;\nprintf(\"T_del=%llu\\n\", v);\n"
     "if (ratio >= 10u) { ok = 1; }\n",
     "同机相对；不可跨机比较\n", 0),
    ("R1 ①：`ms <= 60` ⇒ 必红", "if (ms <= 60) { ok = 1; }\n", "同机相对\n不可跨机比较\n", 1),
    ("R1 ②：`elapsed_ms < 100` ⇒ 必红", "if (elapsed_ms < 100u) { ok = 1; }\n",
     "同机相对\n不可跨机比较\n", 1),
    ("R1 ③：`> 500us` ⇒ 必红", "if (t > 500us) { ok = 1; }\n",
     "同机相对\n不可跨机比较\n", 1),
    ("R1 不该误伤注释里的散文", "/* 上界 ≤60s 是设计上界，不是判据 */\n",
     "同机相对\n不可跨机比较\n", 0),
    ("R2：FREEZE 缺「不可跨机比较」 ⇒ 必红", "int x = 1;\n", "同机相对\n", 1),
    ("R2：FREEZE 缺「同机相对」 ⇒ 必红", "int x = 1;\n", "不可跨机比较\n", 1),
    ("R1 与 R2 同时违例 ⇒ 仍然红", "if (ms >= 1) { }\n", "什么都没写\n", 1),
]


def run_self_test() -> int:
    print("==== 阶段 0（同机相对口径）自检 ====")
    bad = 0
    for i, (label, src, freeze, want) in enumerate(_SELF_TEST_CASES, 1):
        got = 1 if (find_absolute_time_thresholds(src) or
                    [p for p in REQUIRED_FREEZE_PHRASES if p not in freeze]) else 0
        ok = (got == want)
        if not ok:
            bad += 1
        print(f"  {'OK  ' if ok else 'FAIL'} [{i}] {label}   （期望 rc={want} 实得 {got}）")
    print(f"\n{len(_SELF_TEST_CASES)} 例：通过 {len(_SELF_TEST_CASES) - bad}，失败 {bad}")
    if bad:
        print("==> 检测器**没有牙**，先修它再用它判别人。")
        return 1
    print("==> 检测器有牙（能抓到合成的绝对阈值与口径缺失）。")
    return 0


def _main() -> int:
    argv = sys.argv[1:]
    root = Path(__file__).resolve().parent
    if "--root" in argv:
        idx = argv.index("--root")
        try:
            root = Path(argv[idx + 1]).resolve()
        except IndexError:
            print("--root 需要一个目录参数")
            return 2
        del argv[idx:idx + 2]
    if "--self-test" in argv:
        return run_self_test()
    if "--rel-attr-check" in argv:
        rc = check_relative_attribution(root)
        print(f"==> 阶段 0 结论：{'FAIL' if rc else 'PASS'}")
        return rc
    rc = check_relative_attribution(Path(__file__).resolve().parent)
    if rc != 0:
        return rc
    return pkg.build_cli(SPEC, Path(__file__).resolve().parent)


if __name__ == "__main__":
    sys.exit(_main())
