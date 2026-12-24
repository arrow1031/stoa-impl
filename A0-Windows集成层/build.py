#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 开发包 `A0-Windows集成层` 构建/验收适配器
（批 A0-A 纯映射层 + 批 A0-B 适配层骨架 + 批 A0-C 无自有缓存的机械判据）
============================================================================
本文件只是**适配器**：六阶段构建与静态检查的实现在共享库 `verify/stfs_pkg.py`。
**阶段 0 是本包自己的加性机械判据**（写在包内、不动 `verify/**`，先例见 `20/build.py`）。

本包范围与窗口：
    批 A0-A —— `AC-A0.2` / `AC-A0.3` / `AC-A0.4` / `AC-A0.5`（纯映射层，零驱动、零 IPC）。
    批 A0-B —— 适配层骨架（`AC-A0.9` 游标在调用方 / `AC-A0.12` flush→`volume_flush(sync=1)`）
                ＋ `AC-A0.6` 的**编解码半** ＋ `AC-A0.7` 的**适配层半**（大小写能力协商）。
    批 A0-C —— `AC-A0.11`：适配层**不新建元数据缓存**（机械判据 + 坏样本自检）。
    窗口仍取 `[2, 5]`：区间内**逐条**必须 `[x]`。
    A0-B / A0-C 均**不扩窗**，原因有两条（都不是"懒得做"）：
      ① `AC-A0.6`（WTF-8）在开发包《完成判据》里被明写"**必须真机验证，不能只靠单元测试**"
         ⇒ 本批只交付**编解码半**，**整条未具备**（与 `AC-80.8`、`B0` 的 `.8~.11` 同类）；
      ② `AC-A0.7` 的"卷侧真的两者兼备"半属**核心**，本批只做**适配层半**（挂载前能力协商）。
    而 `.6` 正好夹在 `.5` 与 `.7` 之间 ⇒ 区间要求逐条 `[x]`，把 `ac_last` 推到 7 就是**假标记**。
    故各批的窗口外条目一律**单独登记**（与包 `80` 批 80-B、包 `90` 批 90-B 同一处理方式）。
    `AC-A0.1`（进程边界/依赖图）**不在窗口内**：判据取决于**尚未选定**的适配框架
    （WinFsp / Dokany）；`AC-A0.8`（驱动认领）与 `10-公共约定` §15 第 3 条直接冲突 ⇒ **整条留人工**。

用法：
    python A0-Windows集成层/build.py
    python A0-Windows集成层/build.py --clean
    python A0-Windows集成层/build.py --cache-check [--root DIR]   # 只跑阶段 0（可指向副本做负对照）
    python A0-Windows集成层/build.py --self-test                  # 用**合成违规**验证阶段 0 有牙
