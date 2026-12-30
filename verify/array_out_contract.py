#!/usr/bin/env python3
"""array_out_contract.py — 门禁器件：「调用方的**出参数组**契约」多档位回归。

为什么要它（2026-11-13 的实账）：`stfs_journal_payload_link_append_chain` 的 `out_slot` 是
**数组**（`journal.h`：`out_slot[i] == out_slot[0] + i`，需 `sizeof(uint32_t) * count`；
只给一个 `uint32_t` ⇒ 被调方回填时**写穿调用方帧** `(count-1)*4` 字节）。
这一类的欺骗性在于**三件套**：`-O0` 常侥幸通过、从 `main` 直调常侥幸通过、
加/删无关局部变量就能"翻面"——于是"不崩了"被当成修好。**静态 lint 判不了**
"这个指针后面有没有 count 个元素"，能抓住它的只有：**多档位 + 哨兵 + 负对照**。

判据（每一档都必须同时满足，缺一条即红）：
  [pos]  `slots[count]` + 后贴 4 个 u32 哨兵 ⇒ 槽位单调 +1 **且**哨兵一个不动；
  [neg]  只给 1 个 u32 + 兜底区 ⇒ 兜底区**必须被打**（证明哨兵判据有牙）；
  [read] 追加后回读头记录：`entry_count` 前进 count。

档位：`-O0` / `-O1` / `-O2` **各跑一次**（`-O0` 经常掩盖，故不许只跑它）。

**怎么把它扩到下一个接口（三步）**：
  1. 在 `array_out_contract.c` 里新增一段 `aoc_<api>_*`，按被调方**契约原文**算数组长度
     （`sizeof(element) * count`；count 从契约里取，别自己拍）；
  2. 照 `[pos]/[neg]/[read]` 三段写：正确用法 + 尾部哨兵、单值负对照 + 兜底区、
     以及一条"确实写进去了"的读数（否则"没写"也能让哨兵常绿）；
  3. 在本文件 `CASES` 里登记名字；`gate_all` 的 `must` 证据串里加上它的 `[pos]` 行。
  新增「数组出参」API 时**同批**做这三步 —— 本判据**不会**自动覆盖新接口（见 GATE-ROSTER 的清账条件）。

用法：
    python verify/array_out_contract.py              # 三档全跑（门禁用这个）
    python verify/array_out_contract.py --opt 1      # 只跑某一档（调试用）
    python verify/array_out_contract.py --self-test  # 只验"判据有牙"：故意用单值跑 [pos] 必须红
"""
from __future__ import annotations

import argparse
import importlib.util
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent          # stoa-impl
ZIG = os.environ.get("ZIG") or ""
PKG50 = ROOT / "50-日志体系与恢复"
PROBE = ROOT / "verify" / "array_out_contract.c"
# 产物**不落仓**（门禁器件不该污染工作树）：走仓规的 `verify/_tmpdir.py`（0700 在受限令牌下
# 不可用，已在那个模块里统一处置）；受限环境可用 STFS_AOC_OUT 指到可写处。
# ⚠️ 2026-11-13：原实现直接 `tempfile.mkdtemp` ⇒ 被「临时目录口径」判据当场抓红
# （它只许出现在 verify/_tmpdir.py 里）。抓得对：绕过统一处置点，下一个受限环境又会炸。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir as _tmpdir_mod
OUTDIR = Path(os.environ.get("STFS_AOC_OUT") or _tmpdir_mod.mk_tmpdir(prefix="stfs-aoc-"))
LEVELS = ["0", "1", "2"]

CASES = ["stfs_journal_payload_link_append_chain(out_slot 数组)"]


def resolve_zig() -> str | None:
    cands = []
    if ZIG:
        cands.append(Path(ZIG))
    for base in (ROOT, ROOT.parent, ROOT.parent.parent):
        cands.append(base / ".tools" / "ziglang" / "zig.exe")
    for c in cands:
        if c.exists():
            return str(c)
    return None


def journal_spec():
    """照抄包 50 的构建清单（闭环口径：不自己拟源清单，避免漏符号/漂移）。"""
    sys.path.insert(0, str(ROOT / "verify"))
    spec = importlib.util.spec_from_file_location("aoc_pkg50", PKG50 / "build.py")
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m.SPEC


