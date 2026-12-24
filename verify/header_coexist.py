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

    自检里另有一条**编译级负对照**（工单 #6 自检面，2026-12-09）：同一 TU 里把同一个头
    include 两次，**必须**被编译探针抓成"重定义"。此前自检只证明了名字级解析有牙，
    没证明矩阵用的那条编译探针真能抓重定义 —— 而 `40-元数据引擎/meta_internal.h` 的守卫
    提前闭合（`:724` 结束、文件到 `:805`）正是这一类：同一 TU 两次包含 ⇒ 后半段重定义。
    负对照两种形态（完全无守卫 / 守卫提前闭合）都必须红；完整守卫的同一夹具必须绿
    （否则"包含两次"本身会被误当成错）。

    而编译探针只看得到**同一个 TU**：两个头各自单独编过、合进一个程序时，一边的
    声明落在 `extern "C"` 里、另一边漏了（同样是 #6 的同类事故），同 TU 编译不一定
    报、拆成两个 TU 才被链接器抓住（「预处理相同、C++ 链接名不同」）。所以矩阵每一项
    在编译之后还要走一步**真链接**（B10，2026-12-15）：两个 .cpp 各 include 自己那包的
    公开头，各自按头里的声明定义同名函数、并按「头承诺的 C 链接」引用对方符号，
    `zig c++ -c` 后 `zig c++` 链成可执行；链接名一分叉（undefined reference）即红。
    `--self-test` 里有它的有牙负对照：合成头去掉 `extern "C"` 一处，链接必须红。

用法：
    python verify/header_coexist.py            # 全部两两组合
    python verify/header_coexist.py --verbose   # 打印每个 TU 的编译错误开头
