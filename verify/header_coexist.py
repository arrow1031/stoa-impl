#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
header_coexist.py — **公开头共存矩阵**：各包的公开头能不能在同一个编译单元里共存？
============================================================================
为什么要有它（2026-09-26 晚，真机接线时暴露）：
    `tools/vm/uefi_wiring.c` 第一次把 30/60/70 放进同一个编译单元，立刻撞上
    `70-文件块与分配/stfs_block_alloc.h` 重定义 API 冻结类型 `stfs_write_mode_t`
    （且取值与 `stfs.h` 相反：`STFS_WRITE_IN_PLACE_ONLY` = 0 vs 冻结的 1）。

    `check_deps.py` 查的是"包与包之间的 include 是否合规"（单向、只用公开头），
    它**看不见**"两个公开头各自定义了同名类型"这种**词汇表分叉**。
    而这类分叉的危险在于：真把它们放在一个程序里（或拆成两个 TU）时，
    要么编译不过（同 TU），要么链接器抓不到、**语义静默错位**（跨 TU）。

本脚本就是把这件事一次查透：任取两个包的公开头，各编译一个 TU，看是否共存。
    · 每个 TU 都先 `#include "stfs.h"`（设计 API 是所有实现包的共同词汇表）；
    · 再 include 被测包的公开头（按 `SPEC.headers` / `SPEC.format_header`）；
    · 64 对组合全跑一遍，输出矩阵。

用法：
    python verify/header_coexist.py            # 全部两两组合
    python verify/header_coexist.py --verbose   # 打印每个 TU 的编译错误开头
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

# 与 `run_all.py` / `gate_all.py` / `image_e2e.py` 逐字同形（被聚合入口当子进程拉起时，
# 继承的是 GBK 管道 —— 打印里的 `⇒` / `↔` / `×` 等非 GBK 字符会直接崩）。
try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:  # pragma: no cover
    pass

sys.path.insert(0, str(Path(__file__).resolve().parent))
import stfs_pkg as pkg  # noqa: E402

# ── 名字级扫描用的三个模式 ────────────────────────────────────────────────
# 只抓**定义**，不抓**引用**：`typedef ...;` 与 `}` 结尾的具名 typedef，
# `enum/struct/union <tag>`，以及 `#define STFS_*`。
_RE_TYPEDEF_NAMED = re.compile(r"\btypedef\b[^;{}]*?\b([A-Za-z_]\w*)\s*;", re.S)
_RE_TYPEDEF_CLOSE = re.compile(r"\}\s*([A-Za-z_]\w*)\s*;")
_RE_TAG = re.compile(r"\b(?:enum|struct|union)\s+([A-Za-z_]\w*)")
_RE_MACRO = re.compile(r"^\s*#\s*define\s+(STFS_[A-Za-z0-9_]+)", re.M)
# 枚举体里的**枚举量名**：这才是"同名不同值"最常见的落点
# （D-70 就是 `STFS_WRITE_IN_PLACE_ONLY` 一个 0 一个 1）。
# 自检第一次跑就抓出过"没提取枚举量"这个漏 —— 所以这一条不能省。
_RE_ENUM_BODY = re.compile(r"\benum\b[^;{]*\{(.*?)\}", re.S)
_RE_ENUM_ITEM = re.compile(r"(?:^|,)\s*([A-Za-z_]\w*)\s*(?:=|,|$)", re.M)


def defined_names(text: str) -> set[str]:
    """这份头**定义**了哪些类型名 / 标签名 / 枚举量名 / STFS_* 宏名。"""
    names: set[str] = set()
    names.update(_RE_TYPEDEF_NAMED.findall(text))
    names.update(_RE_TYPEDEF_CLOSE.findall(text))
    names.update(_RE_TAG.findall(text))
    names.update(_RE_MACRO.findall(text))
    for body in _RE_ENUM_BODY.findall(text):
        names.update(_RE_ENUM_ITEM.findall(body))
    return names


def api_names(api_dir: str) -> set[str]:
    """设计 API（`stfs.h`）拥有的全部名字。"""
    h = Path(api_dir) / "stfs.h"
    if not h.exists():
        return set()
    return defined_names(h.read_text(encoding="utf-8", errors="replace"))


