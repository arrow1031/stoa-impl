#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
check_deps.py — 依赖权属与重复编译的封口校验
============================================================================
问题（本工具要封的口子）
    每个包用 `sources` 声明**自有**源、用 `link_only` 声明"依赖方需链接的别包源"。
    包级构建各自成二进制，所以 `link_only` 里重复引用同一个源**看不出问题**——
    例如 `20/safepath.c` 同时出现在 30 与 40 的 `link_only` 中。
    但一旦出现聚合构建（把多个包的闭包并起来），同一个源就会被编译多次，
    结果是 `multiple definition` 链接失败；而包级测试**永远抓不到**。

    解析逻辑本身在共享库 `verify/stfs_pkg.py` 里（`resolve_dependencies`），
    与 `PackageSpec` 同源——本文件只负责**把它跑起来、报出来、并加一道经验证明**。
    后续任何聚合构建（合练、集成二进制）应当直接调用那份权威解析，不要自己拼清单。

六道检查
    A 源归属    —— 自有源必须写在本包目录内；跨包同名源点名（重复实现的嫌疑）
    B link_only —— 必须指向**他人拥有**的真实源（不得指向自己/不存在的包/拼错名）
    C 去重解析  —— 给出聚合构建用的权威去重源集合；重复引用只算一次并登记来源
    D 合并链接冒烟 —— 用去重后的集合链成**一个可执行文件**，证明无重复符号；
                      并做**负对照**（不去重时多链一份副本对象，必须如期报重复符号）
    E 头文件副本/遮蔽 —— 包内 API 头副本、跨包同名头内容相同（副本）、有依赖关系
                      却同名不同内容（`-I` 顺序造成**静默遮蔽**）、跨包同名
                      **include guard**（同时包含时后者被静默跳过；含 `test/`）——
                      重复的 `.c` 会被链接器抓到，头文件层面的问题谁都不报错，只能机器查
    F 规则重写  —— 布局/格式**推导公式**在非所有者包里被重写（登记表驱动，
                      `verify/rule_registry.py`）。编译器与链接器都抓不到这一类：
                      两侧漂移后消费者会去读写**另一个扇区**而无一处报错。
                      新出现的重写 FAIL；已登记的债务打印出来（可见）；债务还清后
                      提醒删登记行但不拦 CI；测试侧独立复算永久允许。

另有 31 例**自检**：每次运行先喂进已知坏/好形态，必须恰好被抓到——防"校验器悄悄
失效、于是所有检查都报 PASS"这种最危险的失败模式。

用法
    python verify/check_deps.py                 # A/B/C/E/F（CI 默认，不需要编译器）
    python verify/check_deps.py --link-smoke    # 追加 D
    python verify/check_deps.py --json          # 机器可读输出
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import pathlib as _pl
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import stfs_pkg as nspkg  # noqa: E402  —— 复用共享库：依赖解析 + zig/stfs.h 定位
import rule_registry  # noqa: E402  —— 规则重写登记表（F 段）
import _tmpdir  # noqa: E402  —— 临时目录唯一实现（0700 在受限令牌下不可用）

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except Exception:  # pragma: no cover
    pass


# ------------------------------------------------------------------ E 头文件副本与遮蔽
#
# 重复的 `.c` 会被链接器抓到（D 段就是在证明这件事），但**同名头文件的遮蔽是静默的**：
# 聚合链接时 `-I` 顺序决定谁生效，谁都不会报错。所以这条必须机器查。
# 规则：
#   1 包目录内出现 API 头副本（`stfs.h` / `index.d.ts`）——ABI 单一事实源，绝不允许；
#   2 两包之间存在**同名**头文件且内容相同 —— 铁证是副本（对方更新不会同步）；
#   3 两包之间同名但内容不同，且**其中一包依赖另一包** —— 遮蔽必然有害（FAIL）；
#     无依赖关系时只记警告（可能是巧合命名）。

API_HEADER_NAMES = ("stfs.h", "index.d.ts")


def scan_package_headers(root: Path, specs):
    """扫各包**根目录**的头文件（`test/` 与产物目录不计）：{包: {文件名: sha256}}。"""
    import hashlib

    out: dict[str, dict[str, str]] = {}
    for pn, _spec in specs:
        d = root / pn
        if not d.is_dir():
            continue
        files: dict[str, str] = {}
        for p in sorted(d.glob("*.h")) + sorted(d.glob("*.hpp")):
            files[p.name] = hashlib.sha256(p.read_bytes()).hexdigest()[:16]
        out[pn] = files
    return out


