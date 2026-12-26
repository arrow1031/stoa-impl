#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""tools/_srctable.py — 手工源表的**完整性对账**（构建前红；唯一实现）。

为什么必须有（2026-12-14 一天里两次同类实测）：
  · `tools/build_stfs_use.py` 的 `D0_TOOL_SOURCES` 漏了 `d0_format_marker.c`；
  · `tools/build_d0_discard_probe.py` 的 `D0_TOOL_SOURCES` 漏了**同一个**源。
  两次都只在 `lld-link: error: undefined symbol: d0_marker_build` 才暴露。
  更糟的是**新鲜度门禁在漏源期间照样绿**：`--print-sources` 打的就是这份漏了源的
  子集，门禁比的也是它 ⇒ 判据指向的不是被测对象，"我测的是哪份代码"回答不了。

根因不是"漏了哪个文件"，是**手工子集可以静默漏**：漏掉的源既不进链接，也不进任何
判据的视野。本文件把"漏"变成**构建前的一等错误**：

  对工具点名的每个实现包，该包 `SPEC.sources` 的每个源必须二选一：
    ① 进链接源表（`linked`）；或
    ② 进**带理由**的排除表（`excluded`：`"<包目录>/<源>"` → 理由）。
  两者都不是 ⇒ 构建前报错并点名源文件（不是等链接器报符号）。

  排除表自身也被查：条目必须是该包真实拥有的自有源、理由必须非空
  —— 否则它就是能让真漏混过去的过期条目。

诚实边界（别把它当证明）：本对账证明"**没有未分类的源**"，**不证明排除写得对**。
排除写错仍会在链接期炸；但那时的排除是显式一行 + 理由，review 面可见。
它买到的是：漏源从"链接期符号"变成"构建前点名"，分类错误从"静默"变成"一行可审"。

用法：
    python tools/_srctable.py --self-test      # 判据自检（7 个场景，含 4 个负对照）
