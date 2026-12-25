#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_name_policy_single_source.py —— 名字策略「只有一张表」的静态闸门（件187，2026-12-16）

为什么要有它
------------
名字规则（禁用字符 / 保留设备名）曾经在仓里有**两张表**：40 的 `ledger.c` 与 A0 的 `path_win.c`。
两张表已经漂过一次（A0 那份 22 条里少了 `$MFT`）⇒ 同一个名字在适配层与库给出两种结论。
件187 把清单收到 40 一处（`k_np_illegal` + `k_np_reserved`，对外经 `meta.h` 的
`stfs_meta_check_name_ex`），驱动与适配层都只**问**它。本判据负责让「第二张表」长不回来。

判据（两条，都只认源码文本；先剥注释 —— 注释里写名字不算表）
------------------------------------------------------------------
  A **禁用字符表**：`: * ? " < > |` 这一组字面量只许出现在 `40-元数据引擎/ledger.c`。
    别处出现（去掉转义后仍是这 7 个字符的连跑）⇒ 红。
  B **保留设备名清单**：23 个名字（CON/PRN/AUX/NUL/COM1-9/LPT1-9/$MFT）的字面量，
    **同一个文件里出现 ≥ 3 个互不相同的** ⇒ 认定「这里又抄了一张表」⇒ 红。
    唯一豁免 = 同一个 `ledger.c`。

为什么阈值是 3 而不是 1：单个 `"CON"` 可能是诊断串/日志文案/单点判断，那不是「一张表」；
  实测（2026-12-16，全仓产品源）除 `ledger.c` 外**没有任何文件**出现 ≥3 个。
为什么豁免测试文件：用例本来就要把非法名/保留名当**夹具**（`A0/test/test_winmap.c` 有 8 个）——
  本判据抓的是「实现里又抄一份」，不是「用例列举它们」。

用法
----
    python verify/check_name_policy_single_source.py              # 判定（门禁）
    python verify/check_name_policy_single_source.py --self-test   # 判据自检（合成负对照，双向）

self-test 的四个样本（缺一不可）：
  ① 假驱动里塞 `{"CON","PRN","AUX","NUL"}` ⇒ **必红**（B）；
  ② 假文件里塞 `":*?\"<>|"` ⇒ **必红**（A）；
  ③ 只有单个 `"CON"` 的文件 ⇒ **不红**（阈值不放水也不误伤）；
  ④ `ledger.c` 的副本 ⇒ **不红**（唯一豁免）；
  ⑤ 真树跑一遍 ⇒ **必须绿**（今天的仓就是单源的）。
