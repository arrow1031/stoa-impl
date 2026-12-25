#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py — 动作 80（翻译层与热缓存）构建 / 测试 / 静态检查
============================================================================
本文件只是**适配器**：六阶段构建与静态检查的实现在共享库
`verify/stfs_pkg.py`（实现仓基础设施，所有实现包复用）。**新包不写构建逻辑。**

用法：
    python 80-翻译层与热缓存/build.py            # 构建 + 跑全部测试与检查
    python 80-翻译层与热缓存/build.py --clean    # 先清 build/ 再构建
    python 80-翻译层与热缓存/build.py --skip-tests   # 只编译与静态检查

本包声明要点：
    sources / headers —— **只列本项目真的落盘的文件**（未落盘的源会让构建直接失败）。
    uefi_sources      —— 本批三份实现源都是纯逻辑层（只依赖 `stfs.h`，
                         无宿主头、无动态分配）⇒ 声明为 freestanding 源，
                         让"UEFI 目标可编译 + 无系统头"成为**每次构建都跑**的机械判据。
    ac_prefix / ac_first / ac_last —— 本包**从 `.1` 起**，窗口保持 `[4,6]`：
                         批 80-A 做 `AC-80.4` / `AC-80.5` / `AC-80.6`（缓存一致性最小闭环）。
                         批 80-B **不扩窗**——它做的 `AC-80.7`（ring 可见性）在开发包里的验证方式
                         是**并发注入**，且《完成判据》把 `.7` 与 `.8` 一并要求「在弱内存序架构上
                         验证，不能只在 x86 上通过就算完成」⇒ 本批只用**顺序注入**证明了状态门，
                         `.7` 的并发半**未具备**，与 `.8` 一起留 ARM/人工；区间要求逐条 `[x]`，
                         故**不把窗口推到 7**（否则就是用假标记过门禁）。
                         批 80-B 在窗口外**单独登记** `.7`（顺序可判的部分）/`.9`（acked_seq 跳跃）/
                         `.10`（步长 4096），与 `B0` 的 `.12`/`.13` 同一处理方式；
                         `.1~.3`、`.7`（并发半）、`.8`、`.11~.13` 明确**未具备**
                         （见 FREEZE.md §9.6 与 README §4）。
    ac_markers_required —— 本包测试二进制就是 AC 的证据源 ⇒ 要求 `[4,6]` **逐条**打印标记
                         （正例 + 负对照），防"测试静默通过"。
    format_* / struct_sizes —— 本批**不定义任何盘上结构**，一律留空。
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "verify"))
import stfs_pkg as pkg  # noqa: E402