def self_test(api_dir: str) -> int:
    """证明检测器有牙：拿 D-70 的**真实片段**反证必须被抓出来。

    没有这一步，"扫描通过"就只是"没报错"，无法区分"干净"与"瞎了"。
    """
    owned = api_names(api_dir)
    fails = 0

    # ① 形状解析：typedef 名 / 标签名 / 枚举量 / 宏名 都要能提取出来
    sample = (
        "typedef enum stfs_write_mode {\n"
        "    STFS_WRITE_IN_PLACE_ONLY = 0,\n"
        "    STFS_WRITE_ALLOW_MIGRATE = 1\n"
        "} stfs_write_mode_t;\n"
        "typedef enum stfs_subject_state {\n"
        "    STFS_SUBJECT_LIVE = 0\n"
        "} stfs_subject_state_t;\n"
        "#define STFS_WRITE_DEFAULT 0\n"
    )
    got = defined_names(sample)
    for want in ("stfs_write_mode_t", "stfs_write_mode", "STFS_WRITE_IN_PLACE_ONLY",
                 "stfs_subject_state_t", "stfs_subject_state", "STFS_SUBJECT_LIVE",
                 "STFS_WRITE_DEFAULT"):
        ok = want in got
        print(f"  {'OK  ' if ok else 'FAIL'} 解析出 `{want}`")
        if not ok:
            fails += 1

    # ② 有牙：这段片段与**真实 API** 的交集必须非空（否则说明扫描是瞎的）
    hit = got & owned
    print(f"  {'OK  ' if hit else 'FAIL'} 与真实 API 的交集非空：{len(hit)} 处命中")
    if not hit:
        fails += 1
    for want in ("stfs_write_mode_t", "stfs_subject_state_t"):
        ok = want in hit
        print(f"  {'OK  ' if ok else 'FAIL'} D-70 的两个类型名确实被判定为遮蔽：`{want}`")
        if not ok:
            fails += 1

    # ③ 不误报：本仓现存的**新名字**（前缀同义词 / 提交者自造的类型）不得命中
    ours = defined_names(
        "typedef enum stfs_blk_write_mode {\n"
        "    STFS_BLK_WRITE_ALLOW_MIGRATION = 2\n"
        "} stfs_blk_write_mode_t;\n"
        "typedef struct stfs_blk_subject_slot {\n"
        "    uint32_t *state;\n"
        "} stfs_blk_subject_slot_t;\n"
    )
    clean = not (ours & owned)
    print(f"  {'OK  ' if clean else 'FAIL'} D-70 修复后的新名字不与 API 撞名")
    if not clean:
        fails += 1

    # ④ PINNED 三档（维护者 2026-11-13）：`#ifndef` 守卫 + **把值钉死的编译期断言** ⇒ PINNED；
    #    删断言 ⇒ FAIL；去掉守卫 ⇒ FAIL。三条都用合成夹具（不依赖 70 的现状）。
    hdr_pin = ("#ifndef STFS_CLUSTER_NONE\n#define STFS_CLUSTER_NONE (~0ull)\n#endif\n"
               "STFS_BLK_LOCK(cluster_state_values_match_channel,\n"
               "              STFS_CLUSTER_NONE == ~0ull);\n")
    v1, why1, expr1 = classify_shadow(hdr_pin, "STFS_CLUSTER_NONE")
    ok1 = v1 == "PINNED" and why1 == "cluster_state_values_match_channel" and "~0" in expr1
    print(f"  {'OK  ' if ok1 else 'FAIL'} 守卫 + 钉值断言 ⇒ PINNED（打印断言原文）")
    if not ok1:
        fails += 1
    hdr_noassert = ("#ifndef STFS_CLUSTER_NONE\n#define STFS_CLUSTER_NONE (~0ull)\n#endif\n")
    v2, why2, _e2 = classify_shadow(hdr_noassert, "STFS_CLUSTER_NONE")
    ok2 = v2 == "FAIL"
    print(f"  {'OK  ' if ok2 else 'FAIL'} 负对照①：删掉钉值断言 ⇒ FAIL（{why2}）")
    if not ok2:
        fails += 1
    hdr_noguard = ("#define STFS_CLUSTER_NONE (~0ull)\n"
                   "STFS_BLK_LOCK(cluster_state_values_match_channel,\n"
                   "              STFS_CLUSTER_NONE == ~0ull);\n")
    v3, why3, _e3 = classify_shadow(hdr_noguard, "STFS_CLUSTER_NONE")
    ok3 = v3 == "FAIL"
    print(f"  {'OK  ' if ok3 else 'FAIL'} 负对照②：去掉 `#ifndef` 守卫 ⇒ FAIL（{why3}）")
    if not ok3:
        fails += 1

    print(f"\n==== 自检：通过 {12 - fails} 项，失败 {fails} 项 ====")
    return 1 if fails else 0


#: 全 1 值（"钉死"的另一半）：只出现符号名**不算**钉值（维护者 2026-11-13 更严版）。
PIN_ONES = re.compile(r"~\s*0[uUlL]*\b|~\s*\(\s*[A-Za-z_]\w*\s*\)\s*0|UINT64_MAX|UINT64_C\(\s*0[xX][fF]{16}\s*\)|0[xX][fF]{16}")