def compare_headers(header_hashes: dict[str, dict[str, str]], deps: dict[str, set[str]]):
    """纯函数（可自检）：返回 (违规, 警告)。deps[甲] = 甲依赖的包集合（双向都算遮蔽风险）。"""
    violations, warnings = [], []
    names = sorted(header_hashes)
    for i, a in enumerate(names):
        for b in names[i + 1:]:
            shared = sorted(set(header_hashes[a]) & set(header_hashes[b]))
            related = b in deps.get(a, set()) or a in deps.get(b, set())
            for h in shared:
                same = header_hashes[a][h] == header_hashes[b][h]
                if same:
                    violations.append(
                        f"`{h}` 在 {a} 与 {b} 里内容完全相同 —— 副本（对方更新不会同步）；"
                        f"应直接 include 对方冻结头")
                elif related:
                    violations.append(
                        f"`{h}` 在 {a} 与 {b} 里同名但内容不同，且二者有依赖关系 —— "
                        f"`-I` 顺序会造成**静默遮蔽**，谁生效不可预期；须改名或删除其一")
                else:
                    warnings.append(f"`{h}` 在 {a} 与 {b} 里同名（内容不同，无依赖关系）—— 留意见名知义")
    return violations, warnings


def scan_header_guards(root: Path, specs) -> dict[str, list[str]]:
    """扫各包**全部**头文件（含 `test/`）的 include guard：{guard: [限定路径]}。

    为什么必须含 `test/`：包级 `sources`/`headers` 之外的测试头也在同一仓库里，
    而 `test_device.h` 这类文件三包各有一份——**同名 + 同 guard** 时，同一 TU
    同时包含两者会**静默跳过**后者（`#ifndef` 已定义），谁都不报错。
    """
    guards: dict[str, list[str]] = {}
    for pn, _spec in specs:
        d = root / pn
        if not d.is_dir():
            continue
        for p in sorted(d.rglob("*.h")):
            rel = p.relative_to(d)
            if "build" in rel.parts:      # 产物目录不算
                continue
            try:
                text = p.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            m = re.search(r"^[ \t]*#[ \t]*ifndef[ \t]+([A-Za-z_]\w*)[ \t]*$", text, re.M)
            if m:
                guards.setdefault(m.group(1), []).append(f"{pn}/{rel.as_posix()}")
    return guards


def compare_guards(guards: dict[str, list[str]]) -> list[str]:
    """纯函数（可自检）：同一 guard 名出现在 **≥2 个包**里 → 静默跳过风险。

    包内重复用同一个 guard 或"同名文件用不同 guard"**都不算问题**——
    只有跨包同名才构成遮蔽（这正是 check_deps E 段存在的理由）。
    """
    out = []
    for g, paths in sorted(guards.items()):
        pkgs = sorted({p.split("/", 1)[0] for p in paths})
        if len(pkgs) > 1:
            out.append(f"跨包同名 include guard `{g}`：{'、'.join(sorted(paths))} —— "
                       f"同一 TU 同时包含时**后者被静默跳过**；请按 "
                       f"`<包头>_<包号>_...` 区分（如 `STFS_TEST20_DEVICE_H`）")
    return out


def check_headers(root: Path, specs, deps):
    violations, warnings = [], []
    for pn, _spec in specs:
        for nm in API_HEADER_NAMES:
            if (root / pn / nm).exists():
                violations.append(
                    f"{pn}: 包目录内出现 API 头副本 `{nm}` —— ABI 单一事实源在 fs-api-design，"
                    f"实现侧不得自建副本")
    v2, w2 = compare_headers(scan_package_headers(root, specs), deps)
    v3 = compare_guards(scan_header_guards(root, specs))
    return violations + v2 + v3, warnings + w2


# ------------------------------------------------------------------ F 规则重写（登记表驱动）