"""

import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

def _assembly_closure():
    """照抄包 05 的 `SPEC`（取其 `includes` 与 `link_only` 闭包）。

    批 A0-D（审计 C-44）的 IPC 客户端经 05 装配面 `stfs_query_interface` 取表；
    其取证用例要**真链到核心实现**（`volume_flush`/`dir_enum` 落在包 40）⇒ 必须链
    05 的 `assembly.c` **加上** 05 自己的完整闭包（40/30/20/50/70/D0）。
    口径**照抄 05 的 SPEC**（那份清单已由 05 的测试验证完整），本包不自拟（自拟会漏符号）。
    """
    import importlib.util

    p = Path(__file__).resolve().parent.parent / "05-API装配层" / "build.py"
    s = importlib.util.spec_from_file_location("stfs_pkg05_build", p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m.SPEC


_ASM = _assembly_closure()

SPEC = pkg.PackageSpec(
    name="A0-Windows集成层",
    # 四个源都是**平台中立纯逻辑**：不 include <windows.h>、无宿主头、无分配。
    # 登记为 uefi_sources 是为了拿到**最强的机械核验**（freestanding 前置检查 +
    # x86_64-uefi 编译 + x86_64-linux-gnu 交叉链接），而不是声称本包是 UEFI 组件。
    # 批 A0-D：`ipc_client.c` = 经 05 装配面取表 + 填操作表的**生产消费者**（C-44 接线）。
    sources=["semantics.c", "path_win.c", "adapter.c", "ipc_client.c"],
    headers=["stfs_winmap.h"],
    tests=["test/test_winmap.c", "test/test_adapter.c", "test/test_ipc_client.c"],
    uefi_sources=["semantics.c", "path_win.c", "adapter.c", "ipc_client.c"],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    # 05 装配层（`stfs_query_interface` 的所有者）+ 05 的闭包（40/30/20/50/70/D0）
    includes=["05-API装配层", *_ASM.includes],
    # 05 的 `assembly.c`（取表入口）+ 05 的完整闭包：只参与测试链接，不算本包交付面。
    # ⚠️ 2026-12-14（P4）：`assembly.c` 现在还会调 **05 自己的** `stfs_ea_footprint_wiring_init()`
    # （脚印接进释放路径的落地面桥，实现在 `05-API装配层/footprint_sink.c`）⇒ 只链
    # `assembly.c` 会在 POSIX 交叉链接上 `undefined symbol: stfs_ea_footprint_wiring_init`。
    # 这不是新的跨包依赖：`footprint_sink.c` 是 05 的源，它要的 50/70 符号 A0 本来就已经链上
    # （`_ASM.link_only` 照抄 05 的闭包）。
    link_only=["05-API装配层/assembly.c", "05-API装配层/footprint_sink.c", *_ASM.link_only],
    ac_prefix="AC-A0",
    ac_first=2,
    ac_last=5,
    # 测试二进制就是本批 AC 的证据源 ⇒ 要求逐条 AC 标记真的打印
    ac_markers_required=True,
    format_header=None,
    format_constants={},
    struct_sizes=[],
    size_anchor=None,
    stale_tokens=(),
    meta_doc="A0-Windows集成层/开发包.md",
    extra_notes=[
        "批 A0-A = Win32 ↔ StFS 纯映射层（AC-A0.2/.3/.4/.5），零驱动、零 IPC、零真实挂载。",
        "批 A0-B = 适配层骨架（IPC 无关的派发）：核心操作表**由调用方注入**"
        "（真实实现 = IPC 客户端填充）⇒ 这是「进程边界」（AC-A0.1）的结构前提；"
        "适配层**零自有状态、零缓存**（AC-A0.11 在骨架上的体现）。",
        "批 A0-C = `AC-A0.11` 的**机械判据**：包内 `build.py` **阶段 0** 扫实现源与公开头，"
        "要求『文件作用域可变对象 0 个』且『代码（去注释）中缓存词 0 处』；"
        "检测器自带**坏样本必须红**的自检（先例：`20/build.py` 阶段 0）；"
        "带负对照的取证器具在 `test/static_checks.py`（**规则只有一处实现点**，器具直接 import）。"
        "⇒ 与包 A0-B 的『零自有状态』是同一事实的**两个观察面**：A0-B 用记录桩证明行为，"
        "A0-C 用源码扫描证明结构。",
        "Win32 常量在 stfs_winmap.h 内**镜像自 Windows SDK**（不 include <windows.h>），"
        "理由见该头注释（平台中立 + 许可证边界）。",
        "**不扩窗**：AC-A0.6（WTF-8）开发包《完成判据》明写『必须真机验证，不能只靠单元测试』，"
        "本批只交付**编解码半**；AC-A0.7 的『卷侧两者兼备』半属核心，本批只做**适配层半**"
        "（挂载前能力协商：缺任一能力位即拒绝挂载）。四条一律**窗口外单独登记**。",
        "AC-A0.1（进程边界/依赖图）待适配框架选定后再做；AC-A0.8 与 §15 第 3 条冲突 ⇒ 整条留人工；"
        "AC-A0.10 的载体（5 万文件计时）属核心（`70 开发包.md:207` 已有）。",
        "真实挂载未验，留人工。",
        "批 A0-D（审计 C-44）：`ipc_client.c` 经 05 装配面 `stfs_query_interface` **取表**、"
        "按签名逐字一致的别名**填操作表**，使 `stfs_win_flush`/`stfs_win_enum_step` 真的走到核心；"
        "阶段 0 的 AC-A0.11 扫描已把 `ipc_client.c` 纳入（零可变文件作用域对象、零缓存词）。",
    ],
)

# ═══════════════════════════════════════════════════════════════════════════
# 阶段 0：适配层**无自有缓存**（机械判据；`AC-A0.11`）
# ═══════════════════════════════════════════════════════════════════════════
# 开发包《验收标准》`AC-A0.11`：**适配层不新建元数据缓存（断言无自有缓存结构）**，
# 验证方式 = **代码审查 + 计数**。人手审查会漏（"就加一个 static 数组，不算缓存吧"），
# 所以把它变成**机器能查的两条规则**，并给检测器配"坏样本必须红"的自检：
#
#   规则 1（结构）：实现源与公开头在**文件作用域**不得有**可变对象**（`const` 常量表不算缓存）。
#   规则 2（词汇）：实现源与公开头在**代码**（去注释）中不得出现缓存词（`cache` / `缓存`）。
#
# 为什么两条都要：规则 1 抓"状态藏在实现里"，规则 2 抓"缓存藏在类型/名字里"
# （`typedef struct { ... } stfs_win_cache_t;` 没有可变对象，但显然是自有缓存结构）。
# 为什么去注释：本包的注释**必须**能写"适配层没有缓存"这句话 —— 判据不该惩罚真话。
_IMPL_FILES = ("semantics.c", "path_win.c", "adapter.c", "ipc_client.c", "stfs_winmap.h")
_CACHE_WORDS = ("cache", "缓存")


def strip_comments(text: str) -> str:
    """去掉 `//` 与 `/* */` 注释（保留换行，使行号不变）；字符串/字符字面量原样保留。

    为什么不用正则：`static const char *const k_reserved[] = {"NUL", "COM1"};` 这类
    字面量里可能出现 `//`，正则会把后面的代码整段吃掉（假绿）。故用状态机。
    """
    out = []
    i = 0
    n = len(text)
    state = 0  # 0=正常 1=行注释 2=块注释 3=字符串 4=字符字面量
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == 0:
            if c == "/" and nxt == "/":
                state = 1
                out.append("  ")
                i += 2
                continue
            if c == "/" and nxt == "*":
                state = 2
                out.append("  ")
                i += 2
                continue
            if c == '"':
                state = 3
            elif c == "'":
                state = 4
            out.append(c)
            i += 1
            continue
        if state == 1:
            out.append(c if c == "\n" else " ")
            if c == "\n":
                state = 0
            i += 1
            continue
        if state == 2:
            if c == "*" and nxt == "/":
                state = 0
                out.append("  ")
                i += 2
                continue
            out.append(c if c == "\n" else " ")
            i += 1
            continue
        # 字符串 / 字符字面量
        if c == "\\":
            out.append(c)
            out.append(nxt)
            i += 2
            continue
        if (state == 3 and c == '"') or (state == 4 and c == "'"):
            state = 0
        out.append(c)
        i += 1
    return "".join(out)


def _classify_statement(stmt: str, line: int):
    """把一条文件作用域语句判成 `None`（不是对象）或 `(名字, 行号, 是否 const)`。"""
    text = stmt.strip()
    if not text:
        return None
    if text.startswith("typedef") or text.startswith("extern"):
        return None
    body = text[:-1].strip() if text.endswith(";") else text
    if not body:
        return None
    # 函数原型 / 宏调用（`STFS_STATIC_ASSERT(...)` 也走这条）：以 `)` 收尾 ⇒ 不是对象
    if body.endswith(")"):
        return None
    # 结构体定义后的裸类型名（`} stfs_win_core_t;` 的尾巴）⇒ 不是对象
    if re.fullmatch(r"[A-Za-z_]\w*", body):
        return None
    m = re.search(r"([A-Za-z_]\w*)\s*(\[[^\]]*\])?\s*(=.*)?$", body, re.S)
    if m is None:
        return None
    name = m.group(1)
    head = body[: m.start(1)]
    is_const = re.search(r"\bconst\b", head) is not None
    return (name, line, is_const)


def file_scope_objects(code: str):
    """文件作用域（花括号深度 0）的**对象定义**列表：`[(名字, 行号, 是否 const)]`。"""
    objs = []
    depth = 0
    stmt = ""
    stmt_line = 1
    line = 1
    i = 0
    n = len(code)
    while i < n:
        c = code[i]
        if c == "\n":
            line += 1
        if depth == 0 and not stmt.strip():
            if c == "\n" or c in " \t\r":
                i += 1
                continue
            stmt = ""
            stmt_line = line
        if depth == 0 and c == "#":
            # 预处理行整行跳过
            while i < n and code[i] != "\n":
                i += 1
            continue
        if c == "{":
            if depth == 0:
                if stmt.rstrip().endswith("="):
                    # 对象初始化器：配对跳到 `}`，再读到 `;`
                    d2 = 1
                    i += 1
                    while i < n and d2:
                        if code[i] == "{":
                            d2 += 1
                        elif code[i] == "}":
                            d2 -= 1
                        elif code[i] == "\n":
                            line += 1
                        i += 1
                    while i < n and code[i] != ";":
                        if code[i] == "\n":
                            line += 1
                        stmt += code[i]
                        i += 1
                    stmt += ";"
                    i += 1
                    got = _classify_statement(stmt, stmt_line)
                    if got is not None:
                        objs.append(got)
                    stmt = ""
                    continue
                # 函数体 / 结构体定义：函数体不计，`}` 之后的裸类型名已被 classify 排除
                depth = 1
                stmt = ""
                i += 1
                continue
            depth += 1
            i += 1
            continue
        if c == "}":
            if depth > 0:
                depth -= 1
            i += 1
            continue
        if c == ";" and depth == 0:
            got = _classify_statement(stmt, stmt_line)
            if got is not None:
                objs.append(got)
            stmt = ""
            i += 1
            continue
        if depth == 0:
            stmt += c
        i += 1
    return objs


def scan_impl_text(fname: str, text: str):
    """对一份源码文本跑两条规则，返回问题清单（空 = 合规）。"""
    problems = []
    code = strip_comments(text)
    for name, line, is_const in file_scope_objects(code):
        if not is_const:
            problems.append(f"{fname}:{line}: 文件作用域**可变**对象 `{name}`"
                            f" —— 适配层必须零自有状态（AC-A0.11）")
    for word in _CACHE_WORDS:
        for m in re.finditer(re.escape(word), code, re.IGNORECASE):
            ln = code.count("\n", 0, m.start()) + 1
            problems.append(f"{fname}:{ln}: 代码中出现缓存词 `{word}`（去注释后仍在）"
                            f" —— 适配层不得新建自有缓存结构（AC-A0.11）")
    return problems


def check_no_own_cache(root: Path, quiet: bool = False, sink=None) -> int:
    """返回 0 = 适配层无自有缓存；1 = 有（逐条指名）。

    `quiet=True` 且给了 `sink`（list）时，把问题**收集**进 sink 而不打印 ——
    供 `test/static_checks.py` 的负对照器具"拿到判据原文再自己排版"。
    """
    problems = []
    n_obj = 0
    n_const = 0
    n_words = 0
    for fname in _IMPL_FILES:
        path = root / fname
        if not path.is_file():
            problems.append(f"缺文件：{path}")
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        code = strip_comments(text)
        for _name, _line, is_const in file_scope_objects(code):
            n_obj += 1
            if is_const:
                n_const += 1
        n_words += sum(len(re.findall(re.escape(w), code, re.IGNORECASE)) for w in _CACHE_WORDS)
        problems.extend(scan_impl_text(fname, text))
    if not quiet:
        print("=== [0/6] 阶段 0：适配层无自有缓存（AC-A0.11）===")
        print(f"  扫描 {len(_IMPL_FILES)} 个实现源/公开头：文件作用域对象 {n_obj} 个"
              f"（`const` 常量 {n_const} 个、**可变 {n_obj - n_const} 个**，合规要求可变 == 0）；"
              f"去注释后缓存词 {n_words} 处（合规要求 == 0）")
    if problems:
        if sink is not None:
            sink.extend(problems)
        if not quiet:
            for p in problems:
                print(f"  FAIL  {p}")
            print("       —— 适配层一旦自带元数据缓存，就会出现『核心已改写、适配层仍返回陈旧元数据』"
                  "（开发包 §4 与常见坑 6；先例同 A0-B 的 M2 变异）。")
        return 1
    if not quiet:
        print("  OK    文件作用域**可变对象 0 个**、代码中**缓存词 0 处**"
              "（`const` 常量表不算缓存）")
        print("  [A0-AC-A0.11] PASS 适配层不新建元数据缓存（机械判据）")
    return 0


# 自检用例：(说明, 文件名, 源码文本, 期望 rc)
_SELF_TEST_CASES = [
    ("干净样本：只有函数 + `const` 常量表 ⇒ 通过",
     "adapter.c",
     '/* 适配层没有缓存 */\nstatic const char *const k_reserved[] = {"NUL", "COM1"};\n'
     'stfs_status_t stfs_win_flush(const stfs_win_core_t *core) { return stfs_win_flush_low(core); }\n',
     0),
    ("`static int g_cache_hits;`（状态 + 缓存词）⇒ 必红",
     "adapter.c",
     "static int g_cache_hits;\n",
     1),
    ("`static stfs_win_core_ops_t g_ops;`（可变对象，无缓存词）⇒ 必红",
     "adapter.c",
     "static stfs_win_core_ops_t g_ops;\n",
     1),
    ("`typedef struct { uint32_t hits; } stfs_win_cache_t;`（缓存藏在类型名里）⇒ 必红",
     "stfs_winmap.h",
     "typedef struct { uint32_t hits; } stfs_win_cache_t;\n",
     1),
    ("注释里写 `cache` / `缓存` ⇒ 通过（判据不该惩罚真话）",
     "adapter.c",
     "/* 这里**没有** cache，也没有元数据缓存 */\n"
     "static const uint32_t k_shift = 3u; /* cache-free by construction */\n",
     0),
    ("函数原型（以 `)` 收尾）不是对象 ⇒ 通过",
     "stfs_winmap.h",
     "uint32_t stfs_win_case_caps_missing(uint64_t caps);\n",
     0),
    ("结构体定义后的裸类型名不是对象 ⇒ 通过",
     "stfs_winmap.h",
     "typedef struct stfs_win_core {\n    const stfs_win_core_ops_t *ops;\n} stfs_win_core_t;\n",
     0),
    ("字符串字面量里的 `//` 不会吃掉后续代码（正则式剥离会假绿）⇒ 必红",
     "path_win.c",
     'static const char *const k_sep = "//";\nstatic int g_win_cache[4];\n',
     1),
    ("空实现文件 ⇒ 通过（无事可查不是漏查）",
     "semantics.c",
     "\n",
     0),
]


def run_self_test(quiet: bool = False) -> int:
    """用**合成违规**验证阶段 0 的检测器**有牙**（"不会报警的检测器等于没有"）。"""
    bad = 0
    if not quiet:
        print("==== 阶段 0（适配层无自有缓存）自检 ====")
    for i, (label, fname, text, want) in enumerate(_SELF_TEST_CASES, 1):
        got = 1 if scan_impl_text(fname, text) else 0
        ok = (got == want)
        if not ok:
            bad += 1
        if not quiet:
            print(f"  {'OK  ' if ok else 'FAIL'} [{i}] {label}   （期望 rc={want} 实得 {got}）")
    if quiet:
        return 1 if bad else 0
    print(f"\n{len(_SELF_TEST_CASES)} 例：通过 {len(_SELF_TEST_CASES) - bad}，失败 {bad}")
    if bad:
        print("==> 检测器**没有牙**，先修它再用它判别人。")
        return 1
    print("==> 检测器有牙（能抓到合成的自有缓存/可变状态，且不误伤注释与 `const` 表）。")
    return 0


def _main() -> int:
    argv = sys.argv[1:]
    if "--self-test" in argv:
        return run_self_test()
    if "--cache-check" in argv:
        root = Path(__file__).resolve().parent
        if "--root" in argv:
            idx = argv.index("--root")
            try:
                root = Path(argv[idx + 1]).resolve()
            except IndexError:
                print("--root 需要一个目录参数")
                return 2
        rc = check_no_own_cache(root)
        print(f"==> 阶段 0 结论：{'FAIL' if rc else 'PASS'}")
        return rc
    rc = check_no_own_cache(Path(__file__).resolve().parent)
    if rc != 0:
        return rc
    return pkg.build_cli(SPEC, Path(__file__).resolve().parent)


if __name__ == "__main__":
    sys.exit(_main())