#: 编译期断言的三类写法（本仓主用 STFS_BLK_LOCK）。
ASSERT_RE = re.compile(r"(STFS_BLK_LOCK|STATIC_ASSERT|_Static_assert)\s*\(\s*([A-Za-z_]\w*)\s*,([^;]*)")


def has_ifndef_guard(text: str, sym: str) -> bool:
    """这个头里有没有 `#ifndef <sym>` 守卫（"我自己带一份副本"的前提）。"""
    return re.search(r"#\s*ifndef\s+" + re.escape(sym) + r"\b", text) is not None


def pin_assertion(text: str, sym: str):
    """找"把 `sym` 的值钉死"的编译期断言 ⇒ `(断言名, 断言原文)` 或 None。

    **更严版（维护者 2026-11-13）**：表达式里必须**同时**出现符号名与全 1 值 ——
    只出现符号名（`assert(STFS_CLUSTER_NONE)`）不算钉值。
    """
    for m in ASSERT_RE.finditer(text):
        expr = m.group(3)
        if re.search(r"\b" + re.escape(sym) + r"\b", expr) and PIN_ONES.search(expr):
            return m.group(2), " ".join(m.group(0).split())
    return None


def classify_shadow(text: str, sym: str):
    """三档：`("PINNED", 断言名, 断言原文)` / `("FAIL", 原因, "")`。"""
    if not has_ifndef_guard(text, sym):
        return "FAIL", "无条件重定义（没有 `#ifndef` 守卫）", ""
    pin = pin_assertion(text, sym)
    if pin is None:
        return "FAIL", "有守卫但**没有**把值钉死的编译期断言", ""
    return "PINNED", pin[0], pin[1]


def public_headers(pkg_dir: Path, spec) -> list[str]:
    """该包对外暴露的头（README/文档里被引用、别人可以 include 的那些）。"""
    names: list[str] = []
    for n in list(spec.headers) + ([spec.format_header] if spec.format_header else []):
        if n and n not in names:
            names.append(n)
    return [n for n in names if (pkg_dir / n).exists()]