def collect_rule_texts(root: Path, specs):
    """各包**声明的**实现源 / 测试源 / 头文件文本：{限定路径: 文本}。

    只读包自己声明的文件——别包的源不由本包声明（A/B 段已保证），产物目录不进来。
    头文件用于 F 段的"所有者必须真的提供唯一实现点"检查（光没人重写 ≠ 已单点化）。
    """
    impl, tests, headers = {}, {}, {}
    for pn, spec in specs:
        for rel in spec.sources:
            p = root / pn / rel
            if p.exists():
                impl[f"{pn}/{rel}"] = p.read_text(encoding="utf-8", errors="replace")
        for rel in spec.tests:
            p = root / pn / rel
            if p.exists():
                tests[f"{pn}/{rel}"] = p.read_text(encoding="utf-8", errors="replace")
        for rel in spec.headers:
            p = root / pn / rel
            if p.exists():
                headers[f"{pn}/{rel}"] = p.read_text(encoding="utf-8", errors="replace")
    return impl, tests, headers


def check_shared_refs(root: Path, graph):
    """校验 `link_only` 里的**共享设施源**（`verify/**`）：存在、是文件、不指向产物目录。

    为什么单列：共享设施源**没有所有者包**（A/B 段的"一包一主"查不到它），
    所以"路径写错"不会被 A/B 段抓住——那正是本函数存在的理由。
    规则见 `10-公共约定` §14.1；`link_only` 允许它，语义是"依赖但不属本包交付面"。
    """
    violations, notices = [], []
    for s in sorted(set(graph.shared_refs)):
        p = root / s
        if not p.exists():
            violations.append(
                f"link_only 的共享设施源 `{s}` 不存在（相对仓根 {root}）——"
                f"共享设施改路径要同步改引用方")
        elif p.is_dir():
            violations.append(f"link_only 的共享设施源 `{s}` 是目录，应指向具体源文件")
        elif "build" in p.relative_to(root).parts:
            violations.append(f"link_only 的共享设施源 `{s}` 指向产物目录")
    if graph.shared_refs:
        notices.append("共享设施源（link_only）：" + "、".join(sorted(set(graph.shared_refs))))
    return violations, notices


# ------------------------------------------------------------------ 自检（校验器自己的牙齿）

def dep_edges(graph) -> dict[str, set[str]]:
    """包 → 它依赖的包集合（来自 includes 与 link_only 的目录前缀）。"""
    deps: dict[str, set[str]] = {}
    for pn, spec in graph.specs:
        s = set(spec.includes)
        s |= {x.split("/", 1)[0] for x in spec.link_only if "/" in x}
        deps[pn] = {d for d in s if d != pn}
    return deps


def _spec(name, sources=(), link_only=(), includes=()):
    return nspkg.PackageSpec(name=name, sources=list(sources), headers=[], tests=[],
                             link_only=list(link_only), includes=list(includes))