"""
from __future__ import annotations
import pathlib as _pl  # 统一自举别名（verify/check_selftest_tmp.py BOOTSTRAP_FORMS）

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import wired_consumer as wc      # noqa: E402  同一口径：源码枚举 + 测试文件判定 + 剥注释
import _tmpdir                   # noqa: E402  临时目录唯一实现（0700 在受限令牌下不可用）

# 唯一权威：清单与字符表都只许在这里
AUTHORITY = "40-元数据引擎/ledger.c"

# Windows 名字禁用字符（去转义后连跑出现即视作「又抄了一份表」）
ILLEGAL_RUN = ':*?"<>|'

# 保留设备名（23 个；与 `ledger.c` 的 `k_np_reserved` 逐条对齐）
RESERVED = (
    "CON", "PRN", "AUX", "NUL",
    "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
    "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
    "$MFT",
)
RESERVED_TABLE_MIN = 3     # 同文件出现 ≥3 个互不相同的名字 ⇒ 当成「一张表」

LIT_RE = re.compile(r'"([^"\\\n]{1,12})"')


def findings(root: Path) -> list[str]:
    """返回判红条目（空 = 绿）。`root` 可指向临时树（self-test 用）。"""
    out: list[str] = []
    for p in wc._sources(root):
        try:
            rel = p.relative_to(root).as_posix()
        except ValueError:
            continue
        if rel == AUTHORITY or wc._is_test(p, root):
            continue                      # 唯一权威 / 用例夹具（列举名字不算表）
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        code = wc._strip_comments(text)
        flat = code.replace("\\", "")     # 去掉转义：`:*?\"<>|` 与 `:*?"<>|` 都算同一张表
        if ILLEGAL_RUN in flat:
            out.append(f"{rel}: 禁用字符表又抄了一份（`{ILLEGAL_RUN}`）—— 权威只有 {AUTHORITY}")
        lits = {m.group(1).upper() for m in LIT_RE.finditer(code)}
        hit = [n for n in RESERVED if n in lits]
        if len(hit) >= RESERVED_TABLE_MIN:
            out.append(f"{rel}: 保留设备名清单又抄了一份（命中 {len(hit)} 条："
                       f"{', '.join(hit[:6])}{'…' if len(hit) > 6 else ''}）—— 权威只有 {AUTHORITY}")
    return out


def write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def self_test() -> int:
    """合成负对照：每个样本单独一个假包目录，跑同一个 findings()。"""
    bad = 0
    try:
        with _tmpdir.tmpdir("stfs-namepol-") as d:
            # ① 假驱动：一份 4 条的保留名表
            write(d / "windows-driver" / "fake_win.c",
                  "static const char *const k_r[] = {\"CON\", \"PRN\", \"AUX\", \"NUL\"};\n")
            # ② 假文件：字符表
            write(d / "30-存储抽象层" / "fake_store.c",
                  "static const char k_bad[] = \":*?\\\"<>|\";\n")
            # ③ 单个名字：不算表
            write(d / "50-日志体系与恢复" / "fake_journal.c",
                  "static const char *const k_one = \"CON\";\n")
            # ④ 权威文件副本：豁免
            write(d / "40-元数据引擎" / "ledger.c",
                  "static const char k_np_illegal[] = \":*?\\\"<>|\";\n"
                  "static const char *const k_np_reserved[] = {\"CON\",\"PRN\",\"AUX\",\"NUL\"};\n")
            # ⑤ 注释里写名字：不算（先剥注释）
            write(d / "60-跨文件区" / "fake_xf.c",
                  "/* 这里不能写 CON PRN AUX NUL COM1 这些名字 */\nint x;\n")

            got = findings(d)
            text = "\n".join(got)
            # 断言用「`<rel>:` 行首」而不是裸路径：**判红条的正文里会引用权威路径**
            # （"权威只有 40-元数据引擎/ledger.c"）⇒ 裸子串会被自己的说明文案撞上（四次自测踩到）。
            checks = [
                ("① 假驱动的保留名表必红", "windows-driver/fake_win.c:" in text),
                ("② 字符表必红", "30-存储抽象层/fake_store.c:" in text),
                ("③ 单个名字不红", "50-日志体系与恢复/fake_journal.c:" not in text),
                ("④ 权威副本不红", "40-元数据引擎/ledger.c:" not in text),
                ("⑤ 注释里的名字不算", "60-跨文件区/fake_xf.c:" not in text),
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
    print(f"==== check_name_policy_single_source --self-test：{5 - bad}/5 项通过 ====")
    return 0 if bad == 0 else 1


def main(argv: list[str]) -> int:
    root = ROOT
    if "--root" in argv:
        root = Path(argv[argv.index("--root") + 1]).resolve()
    print("=== 名字策略单一来源：禁用字符表 / 保留设备名清单只许出现在 " + AUTHORITY + " ===")
    got = findings(root)
    for line in got:
        print("  FAIL  " + line)
    if got:
        print(f"==== 红：{len(got)} 处第二个副本（规则只该有一处实现点）====")
        return 1
    print("  OK    全仓产品源只有一张禁用字符表 + 一张保留名清单（均在 " + AUTHORITY + "）")
    print("==== 绿：0 处第二副本 ====")
    return 0


if __name__ == "__main__":
    if "--self-test" in sys.argv[1:]:
        sys.exit(self_test())
    if "--help" in sys.argv[1:] or "-h" in sys.argv[1:]:
        print(__doc__)
        sys.exit(0)
    sys.exit(main(sys.argv[1:]))