"""

from __future__ import annotations

import argparse
import os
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


def self_test(api_dir: str, zig: str = "", repo: Path | None = None) -> int:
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

    # ④ PINNED 三档（Lead 2026-11-13）：`#ifndef` 守卫 + **把值钉死的编译期断言** ⇒ PINNED；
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

    # ⑤ 编译级负对照（工单 #6 自检面）：**同一 TU 两次包含同一头**必须被抓成重定义。
    #    矩阵只看"两个不同的头能否共存"，这条补的是"同一个头被包含两次"——`meta_internal.h`
    #    的守卫提前闭合（`:724` 结束、文件到 `:805`）删掉守卫后半段就正是这个形态。
    #    三个夹具（都是同一 TU 各 include 两次）：
    #      N1 完全无守卫            ⇒ 必须编译失败，且错因是 redefinition
    #      N2 守卫提前闭合（#6 形态）⇒ 必须编译失败，且错误落在守卫外那个类型上
    #      P1 完整守卫              ⇒ 必须编译通过（探针不把"包含两次"本身当错）
    #    既有 12 项在旧汇总行里写的是 12，但实际打印 **14** 项（7 解析 + 交集 + 2 类型 +
    #    新名字不撞 + PINNED + 负对照①/②）⇒ 旧汇总行少算 2 项，本条一并订正（判据不变）。
    checks = 14
    if zig and repo:
        scratch = Path(os.environ.get("STFS_COEXIST_DIR", str(repo / "verify" / ".coexist")))
        scratch.mkdir(parents=True, exist_ok=True)
        fx = {
            "n1": scratch / "self_test_n1_unguarded.h",
            "n2": scratch / "self_test_n2_early_guard.h",
            "p1": scratch / "self_test_p1_guarded.h",
        }

        def _twice(hname: str):
            body = ('#include "stfs.h"' + chr(10)
                    + f'#include "{hname}"' + chr(10)
                    + f'#include "{hname}"' + chr(10))
            return compile_tu(zig, repo, api_dir, [scratch], body)

        def _why(err: str) -> str:
            for ln in err.splitlines():
                if "error:" in ln:
                    return " ".join(ln.strip().split())[:160]
            return "（无 error 行）"

        try:
            fx["n1"].write_text("typedef struct stfs_fx_n1 { unsigned int marker; } stfs_fx_n1_t;"
                                + chr(10), encoding="utf-8")
            fx["n2"].write_text("#ifndef STFS_FX_N2_H" + chr(10)
                                + "#define STFS_FX_N2_H" + chr(10)
                                + "typedef struct stfs_fx_n2_a { unsigned int a; } stfs_fx_n2_a_t;"
                                + chr(10) + "#endif" + chr(10)
                                + "typedef struct stfs_fx_n2_b { unsigned int b; } stfs_fx_n2_b_t;"
                                + chr(10), encoding="utf-8")
            fx["p1"].write_text("#ifndef STFS_FX_P1_H" + chr(10)
                                + "#define STFS_FX_P1_H" + chr(10)
                                + "typedef struct stfs_fx_p1 { unsigned int p; } stfs_fx_p1_t;"
                                + chr(10) + "#endif" + chr(10), encoding="utf-8")
            ok_n1, err_n1 = _twice(fx["n1"].name)
            ok_n2, err_n2 = _twice(fx["n2"].name)
            ok_p1, err_p1 = _twice(fx["p1"].name)
        finally:
            for f in fx.values():
                try:
                    f.unlink()
                except OSError:
                    pass
        n1_ok = (not ok_n1) and ("redefinition" in err_n1.lower())
        print(f"  {'OK  ' if n1_ok else 'FAIL'} 负对照③（#6）：无守卫的头包含两次 ⇒ 编译失败且错因是重定义"
              f"（{_why(err_n1)}）")
        if not n1_ok:
            fails += 1
        n2_ok = ((not ok_n2) and ("redefinition" in err_n2.lower())
                 and ("stfs_fx_n2_b" in err_n2))
        print(f"  {'OK  ' if n2_ok else 'FAIL'} 负对照④（#6）：`#ifndef` 守卫提前闭合 ⇒ 守卫外的类型在第二次包含时重定义"
              f"（{_why(err_n2)}）")
        if not n2_ok:
            fails += 1
        print(f"  {'OK  ' if ok_p1 else 'FAIL'} 正对照（#6）：完整守卫的头包含两次 ⇒ 编译通过"
              + ("（不把两次包含本身当错）" if ok_p1 else f"（{_why(err_p1)}）"))
        if not ok_p1:
            fails += 1
        checks += 3

        # ⑥ 链接级负对照（B10）：矩阵每格的**真链接**必须有牙。
        #    编译探针只看同一个 TU；`extern "C"` 少一处导致「预处理相同、C++ 链接名
        #    不同」时，拆成两个 TU 才被链接器抓住。夹具两个合成头各声明一个函数：
        #    A/B 都带 extern "C" ⇒ 跨 TU 链接通过（正对照）；任一侧去掉 extern "C"
        #    ⇒ 定义侧变 C++ 修饰名、引用侧按 C 链接找 ⇒ undefined（负对照，必须红）。
        def _fx_lh(guard: str, sym: str, c_link: bool) -> str:
            ls = [f"#ifndef {guard}", f"#define {guard}"]
            if c_link:
                ls += ["#ifdef __cplusplus", 'extern "C" {', "#endif"]
            ls.append(f"int {sym}(int v);")
            if c_link:
                ls += ["#ifdef __cplusplus", "}", "#endif"]
            ls.append("#endif")
            return "\n".join(ls) + "\n"

        lfx = {
            "a": scratch / "self_test_link_a.h",
            "a_bad": scratch / "self_test_link_a_no_c.h",
            "b": scratch / "self_test_link_b.h",
            "b_bad": scratch / "self_test_link_b_no_c.h",
        }

        def _lp(ka: str, kb: str, tag: str):
            sa = link_symbols(scratch, [lfx[ka].name])
            sb = link_symbols(scratch, [lfx[kb].name])
            ldirs = [Path(api_dir), scratch]
            ba = _link_tu([lfx[ka].name], sa, sb, with_main=True, scan_dirs=ldirs)
            bb = _link_tu([lfx[kb].name], sb, sa, with_main=False, scan_dirs=ldirs)
            return link_pair(zig, repo, api_dir, [scratch], ba, bb, tag)

        try:
            lfx["a"].write_text(_fx_lh("STFS_FX_LINK_A_H", "stfs_fx_link_a", True), encoding="utf-8")
            lfx["a_bad"].write_text(_fx_lh("STFS_FX_LINK_A_BAD_H", "stfs_fx_link_a", False), encoding="utf-8")
            lfx["b"].write_text(_fx_lh("STFS_FX_LINK_B_H", "stfs_fx_link_b", True), encoding="utf-8")
            lfx["b_bad"].write_text(_fx_lh("STFS_FX_LINK_B_BAD_H", "stfs_fx_link_b", False), encoding="utf-8")
            l_ok, l_err = _lp("a", "b", "self_pos")
            la_ok, la_err = _lp("a_bad", "b", "self_neg_a")
            lb_ok, lb_err = _lp("a", "b_bad", "self_neg_b")
        finally:
            for f in lfx.values():
                try:
                    f.unlink()
                except OSError:
                    pass
        print(f"  {'OK  ' if l_ok else 'FAIL'} 正对照（B10 链接）：两端头都带 `extern \"C\"` ⇒ 跨 TU 链接通过"
              + ("" if l_ok else f"（{_why(l_err)}）"))
        if not l_ok:
            fails += 1
        la_red = (not la_ok) and (("undefined" in la_err.lower()) or ("stfs_fx_link_a" in la_err))
        print(f"  {'OK  ' if la_red else 'FAIL'} 负对照⑤（B10 链接）：A 头去掉 `extern \"C\"` 一处 ⇒ 链接判据红"
              + (f"（{_why(la_err)}）" if not la_ok else "（竟然链过了 —— 链接判据没牙）"))
        if not la_red:
            fails += 1
        lb_red = (not lb_ok) and (("undefined" in lb_err.lower()) or ("stfs_fx_link_b" in lb_err))
        print(f"  {'OK  ' if lb_red else 'FAIL'} 负对照⑥（B10 链接）：B 头去掉 `extern \"C\"` 一处 ⇒ 链接判据红"
              + (f"（{_why(lb_err)}）" if not lb_ok else "（竟然链过了 —— 链接判据没牙）"))
        if not lb_red:
            fails += 1
        checks += 3

    print(f"\n==== 自检：通过 {checks - fails} 项，失败 {fails} 项 ====")
    return 1 if fails else 0


#: 全 1 值（"钉死"的另一半）：只出现符号名**不算**钉值（Lead 2026-11-13 更严版）。
PIN_ONES = re.compile(r"~\s*0[uUlL]*\b|~\s*\(\s*[A-Za-z_]\w*\s*\)\s*0|UINT64_MAX|UINT64_C\(\s*0[xX][fF]{16}\s*\)|0[xX][fF]{16}")

#: 编译期断言的三类写法（本仓主用 STFS_BLK_LOCK）。
ASSERT_RE = re.compile(r"(STFS_BLK_LOCK|STATIC_ASSERT|_Static_assert)\s*\(\s*([A-Za-z_]\w*)\s*,([^;]*)")


def has_ifndef_guard(text: str, sym: str) -> bool:
    """这个头里有没有 `#ifndef <sym>` 守卫（"我自己带一份副本"的前提）。"""
    return re.search(r"#\s*ifndef\s+" + re.escape(sym) + r"\b", text) is not None


def pin_assertion(text: str, sym: str):
    """找"把 `sym` 的值钉死"的编译期断言 ⇒ `(断言名, 断言原文)` 或 None。

    **更严版（Lead 2026-11-13）**：表达式里必须**同时**出现符号名与全 1 值 ——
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
    # 2026-12-16：**包内共享头**（spec.internal_headers）不是对外契约 ⇒ 不进公开面
    _internal = set(getattr(spec, "internal_headers", ()) or ())
    for n in list(spec.headers) + ([spec.format_header] if spec.format_header else []):
        if n in _internal:
            continue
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
    scratch = Path(os.environ.get("STFS_COEXIST_DIR", str(repo / "verify" / ".coexist")))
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