def self_test():
    """喂进已知的坏形态，必须恰好被抓到——否则这个校验器本身不可信。

    返回 (通过数, 总用例数, 失败说明)。每次运行都会自证，避免"校验器悄悄失效、
    于是所有检查都报 PASS"这种最危险的失败模式。
    """
    def ok_graph(pkgs):
        specs, _ = pkgs, None
        return nspkg.resolve_dependencies(list(specs))

    cases: list[tuple[str, object, str]] = []

    # 1 合法依赖：20 自有 a.c，30 只 link_only 引用它
    cases.append((
        "合法依赖（link_only 指向别包自有源）",
        ok_graph([("20-low", _spec("20-low", ["a.c"])),
                  ("30-up", _spec("30-up", ["b.c"], link_only=["20-low/a.c"]))]),
        "ok"))
    # 2 越界自有源：把别包的源写进自己的 sources
    cases.append((
        "越界自有源（sources 含路径分隔符）",
        ok_graph([("20-low", _spec("20-low", ["a.c"])),
                  ("30-up", _spec("30-up", ["../20-low/a.c"]))]),
        "own"))
    # 3 link_only 指向本包
    cases.append((
        "link_only 指向本包的源",
        ok_graph([("30-up", _spec("30-up", ["b.c"], link_only=["30-up/b.c"]))]),
        "link"))
    # 4 link_only 指向不存在的包
    cases.append((
        "link_only 指向不存在的实现包",
        ok_graph([("30-up", _spec("30-up", ["b.c"], link_only=["99-ghost/z.c"]))]),
        "link"))
    # 5 link_only 拼错文件名：包存在，但对方没这个源
    cases.append((
        "link_only 拼错文件名（对方无此源）",
        ok_graph([("20-low", _spec("20-low", ["a.c"])),
                  ("30-up", _spec("30-up", ["b.c"], link_only=["20-low/aa.c"]))]),
        "link"))
    # 6 link_only 缺包目录前缀
    cases.append((
        "link_only 缺包目录前缀",
        ok_graph([("30-up", _spec("30-up", ["b.c"], link_only=["a.c"]))]),
        "link"))
    # 7 跨包同名源 → 只记嫌疑，不判违规（可能是巧合命名，交给聚合链接兜）
    cases.append((
        "跨包同名源（重复实现嫌疑，非违规）",
        ok_graph([("20-low", _spec("20-low", ["util.c"])),
                  ("30-up", _spec("30-up", ["util.c"]))]),
        "suspect"))
    # 8 去重：同一源被 3 处引用（1 次自有 + 2 次 link_only），聚合只编译一次
    cases.append((
        "去重解析（5 处引用 → 3 个源）",
        ok_graph([("20-low", _spec("20-low", ["a.c"])),
                  ("30-up", _spec("30-up", ["b.c"], link_only=["20-low/a.c"])),
                  ("40-meta", _spec("40-meta", ["c.c"], link_only=["20-low/a.c"]))]),
        "dedup3"))

    passed, failures = 0, []
    for label, g, expect in cases:
        if expect == "ok":
            good = g.ok
        elif expect == "own":
            good = len(g.own_violations) == 1 and not g.link_violations
        elif expect == "link":
            good = len(g.link_violations) == 1 and not g.own_violations
        elif expect == "suspect":
            good = g.ok and len(g.suspects) == 1
        elif expect == "dedup3":
            good = g.ok and g.total_refs == 5 and len(g.dedup_sources) == 3
        else:  # pragma: no cover
            good = False
        if good:
            passed += 1
        else:
            failures.append(f"{label} —— 期望 {expect}，实得 "
                            f"own={g.own_violations} link={g.link_violations} "
                            f"suspects={g.suspects} refs={g.total_refs} dedup={len(g.dedup_sources)}")

    # —— E 段（头文件副本 / 遮蔽）的自检 ——
    hdr_cases = [
        ("头文件：跨包同名同内容 = 副本",
         ({"20-a": {"same.h": "aaa"}, "30-b": {"same.h": "aaa"}}, {"30-b": {"20-a"}}),
         "violation"),
        ("头文件：同名不同内容且有依赖 = 静默遮蔽",
         ({"20-a": {"same.h": "aaa"}, "30-b": {"same.h": "bbb"}}, {"30-b": {"20-a"}}),
         "violation"),
        ("头文件：同名不同内容且无依赖 = 仅警告",
         ({"20-a": {"same.h": "aaa"}, "30-b": {"same.h": "bbb"}}, {}),
         "warning"),
        ("头文件：各自独立命名 = 干净",
         ({"20-a": {"safepath.h": "aaa"}, "30-b": {"storage.h": "bbb"}}, {"30-b": {"20-a"}}),
         "clean"),
    ]
    for label, (hh, deps), expect in hdr_cases:
        v, w = compare_headers(hh, deps)
        if expect == "violation":
            good = len(v) == 1 and not w
        elif expect == "warning":
            good = not v and len(w) == 1
        else:
            good = not v and not w
        if good:
            passed += 1
        else:
            failures.append(f"{label} —— 期望 {expect}，实得 violations={v} warnings={w}")

    # —— F 段（规则重写登记表）的自检 ——
    pat = r"&\s*~\s*1023u?\b"
    fake = {
        "id": "FAKE", "rule": "示例推导", "owner": "20-owner", "planned": "导出 inline",
        "spec": "§14.4", "impl_patterns": [pat], "test_patterns": [pat],
        "registered": {"40-user/x.c": 1},
    }
    one = "uint64_t a = (cap / 2u) & ~1023u;\n"
    rule_cases = [
        ("规则重写：非所有者新增一处（超登记）→ 违规",
         ({f"40-user/x.c": one + one}, {}), "violation"),
        ("规则重写：正好等于登记处数 → 仅记录",
         ({"40-user/x.c": one}, {}), "notice"),
        ("规则重写：所有者自己写的 → 不算违规",
         ({"20-owner/own.c": one + one + one}, {}), "clean"),
        ("规则重写：测试侧独立复算 → 允许",
         ({}, {"40-user/test/t.c": one}), "clean"),
        ("规则重写：登记过期（已无重写）→ 提醒但不是违规",
         ({"40-user/x.c": "int nothing;\n"}, {}), "stale"),
    ]
    for label, (impl, tests), expect in rule_cases:
        v, n = rule_registry.evaluate(fake, impl, tests)
        if expect == "violation":
            good = len(v) == 1
        elif expect == "notice":
            good = not v and len(n) == 1
        elif expect == "stale":
            good = not v and any("过期" in x for x in n)
        else:
            good = not v
        if good:
            passed += 1
        else:
            failures.append(f"{label} —— 期望 {expect}，实得 violations={v} notices={n}")

    # —— E 段（跨包 include guard 撞名）的自检 ——
    guard_cases = [
        ("守卫：两包同名 guard → 静默跳过风险",
         {"STFS_TEST_DEVICE_H": ["20-a/test/test_device.h", "40-c/test/test_device.h"]},
         "violation"),
        ("守卫：同包内重复用同名 guard → 不算问题",
         {"STFS_SAME_H": ["20-a/x.h", "20-a/y.h"]}, "clean"),
        ("守卫：同名文件但 guard 各带包号 → 干净",
         {"STFS_TEST20_DEVICE_H": ["20-a/test/test_device.h"],
          "STFS_TEST40_DEVICE_H": ["40-c/test/test_device.h"]}, "clean"),
        ("守卫：不同名 guard → 干净",
         {"STFS_A_H": ["20-a/x.h"], "STFS_B_H": ["40-c/y.h"]}, "clean"),
    ]
    for label, guards, expect in guard_cases:
        v = compare_guards(guards)
        good = (len(v) == 1) if expect == "violation" else (not v)
        if good:
            passed += 1
        else:
            failures.append(f"{label} —— 期望 {expect}，实得 violations={v}")

    # —— F 段"所有者必须真的提供唯一实现点"的自检 ——
    fake2 = dict(fake)
    fake2["owner_symbols"] = ["stfs_owner_rule"]
    owner_hdr = {"20-owner/layout.h": "static inline uint64_t stfs_owner_rule(uint64_t x) { return x; }\n"}
    cases2 = [
        ("F：所有者头里有唯一实现点 → 干净", owner_hdr, "clean"),
        ("F：所有者头里没有该符号 → 违规（零重写 ≠ 已单点化）",
         {"20-owner/layout.h": "/* 只有注释，没有实现 */\n"}, "violation"),
    ]
    for label, hdrs, expect in cases2:
        v, _n = rule_registry.evaluate(fake2, {}, {}, hdrs)
        good = (len(v) == 1) if expect == "violation" else (not v)
        if good:
            passed += 1
        else:
            failures.append(f"{label} —— 期望 {expect}，实得 violations={v}")

    # —— 共享设施源（link_only 允许 `verify/**`）的自检 ——
    class _G:  # 只为自检造一个最小图对象
        def __init__(self, refs):
            self.shared_refs = refs

    shared_cases = [
        ("共享设施源：存在的 verify/ 源 → 通过",
         _G(["verify/fixtures/stfs_fixture.c"]), "clean"),
        ("共享设施源：路径写错 → 违规（A/B 段查不到它，只能靠这一条）",
         _G(["verify/fixtures/does_not_exist.c"]), "violation"),
        ("共享设施源：指向目录 → 违规",
         _G(["verify/fixtures"]), "violation"),
    ]
    for label, graph, expect in shared_cases:
        v, _n = check_shared_refs(ROOT, graph)
        good = (len(v) == 1) if expect == "violation" else (not v)
        if good:
            passed += 1
        else:
            failures.append(f"{label} —— 期望 {expect}，实得 violations={v}")

    # —— 独立原型登记（包发现规则本身）的自检 ——
    # 规则：实现包 = 命名匹配 PKG_DIR_RE 且**未**登记在 INDEPENDENT_PROTOTYPE_DIRS；
    # 登记只能罩住「既无 SPEC 又无 verify_freeze.py」的目录——长出任一资格证据就必须撤登记
    # （半准入 = 违规），否则"登记表"就是第二个「缺 SPEC 也能躲」的洞。
    reg_cases: list[tuple[str, bool, str]] = []
    with _tmpdir.tmpdir(prefix="check_deps_reg_") as td:
        root = Path(td)
        d0 = root / "C0-独立原型"        # 登记在册：有自己的 build.py，但无 SPEC / verify_freeze
        d0.mkdir()
        (d0 / "build.py").write_text("print('own cli')\n", encoding="utf-8")
        d1 = root / "30-真包"             # 未登记的真包：有 SPEC
        d1.mkdir()
        (d1 / "build.py").write_text("SPEC = object()\n", encoding="utf-8")
        saved = nspkg.INDEPENDENT_PROTOTYPE_DIRS
        nspkg.INDEPENDENT_PROTOTYPE_DIRS = {"C0-独立原型": "自检夹具"}
        try:
            names = [p.name for p in nspkg.iter_pkg_dirs(root)]
            reg_cases.append(("独立原型登记：只罩住自己，未登记的真包照样枚举",
                              names == ["30-真包"], f"names={names}"))
            v = nspkg.independent_claim_violations(root)
            reg_cases.append(("独立原型登记：无资格证据的登记项零违规", v == [], f"v={v}"))
            (d0 / "build.py").write_text("SPEC = object()\n", encoding="utf-8")
            v = nspkg.independent_claim_violations(root)
            reg_cases.append(("独立原型登记：长出 SPEC ⇒ 违规（不许半准入躲在登记里）",
                              len(v) == 1 and "SPEC" in v[0], f"v={v}"))
            (d0 / "build.py").write_text("print('own cli')\n", encoding="utf-8")
            (d0 / "verify_freeze.py").write_text("raise SystemExit(0)\n", encoding="utf-8")
            v = nspkg.independent_claim_violations(root)
            reg_cases.append(("独立原型登记：长出 verify_freeze.py ⇒ 违规",
                              len(v) == 1 and "verify_freeze" in v[0], f"v={v}"))
            (d0 / "verify_freeze.py").unlink()
            nspkg.INDEPENDENT_PROTOTYPE_DIRS = {"C0-独立原型": "自检夹具", "D0-已撤目录": "自检夹具"}
            v = nspkg.independent_claim_violations(root)
            reg_cases.append(("独立原型登记：登记项目录不存在 ⇒ 违规（登记过期）",
                              len(v) == 1 and "不存在" in v[0], f"v={v}"))
        finally:
            nspkg.INDEPENDENT_PROTOTYPE_DIRS = saved
    for label, good, detail in reg_cases:
        if good:
            passed += 1
        else:
            failures.append(f"{label} —— {detail}")
    return (passed, len(cases) + len(hdr_cases) + len(rule_cases) + len(guard_cases)
            + len(cases2) + len(shared_cases) + len(reg_cases), failures)


