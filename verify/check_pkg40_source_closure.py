#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_pkg40_source_closure.py —— 「包 40 的源清单」只许推导、且必须完整（2026-12-16）

为什么要有它
------------
40 的源清单在别的包 `build.py` 里被**手抄**过四份（05 / 50 / D0，以及继承 05 闭包的 A0）。
手抄清单每加一次源就漏一次，历史已经栽过三回（lock.c 2026-12-14 / quota.c 12-15 / usn.c 12-15），
第四回是 E0 批次的 `refcount.c` + `refcount_store.c`：40 的 `cow.c` 引用了它们，
而四份手抄清单都没跟上 ⇒ 任何继承该闭包的包链接期 44 个 `undefined symbol: stfs_meta_refcount_*`
（A0 的 build 就是这样红的，2026-12-16 实测）。

判据（两条，都用**真实 SPEC 对象**比，不拿正则猜语句）
------------------------------------------------------
  R1 **不许手抄**：任何包 `build.py` 里不得出现 `"40-元数据引擎/<name>.c"` 这种字面量。
     要链 40 就写 `*_meta_sources()`（从 40 的 `SPEC.sources` 推导）。
  R2 **必须完整**：任何包的 `link_only` 一旦引用了 40 的源，就必须**恰好等于** 40 的
     `SPEC.sources`（少一条 = 抄漏，多一条 = 抄了个已不存在的源）。

为什么只判 40（不推广到所有包）
--------------------------------
别的包对别包的引用**本来就是子集**：20 的 `safepath_platform_uefi.c`/`_user.c` 按目标二选一、
70 的 alloc 子模块只有东家才全要、A0 只取 05 的 `assembly.c` 与 `footprint_sink.c`……
（2026-12-16 实测 12 个包里 14 组「子集」引用，全都是**故意**的）。
40 不一样：它是**紧耦合闭包**（`ledger.c` 一路调到 file/dir/lock/quota/usn/refcount），
少一条就链接不过 ⇒ 这里的「完整」是硬要求，且它就是四次踩坑的地方。

用法
----
    python verify/check_pkg40_source_closure.py              # 判定（门禁）
    python verify/check_pkg40_source_closure.py --self-test   # 判据自检（合成负对照）