# ── 跨 TU 链接探针（B10，2026-12-15）────────────────────────────────────────
# 编译探针看不见「预处理相同、C++ 链接名不同」：两个头各自单独编过、合进一个
# 程序时，一边的声明落在 extern "C" 内、另一边漏了（40 的 meta_internal.h guard
# 事故 #6 同类）——同 TU 编译不一定报，拆成两个 TU 才被链接器抓住。
# 矩阵每一项编译通过后再走这一步：两个 .cpp 各 include 自己那包的头；
#   TU_A：按 A 头里的声明**定义** A 的符号，并按「头承诺的 C 链接」**引用** B 的符号
#   TU_B：按 B 头里的声明**定义** B 的符号，并引用 A 的符号
# zig c++ -c 各出一个 .o，再 zig c++ 链成可执行；undefined reference 即红。
_RE_LINK_PROTO = re.compile(
    r"^([A-Za-z_][A-Za-z0-9_ ]*?(?:\s*\*+)?)\s*\b((?:stfs|d0)_[a-z0-9_]+)\s*\(([^;{}]*)\)\s*;\s*$")


def link_symbols(pkg_dir: Path, headers: list[str]) -> list[tuple[str, str]]:
    """每个公开头挑第一条**顶格单行**函数原型；返回 [(声明原文, 符号名)]。

    只认 `stfs_*` / `d0_*`（排除头里顺手声明的 libc 名字）；必须从零列起头
    （缩进行是函数体内的 `return foo(...)`，不是原型）。同名符号只取首次。
    """
    out: list[tuple[str, str]] = []
    seen: set[str] = set()
    for h in headers:
        f = pkg_dir / h
        if not f.exists():
            continue
        text = pkg.strip_c_comments(f.read_text(encoding="utf-8", errors="replace"))
        for ln in text.splitlines():
            if not ln or ln[0].isspace() or ln.startswith("#"):
                continue
            m = _RE_LINK_PROTO.match(ln)
            if not m:
                continue
            ret = m.group(1).strip()
            name = m.group(2)
            if "typedef" in ret or "static" in ret or "inline" in ret:
                continue
            if name in seen:
                continue
            seen.add(name)
            out.append((ln.strip(), name))
            break
    return out