def build_and_run(zig: str, level: str, extra: list[str] | None = None) -> tuple[bool, str]:
    spec = journal_spec()
    api = ROOT / "fs-api-design"
    inc = ["-I", str(ROOT / "verify" / "fixtures"), "-I", str(PKG50), "-I", str(api)]
    for dep in spec.includes:
        inc += ["-I", str(ROOT / dep)]
    srcs = [str(ROOT / s) for s in spec.link_only]
    srcs += [str(PKG50 / s) for s in spec.sources]
    srcs.append(str(ROOT / "verify" / "fixtures" / "stfs_fixture.c"))
    srcs.append(str(PROBE))
    OUTDIR.mkdir(parents=True, exist_ok=True)
    exe = OUTDIR / f"aoc_o{level}{'_bad' if extra else ''}.exe"
    env = dict(os.environ)
    env["ZIG_GLOBAL_CACHE_DIR"] = str(OUTDIR / "zig-cache")
    env["ZIG_LOCAL_CACHE_DIR"] = env["ZIG_GLOBAL_CACHE_DIR"]
    env["TMP"] = env["TEMP"] = env["TMPDIR"] = env["ZIG_GLOBAL_CACHE_DIR"]
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", f"-O{level}", *(extra or []),
           *inc, *srcs, "-o", str(exe)]
    r = subprocess.run(cmd, env=env, capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    if r.returncode != 0:
        return False, (r.stdout or "") + (r.stderr or "")
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    out = (r.stdout or "") + (r.stderr or "")
    ok = r.returncode == 0 and "[pos]" in out and "[neg]" in out and \
        "ARRAY_OUT_CONTRACT: PASS" in out and "[fail]" not in out
    return ok, out


def main() -> int:
    ap = argparse.ArgumentParser(description="调用方出参数组契约（多档位 + 哨兵 + 负对照）")
    ap.add_argument("--opt", choices=LEVELS, default=None, help="只跑某一档（调试用）")
    ap.add_argument("--self-test", action="store_true",
                    help="只验判据有牙：把 [pos] 的数组改成单值，必须红")
    a = ap.parse_args()

    zig = resolve_zig()
    if zig is None:
        print("  FAIL 找不到 zig（设 ZIG 或放 .tools/ziglang/zig.exe）⇒ 红")
        return 1
    print(f"ARRAY_OUT_CONTRACT cases={len(CASES)}: {', '.join(CASES)}")
    for c in CASES:
        print(f"  · {c}")

    if a.self_test:
        # 判据自检：把 [pos] 的数组改成单值，**必须**红（否则"哨兵没动"永远是绿的）
        ok, out = build_and_run(zig, "1", ["-DAOC_SELFTEST_BAD_POS"])
        bad_green = ok
        print(f"  {'FAIL' if bad_green else 'OK  '} --self-test  单值 [pos] 被判红 = {not bad_green}")
        detail = [x for x in out.splitlines() if x.startswith("[pos]") or x.startswith("[fail]")]
        for x in detail[:4]:
            print(f"        {x}")
        print("[result] self-test=" + ("FAIL（单值竟然也绿 ⇒ 哨兵判据没牙）" if bad_green else "OK"))
        return 0 if not bad_green else 1

    levels = [a.opt] if a.opt else LEVELS
    failed = []
    for lv in levels:
        ok, out = build_and_run(zig, lv)
        line = [x for x in out.splitlines() if x.startswith("[pos]") or x.startswith("[neg]")]
        detail = " | ".join(line) if line else out.strip().splitlines()[-1] if out.strip() else ""
        print(f"  {'OK  ' if ok else 'FAIL'} -O{lv}  {detail}")
        if not ok:
            failed.append(lv)
            for x in out.splitlines()[-12:]:
                print(f"        {x}")

    total = len(levels)
    print(f"[result] levels={total - len(failed)}/{total} failed={len(failed)}")
    if failed:
        print("ARRAY_OUT_CONTRACT: FAIL")
        return 1
    print("ARRAY_OUT_CONTRACT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())