SPEC = pkg.PackageSpec(
    name="80-翻译层与热缓存",
    sources=[
        "invalidate.c",
        "cache.c",
        "ring.c",
        "hotpath.c",
        # 批 E5-补：卷级实例（装配面）—— 让 T19 点名的 9 条入口有真实生产调用者。
        "bind.c",
    ],
    headers=["stfs_translate.h"],
    tests=[
        "test/test_cache_invalidate.c",
        "test/test_ring.c",
        "test/test_hotpath.c",
        # 批 W3：`AC-80.12`（父日志条目"偏移与类型标记同簇"）——不带 main，
        # 由 `test/test_cache_invalidate.c` 的唯一 main 调具名入口。
        "test/test_layout_align.c",
        # 批 E5-补：卷级实例（装配面）—— 同样不带 main。
        "test/test_bind.c",
    ],
    # 纯逻辑层：只依赖 stfs.h，无宿主头、无动态分配 ⇒ freestanding 可编译
    uefi_sources=[
        "invalidate.c",
        "cache.c",
        "ring.c",
        "hotpath.c",
        "bind.c",
    ],
    # B6（一块对一库、多系统同库）：opt-in 静态库产物 —— 同一份源码出 Windows/Linux/UEFI 三库。
    # 落点与命名见 `verify/stfs_pkg.py` 文件头；本项**只影响构建产物**，功能源码零改动。
    lib_targets=["windows-x86_64", "linux-x86_64", "uefi-x86_64"],
    # 本包**不引任何别包的实现**：缓存键用最小责任主体 (kind, a, b) + 世代号；ring 用 stfs.h 的
    # 冻结结构；槽位 crc32c 由生产者作为入参给出（算法归包 20，本包不重写）。
    #
    # —— 批 W3 起本包**只读引用**包 50 的布局（`AC-80.12`）——
    # `stfs_translate.h` 现在 `#include "stfs_journal_layout.h"`，把"父日志条目里
    # 偏移与类型标记同簇"这条判据**锚在 50 的单一真源**上（本包不复制任何布局数字）。
    # 该头自身又 `#include` 包 20 的 `safepath.h`（CRC32C 实现点）与包 30 的
    # `stfs_storage_layout.h`（簇载荷宽度）⇒ 两个目录也要进 `-I`。
    # 只进 `includes`（读公开头），**不进** `link_only`（不链接 50 的实现、不引它的符号）。
    includes=["20-兼容层与安全路径", "30-存储抽象层", "50-日志体系与恢复"],
    link_only=[],
    ac_prefix="AC-80",
    # 窗口保持 [4,6]（批 80-A 的三条）。批 80-B **不扩窗**：`.7`（ring 可见性）的验证方式在
    # 开发包里是**并发注入**，且《完成判据》把 `.7` 与 `.8` 一并要求「在弱内存序架构上验证，
    # 不能只在 x86 上通过就算完成」⇒ 本批只用**顺序注入**证明了状态门，`.7` 的并发半**未具备**，
    # 与 `.8` 一起留 ARM/人工。区间要求逐条 `[x]` ⇒ **不把窗口推到 7**（否则就是假标记）。
    # 批 80-B 在窗口外**单独登记** `.7`/`.9`/`.10`（与 `B0` 的 `.12`/`.13` 同一处理方式）。
    ac_first=4,
    ac_last=6,
    ac_markers_required=True,
    # 本批不定义盘上结构：格式头、格式常量、结构尺寸断言一律留空。
    format_header=None,
    format_constants={},
    struct_sizes=[],
    size_anchor=None,
    stale_tokens=(),
    meta_doc="80-翻译层与热缓存/开发包.md",
    extra_notes=[
        "批 80-A = 缓存一致性最小闭环：AC-80.4（版本比较、不依赖通知）、"
        "AC-80.5（通知幂等/可丢失/可乱序/可重放）、AC-80.6（精确失效）。",
        "批 80-B = 数据面 ring：AC-80.7（只有 COMMITTED 可见、WRITING 被拒）、"
        "AC-80.9（acked_seq 可跳跃、不回退）、AC-80.10（槽位步长 4096）；"
        "三者均在**窗口外单独登记**，门禁窗口仍为 [4,6]。",
        "批 80-C = 提交闸门 + 热路径：AC-80.3（暂存位对查询不可见 ⇒ 提交前必 miss）、"
        "AC-80.1（命中**只**调 block_read，module_calls 不增）、AC-80.2（命中平均 ~100 ns/次，"
        "上界 1000 ns，块读取器是内存桩 ⇒ 不含寻道）、AC-80.13（bypass_cache 绕过并刷新缓存）、"
        "AC-80.11（源码层 + uefi_sources 结构层 + 目标文件符号表层，器具 test/static_checks.py）；"
        "五条均在**窗口外单独登记**，门禁窗口仍为 [4,6]。",
        "AC-80.7 的判据含『并发注入』，且《完成判据》要求 .7/.8 在弱内存序架构上验证 ⇒ "
        "本批只用顺序注入证明了状态门，**并发半未具备**；AC-80.8 的实现半（release/acquire）"
        "已落地，但其验证必须在 ARM 上做 ⇒ x86_64 通过**不构成证据**。",
        "跨包依赖：**除批 W3 起只读引用包 50 的布局头外为零**。本包只用 stfs.h 的 "
        "stfs_subject_t / stfs_gen_t / stfs_seq_t / ring 结构与既有错误码"
        "（-40 / -110 / -111 / -5 / -11 / -20 / -24 / -1），本包不新增错误码。",
        "批 W3 = 父日志条目**同簇布局对齐**（AC-80.12）：`stfs_translate.h` §11 以编译期断言"
        "（引用包 50 的常量与推导宏，**不复制任何布局数字**）钉住'偏移字段(+0)与类型标记(+13)"
        "落在同一簇'，`test/test_layout_align.c` 对 4/16/64 KiB 三档逐槽位独立复算并给负对照。"
        "**窗口外单独登记**，门禁窗口仍为 [4,6]。",
        "未具备项（批 W3 之后的累计）：AC-80.7 的**并发注入半**、AC-80.8（弱内存序验证，"
        "**必须在 ARM 上做**，x86_64 通过不构成证据）、"
        "以及真实设备上的块读取面接线（留人工）——见 FREEZE.md §10.7 的逐条依赖与验收归属。",
        "真实挂载未验，留人工（本批全流程为纯内存逻辑，不接触任何物理盘或真实卷）。",
    ],
)

if __name__ == "__main__":
    _rc = pkg.build_cli(SPEC, Path(__file__).resolve().parent)
    # AC-80.11 第三层（目标文件符号表复扫）的**唯一执行点**。
    # 为什么必须在这里调，而不是只留一个独立脚本：独立脚本没有门禁调用它 ⇒
    # 2026-11-12 假绿扫描实测"声称三层、实际两层"（脚本在、没人跑，gate_all/run_all 各 0 命中）。
    # 放在 build_cli 之后：S3 需要 build/ 下的目标文件（先构建再扫）。
    # 判据：把 hotpath.c 注入 malloc( ⇒ 本步必须让整个 build.py 退出码非 0（见交接记录 F3 负对照）。
    if _rc == 0:
        import subprocess as _sp
        _sc = _sp.run([sys.executable, str(Path(__file__).resolve().parent / "test" / "static_checks.py")])
        if _sc.returncode != 0:
            print("  FAIL  AC-80.11 静态判据未过（test/static_checks.py 退出码 %d）" % _sc.returncode)
            _rc = 1
    sys.exit(_rc)