def _link_def(decl: str, name: str) -> str:
    """把一条函数原型改写成定义（空体 / 返回 `{}`）——按声明原样，不重打签名。"""
    prefix = decl[: decl.index("(")]
    ret = prefix[: prefix.rfind(name)].strip()
    body = "{}" if ret == "void" else "{ return {}; }"
    return decl[:-1].rstrip() + " " + body


def _declared_names(scan_dirs: list[Path], headers: list[str]) -> set[str]:
    """这些头及其递归 include 闭包里出现过的函数名（`name(` 形式）。

    用来判断「对方符号是否已经在我这 TU 的头闭包里声明过」——已经声明过就
    直接用那个声明取地址（再补一条通用 extern \"C\" 原型会与真实原型冲突）。"""
    names: set[str] = set()
    seen: set[Path] = set()
    stack: list[Path] = []
    for d in scan_dirs:
        for h in headers:
            p = d / h
            if p.exists():
                stack.append(p)
    while stack:
        p = stack.pop()
        try:
            rp = p.resolve()
        except OSError:
            continue
        if rp in seen:
            continue
        seen.add(rp)
        text = pkg.strip_c_comments(p.read_text(encoding="utf-8", errors="replace"))
        names.update(re.findall(r"\b([A-Za-z_]\w*)\s*\(", text))
        for m in re.finditer(r'^\s*#\s*include\s+"([^"]+)"', text, re.M):
            for d in scan_dirs:
                q = d / m.group(1)
                if q.exists():
                    stack.append(q)
                    break
    return names


def _link_tu(own_headers: list[str], own_syms, partner_syms, with_main: bool,
             scan_dirs: list[Path]) -> str:
    """一个链接探针 TU：include 自己那包的头 → 定义自己的符号 → 按「头承诺的
    C 链接」（extern "C" 原型）引用对方符号；with_main 的一侧带 main。"""
    declared = _declared_names(scan_dirs, own_headers)
    lines = ['#include "stfs.h"']
    lines += [f'#include "{h}"' for h in own_headers]
    for decl, name in own_syms:
        lines.append(_link_def(decl, name))
    for _decl, name in partner_syms:
        # 对方符号只按**链接名**引用（C 链接不带签名）：不复制对方原型 —— 对方的类型
        # 不在本 TU 的头里，复制过来会因缺 typedef 编译不过；extern "C" 的符号名
        # 才是这一步要验的东西（extern "C" 漏一处 ⇒ 定义侧变 C++ 修饰名 ⇒ 这里 undefined）。
        # 已有声明（含经其它头间接带进来的）就沿用它，避免与真实原型冲突。
        if name not in declared:
            lines.append(f'extern "C" void {name}();')
    if with_main:
        lines.append("int main() { return 0; }")
    # 每个 TU 都对对方符号发出一处真引用（volatile 全局指针初始化的重定位，不会被优化掉）：
    # 只写 extern "C" 原型而不引用的话，链接器根本不需要那个符号，负对照就抓不到。
    role = "a" if with_main else "b"
    for i, (_decl, name) in enumerate(partner_syms):
        lines.append(f"void (*volatile stfs_link_ref_{role}_{i})() = (void (*)())&{name};")
    return "\n".join(lines) + "\n"