def compile_tu(zig: str, repo: Path, api: str, inc_dirs: list[Path], body: str):
    """把 body 编成一个 TU；返回 (ok, stderr)。

    踩坑记录（实测）：临时文件放 `%TEMP%`、或用 `-fsyntax-only`，zig 都会报
    `<源文件>:1:1: error: FileNotFound` —— 那是**伪失败**（8.3 短路径 + 不产物的
    组合），会把它误读成"头共存失败"。故：源文件写在**仓内** scratch 目录，
    且用和真实构建完全一致的 `-c -o`（这才是探针/合练用的调用形状）。
    """
    scratch = repo / "verify" / ".coexist"
    scratch.mkdir(parents=True, exist_ok=True)
    src = scratch / "coexist.c"
    obj = scratch / "coexist.o"
    src.write_text(body, encoding="utf-8")
    cmd = [zig, "cc", "-std=c11", "-c", "-Wall", "-ffreestanding",
           "-target", "x86_64-uefi", "-fno-sanitize=undefined", "-I", api]
    for d in inc_dirs:
        cmd += ["-I", str(d)]
    cmd += [str(src), "-o", str(obj)]
    r = subprocess.run(cmd, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    return r.returncode == 0, (r.stderr or "") + (r.stdout or "")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--self-test", action="store_true",
                    help="先证明检测器**有牙**：拿真实的 D-70 片段反证能抓出来")
    a = ap.parse_args()

    repo = Path(__file__).resolve().parent.parent
    zig = pkg.find_zig(repo)
    if not zig:
        print("找不到 zig")
        return 1
    api = pkg.find_api_dir(repo / "20-兼容层与安全路径")
    if not api:
        print("找不到 stfs.h")
        return 1

    if a.self_test:
        return self_test(api)

    specs, missing = pkg.collect_specs(repo)
    for name, err in missing:
        print(f"!! 包 {name} 规格读取失败：{err}")
    inc_dirs: list[Path] = [Path(api)]
    all_dirs = [repo / name for name, _ in specs]

    pkgs: list[tuple[str, Path, list[str]]] = []
    for name, spec in specs:
        d = repo / name
        hs = public_headers(d, spec)
        if hs:
            pkgs.append((name, d, hs))
    print(f"参与矩阵的包：{len(pkgs)} 个")
    for name, _, hs in pkgs:
        print(f"  {name}: {', '.join(hs)}")

    # 单包基线：每个包的公开头 + stfs.h 自己能不能编过
    print("\n=== 0. 单包基线（stfs.h + 本包公开头）===")
    base_bad = []
    for name, d, hs in pkgs:
        body = '#include "stfs.h"\n' + "".join(f'#include "{h}"\n' for h in hs)
        ok, err = compile_tu(zig, repo, api, [d] + all_dirs, body)
        print(f"  {'OK  ' if ok else 'FAIL'} {name}")
        if not ok:
            base_bad.append((name, err))
            if a.verbose:
                print("      " + "\n      ".join(err.strip().splitlines()[:8]))

    print("\n=== 1. 两两共存矩阵（行 include 列，均含 stfs.h）===")
    head = "".join(f"{n.split('-')[0]:>6}" for n, _, _ in pkgs)
    print(f"{'':<24}{head}")
    fails: list[tuple[str, str, str]] = []
    for i, (na, da, ha) in enumerate(pkgs):
        row = f"{na:<24}"
        for j, (nb, db, hb) in enumerate(pkgs):
            if i == j:
                row += f"{'·':>6}"
                continue
            body = ('#include "stfs.h"\n'
                    + "".join(f'#include "{h}"\n' for h in ha)
                    + "".join(f'#include "{h}"\n' for h in hb))
            ok, err = compile_tu(zig, repo, api, [da, db] + all_dirs, body)
            row += f"{'OK' if ok else 'FAIL':>6}"
            if not ok:
                fails.append((na, nb, err))
        print(row)

    # 去重：A×B 与 B×A 是同一对
    seen = set()
    uniq = []
    for na, nb, err in fails:
        k = tuple(sorted((na, nb)))
        if k in seen:
            continue
        seen.add(k)
        uniq.append((k[0], k[1], err))

    # ---------- 2. API 符号遮蔽扫描（不必两个头同框也能报出来）----------
    # 为什么还要这一层：共存矩阵只在"两个头真的被放进同一个 TU"时才红，
    # 而这恰恰是最容易被绕开的条件（拆成两个 TU 就静默了）。名字级扫描是
    # **不看条件**的那一道：谁定义了 API 已有的名字，直接点名。
    print("\n=== 2. API 符号遮蔽扫描（公开头不得重定义 stfs.h 已有的名字）===")
    owned = api_names(api)
    print(f"  stfs.h 拥有 {len(owned)} 个名字（类型/标签/宏）")
    shadow: list[tuple[str, str, str]] = []
    pinned: list[tuple[str, str, str, str, str]] = []      # (包, 头, 符号, 断言名, 断言原文)
    for name, d, hs in pkgs:
        for h in hs:
            f = d / h
            if not f.exists():
                continue
            text = f.read_text(encoding="utf-8", errors="replace")
            for n in sorted(defined_names(text)):
                if n not in owned:
                    continue
                # **三档**（维护者 2026-11-13）：
                #   OK    = 不定义 API 的名字（根本不会走到这里）；
                #   PINNED= `#ifndef` 守卫的副本 **且** 同一头里有编译期断言把值与 API 钉死；
                #   FAIL  = 无条件重定义，或有守卫但**没有**钉值断言。
                verdict, why, expr = classify_shadow(text, n)
                if verdict == "PINNED":
                    pinned.append((name, h, n, why, expr))
                else:
                    shadow.append((name, h, n))
                    print(f"  FAIL {name}/{h} 重定义了 API 的 `{n}` —— {why}")
    for name, h, n, why, expr in pinned:
        print(f"  PINNED {name}/{h} `{n}`（断言 {why} 钉值：{expr[:80]}）")
    if not shadow and not pinned:
        print("  OK   没有任何包重定义 API 的名字")

    print(f"\n=== 3. 结论 ===")
    print(f"单包基线失败：{len(base_bad)} 个")
    for n, _ in base_bad:
        print(f"  · {n}")
    print(f"两两共存失败：{len(uniq)} 对（去重后）")
    for na, nb, err in uniq:
        first = [l for l in err.strip().splitlines()
                 if "error:" in l][:3]
        print(f"  · {na} × {nb}")
        for l in first:
            print(f"      {l.strip()}")
    # PINNED **单独计数**，不混进 OK 或 FAIL（维护者 2026-11-13）
    print(f"API 符号遮蔽：FAIL {len(shadow)} 处 / PINNED {len(pinned)} 处（PINNED 不计红，逐条列在上方）")
    if not uniq and not base_bad and not shadow:
        print("  （全部共存、无遮蔽 —— 公开头词汇表一致且不侵犯 API）")
    return 1 if (uniq or base_bad or shadow) else 0


if __name__ == "__main__":
    sys.exit(main())
