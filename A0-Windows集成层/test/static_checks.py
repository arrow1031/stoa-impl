#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""test/static_checks.py — 包 A0 的**机械判据器具**（`AC-A0.11`）
============================================================================
开发包《验收标准》`AC-A0.11`：**适配层不新建元数据缓存（断言无自有缓存结构）**，
验证方式 = **代码审查 + 计数**。人手审查会漏，所以：

  · **规则的唯一实现点**在包内 `build.py` 的阶段 0（`check_no_own_cache()` /
    `scan_impl_text()`），本器具**直接 import 它**——不复制第二份规则
    （`10-公共约定` §14「唯一实现点」，另写一份 = 第二处实现）。
  · 本器具负责**取证**：把"能红"这件事**跑出来**——在**真实交付物的副本**上注入
    违规，确认判据真的变红；再在副本上写"只在注释里的 cache"，确认判据**不误伤真话**。
  · `build.py` 阶段 0 与本器具是**同一判据的两个入口**：构建时先跑（快），
    器具提供带**负对照**的完整复现（慢一点、可单独跑、可进 CI 的静态检查面）。

口径（与 `build.py` 阶段 0 逐字一致）：
    规则 1（结构）：实现源与公开头在**文件作用域**不得有**可变对象**（`const` 常量表豁免）。
    规则 2（词汇）：实现源与公开头在**去注释后的代码**里不得出现缓存词（`cache` / `缓存`）。

用法：
    python A0-Windows集成层/test/static_checks.py
    python A0-Windows集成层/test/static_checks.py --quiet
退出码：0 = 全部判据通过（且负对照如期变红）；1 = 有判据不符。
"""

import importlib.util
import shutil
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

PKG_ROOT = Path(__file__).resolve().parent.parent


def _load_build_module():
    """按**文件路径**加载包内 `build.py`（不靠 sys.path 猜，避免装到别的包的同名模块）。"""
    spec = importlib.util.spec_from_file_location("a0_build", PKG_ROOT / "build.py")
    if spec is None or spec.loader is None:
        raise RuntimeError("无法加载 A0 的 build.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


B = _load_build_module()
IMPL_FILES = B._IMPL_FILES


def _copy_pkg_to(tmp: Path) -> None:
    for fname in IMPL_FILES:
        shutil.copyfile(PKG_ROOT / fname, tmp / fname)


def _rc_on_copy(inject=None, inject_into: str = "adapter.c", sink=None) -> int:
    """把真实交付物复制到临时目录、按需注入一段文本，再跑**同一个**检测器。

    `sink` 非空时收下判据原文（供打印"它红在哪一行"），避免与器具自己的输出交错。
    """
    with _tmpdir.tmpdir(prefix="a0-static-") as td:
        tmp = Path(td)
        _copy_pkg_to(tmp)
        if inject:
            with (tmp / inject_into).open("a", encoding="utf-8") as fh:
                fh.write(inject)
        return B.check_no_own_cache(tmp, quiet=True, sink=sink)


def main() -> int:
    quiet = "--quiet" in sys.argv[1:]
    checks = []

    def add(label: str, ok: bool, detail: str) -> None:
        checks.append((label, ok, detail))
        if not quiet:
            print(f"  {'OK  ' if ok else 'FAIL'} {label}   （{detail}）")

    if not quiet:
        print("==== A0 静态/机械判据（AC-A0.11：适配层不新建元数据缓存）====")
        print(f"  （规则唯一实现点在 {PKG_ROOT.name}/build.py 阶段 0，本器具直接 import 它）")

    # —— S1 真实交付物：判据必须 PASS，且计数必须是"可变 0 / 缓存词 0" ——
    real_rc = B.check_no_own_cache(PKG_ROOT, quiet=True)
    n_obj = 0
    n_mut = 0
    for fname in IMPL_FILES:
        code = B.strip_comments((PKG_ROOT / fname).read_text(encoding="utf-8", errors="replace"))
        for _n, _l, is_const in B.file_scope_objects(code):
            n_obj += 1
            if not is_const:
                n_mut += 1
    add("S1 真实交付物无自有缓存（可变对象 0、缓存词 0）",
        real_rc == 0 and n_mut == 0,
        f"rc={real_rc} 文件作用域对象 {n_obj} 个、可变 {n_mut} 个")

    # —— S2 负对照：状态藏在实现里 ⇒ 必须红 ——
    s2 = []
    rc = _rc_on_copy("\nstatic uint32_t g_win_meta_hits;\n", sink=s2)
    add("S2 负对照：注入 `static uint32_t g_win_meta_hits;` ⇒ 判据必红", rc == 1,
        f"rc={rc}；判据原文：{s2[0] if s2 else '（无）'}")

    # —— S3 负对照：缓存藏在类型名里（无可变对象）⇒ 必须红（规则 2 有牙）——
    s3 = []
    rc = _rc_on_copy("\ntypedef struct { uint32_t n; } stfs_win_cache_t;\n", "stfs_winmap.h",
                     sink=s3)
    add("S3 负对照：注入 `stfs_win_cache_t` 类型 ⇒ 判据必红（规则 2）", rc == 1,
        f"rc={rc}；判据原文：{s3[0] if s3 else '（无）'}")

    # —— S4 防误伤：只在**注释**里写缓存词 ⇒ 必须仍 PASS（判据不该惩罚真话）——
    s4 = []
    rc = _rc_on_copy("\n/* 本层没有 cache，也没有元数据缓存 */\n", sink=s4)
    add("S4 防误伤：注释里写 `cache`/`缓存` ⇒ 仍 PASS", rc == 0,
        f"rc={rc}；判据原文：{s4[0] if s4 else '（无 → 正是要的不误伤）'}")

    # —— S5 防假绿：字符串字面量里的 `//` 不得吃掉后续代码 ⇒ 注入后仍必须红 ——
    s5 = []
    rc = _rc_on_copy('\nstatic const char *const k_sep_probe = "//";\n'
                     "static int g_probe_cache[4];\n", sink=s5)
    add("S5 防假绿：字面量含 `//` 时仍能抓到后面的缓存对象 ⇒ 必红", rc == 1,
        f"rc={rc}；判据原文：{s5[0] if s5 else '（无）'}")

    # —— S6 检测器自检（合成违规，含防误伤/防假绿两例）——
    st_rc = B.run_self_test(quiet=quiet)
    add("S6 检测器自检（9 例合成违规：坏样本必红、注释与 const 表不误伤）", st_rc == 0,
        f"rc={st_rc}")

    bad = [c for c in checks if not c[1]]
    if not quiet:
        print(f"\n{len(checks)} 项：通过 {len(checks) - len(bad)}，失败 {len(bad)}")
    if bad:
        print("==> 机械判据未过（或负对照没能变红 ⇒ 判据没有牙）。")
        return 1
    print("[A0-AC-A0.11] PASS 适配层不新建元数据缓存（文件作用域可变对象 0 个、"
          "去注释后缓存词 0 处；注入违规的副本如期变红、注释与 `const` 常量表不误伤）")
    return 0


if __name__ == "__main__":
    sys.exit(main())