def link_pair(zig: str, repo: Path, api: str, inc_dirs: list[Path],
              body_a: str, body_b: str, tag: str = "pair"):
    """两个 .cpp 各自 zig c++ -c，再 zig c++ 链成可执行；返回 (ok, stderr)。"""
    scratch = Path(os.environ.get("STFS_COEXIST_DIR", str(repo / "verify" / ".coexist"))) / "link"
    scratch.mkdir(parents=True, exist_ok=True)
    a_cpp, b_cpp = scratch / f"{tag}_a.cpp", scratch / f"{tag}_b.cpp"
    a_o, b_o, exe = scratch / f"{tag}_a.o", scratch / f"{tag}_b.o", scratch / f"{tag}.exe"
    a_cpp.write_text(body_a, encoding="utf-8")
    b_cpp.write_text(body_b, encoding="utf-8")
    cmd = [zig, "c++", "-std=c++17", "-c", "-I", api]
    for d in inc_dirs:
        cmd += ["-I", str(d)]
    for src, obj in ((a_cpp, a_o), (b_cpp, b_o)):
        r = subprocess.run(cmd + [str(src), "-o", str(obj)],
                           capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode != 0:
            return False, f"compile {src.name}: " + (r.stderr or "") + (r.stdout or "")
    r = subprocess.run([zig, "c++", str(a_o), str(b_o), "-o", str(exe)],
                       capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode != 0:
        return False, "link: " + (r.stderr or "") + (r.stdout or "")
    return True, ""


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
        return self_test(api, zig, repo)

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

    print("\n=== 1. 两两共存矩阵（行 include 列，均含 stfs.h；每格 = 同 TU 编译 + 跨 TU 真链接）===")
    head = "".join(f"{n.split('-')[0]:>6}" for n, _, _ in pkgs)
    print(f"{'':<24}{head}")
    fails: list[tuple[str, str, str]] = []
    link_fails: list[tuple[str, str, str]] = []
    link_syms = {name: link_symbols(d, hs) for name, d, hs in pkgs}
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
            if not ok:
                fails.append((na, nb, err))
            else:
                # B10：编译过了还不够 —— 两个 .cpp 各 include 自己那包的头（拆成跨 TU），
                # 各自按本包头里的声明定义符号、并按「头承诺的 C 链接」引用对方符号，
                # 再真链成可执行；链接名分叉（extern "C" 漏一处）在这里才现形。
                sa, sb = link_syms[na], link_syms[nb]
                ldirs = [Path(api), da, db] + all_dirs
                la = _link_tu(ha, sa, sb, with_main=True, scan_dirs=ldirs)
                lb = _link_tu(hb, sb, sa, with_main=False, scan_dirs=ldirs)
                lok, lerr = link_pair(zig, repo, api, [da, db] + all_dirs, la, lb,
                                      f"p{i:02d}_{j:02d}")
                if not lok:
                    ok = False
                    link_fails.append((na, nb, lerr))
            row += f"{'OK' if ok else 'FAIL':>6}"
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

    # 链接失败同样去重（A×B 与 B×A 同一对）
    lseen = set()
    link_uniq = []
    for na, nb, err in link_fails:
        k = tuple(sorted((na, nb)))
        if k in lseen:
            continue
        lseen.add(k)
        link_uniq.append((k[0], k[1], err))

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
                # **三档**（Lead 2026-11-13）：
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
    print(f"两两链接失败：{len(link_uniq)} 对（去重后）")
    for na, nb, err in link_uniq:
        first = [l for l in err.strip().splitlines()
                 if "error:" in l or "undefined" in l][:3]
        print(f"  · {na} × {nb}（跨 TU 链接）")
        for l in first:
            print(f"      {l.strip()}")
    # PINNED **单独计数**，不混进 OK 或 FAIL（Lead 2026-11-13）
    print(f"API 符号遮蔽：FAIL {len(shadow)} 处 / PINNED {len(pinned)} 处（PINNED 不计红，逐条列在上方）")
    if not uniq and not link_uniq and not base_bad and not shadow:
        print("  （全部共存、跨 TU 链接通过、无遮蔽 —— 公开头词汇表一致且不侵犯 API）")
    return 1 if (uniq or link_uniq or base_bad or shadow) else 0


if __name__ == "__main__":
    sys.exit(main())