# ------------------------------------------------------------------ 合并链接冒烟

def link_smoke(graph, out_dir: Path):
    """把去重后的全部源各编译一次并链成可执行文件 → 链接器证明无重复符号。

    另做一次**负对照**：按"不去重"的朴素方式（重复源多链一份**独立副本对象**）
    再链一次，必须失败。否则说明这次冒烟根本没有牙齿（例如全部符号都是
    static/local），此时重复编译其实无害，但必须如实报出来，不能假装校验通过。

    实测（zig 0.15 / lld-link）：把**完全相同的路径**传两遍会被驱动去重而链过；
    同内容但不同路径的对象仍报 `duplicate symbol`。真实聚合构建里各包各建各的
    `.o`（路径必然不同，甚至因 -I/宏不同而内容不同），故副本才是忠实的负对照。
    """
    zig = nspkg.find_zig(ROOT)
    if not zig:
        return None, "未找到 zig（设 ZIG 环境变量、或放入 PATH、或 <仓根>/.tools/ziglang/）"

    api = nspkg.find_api_dir(ROOT / graph.specs[0][0]) if graph.specs else None
    if not api:
        return None, "未找到 fs-api-design（stfs.h）；先 `git submodule update --init`"

    incs = ["-I", api]
    for pn, spec in graph.specs:
        incs += ["-I", str(ROOT / pn)]
        for d in spec.includes:
            incs += ["-I", str(ROOT / d)]

    out_dir.mkdir(parents=True, exist_ok=True)
    # zig 需要可写缓存；受限环境下 HOME/%LOCALAPPDATA% 可能不可写，故放进本目录
    # 2026-12-16: 仓库内 `.link-smoke/zig-cache` 在受限令牌下 zig 建 tmp 子目录会 AccessDenied
    #   ⇒ 默认先看 STFS_ZIG_* 环境（同 tools/build*.py），否则本目录。
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = os.environ.get("STFS_ZIG_GLOBAL_CACHE", str(out_dir / "zig-cache"))
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ.get("STFS_ZIG_LOCAL_CACHE", os.environ["ZIG_GLOBAL_CACHE_DIR"])

    objs, obj_of, failed = [], {}, []
    for rel in graph.dedup_sources:
        src = ROOT / rel
        if not src.exists():
            failed.append(f"{rel}: 文件不存在")
            continue
        obj = out_dir / (rel.replace("/", "__").replace("\\", "__") + ".o")
        r = subprocess.run([zig, "cc", "-std=c11", "-c", *incs, str(src), "-o", str(obj)],
                           capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode != 0:
            failed.append(f"{rel}: 编译失败\n{(r.stderr or '').strip()[:400]}")
        else:
            objs.append(str(obj))
            obj_of[rel] = str(obj)
    if failed:
        return False, "编译阶段失败：\n" + "\n".join(failed)

    stub = out_dir / "link_smoke_main.c"
    stub.write_text("/* check_deps.py 生成的占位入口：合并链接冒烟只需要一个 main */\n"
                    "int main(void) { return 0; }\n", encoding="utf-8")

    def link(obj_list, out_name):
        r = subprocess.run([zig, "cc", *obj_list, str(stub), "-o", str(out_dir / out_name)],
                           capture_output=True, text=True, encoding="utf-8", errors="replace")
        return r.returncode, (r.stderr or "").strip()

    def is_dup_error(msg):
        return "multiple definition" in msg or "duplicate symbol" in msg

    # —— 正片：去重集合必须链得过 ——
    rc, msg = link(objs, "combined.exe")
    if rc != 0:
        if is_dup_error(msg):
            return False, "合并链接暴露**重复符号**（去重集合仍有重复，口子未封）：\n" + msg[:800]
        return False, "合并链接失败：\n" + msg[:800]
    lines = [f"合并链接通过：{len(objs)} 个对象 → 单一可执行文件（无重复符号）"]

    # —— 负对照：不去重的那几个源多链一份独立副本对象，必须链不过 ——
    extra = []
    for i, (s, _users) in enumerate(graph.duplicates, 1):
        if s not in obj_of:
            continue
        copy = out_dir / f"naive_dup{i:02d}_{Path(obj_of[s]).name}"
        shutil.copyfile(obj_of[s], copy)
        extra.append(str(copy))
    if not extra:
        lines.append("负对照：本次无重复引用，跳过")
        return True, "\n    ".join(lines)

    rc2, msg2 = link(objs + extra, "naive.exe")
    if rc2 == 0:
        lines.append(f"负对照：把 {len(extra)} 个重复源再链一遍**竟然也通过** —— "
                     f"本次冒烟抓不到重复定义（相关符号可能都是 static/local）")
        return False, "\n    ".join(lines)
    if is_dup_error(msg2):
        lines.append(f"负对照：不去重时（多链 {len(extra)} 份重复对象副本）如期报重复符号 —— 冒烟有效")
        return True, "\n    ".join(lines)
    lines.append(f"负对照：不去重时报了错，但不是重复符号（{msg2[:200]}）—— 结论不可靠")
    return False, "\n    ".join(lines)


# ------------------------------------------------------------------ 主流程

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--link-smoke", action="store_true", help="追加合并链接冒烟（需 zig）")
    ap.add_argument("--json", action="store_true", help="机器可读输出")
    args = ap.parse_args()

    # 独立原型登记（包发现规则本身）的牙：登记与目录实际状态矛盾就红——不能靠登记躲开
    # 「实现包要有 SPEC / verify_freeze.py」。放在 collect_specs 之前：先判规则，再判包。
    claim_bad = nspkg.independent_claim_violations(ROOT)
    if claim_bad:
        print("=== 独立原型登记（verify/stfs_pkg.INDEPENDENT_PROTOTYPE_DIRS）===")
        for v in claim_bad:
            print(f"  !! {v}")
        print("FAIL —— 登记与目录实际状态矛盾：要么删登记让门禁接管，要么删掉资格证据")
        return 1

    specs, skipped = nspkg.collect_specs(ROOT)
    if not specs:
        print("未发现任何实现包（命名应为 `<包号>-<名称>`）")
        return 1

    st_pass, st_total, st_fail = self_test()
    if not args.json:
        print(f"自检：{st_pass}/{st_total} 用例符合预期 —— "
              f"{'PASS' if not st_fail else 'FAIL'}")
        for f in st_fail:
            print(f"    !! {f}")
        print()

    g = nspkg.resolve_dependencies(specs)
    dedup_count = len(g.dedup_sources)
    shared_violations, shared_notices = check_shared_refs(ROOT, g)
    hdr_violations, hdr_warnings = check_headers(ROOT, specs, dep_edges(g))
    impl_texts, test_texts, header_texts = collect_rule_texts(ROOT, specs)
    rule_violations, rule_notices = rule_registry.evaluate_all(impl_texts, test_texts,
                                                               header_texts)

    if args.json:
        print(json.dumps({
            "packages": [p for p, _ in specs],
            "skipped": skipped,
            "owned_sources": len(g.owned),
            "same_name_suspects": g.suspects,
            "dedup_sources": dedup_count,
            "total_refs": g.total_refs,
            "duplicate_refs": g.duplicates,
            "own_violations": g.own_violations,
            "link_violations": g.link_violations,
            "header_violations": hdr_violations,
            "header_warnings": hdr_warnings,
            "rule_violations": rule_violations,
            "rule_notices": rule_notices,
        }, ensure_ascii=False, indent=2))
    else:
        print("=== 依赖权属与重复编译校验 ===\n")
        print(f"实现包: {len(specs)} 个 —— " + "、".join(p for p, _ in specs))
        for name, err in skipped:
            print(f"  跳过 {name}: {err}")
        print()
        print(f"A 源归属：{len(g.owned)} 个自有源，每个都写在本包目录内 —— "
              f"{'PASS' if not g.own_violations else 'FAIL'}")
        for v in g.own_violations:
            print(f"    !! {v}")
        if g.suspects:
            print(f"    · 跨包同名源 {len(g.suspects)} 处（重复实现的嫌疑，聚合链接会兜住）：")
            for b, ps in g.suspects:
                print(f"        `{b}`: {'、'.join(ps)}")
        print()
        print(f"B link_only 合法：每条都指向真实存在的别包源 —— "
              f"{'PASS' if not (g.link_violations + shared_violations) else 'FAIL'}")
        for v in g.link_violations:
            print(f"    !! {v}")
        for v in shared_violations:
            print(f"    !! {v}")
        for n in shared_notices:
            print(f"    · {n}")
        print()
        print(f"C 去重解析：引用 {g.total_refs} 处 → 去重后 {dedup_count} 个源"
              f"{'（有重复引用，已去重）' if g.total_refs != dedup_count else '（无重复）'}")
        for s, users in g.duplicates:
            print(f"    · `{s}` 被 {len(users)} 个包引用：{'、'.join(users)} → 聚合时只编译一次")
        print()
        print(f"E 头文件：包内无 API 头副本；跨包无同名副本/遮蔽/守卫撞名 —— "
              f"{'PASS' if not hdr_violations else 'FAIL'}")
        for v in hdr_violations:
            print(f"    !! {v}")
        for w in hdr_warnings:
            print(f"    · {w}")
        print()
        print(f"F 规则重写：无未登记的公式重写（登记表见 verify/rule_registry.py）—— "
              f"{'PASS' if not rule_violations else 'FAIL'}")
        for v in rule_violations:
            print(f"    !! {v}")
        for n in rule_notices:
            print(f"    · {n}")

    ok = g.ok and not st_fail and not hdr_violations and not rule_violations and not shared_violations

    if args.link_smoke:
        print("\nD 合并链接冒烟：")
        # 2026-12-16: `verify/.link-smoke` 目录 ACL 含 `Everyone Deny DeleteSubdirectoriesAndFiles`
        #   ⇒ python 里 `mkdir -p` 与 zig 的 LLD 输出都 AccessDenied（pwsh 身份不同，能写）。
        #   可用 `STFS_LINK_SMOKE_DIR` 指到 `_arena\tmp` 的可写目录（默认逻辑不变）。
        _smoke_dir = os.environ.get("STFS_LINK_SMOKE_DIR")
        res, msg = link_smoke(g, Path(_smoke_dir) if _smoke_dir else (ROOT / "verify" / ".link-smoke"))
        # 明确要求了冒烟却没有 zig / stfs.h：**判 FAIL 而不是跳过**——"要求了却悄悄没做"
        # 正是本工具要防的失败模式（构建本身也离不开 zig，所以这不算苛刻）。
        print(f"    {'PASS' if res is True else 'FAIL'} —— {msg}")
        if res is not True:
            ok = False

    print("\n结论:", "PASS —— 口子已封（每源一个所有者；聚合构建按去重集合编译）"
          if ok else "FAIL —— 存在权属/引用违规")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