"""

from __future__ import annotations

import sys

#: 各工具共用的一条排除：20 包的 UEFI 平台包装（宿主编译用不到；UEFI 类型头在
#: 宿主工具编译下不可用）。**理由只写这一处**，免得每个脚本各写一份又漂移。
SKIP_UEFI_PLATFORM = {
    "20-兼容层与安全路径/safepath_platform_uefi.c":
        "UEFI 平台包装：宿主编译用不到（UEFI 类型头在宿主工具编译下不可用）",
}

#: 各工具共用的一条排除：D0 的卷管理动作（建卷/卸卷/挂载）。格式化与分区路径
#: 不调用它；键是**裸文件名**（D0 包内），调用方自己拼成 "<包>/<源>"。
D0_VOLUME_ACTION = {
    "d0_volume.c": "卷管理动作（建卷/卸卷/挂载）；本工具只走格式化与分区路径，不调用",
}


def _norm_path(s: str) -> str:
    return (s or "").strip().replace("\\", "/")


def check(pkgs, by_name, linked, excluded=None) -> list[str]:
    """返回问题列表（空 = 每个自有源都已分类，且排除表自洽）。纯函数，不碰文件系统。"""
    ex = {_norm_path(k): (v or "").strip() for k, v in (excluded or {}).items()}
    linked = {_norm_path(s) for s in (linked or ())}
    bad: list[str] = []
    for pkg in pkgs:
        spec = by_name.get(pkg)
        if spec is None:
            bad.append(f"缺实现包：{pkg}（连 SPEC 都取不到，源表无从核对）")
            continue
        for src in spec.sources:
            q = f"{pkg}/{src}"
            if q in linked:
                continue
            if q not in ex:
                bad.append(f"{q}：未分类 —— 既不在链接源表里，也不在排除表里")
            elif not ex[q]:
                bad.append(f"{q}：排除条目没有理由（必须写明本工具为什么不需要它）")
    for q, why in sorted(ex.items()):
        pkg, _, src = q.partition("/")
        spec = by_name.get(pkg)
        if spec is None:
            bad.append(f"排除表条目 {q}：指向未登记的实现包（拼错，或该包已删）")
        elif src not in spec.sources:
            bad.append(f"排除表条目 {q}：{pkg} 没有这个自有源（过期条目会让真漏混过去）")
    return bad


def enforce(pkgs, by_name, linked, excluded=None, script: str = "") -> None:
    """对账；不通过就**在编译前** SystemExit（判据只读：不改源表、不编译）。"""
    for q in sorted(_norm_path(k) for k in (excluded or {})):
        why = ((excluded or {}).get(q) or "").strip()
        print(f"  （排除 {q}：{why or '⚠️ 缺理由'}）")
    bad = check(pkgs, by_name, linked, excluded)
    if not bad:
        print(f"  OK   源表对账：{len(pkgs)} 个包的每个自有源都已分类（链接，或带理由排除）")
        return
    lines = ["手工源表不完整 —— **构建前拒绝**（不进入编译，不等链接期 undefined symbol）："]
    lines += [f"  - {b}" for b in bad]
    lines.append("处置：本工具确实调用它 ⇒ 加进本脚本的链接源表；确实不需要 ⇒ 加进排除表并写明理由。")
    lines.append("判据：python tools/_srctable.py --self-test"
                 + (f"（脚本：{script}）" if script else ""))
    raise SystemExit("\n".join(lines))


class _FakeSpec:
    """自检用的最小 SPEC（只用到 `.sources`，不导入 stfs_pkg ⇒ 自检不依赖仓状态）。"""

    def __init__(self, sources):
        self.sources = list(sources)


def self_test() -> int:
    """7 个场景：3 个正例 + 4 个负对照（每个都必须是"点名"而不是"静默通过"）。"""
    d0 = "D0-卷与分区管理"
    by_name = {d0: _FakeSpec(["d0_format.c", "d0_selfdesc.c", "d0_format_marker.c"])}
    ok_n = bad_n = 0

    def chk(cond: bool, title: str, detail: str = "") -> None:
        nonlocal ok_n, bad_n
        if cond:
            ok_n += 1
            print(f"  OK    {title}")
        else:
            bad_n += 1
            print(f"  FAIL  {title}" + (f"  —— {detail}" if detail else ""))

    full = {f"{d0}/d0_format.c", f"{d0}/d0_selfdesc.c", f"{d0}/d0_format_marker.c"}
    chk(check((d0,), by_name, full) == [], "正例：每个自有源都在链接源表 ⇒ 无问题",
        str(check((d0,), by_name, full)))
    ex = {f"{d0}/d0_format_marker.c": "只做几何计算，本工具不调用 marker"}
    partial = {f"{d0}/d0_format.c", f"{d0}/d0_selfdesc.c"}
    chk(check((d0,), by_name, partial, ex) == [], "正例：漏在链接表但**带理由**排除 ⇒ 无问题",
        str(check((d0,), by_name, partial, ex)))
    got = check((d0,), by_name, partial)
    chk(len(got) == 1 and f"{d0}/d0_format_marker.c" in got[0] and "未分类" in got[0],
        "负对照：漏一个源且不排除 ⇒ 必须点名该源（这就是本文件要防的现场）", str(got))
    got = check((d0,), by_name, partial, {f"{d0}/d0_format_marker.c": "  "})
    chk(len(got) == 1 and "没有理由" in got[0],
        "负对照：排除理由为空 ⇒ 红（空理由等于没写）", str(got))
    got = check((d0,), by_name, partial, {f"{d0}/d0_ghost.c": "猜的"})
    chk(any("没有这个自有源" in x for x in got),
        "负对照：排除表指向不存在的源 ⇒ 红（过期条目）", str(got))
    got = check((d0,), by_name, partial, {"99-不存在/d0_format.c": "猜的"})
    chk(any("未登记的实现包" in x for x in got),
        "负对照：排除表指向不存在的包 ⇒ 红", str(got))
    got = check(("99-不存在",), by_name, set())
    chk(any("缺实现包" in x for x in got), "负对照：点名的包取不到 SPEC ⇒ 红", str(got))
    print(f"  —— _srctable 判据自检：通过 {ok_n}，失败 {bad_n}")
    return 0 if bad_n == 0 else 1


def main(argv) -> int:
    if "--self-test" in argv[1:]:
        return self_test()
    print(__doc__)
    print("这是一个被各 build_*.py 引用的判据模块；用 --self-test 验它自己。")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