"""
from __future__ import annotations
import pathlib as _pl  # 统一自举别名（verify/check_selftest_tmp.py BOOTSTRAP_FORMS）

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import stfs_pkg as pkg          # noqa: E402  包 SPEC 的唯一装载口径（load_spec）
import _tmpdir                   # noqa: E402  临时目录唯一实现（0700 在受限令牌下不可用）

META = "40-元数据引擎"
# R1 的靶：`"40-元数据引擎/x.c"` 或 `f"{_META_DIR}/x.c"` 这类**直写**（推导调用不算）
LITERAL_RE = re.compile(r"[\"'](?:40-元数据引擎|\{_META_DIR\})/[A-Za-z0-9_]+\.c[\"']")


def _specs(root: Path):
    """{包目录名: SPEC}，跳过导入失败的（未登记为独立原型、但 build.py 缺 SPEC 的包仍会在这里被跳过）。"""
    out = {}
    for d in pkg.iter_pkg_dirs(root):
        spec, _err = pkg.load_spec(d)
        if spec is not None:
            out[d.name] = spec
    return out


def findings(root: Path) -> list[str]:
    specs = _specs(root)
    if META not in specs:
        return [f"找不到权威包 {META} 的 SPEC（无法判定）"]
    want = list(specs[META].sources)
    out: list[str] = []
    for name, spec in specs.items():
        if name == META:
            continue
        build_py = root / name / "build.py"
        if build_py.is_file():
            text = build_py.read_text(encoding="utf-8", errors="replace")
            for m in LITERAL_RE.finditer(text):
                ln = text.count(chr(10), 0, m.start()) + 1
                out.append(f"{name}/build.py:{ln}: 手抄了 40 的源 {m.group(0)} —— 改成 `*_meta_sources()` 推导")
        refs = [e.split("/", 1)[1] for e in spec.link_only
                if e.startswith(META + "/") and e.endswith(".c")]
        if not refs:
            continue
        miss = [x for x in want if x not in refs]
        extra = [x for x in refs if x not in want]
        if miss:
            out.append(f"{name}/build.py: link_only 里 40 的源少 {len(miss)} 条：{', '.join(miss)}"
                       f"（40 的 SPEC.sources 共 {len(want)} 条）")
        if extra:
            out.append(f"{name}/build.py: link_only 里 40 的源多 {len(extra)} 条：{', '.join(extra)}"
                       f"（40 的 SPEC.sources 里没有它们）")
    return out


def _fake_pkg(root: Path, name: str, sources: list[str], link_only: list[str],
              derived: bool = False) -> None:
    """在临时树里造一个最小包（build.py 只定义 SPEC，够 `load_spec` 取到）。

    `derived=True` 写成**推导**形态（`[D + "/" + n for n in (...)]`）：文本里没有
    `"40-元数据引擎/x.c"` 字面量 —— 用来证明「推导且完整 ⇒ 绿」。
    """
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    if derived:
        listing = ("[D + \"/\" + n for n in ("
                   + ", ".join(repr(x.split("/", 1)[1]) for x in link_only) + ")]")
        lo_line = f"    link_only={listing},\n"
        prelude = "D = \"40-元数据引擎\"\n"
    else:
        lo_line = f"    link_only={link_only!r},\n"
        prelude = ""
    parts = [
        "import sys\n",
        f"sys.path.insert(0, {str(Path(__file__).resolve().parent)!r})\n",
        "import stfs_pkg as pkg\n",
    ]
    if prelude:
        parts.append(prelude)
    parts += [
        "SPEC = pkg.PackageSpec(\n",
        f"    name={name!r},\n",
        f"    sources={sources!r},\n",
        "    headers=[],\n",      # PackageSpec 的必填字段（无默认值）
        "    tests=[],\n",
        lo_line,
        ")\n",
    ]
    (d / "build.py").write_text("".join(parts), encoding="utf-8")


def self_test() -> int:
    bad = 0
    try:
        with _tmpdir.tmpdir("stfs-pkg40-") as d:
            _fake_pkg(d, META, ["a.c", "b.c", "c.c"], [])
            # ① 手抄且漏一条 ⇒ R1 + R2 双红
            _fake_pkg(d, "05-假装配层", [], [f"{META}/a.c", f"{META}/b.c"])
            # ② 手抄但完整 ⇒ 只红 R1（手抄本身就是靶）
            _fake_pkg(d, "50-假日志", [], [f"{META}/a.c", f"{META}/b.c", f"{META}/c.c"])
            # ③ 推导形态 + 完整 ⇒ 必须绿（文本里没有字面量，SPEC 里是完整集合）
            _fake_pkg(d, "60-假跨区", [], [f"{META}/a.c", f"{META}/b.c", f"{META}/c.c"], derived=True)

            got = findings(d)
            text = "\n".join(got)
            checks = [
                ("① 手抄且漏一条 ⇒ 红", "05-假装配层/build.py" in text and "少 1 条" in text),
                ("① 手抄本身也要报（R1）", "手抄了 40 的源" in text),
                ("② 手抄但完整 ⇒ 仍红 R1", "50-假日志/build.py" in text),
                ("③ 完整且推导的包不报", "60-假跨区" not in text),
            ]
            for label, ok in checks:
                print(("  OK    " if ok else "  FAIL  ") + label)
                if not ok:
                    bad += 1
            if got:
                print("  （命中明细）" + " | ".join(got))
    except _tmpdir.TmpdirUnavailable as e:
        print(f"  FAIL  临时目录不可用：{e}")
        return 1
    print(f"==== check_pkg40_source_closure --self-test：{4 - bad}/4 项通过 ====")
    return 0 if bad == 0 else 1


def main(argv: list[str]) -> int:
    root = ROOT
    if "--root" in argv:
        root = Path(argv[argv.index("--root") + 1]).resolve()
    print("=== 包 40 的源清单：只许从 40 的 SPEC.sources 推导，且引用必须完整 ===")
    got = findings(root)
    for line in got:
        print("  FAIL  " + line)
    if got:
        print(f"==== 红：{len(got)} 处 ====")
        return 1
    print("  OK    没有任何包手抄 40 的源清单；引用 40 的包全部等于 40 的 SPEC.sources")
    print("==== 绿 ====")
    return 0


if __name__ == "__main__":
    if "--self-test" in sys.argv[1:]:
        sys.exit(self_test())
    if "--help" in sys.argv[1:] or "-h" in sys.argv[1:]:
        print(__doc__)
        sys.exit(0)
    sys.exit(main(sys.argv[1:]))
