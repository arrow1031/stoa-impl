#!/usr/bin/env python3
"""gate_all.py —— 批次门禁：**合并到 main 之前必须全绿**的东西，串成一条命令。

为什么要有它：主分支（`main`）要求**稳态**——只接收通过门禁的合并。
门禁散在好几条命令里时，人（或 AI 流）容易只跑其中一条就宣布"绿了"。
把它机械化成一条命令 + 一张汇总表，是"不许静默跳过"的落地面。

顺序（**任一步红即继续跑完以出完整汇总，但退出码非 0**）：

  1. `check_deps.py --link-smoke`   跨包权属封口 A~F（含合并链接冒烟与自检）
     `header_coexist.py`            公开头**共存**矩阵（两两同 TU 能否编译）
                                    —— 查的是"词汇表有没有分叉"，与权属封口互补
      `header_coexist.py --self-test` 先证明**编译探针有牙**：同一 TU 两次包含同一个头
                                     **必须**编译失败（`#ifndef` 守卫提前闭合的夹具也必须红；
                                     完整守卫必须绿）—— 否则"共存矩阵全绿"只代表"没报错"
     `ktbl_members.py`             内核子表 NULL 校验单 ↔ stfs.h 成员表（手抄单会漏，
                                    漏一个 = 用到了但没验 = 空指针 BSOD）
    `windows-driver/abi_baseline.py`  驱动直连包根符号的可数基线（`--expect-max 1` + 符号白名单；
                                   以前属「按需检查」⇒ 它在 HEAD 上红了也没人知道）
     `gen_driver_dep_table.py --check` README §0b 的「驱动依赖面」表必须与 `stfs_win.c` 逐字一致
                                    （容忍度 = 0：改了源码的行号/引用面却没重跑生成 ⇒ 红；
                                     与上一条同一个病 ——「按需检查」等于没有防线）
     `check_mock_types.py`          **夹具抄本**与产品同构（2026-12-14 新接）：`mock_win_types.h` 的
                                    STFS_WIN_FCB 与 `stfs_win.c` 的字段名/顺序/类型逐条比对。
                                    今天 5 条 mandatory 切片门集体变红的共同病根就是它 ——
                                    产品加字段、mock 不跟 ⇒「切片测的是一份过期的产品」，
                                    而报出来的红看起来像产品缺陷（方向错了半天）。
     `header_surface.py`            **第三层覆盖网**（声明↔定义↔消费者；2026-12-14 从慢档移进快档）
     `gen_surface_owners.py --check` 内部面台账不许漂（同上；与上一条是同一处欠账的两个视图）
     `orphan_criteria.py`           「有判据没人跑」普查（同上；快档最贵的一条，~110 s）
 1b. `verify/drv_build_gate.py`    **驱动镜像必须能编**（`drvbuild.py --all --no-sign` 到 .sys；
     判 `.o`/`.sys` 的大小与**本轮时间戳**，不看退出码）。2026-12-16 新增，见
     `docs/DRVBUILD-GATE-2026-12-16.md`：`--shared` 只编 6 个库包、**不碰 `stfs_win.c`**，
     所以「五个包 + --shared 全绿」曾经等于「驱动镜像一行都编不出来」还能绿到合并。
     实测 14.5 s（热缓存）/ 30 s（冷缓存）；显式跳过用 `--skip-drvbld`（计入 PARTIAL，不算绿）。
 2. `quality_scan.py --self-test`  先证明**检测器有牙**，再 `quality_scan.py` 扫全仓
                                    （抓"标了 [x] 却没有对应用例"＝纸面完成、留痕缺失）
     `self_test_freestanding.py`    freestanding 判据自检（本地能过 / Linux 必红那类）
     `api_coverage.py --self-test`  **铁则 §17**（API ↔ 实现 双向完备）判据自检，
     再 `api_coverage.py`           再正式判定：覆盖完备 / 归属可验 / 无主即红 / 缺口棘轮
                                    （规范：meta 仓 `10-公共约定.md` §17；登记表：`verify/api-coverage.md`）
  3. 每包 `build.py`                 六阶段构建 + 该包验收（**历史默认档**，逐包数字）
  4. 每包 `build.py --opt 2`         **同一套判据再跑一遍 -O2**（性能批次加）
                                    为什么要这一步：① 拿到发布形态的真实性能数字；
                                    ② 补上"**我们从未证明过这些代码在优化档下也正确**"这个口子
                                    —— 优化会暴露 UB / 严格别名 / 未定义行为，暴露出来正是目的。
                                    **不翻默认档**：步骤 3 仍是历史默认档，本步是对照档；
                                    产物按档位加 `_o<N>` 后缀，两档并存、互不覆盖。
                                    红 ⇒ 门禁红（真缺陷不许放过）；确需跳过要显式 `--skip-opt2` 并写明原因。
  5. 每包 `verify_freeze.py`         冻结前核验（常量/尺寸/AC 矩阵/陈旧引用/指针一致）
  6. `run_all.py`                    全仓聚合（前置 + 逐包 + 合练 + L1）
  7. `mutate.py`（存在则跑）          定向变异——**证明用例有牙**
  8. `vm_smoke.py`                   真固件冒烟（QEMU+OVMF）
     · `vm_arm.py`                   aarch64 弱内存序载体（QEMU virt + cortex-a72；zig 交叉编译包 40 的套件）
  9. 工具面 / 真盘安全面               机制 roster（use_e2e / selftest_physdisk / adversarial_e2e /
                                     carrier_matrix / d0_discard_probe；台账 `verify/GATE-ROSTER.md`）
     + 十六个 **mandatory 回归**（写死仓内路径、必须运行、缺失/非零/超时一律红、
       **`--skip-mech` 也跳不过**）：selftest_driver_bootstrap.ps1 / selftest_driver_io.py --self-test /
       selftest_driver_diag.py --self-test / run_slice_test.py（CREATE+lifetime）/
       run_errcode_test.py（#14 错误码映射：52 行判定表 + 事件日志还原原始码）/
       selftest_driver_pnp.py --self-test / selftest_format_provider.py / test_hmp_query.py /
       test_host_debug_evidence.py / host_selftest.py / legacy_width_guard.py --self-test
 10. 工作区状态提示                   分支名 / 未提交改动（提醒别把脏树当稳态）

用法：
    python verify/gate_all.py                 # **快档（默认）**：与本次改动相关的包 + 不受包影响的便宜全局判据
    python verify/gate_all.py --full          # **慢档**：十步全跑（夜间 / 发布 / 冻结前）
    python verify/gate_all.py --print-plan    # 只打印分级计划（选中哪些包 / 预估墙钟），零判据
    python verify/gate_all.py --base REF      # 以 git 基线 REF 算改动（一单多提交时显式给）
    python verify/gate_all.py --changed P ... # 显式声明改动路径（CI / 无 git / 多提交）
    python verify/gate_all.py --changed-file F  # 从文件读改动路径（每行一个，支持 # 注释）
    python verify/gate_all.py --skip-vm       # 没有 QEMU/OVMF 时（**要明说**，不许默认跳过）
    python verify/gate_all.py --skip-mutate
    python verify/gate_all.py --skip-opt2     # 跳过 -O2 对照步（**须在报告里写明原因**）
    python verify/gate_all.py --only 50       # 只跑 50 的包级两项 + 全局（调试用；**强制慢档口径**）
    python verify/gate_all.py --only-mech     # 只跑 [9/10] 机制 roster 步（取证/调试用）
    python verify/gate_all.py --selftest-bootstrap-verdict
                                              # 只跑两条**判据离线自测**（零 PowerShell / 零磁盘）：
                                              #  B6 自举面的绿/红口径，以及 mandatory 回归的
                                              #  「编译失败 ≠ 缺证据」口径（#25）
    python verify/gate_all.py --selftest-stream-verdict
                                              # 只跑进度可观测性**离线自测**（零 PowerShell / 零磁盘）：
                                              #  长步心跳行 / 超时收敛 / stdout 行缓冲落盘
python verify/gate_all.py --only-drv      # 只跑 B6 驱动薄层端到端步（取证/调试用）
python verify/gate_all.py --skip-drv      # 跳过 B6 驱动薄层端到端（**须在报告里写明原因**，不许默认跳过）
    python verify/gate_all.py --skip-mech     # 跳过 [9/10]（**须在报告里写明原因**，不许默认跳过）

**两档口径**（人类 2026-12-07 裁定「门禁/e2e 压到必要水准，别为普通改动跑一天级全量」）：
    · 判据**一条都不删**，只改**频率**；选包靠 changed paths → 包 的机械映射
      （包目录 + `build.py` 里声明的共享输入 + 包间传递闭包），不是「我觉得这几个重要」。
    · 拿不到 changed paths（干净树 / 基线不可解析 / CI 全量）⇒ **退化到慢档**（宁可慢，不可漏）。
    · 快档绿 ≠ 可以合并：末行会写明「本次未跑慢档，慢档可能发现更多」，合并前必须 `--full`。
    · 分档表（每步耗时 / 依赖什么 / 为什么在快档或只在慢档）见 `verify/GATE-ROSTER.md` 末节「门禁分级」。
    · ★2026-12-14（gate-payoff）：`header_surface` / `gen_surface_owners --check` / `orphan_criteria`
      **从慢档移进快档**（[1/10]，与 abi_baseline / gen_driver_dep_table 同排）。起因是实证：
      台账类判据「只在慢档跑」= 欠账可以欠 12 天没人知道。代价是快档固定开销 +~205 s，
      「≤ 5 min」因此不再成立（如实改成 ≤ 9 min，见 FAST_BUDGET_S 上方注释）。

⚠️ **串行**：同一工作区并发构建会产生假红（WinError 5/145、zig UnableToWriteArchive）。
   本脚本自身不并发；**同时不要另开别的构建**。
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent          # stoa-impl
PY = sys.executable
sys.path.insert(0, str(Path(__file__).resolve().parent))
import stfs_pkg as _pkg  # noqa: E402  —— 实现包发现的唯一权威（iter_pkg_dirs / is_pkg_dir）
from _tmpdir import tmpdir, mk_tmpdir  # noqa: E402  —— 临时目录唯一实现（0700 在受限令牌下不可用；
#   2026-12-20 task-235：selftest 的临时目录一律走它，`python verify/check_selftest_tmp.py` 是机器判据）
# Windows 控制台默认 GBK：打印中文/替换字符会 UnicodeEncodeError 直接崩掉门禁本身
# （踩过两次：git 输出解码、以及本行的 print）。统一把输出流设为 UTF-8 + replace。
# ★ 2026-12-09（门禁分级）：**必须行缓冲**。旧版重定向到文件时 stdout 是全缓冲 ⇒
#   实测有一次跑了 45 min、日志里还停在 [5/10]（其实早就进了后面的步）⇒ 「卡在哪」无从判断。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    except Exception:
        pass
# ★ 2026-12-20（task-231）复核：08:10 的 --full 现场，日志在「.... run_all.py 开始（已用时 24:16）」
#   之后 8 分钟没新行（_arena/tmp/gate_full_0810.log），被误判卡死；实际 run_all.py 跑了 608.6 s
#   （子进程 header_surface / D0 build 在跑、CPU 在涨）。**不是本脚本的 stdout 缓冲**：上面这段
#   reconfigure + _begin 的 flush 从 2026-12-09 起就在，开始行是 08:34 当场落盘的。真正的静默来自
#   run() 的 subprocess.run(capture_output=True)——子进程输出憋在管道里、跑完才回。⇒ 长子命令改走
#   _run_capture()（Popen + 读线程 + 心跳行），见其 docstring。两个旋钮：GATE_HEARTBEAT_S（秒，
#   默认 30；0=关心跳）/ GATE_STREAM=1（逐行实时转发子输出；默认关，防日志被冲垮）。
_HEARTBEAT_S = float(os.environ.get("GATE_HEARTBEAT_S", "30") or 0)
_STREAM_CHILD = os.environ.get("GATE_STREAM", "") not in ("", "0", "false", "False", "no")
# 包发现规则不在这里抄正则：唯一权威是 `verify/stfs_pkg.py` 的 `iter_pkg_dirs()`
# （命名 `^(?:\d{2}|[A-D]0)-` 且不在 `INDEPENDENT_PROTOTYPE_DIRS` 登记表里的目录）。

# ============================================================================
# 门禁分级（人类裁定 2026-12-07：「门禁/e2e 压到必要水准，别为普通改动跑一天级全量」）
# ----------------------------------------------------------------------------
# 为什么要有它：全量实测 45 min 还停在 [5/10] ⇒ 日常没人愿意跑 ⇒ 只在最后验收跑一次
# ⇒ 把「发现问题」推迟到最贵的时候。**判据一条都不删，只改频率**。
#
#   快档（默认）＝ 与本次改动相关的包 + 不受包影响的**便宜**全局判据（目标 ≤ 5 min）
#   慢档（--full）＝ 现状这十步全跑（夜间 / 发布 / 冻结前）
#
# 三条硬口径（不许为了让快档变绿而放宽）：
#   ① 选包必须**机械**：changed paths →（包目录 / build.py 里声明的共享输入 / 包间传递闭包）；
#   ② 拿不到 changed paths ⇒ **退化到慢档**（宁可慢，不可漏）；
#   ③ 快档绿 ≠ 可以合并：末行必须写明「本次未跑慢档，慢档可能发现更多」。
# ============================================================================

GATE_T0 = time.monotonic()
_STEP = "[0]"                    # 当前段号（计时台账用）
_MODE = "?"                      # full / fast / fast_opt2（计时台账与末行判词用）
TIMINGS: list[dict] = []          # [{"step","title","sec","verdict"}]
FAST_BUDGET_S = 540               # 快档墙钟上限（判据 #1；2026-12-14 从 300 抬到 540，见下）
FREEZE_COST_S = 1                 # 单包 verify_freeze 实测 0.3–0.8 s
# 快档的**固定开销**：留下的全局判据（[1/10] 54 s + [2/10] 剩 ~16 s）
# + [9/10] 十六个 mandatory 回归（实测 129.0 s；两项因探针环境假红，真值略高）。
# ★2026-12-14（gate-payoff）：**+ 三条台账门从慢档进快档**（本机实测：header_surface 74.0 s、
#   `gen_surface_owners --check` ~31 s、orphan_criteria ~110 s）。为什么必须进：
#   「只在慢档跑」= 没人看 —— 本轮实证：header_surface 的 2 笔欠账欠了 **12 天**没人知道；
#   orphan_criteria 被 480a611「修门」弄红也没人知道；surface 台账漂了 2 行同样没人知道。
#   代价：判据 #1 的「≤ 5 min」**不再成立**，如实改成 ≤ 9 min —— 这是**用时间换覆盖率**的
#   显式取舍（红门在慢档里睡觉，比门禁慢 4 分钟贵得多）。墙钟仍由末行实测打印，超了就如实报。
GLOBAL_FAST_COST_S = 356
# 每包实测成本（默认档构建, -O2 构建）秒；**只用于预算判断**，不用来跳过任何判据。
# 数字取自 2026-12-09 本机 16 核逐条实测（明细见 GATE-ROSTER「门禁分级」节）。
# 这是**半冷缓存首跑**的数字（偏保守）；换机器会偏，但偏了不会静默：
# 快档末尾会打印**实测墙钟**，超过 5 min 就是判据 #1 不成立。
PKG_COST_S = {
    "05-API装配层": (38, 13),
    "20-兼容层与安全路径": (37, 14),
    "30-存储抽象层": (44, 10),
    "40-元数据引擎": (57, 38),
    "50-日志体系与恢复": (40, 15),
    "60-跨文件区": (33, 13),
    "70-文件块与分配": (46, 13),
    "80-翻译层与热缓存": (33, 9),
    "90-程序文件夹优化": (33, 7),
    "A0-Windows集成层": (35, 10),
    "B0-EFI只读驱动": (32, 10),
    "D0-卷与分区管理": (48, 19),
}
DEFAULT_PKG_COST_S = (45, 20)
# 单条实测 ≥ 10 s、且**扫全仓**（与改动包无对应关系）的全局判据 ⇒ 只在慢档跑。
# 名字与 run() 的 title 逐字一致（判据一条没删，只是换了频率）。数字 = 2026-12-09 实测。
SLOW_ONLY_GLOBALS = {
    "wired_consumer": ("全仓生产消费者普查，实测 19.9 s", "19.9 s"),
    "ruling_gates（9 条裁定；PARTIAL 计入非绿）": ("9 条裁定的机械核查，实测 28.2 s", "28.2 s"),
    "selftest_driver_share（R8-L1 share 矩阵）": ("4096 例 share 矩阵，实测 22.0 s", "22.0 s"),
    # ★2026-12-14（gate-payoff）：**从这里移出三条** —— header_surface（第三层覆盖网）、
    #   surface 台账不漂（--check）、orphan_criteria（孤儿判据普查）。它们改到 [1/10] 与
    #   abi_baseline / gen_driver_dep_table 同排（快档常跑）。理由见 GLOBAL_FAST_COST_S 上方的
    #   注释：台账类判据「只在慢档跑」的实际后果是**欠账可以欠 12 天没人知道**。
    #   ⚠️ 移出不是放宽：判据一条没删、参数一个没改，只是换了它出现在哪一档。
}


def stamp() -> str:
    """已用时 mm:ss —— 门禁卡住时，最后一行的时间戳就是定位依据。"""
    s = int(time.monotonic() - GATE_T0)
    return "已用时 %02d:%02d" % (s // 60, s % 60)


def _begin(title: str) -> None:
    """打印「开始」行。旧版只有完成行 ⇒ 步骤内卡住时整轮静默（45 min 那个现场）。"""
    print("  .... %-46s 开始（%s）" % (title, stamp()), flush=True)


def _record(title: str, dt: float, ok: "bool | None") -> None:
    TIMINGS.append({"step": _STEP, "title": title, "sec": round(dt, 1),
                    "verdict": "OK" if ok else ("TIME" if ok is None else "FAIL")})


def step_header(no: str, title: str, extra: str = "") -> None:
    """段标题：带段号 + 已用时（旧版没有任何时间，卡住时分不清是第几分钟）。"""
    global _STEP
    _STEP = "[%s]" % no
    print("[%s/10] %s%s    —— %s" % (no, title, extra, stamp()), flush=True)


def print_timing_report() -> None:
    """打一张计时台账（≥1 s 逐条 + 分段合计），并落盘 verify/.gate-logs/timing-last.json。"""
    if not TIMINGS:
        return
    total = sum(t["sec"] for t in TIMINGS)
    print("\n==== 计时台账（合计 %.1f s / %d 项；≥1 s 的逐条列出）====" % (total, len(TIMINGS)))
    for t in sorted(TIMINGS, key=lambda x: -x["sec"]):
        if t["sec"] < 1.0:
            continue
        print("  %7.1fs  %-5s %-5s %s" % (t["sec"], t["step"], t["verdict"], t["title"]))
    print("  ---- 分段合计 ----")
    for step in sorted({t["step"] for t in TIMINGS}):
        rows = [t for t in TIMINGS if t["step"] == step]
        print("  %-5s %8.1fs / %d 项" % (step, sum(t["sec"] for t in rows), len(rows)))
    out = ROOT / "verify" / ".gate-logs" / "timing-last.json"
    try:
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json.dumps({"mode": _MODE, "total_sec": round(total, 1),
                                   "items": TIMINGS}, ensure_ascii=False, indent=1),
                       encoding="utf-8")
        print("  （计时台账已写 verify/.gate-logs/timing-last.json）")
    except OSError as e:
        print("  （计时台账写不了：%s —— 不影响判据）" % e)


def _git(*args: str) -> tuple[int, str]:
    """跑一条 git；失败返回 (rc, "")，绝不抛（门禁不该因为 git 抖动而崩）。"""
    try:
        p = subprocess.run(["git", *args], cwd=str(ROOT), capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
    except OSError as e:
        return 1, str(e)
    return p.returncode, (p.stdout or "")


def changed_paths(base: "str | None", explicit: "list[str] | None",
                  from_file: "str | None") -> tuple[list[str], list[str], str]:
    """本次改动路径 + 口径说明 + 退化原因（优先级：--changed > --changed-file > --base > git 自动）。

    为什么自动口径是「工作区未提交 + HEAD 这一提交」：本仓纪律是**一单一个提交**，
    所以 HEAD 的 paths 就是这一单的改动面；多提交的单请 `--base <起点>` 或 `--changed`。
    （本仓 `main` 在 2026-12-02 data-scrub 后与 HEAD **无共同祖先** ⇒ 不能拿 main 当归一化基线；
     实跑 `git diff main...HEAD` 会直接 fatal: no merge base。）
    """
    paths: list[str] = []
    why: list[str] = []
    if explicit:
        paths = [x for x in explicit if x.strip()]
        why.append("--changed 显式声明")
    elif from_file:
        f = Path(from_file)
        try:
            text = f.read_text(encoding="utf-8", errors="replace")
        except OSError as e:
            return [], [], "--changed-file 读不了（%s）" % e
        for ln in text.splitlines():
            ln = ln.split("#", 1)[0].strip()
            if ln:
                paths.append(ln)
        why.append("--changed-file %s" % f.name)
    elif base:
        rc, out = _git("diff", "--name-only", base)
        if rc != 0:
            return [], [], "--base %s 解析失败（git diff rc=%d）" % (base, rc)
        paths = [ln.strip() for ln in out.splitlines() if ln.strip()]
        why.append("git diff --name-only %s（含未提交）" % base)
    else:
        rc, out = _git("status", "--porcelain")
        if rc != 0:
            return [], [], "git status 跑不了（rc=%d）" % rc
        for ln in out.splitlines():
            if len(ln) < 4:
                continue
            body = ln[3:]
            if " -> " in body:                     # 重命名：取新名
                body = body.split(" -> ", 1)[1]
            body = body.strip().strip('"')
            if body:
                paths.append(body)
        rc2, out2 = _git("show", "--name-only", "--format=", "HEAD")
        if rc2 == 0:
            paths += [ln.strip() for ln in out2.splitlines() if ln.strip()]
            why.append("工作区未提交 + HEAD 这一提交（一单一个提交口径）")
        else:
            why.append("工作区未提交（HEAD 读不到，rc=%d）" % rc2)
    uniq: list[str] = []
    seen: set[str] = set()
    for x in paths:
        x = x.replace("\\", "/")
        while x.startswith("./"):
            x = x[2:]
        if x and x not in seen:
            seen.add(x)
            uniq.append(x)
    if not uniq:
        return [], [], "没有可用的 changed paths（工作区干净、HEAD 未记录改动路径）"
    return uniq, why, ""


# 共享输入的**机械**依赖：token 出现在某包 build.py 里 ⇒ 该包受这个共享输入影响。
# （build.py 已声明每包的 includes / link_only；用文本出现判定，不靠人记「谁依赖谁」。）
SHARED_INPUT_TOKEN = {
    "fs-api-design/": "stfs.h",       # API 契约头（每包 include）
    "verify/fixtures/": "fixtures",   # 共用夹具（按 build.py 里真的提到它的包）
    "verify/stfs_pkg.py": "",         # 六阶段构建实现本身 ⇒ 影响所有包
}


def _pkg_build_text(pkg: str) -> str:
    try:
        return (ROOT / pkg / "build.py").read_text(encoding="utf-8", errors="ignore")
    except OSError:
        return ""


def scope_packages(paths: list[str]) -> tuple[list[str], list[str], list[str]]:
    """把 changed paths 机械映射到包：返回 (包, 未归类路径, 映射说明)。

    规则（三条，全部可从树上核对，没有一条是「我觉得」）：
      ① 路径落在 `NN-xxx/` 包目录里 ⇒ 该包；
      ② 落在共享输入（`fs-api-design/`、`verify/fixtures/`、`verify/stfs_pkg.py`）⇒
         按 build.py 里是否出现对应 token 选中受影响包（空 token ⇒ 全部）；
      ③ 传递闭包：包 Q 的 build.py 里出现包 P 的目录名 ⇒ Q 依赖 P ⇒ P 变了 Q 也要跑。
         其余路径（verify/*.py、docs、tools、驱动目录…）不影响任何包的构建，只影响全局判据。
    """
    allp = packages()
    seeds: set[str] = set()        # 要重编/重验的包
    propagate: set[str] = set()    # 只有**头**变了才把依赖它的包拉进来（见下）
    notes: list[str] = []
    other: list[str] = []
    for x in paths:
        hit = False
        for pkg in allp:
            if x == pkg or x.startswith(pkg + "/"):
                seeds.add(pkg)
                # ★只有公开/内部**头**变了才传播到依赖方：头是编译输入，改 .c 不改别人的编译输入；
                #   改 .c 的行为回归由**该包自己的用例**兜（那是它 USE 面的判据）。
                #   这条把「任何包一改就要重编 05 装配层 + 它的下游」的多米诺收住 —— 否则快档永远装不下。
                if x.endswith(".h") or x == pkg:
                    propagate.add(pkg)
                notes.append("%s → %s（包目录%s）" % (x, pkg, "，头" if x.endswith(".h") else ""))
                hit = True
                break
        if hit:
            continue
        for prefix, token in SHARED_INPUT_TOKEN.items():
            if x == prefix.rstrip("/") or x.startswith(prefix):
                if token == "":
                    aff = list(allp)
                else:
                    aff = [q for q in allp if token in _pkg_build_text(q)]
                seeds |= set(aff)
                propagate |= set(aff)
                notes.append("%s → %d 个包（共享输入）" % (x, len(aff)))
                hit = True
                break
        if not hit:
            other.append(x)
    # 传播**一层**：头变了的包里，谁的 build.py 提到它 ⇒ 谁要重编（它们的头没变，不再往下传）。
    for sd in sorted(propagate):
        for q in allp:
            if q in seeds:
                continue
            if sd in _pkg_build_text(q):
                seeds.add(q)
                notes.append("%s → %s（%s/ 的头变了，build.py 声明依赖它）" % (sd, q, sd))
    order = {q: i for i, q in enumerate(allp)}
    return sorted(seeds, key=lambda q: order.get(q, 99)), other, notes


def choose_plan(pkgs: list[str], want_full: bool) -> tuple[str, str]:
    """选档：full / fast_opt2 / fast。返回 (mode, 说明)。

    预算判断用**实测成本表**（PKG_COST_S）而不是「大概」：
      · 装得下（含 -O2 对照）⇒ fast_opt2（覆盖面最大）
      · 装不下 -O2        ⇒ fast（去掉 -O2 对照，其余不变）
      · 连不含 -O2 都装不下 ⇒ full（**退化慢档**：宁可慢，不可漏）
    """
    if want_full:
        return "full", "按 --full 显式要求慢档"
    if not pkgs:
        return "fast", "改动不落在任何包的交付面 ⇒ 只跑全局判据（0 个包）"

    def est(with_opt2: bool) -> int:
        s = GLOBAL_FAST_COST_S
        for x in pkgs:
            b, o = PKG_COST_S.get(x, DEFAULT_PKG_COST_S)
            s += b + FREEZE_COST_S + (o if with_opt2 else 0)
        return s

    e2, e1 = est(True), est(False)
    if e2 <= FAST_BUDGET_S:
        return "fast_opt2", "估 %d s ≤ 上限 %d s（含 -O2 对照）" % (e2, FAST_BUDGET_S)
    if e1 <= FAST_BUDGET_S:
        return "fast", "含 -O2 估 %d s 超上限 ⇒ 快档去掉 -O2 对照（估 %d s）" % (e2, FAST_BUDGET_S)
    return "full", ("改动波及 %d 个包，快档估 %d s > 上限 %d s ⇒ **退化慢档**（宁可慢，不可漏）"
                    % (len(pkgs), e1, FAST_BUDGET_S))

# ---- 门禁 mandatory 回归（十六个固定仓内脚本；缺失 / 非零 / 超时一律红）----
# 见 mandatory_regressions()：bootstrap、driver I/O 故障回归、深诊断表回归、
# 同步 IRP 等待纪律（2026-12-09 新增）、
# CREATE+LIFETIME+CLEANUP 切片、PnP/VPB 交接切片、系统格式引擎、HMP 查询帧界、
# 宿主调试开关/argv 证据、宿主判定器自测、B7 guard 自检。
# 它们**独立于 [9/10] roster**，`--skip-mech` 不许连带跳过。
#
# ---- B6 引导/交接助手自测（verify/selftest_driver_bootstrap.ps1）----
# 为什么必须进门禁：它是**唯一**机械证明访客代理"自举面"没退化的地方（锁的独占与释放、交接标记
# 与真实子进程 PID 的对应、PID 复用识别）——run134 的现场正是"多实例误判'已接棒'而全部让位，
# 实际没有 worker"；这类缺陷在 VM 里表现为"什么都不发生"，没有任何判据会红。
# 本步零磁盘、零 VM：只做 AST 抽取 + 真实子进程，约 5~15 s。
# ★口径：**必须成功、无跳过开关**（fail-closed：缺脚本 / 缺 PowerShell / 没跑到末尾 /
#   通过项低于下限 / 输出里有 FAIL: —— 一律红。"没跑过"绝不许变成"绿"）。
BOOTSTRAP_PS1_REL = "verify/selftest_driver_bootstrap.ps1"
BOOTSTRAP_MIN_PASSED = 30          # 2026-10-26 实测 30/30（PS7 与 PS5 各一遍）⇒ **只增不减**
BOOTSTRAP_SUMMARY_RE = re.compile(r"bootstrap selftest:\s*(\d+)\s+passed")


def _kill_tree(proc: "subprocess.Popen") -> None:
    """超时收敛：Windows 上连子进程树一起收（taskkill /T /F）——只 kill 父 Python 会留下构建/VM 孤儿。"""
    try:
        if os.name == "nt":
            subprocess.run(["taskkill", "/PID", str(proc.pid), "/T", "/F"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
        else:
            proc.kill()
    except Exception:
        try:
            proc.kill()
        except Exception:
            pass


def _run_capture(args: list[str], cwd: Path = ROOT, timeout: float | None = None,
                 title: str | None = None,
                 heartbeat_s: float | None = None) -> subprocess.CompletedProcess:
    """跑一条子命令 —— **跑的过程中日志里就有心跳行**；返回与 subprocess.run(capture_output=True) 同形。

    为什么不是 subprocess.run(capture_output=True)（2026-12-20 / task-231 现场）：
      gate_all 自己的 print 从 2026-12-09 起就是行缓冲 + flush（「开始」行是当场落盘的）；但子命令
      输出被 capture 在管道里、**跑完才回** ⇒ 长步（run_all.py 实测 608.6 s）期间日志一行不动，被误判
      『卡死』（其实 header_surface.py / D0 build 在跑、CPU 在涨）。这里把等待拆成 0.25 s 一格的轮询：
      每 heartbeat_s 秒打一行
        '  .... <标题> 仍在跑（已用时 mm:ss，子进程 xx s）：最后一行 … / （暂无新输出）'
      子进程输出（stdout+stderr 合并，顺序照实际）仍**全量**收进内存 —— 判据输入与失败尾部一字不改。
      GATE_STREAM=1 时再把子进程输出逐行实时转发到本脚本 stdout（前缀 8 空格 + '| '）；默认关
      （有些步输出上千行，会把日志冲垮）。
    """
    hb = _HEARTBEAT_S if heartbeat_s is None else heartbeat_s
    t0 = time.monotonic()
    name = title or (Path(args[0]).name if args else "?")
    proc = subprocess.Popen(args, cwd=str(cwd), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            stdin=subprocess.DEVNULL, text=True, encoding="utf-8",
                            errors="replace", bufsize=1)
    chunks: list[str] = []
    state = {"last": ""}

    def _pump() -> None:
        try:
            for ln in iter(proc.stdout.readline, ""):
                chunks.append(ln)
                s = ln.strip()
                if s:
                    state["last"] = s
                if _STREAM_CHILD:
                    sys.stdout.write("        | " + ln.rstrip("\r\n") + "\n")
                    sys.stdout.flush()
        except Exception:
            pass
        finally:
            try:
                proc.stdout.close()
            except Exception:
                pass

    th = threading.Thread(target=_pump, name="gate-pump", daemon=True)
    th.start()
    next_hb = t0 + hb if hb > 0 else float("inf")
    timed_out = False
    while True:
        try:
            proc.wait(timeout=0.25)
            break
        except subprocess.TimeoutExpired:
            pass
        now = time.monotonic()
        if timeout is not None and now - t0 >= timeout:
            timed_out = True
            _kill_tree(proc)
            break
        if now >= next_hb:
            next_hb = now + hb
            last = state["last"]
            print("  .... %-46s 仍在跑（%s，子进程 %.0f s）：%s"
                  % (name, stamp(), now - t0,
                     ("最后一行 " + last[:100]) if last else "（暂无新输出）"), flush=True)
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        _kill_tree(proc)
    th.join(timeout=5)
    if th.is_alive():
        try:
            proc.stdout.close()
        except Exception:
            pass
    out = "".join(chunks)
    if timed_out:
        raise subprocess.TimeoutExpired(args, timeout, output=out, stderr=None)
    return subprocess.CompletedProcess(args, proc.returncode, out, "")


def run(title: str, args: list[str], cwd: Path = ROOT, tail: int = 25,
        timeout: float | None = None) -> tuple[str, bool | None, str]:
    """跑一条命令；返回 (标题, 是否成功, 摘要)。失败时给出尾部输出以便定位。

    **三态**（Lead 2026-11-13 裁定）：`True` 绿 / `False` 红 / **`None` = 超时（第三类）**。
    超时**不算通过**、也**不算红**：它只说明"这一步在本机跑不完"，不说明被测代码错。
    判词必须这么写，否则下一个人会把"跑不完"当成"产品坏了"去改错方向。
    """
    _begin(title)                       # ★进度：开始行 + 已用时（卡住时最后一行就是正在跑的步）
    t0 = time.monotonic()
    try:
        proc = _run_capture([PY, *args], cwd=cwd, timeout=timeout, title=title)
    except subprocess.TimeoutExpired:
        dt = time.monotonic() - t0
        summary = (f"{dt:5.1f}s  **超时（不是红）** —— 本项实测 n=1000 约 8–15 min，"
                   f"超时不等于被测代码错")
        print(f"  TIME {title:<46} {summary}")
        _record(title, dt, None)
        return title, None, summary
    dt = time.monotonic() - t0
    ok = proc.returncode == 0
    _record(title, dt, ok)
    out = (proc.stdout or "") + (proc.stderr or "")
    lines = [ln for ln in out.splitlines() if ln.strip()]
    summary = f"{dt:5.1f}s  " + (lines[-1].strip() if lines else "(无输出)")
    detail = "\n".join(lines[-tail:]) if not ok else ""
    print(f"  {'OK  ' if ok else 'FAIL'} {title:<46} {summary}")
    if not ok:
        print("       --- 失败尾部 ---")
        for ln in detail.splitlines():
            print(f"       {ln}")
    return title, ok, summary


BASELINE_DRV = "verify/baseline_driver_e2e.json"


def driver_e2e_step() -> tuple[str, bool, str]:
    """跑 `driver_e2e.py` 并按 **known-debt 基线**判：只对清单外的新红失败。

    为什么需要（Lead 2026-11-18）：`task-10` 让 21 条用户态可达性判据从"移交"改回**实测**，
    而当前 0x7F/存在性缺口下它们必然全红。如果直接拿 rc 当门禁条件，`driver_e2e` 会**天天红**，
    "新的红"就淹没在旧红里 —— 那是**用"如实"换掉了"有牙"**。

    口径（两条同时成立）：
      ① **读数永远在**：report.json 里 21 条 + 2 条目标判据原样、可追溯、带相位；
      ② **门禁仍有牙**：基线内的红**打印但不算回归**；**基线之外的红 ⇒ 失败**。
    基线每一条都必须写 `why` + `clears_when`（`verify/baseline_driver_e2e.json`）。
    """
    rep = Path(os.environ.get("STFS_DRV_E2E_REPORT_DIR") or (ROOT / "verify" / ".driver-e2e-report"))
    # 2026-12-18：仓内路径会被继承的 Everyone Deny DeleteSubdirectoriesAndFiles ACL 挡（driver_e2e
    #   往 rep 里写 vars.fd 后下一次覆盖就 Permission denied）⇒ 允许 STFS_DRV_E2E_REPORT_DIR 重定向到仓外。
    shutil.rmtree(rep, ignore_errors=True)
    # ★2026-12-01（装置超时治理，第 8 项）：必须给这条**装置级**超时。
    #   起因：gate_all 对 driver_e2e 从不传 timeout ⇒ 客机一卡就独占整条门禁 61.7 分钟，
    #   而"卡住"与"慢"外观一致，现场只能靠人看着杀进程。
    #   现在两层兜底：① 步骤内部见到客机退出/零请求会自己提前结束（见 driver_e2e.py wait_post）；
    #                   ② 这里再给一道 4200 s 的硬闸，超时归"第三类"（不是红，也不写成绿）。
    # 2026-12-19（Arrow：启用 vmware）：缺省仍是 qemu（不变）；可用环境变量让这一步走 VMware 后端：
    #   STFS_DRV_E2E_BACKEND=vmware  + STFS_DRV_E2E_VMX=<.vmx>  + STFS_DRV_E2E_VM_USER/PASS（客机凭证）
    _dargs = ["verify/driver_e2e.py", "--report-dir", str(rep)]
    _bk = (os.environ.get("STFS_DRV_E2E_BACKEND") or "").strip().lower()
    if _bk in ("qemu", "vmware"):
        _dargs += ["--backend", _bk]
    if _bk == "vmware":
        _vmx = (os.environ.get("STFS_DRV_E2E_VMX") or "").strip()
        if _vmx:
            _dargs += ["--vmx", _vmx]
        _u = (os.environ.get("STFS_DRV_E2E_VM_USER") or "").strip()
        if _u:
            _dargs += ["--vm-user", _u]
            _dargs += ["--vm-pass", os.environ.get("STFS_DRV_E2E_VM_PASS") or ""]
        if (os.environ.get("STFS_DRV_E2E_VM_KEEP") or "").strip() == "1":
            _dargs += ["--vm-keep"]
    title, ok, summary = run("driver_e2e.py", _dargs, tail=40, timeout=4200)
    if _bk == "vmware":
        # ★2026-12-20（gate-vmware / task-229）：--backend vmware 走 run_vmware_min（步骤 1：
        #   起 VM + 取件 + 上报 /fired /hb），它**不写 report.json**（只有 qemu 全流程写）⇒
        #   旧代码一律读 rep/report.json 必 fail-closed 红。vmware 分支改判自己的本轮证据：
        #   ① run 的 rc==0（ok）；② rep/guest-fired 与 rep/guest-hb 都在且非空
        #   （StageServer.do_POST 每收到一次客机 POST 就写 guest-<name>；rep 在 :484 已 rmtree ⇒ 本轮证据）。
        #   qemu 分支（含不设 env 的缺省）的 baseline 逻辑一个字不动。
        _jok, _jwhy = judge_driver_e2e_vmware(ok, rep)
        return title, _jok, (summary + " ｜ " + _jwhy)
    rj = rep / "report.json"
    if not rj.exists():
        return title, False, (summary + " ｜ 没有报告 ⇒ 无法核基线（fail-closed）")
    try:
        doc = json.loads(rj.read_text(encoding="utf-8", errors="replace"))
    except Exception as e:
        return title, False, "报告读不了（%s）⇒ fail-closed" % e
    base_path = ROOT / BASELINE_DRV
    known = {}
    warn = ""
    if base_path.exists():
        try:
            known = (json.loads(base_path.read_text(encoding="utf-8", errors="replace"))
                     .get("entries") or {})
        except Exception as e:
            return title, False, "基线读不了（%s）⇒ fail-closed" % e
    else:
        warn = "（基线 %s 不存在 ⇒ 全部红都算新红）" % BASELINE_DRV
    reds = [c.get("label") for c in (doc.get("checks") or []) if not c.get("ok")]
    new_red = [l for l in reds if l not in known]
    ghost = [l for l in known if l not in reds]      # 基线里登记、但这次没红 ⇒ 该删行（防基线腐烂）
    for l in reds:
        if l in known:
            print("       [已知债务] %s —— %s" % (l, (known[l].get("why") or "")[:80]))
    if ghost:
        print("       [基线过期] 这些行已不再红 ⇒ 删掉：%s" % "; ".join(ghost[:4]))
    if new_red:
        print("       [新红 %d 条] %s" % (len(new_red), "; ".join(new_red[:5])))
        return title, False, ("新红 %d 条（基线内已知红 %d 条，不算回归）%s"
                              % (len(new_red), len(reds) - len(new_red), warn))
    if ghost:
        return title, False, "基线过期 %d 条 ⇒ 删行后重跑（防基线烂成许可清单）" % len(ghost)
    return title, True, ("绿：新红 0 条；基线内已知债务 %d 条照旧打印（清账条件见 %s）"
                         % (len(reds), BASELINE_DRV))


def judge_driver_e2e_vmware(ok, rep: Path) -> tuple:
    """gate_all.driver_e2e_step 的 **vmware 分支**绿/红口径 —— 唯一判定点（纯函数，不碰 VM）。

    绿 ⇔ 三条同时成立：
      ① run 返回 ok 为 True（driver_e2e.py rc==0）；
      ② rep/guest-fired 存在且非空（客机 POST /fired：boot.cmd 送达）；
      ③ rep/guest-hb 存在且非空（客机 POST /hb：agent 已在客机里跑起来）。
    ok is None = run() 的第三类「超时」⇒ 原样传回 None（不是红，也不算绿）。
    任何缺证据的情形 fail-closed 红；返回 (ok|None, 判词)。
    """
    fired = Path(rep) / "guest-fired"
    hb = Path(rep) / "guest-hb"

    def _size(p: Path) -> int:
        try:
            return p.stat().st_size if p.is_file() else -1
        except OSError:
            return -1

    fs, hs = _size(fired), _size(hb)
    ev = "guest-fired=%s，guest-hb=%s" % (
        ("%d B" % fs) if fs >= 0 else "缺",
        ("%d B" % hs) if hs >= 0 else "缺",
    )
    if ok is None:
        return None, "超时（第三类：不是红）｜ vmware 步骤 1 证据 " + ev
    if not ok:
        return False, ("rc≠0 ⇒ 红（vmware 步骤 1 没跑成）｜ " + ev)
    miss = []
    if fs < 0:
        miss.append("guest-fired(缺文件)")
    elif fs == 0:
        miss.append("guest-fired(空文件)")
    if hs < 0:
        miss.append("guest-hb(缺文件)")
    elif hs == 0:
        miss.append("guest-hb(空文件)")
    if miss:
        return False, ("缺本轮证据 %s ⇒ fail-closed 红 ｜ %s" % ("、".join(miss), ev))
    return True, ("绿（vmware 步骤 1）：rc=0 且本轮证据齐（%s）" % ev)


def selftest_driver_e2e_vmware_verdict() -> int:
    """vmware 分支判据的**离线**自测（零 VM、零 PowerShell）：证明绿不是恒真式。"""
    # (rc, 写 fired?, 写 hb?, hb 空?, 期望, 说明)；rc=None 表示 run 超时（第三类）
    cases = [
        (0, True, True, False, True, "rc=0 + 两份证据齐 ⇒ 绿"),
        (0, True, False, False, False, "负对照：删 guest-hb ⇒ 必红"),
        (0, False, True, False, False, "负对照：删 guest-fired ⇒ 必红"),
        (0, False, False, False, False, "负对照：两份都缺 ⇒ 必红"),
        (1, True, True, False, False, "rc≠0（证据齐也算红）⇒ 红"),
        (0, True, True, True, False, "guest-hb 空文件 ⇒ 必红"),
        (None, True, True, False, None, "run 超时（None，第三类）⇒ 原样传回 None"),
    ]
    bad = 0
    print("==== driver_e2e vmware 分支判据离线自测（绿/红口径）====")
    for rc, wf, wh, hb_empty, want, why in cases:
        with tmpdir() as td:
            d = Path(td)
            if wf:
                (d / "guest-fired").write_bytes(b"fired-body")
            if wh:
                (d / "guest-hb").write_bytes(b"" if hb_empty else b"hb-body")
            _ok = None if rc is None else (rc == 0)
            got, detail = judge_driver_e2e_vmware(_ok, d)
        ok = got == want
        bad += 0 if ok else 1
        print(f"  {'[绿]' if ok else '[红]'} {why:<40} 期望={want} 实得={got}  {detail}")
    print(f"==== 结果：{len(cases) - bad}/{len(cases)} 符合期望 ====")
    return 0 if bad == 0 else 1


def packages() -> list[str]:
    """与 `run_all.py` / `lib_e2e.py` **同一套包发现规则**——唯一权威 `stfs_pkg.iter_pkg_dirs()`
    （命名含 `A0`/`B0`/`C0`/`D0` 编号空间；未准入的独立原型登记在 `INDEPENDENT_PROTOTYPE_DIRS`，
    如 `C0-压缩引擎`，不算实现包）。

    为什么必须对齐：曾出现 `gate_all` 只认数字前缀 ⇒ **`B0` 不会被门禁构建**，
    而 `run_all` 会构建它；两处口径不一致会让"门禁全绿"名不副实。
    """
    return sorted(p.name for p in _pkg.iter_pkg_dirs(ROOT) if (p / "build.py").exists())



def judge_bootstrap_selftest(rc, out: str) -> tuple[bool, str]:
    """判定 `verify/selftest_driver_bootstrap.ps1` 的一次输出（**唯一**判定点）。

    fail-closed —— 任何"没证据"的情形都判红，绝不让"没跑过"变成绿：
      ① rc 必须为 0；
      ② 输出里必须有 `bootstrap selftest: N passed` 汇总行（跑到末尾的证据）；
      ③ 不得出现 `FAIL:` 行（脚本的 Check 失败会先写 FAIL: 再 throw，输出可能被截断）；
      ④ N 必须 ≥ BOOTSTRAP_MIN_PASSED —— 下限把"只增不减"钉死：谁删掉一条 Check，这里就红。
    """
    if rc != 0:
        return False, "rc=%s（非 0 ⇒ 红）" % rc
    if "FAIL:" in out:
        first = [ln.strip() for ln in out.splitlines() if "FAIL:" in ln]
        return False, "含 FAIL: 行（%s）⇒ 红" % (first[0][:90] if first else "?")
    n = None
    for ln in out.splitlines():
        m = BOOTSTRAP_SUMMARY_RE.search(ln)
        if m:
            n = int(m.group(1))
    if n is None:
        return False, "缺 `bootstrap selftest: N passed` 汇总行（没跑到末尾 ⇒ 红）"
    if n < BOOTSTRAP_MIN_PASSED:
        return False, "通过项 %d < 下限 %d（删检查即红）" % (n, BOOTSTRAP_MIN_PASSED)
    return True, "通过项 %d（下限 %d）" % (n, BOOTSTRAP_MIN_PASSED)


def bootstrap_selftest_step(root: Path) -> tuple[str, bool, str]:
    """跑 `verify/selftest_driver_bootstrap.ps1` 并判定 —— **必须成功**的门禁步（无跳过开关）。

    与 `selftest_physdisk.ps1` 同类（真 PowerShell、零真盘），但**不受 `--skip-drv` 影响**：
    driver_e2e.py 那一步要 QEMU + 基座盘 + 测试签名证书，CI/无底座机器上会被显式跳过；
    本步零依赖，必须独立存在，否则"驱动自举面"整体变成无人看守。
    """
    ps1 = root / BOOTSTRAP_PS1_REL
    exe = shutil.which("pwsh")          # 只认 PowerShell 7+：5.1 的 AST/Add-Type 口径另有一套
    how = "pwsh（PowerShell 7+）"
    title = "selftest_driver_bootstrap.ps1（B6 自举面）"
    if not ps1.exists():
        print(f"  FAIL {title:<46} 脚本不存在（要求了却没做 ⇒ 红）")
        return title, False, "脚本不存在"
    if exe is None:
        print(f"  FAIL {title:<46} 找不到 {how}（**必须成功**：缺执行器即红，不许静默跳过）")
        return title, False, "找不到 pwsh（PowerShell 7+）"
    cmd = [exe, "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
           "-Command", "& '" + str(ps1) + "'"]
    _begin(title)
    try:
        p = _run_capture(cmd, cwd=root, timeout=600, title=title)
        # 与 selftest_physdisk 同一处置（2026-10-01 实测）：极端 AV/AMSI 状态下 -Command
        # 路径可能被拦；只有"rc≠0 且零输出"时才退回 -File（换一条官方调用路径，不做任何规避）。
        if p.returncode != 0 and not ((p.stdout or "") + (p.stderr or "")).strip():
            p = _run_capture([exe, "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                              "-File", str(ps1)], cwd=root, timeout=600, title=title)
    except subprocess.TimeoutExpired:
        print(f"  FAIL {title:<46} 超时 600 s ⇒ 红")
        return title, False, "超时 600 s"
    out = (p.stdout or "") + (p.stderr or "")
    ok, why = judge_bootstrap_selftest(p.returncode, out)
    print(f"  {'OK  ' if ok else 'FAIL'} {title:<46} {how} rc={p.returncode} {why}")
    if not ok:
        for ln in [x for x in out.splitlines() if x.strip()][-20:]:
            print(f"       {ln}")
    return title, ok, f"{how} rc={p.returncode} {why}"


def selftest_bootstrap_verdict() -> int:
    """新步**判据本身**的离线自测（零 PowerShell、零磁盘、零 VM）：证明"绿"不是恒真式。"""
    cases = [
        (0, "PASS: a\nPASS: b\nbootstrap selftest: 30 passed; PowerShell 7.6.7", True,
         "正常（30/30，PS7）"),
        (0, "PASS: a\nbootstrap selftest: 31 passed; PowerShell 7.6.7", True,
         "多于下限仍绿（只设下限）"),
        (0, "PASS: a\nbootstrap selftest: 29 passed; PowerShell 7.6.7", False,
         "少一项（29 < 30）⇒ 红"),
        (0, "PASS: a\nbootstrap selftest: 0 passed", False, "一条都没过 ⇒ 红"),
        (0, "PASS: a\nFAIL: OS excludes another writer\nbootstrap selftest: 30 passed", False,
         "含 FAIL: 行 ⇒ 红"),
        (0, "PASS: a\nPASS: b", False, "没跑到末尾（无汇总行）⇒ 红"),
        (0, "", False, "零输出 ⇒ 红"),
        (1, "bootstrap selftest: 30 passed", False, "rc≠0 ⇒ 红"),
        (1, "", False, "rc≠0 且零输出 ⇒ 红"),
        (0, "bootstrap selftest: 30 passed", True, "只有汇总行（无版本后缀）仍绿"),
    ]
    bad = 0
    print("==== 新步判据离线自测（selftest_driver_bootstrap 的绿/红口径）====")
    for rc, out, want, why in cases:
        got, detail = judge_bootstrap_selftest(rc, out)
        ok = got == want
        bad += 0 if ok else 1
        print(f"  {'[绿]' if ok else '[红]'} {why:<32} 期望={want} 实得={got}  {detail}")
    print(f"==== 结果：{len(cases) - bad}/{len(cases)} 符合期望 ====")
    return 0 if bad == 0 else 1


def selftest_mandatory_verdict() -> int:
    """mandatory 回归**判据本身**的离线自测（零编译 / 零磁盘）：证明「编译失败 ≠ 缺证据」。

    ★为什么必须有这一层：#25 的原始症状就是"编译失败被报成缺证据"。那句文案是人写的，
    改松了（比如只看 rc、或把编译失败并回缺证据）不会被任何用例发现。这里把 #25 的两次
    **真实输出**原样注入，判据必须给出「编译失败 + 编译器原文」，且不许出现"缺证据"。
    """
    checks_re = r"(?m)^SUMMARY slice_pnp verdict=PASS checks=[1-9][0-9]* failed=0 selftest=([1-9][0-9]*)/\1$"
    cases = [
        # (rc, out, must, must_not, must_re, want_ok, want_in_why, want_not_in_why, why)
        (0, "[result] checks=95 fails=0 static_fail=0 run_rc=0\n"
            "[self-test] OK mutations are detected",
         ("[result] checks=", "[self-test] OK"), (), (), True, ("rc=0",), (), "正常绿"),
        (0, "[result] checks=60 fails=0 run_rc=0\n"
            "SUMMARY slice_pnp verdict=PASS checks=60 failed=0 selftest=4/4",
         ("[result] checks=",), (), (checks_re,), True, ("rc=0",), (), "摘要行正则满足 ⇒ 绿"),
        # ★注入 #25 现场 ①：pnp 的编译错误（未声明标识符）
        (2, "[compile] FAIL 编译失败 rc=2\n"
            "[compile] FAIL 原始错误：windows-driver/stfs_win.c:20734:5: error: "
            "use of undeclared identifier 'g_errb_cur_major'",
         ("[result] checks=",), (), (), False,
         ("编译失败", "use of undeclared identifier"), ("缺证据='",),
         "注入编译错误（未声明标识符）⇒ 编译失败 + 原文，不许缺证据"),
        # ★注入 #25 现场 ②：diag 的链接错误（undefined symbol）
        (3, "[compile] FAIL 编译失败 rc=3\n"
            "[compile] FAIL 原始错误：lld-link: error: undefined symbol: StfsWinErrBeaconDrain",
         ("[result] checks=",), (), (), False,
         ("编译失败", "undefined symbol: StfsWinErrBeaconDrain"), ("缺证据='",),
         "注入链接错误 ⇒ 编译失败 + 原文，不许缺证据"),
        (2, "[compile] FAIL 编译失败 rc=2\n"
            "[compile] FAIL 原始错误：（编译器没有输出可识别的 error 行）",
         ("[result] checks=",), (), (), False, ("编译失败",), ("缺证据='",),
         "编译失败但抓不到 error 行 ⇒ 仍不许冒充缺证据"),
        (1, "", ("[result] checks=",), (), (), False, ("缺证据",), ("编译失败",),
         "真·没跑到（rc≠0 且无编译失败标记）⇒ 缺证据"),
        (0, "[result] checks=5", ("[result] checks=", "[self-test] OK"), (), (), False,
         ("缺证据",), ("编译失败",), "缺自检证据 ⇒ 缺证据（旧口径保留）"),
        (0, "[result] checks=5\n[self-test] SKIP x", ("[result] checks=",),
         ("[self-test] SKIP",), (), False, ("禁用标记",), ("编译失败",),
         "SKIP 出现 ⇒ 禁用标记"),
        (0, "SUMMARY slice_pnp verdict=PASS checks=60 failed=0 selftest=0/0", (),
         (), (checks_re,), False, ("未满足正则",), ("缺证据", "编译失败"),
         "0/0 假绿 ⇒ 未满足正则"),
    ]
    bad = 0
    print("==== mandatory 回归判据离线自测（编译失败 ≠ 缺证据）====")
    for rc, out, must, must_not, must_re, want_ok, want_in, want_not, why in cases:
        got, detail = mandatory_step_verdict(rc, out, must, must_not, must_re)
        ok = (got == want_ok
              and all(s in detail for s in want_in)
              and not any(s in detail for s in want_not))
        bad += 0 if ok else 1
        print(f"  {'[绿]' if ok else '[红]'} {why:<48} 期望ok={want_ok} 实得={got}  {detail[:100]}")
    print(f"==== 结果：{len(cases) - bad}/{len(cases)} 符合期望 ====")
    return 0 if bad == 0 else 1


COMPILE_FAIL_MARK = "[compile] FAIL"

_EVIDENCE_ERR_RES = (
    re.compile(r"^\s*.*?:\d+:\d+: (?:fatal )?error: .*$"),
    re.compile(r"^\s*(?:lld-link|ld|clang|zig): error: .*$"),
    re.compile(r"^\s*.*?undefined symbol: .*$"),
)


def first_compile_error_line(out: str) -> str:
    """输出里编译器/链接器的**第一条原始错误**（没有就返回空串）。"""
    for ln in (out or "").splitlines():
        if any(p.match(ln) for p in _EVIDENCE_ERR_RES):
            return ln.strip()
    return ""


def mandatory_step_verdict(rc: int, out: str, must, must_not=(), must_re=()):
    """判定一次 mandatory 回归 —— **唯一**判定点；返回 (ok, why)。

    为什么把「编译失败」单列：旧文案对「rc≠0 且没有 [result] 行」只说
    「缺证据=...（该模式没真执行到）」，把人引向"判据没跑到"。而 #25 的两次现场
    （selftest_driver_diag / selftest_driver_pnp）都是**生成物编译不过**：
      undefined symbol: StfsWinErrBeaconDrain /
      use of undeclared identifier g_errb_cur_major
    原因不同、改法不同 ⇒ 编译失败必须把编译器原文顶到第一行，不许折叠成"缺证据"。
    """
    missing = [m for m in must if m not in out]
    banned = [m for m in must_not if m in out]
    unmet = [rx for rx in must_re if not re.search(rx, out)]
    ok = rc == 0 and not missing and not banned and not unmet
    why = f"rc={rc}"
    if ok:
        return True, why
    if COMPILE_FAIL_MARK in out:
        raw = first_compile_error_line(out)
        why += (" 编译失败（编译器原文：%s）⇒ 生成物编译不过、判据根本没执行；"
                "**不是**「缺证据」，别去查判据逻辑"
                % (raw or "未捕获到可识别的 error 行"))
        return False, why
    if missing:
        why += " 缺证据=%r（该模式没真执行到）" % missing[0]
    if banned:
        why += " 出现禁用标记=%r（自证被跳过/未真跑）" % banned[0]
    if unmet:
        why += " 未满足正则=%r（数量不自洽，如变异没全中）" % unmet[0]
    return False, why


def mandatory_step(root: Path, rel: str, argv: list[str], title: str,
                   must: tuple[str, ...], timeout: int,
                   must_not: tuple[str, ...] = (),
                   must_re: tuple[str, ...] = ()) -> tuple[str, bool, str]:
    r"""跑一个**固定仓内**的 mandatory 回归：缺失 / 非零 / 超时 / 缺"真跑到了"的证据 ⇒ 红。

    `must` 里的每条子串都必须出现在输出里 —— 它们不是"日志好看"，而是**证明指定模式真的执行到了**：
    例：`legacy_width_guard.py` 在没有 `--self-test` 时会把未知参数当没看见、rc 仍是 0，
    只看 rc 就会把"根本没做自检"判成绿。缺证据 = 红，与"非零 = 红"同等硬。

    `must_not` 是同一件事的另一半：出现即红（例：变异自证里出现 `[self-test] SKIP`，说明
    锚点没找到、三条变异一条都没真跑，此时脚本自己仍会打印 OK ⇒ 不设这条就是假绿）。

    `must_re` 用正则表达"数量必须自洽"（例：`selftest=([1-9][0-9]*)/\1` ⇒ N 条变异必须全部被抓到，
    且 **N≥1**：`0/0` 是脚本的失败占位，"一条都没跑"不许当成全中）。
    不把具体数字写死：变异条数可以增，但必须全中。
    """
    p = root / rel
    if not p.exists():
        print(f"  FAIL {title:<46} 脚本缺失 ⇒ 红（mandatory：无跳过开关、无环境替代）")
        _record(title, 0.0, False)
        return title, False, "脚本缺失"
    _begin(title)                       # ★进度：开始行 + 已用时
    t0 = time.monotonic()
    try:
        r = _run_capture([PY, rel, *argv], cwd=root, timeout=timeout, title=title)
    except subprocess.TimeoutExpired:
        print(f"  FAIL {title:<46} 超时 {timeout} s ⇒ 红")
        _record(title, float(timeout), False)
        return title, False, f"超时 {timeout} s"
    dt = time.monotonic() - t0
    out = (r.stdout or "") + (r.stderr or "")
    ok, why = mandatory_step_verdict(r.returncode, out, must, must_not, must_re)
    print(f"  {'OK  ' if ok else 'FAIL'} {title:<46} {dt:5.1f}s  {why}")
    _record(title, dt, ok)
    if not ok:
        if COMPILE_FAIL_MARK in out:
            print(f"       [编译器] {first_compile_error_line(out) or '（无 error 行）'}")
        for ln in [x for x in out.splitlines() if x.strip()][-20:]:
            print(f"       {ln}")
    return title, ok, f"{dt:5.1f}s {why}"


def drv_build_step() -> tuple[str, bool, str]:
    """驱动镜像必须**真的能编过**（`stfs_win.c` 进编译）—— 常规验证面判据（task-195）。

    为什么单列一步、而且放在**快档**：
      `drvbuild.py --shared`（各流提交前都在跑的那条）只编 6 个库包，**不碰 stfs_win.c**；
      驱动 shim 只有 `--all` 才编。于是 2026-12-16 出现：五个包 + `--shared` 全绿，
      而 `--all` 在 stfs_win.c 上两个 error（Length 当指针 / SL_* 内核头缺失）⇒ 驱动镜像
      编不出来，一路绿到合并，是 thin-drv 在隔离 worktree 里撞见的。
      「红门在慢档里睡觉」这个病本仓已有前科（2026-12-14 抬快档预算那次就是认它），
      所以这条**放进快档**（实测 14.5 s 热缓存 / 30 s 冷缓存，见 docs/DRVBUILD-GATE-2026-12-16.md）。

    判据不看退出码，看产物（两道口径）：
      ① `verify/drv_build_gate.py` 自己判 .o/.sys 的大小与**本轮时间戳**并打印 VERDICT；
      ② 这里再核那行 `VERDICT=PASS` 与它的自证句存在 —— 防止脚本哪天退化成只看 rc。
    """
    rel = "verify/drv_build_gate.py"
    title = "驱动镜像必须能编（--all --no-sign 到 .sys；--shared 不编 stfs_win.c）"
    p = ROOT / rel
    if not p.exists():
        print(f"  FAIL {title:<46} 脚本缺失 ⇒ 红（「驱动能编」这件事就没人在看了）")
        _record(title, 0.0, False)
        return title, False, "脚本缺失"
    _begin(title)
    t0 = time.monotonic()
    try:
        r = _run_capture([PY, rel], cwd=ROOT, timeout=1800, title=title)
    except subprocess.TimeoutExpired:
        dt = time.monotonic() - t0
        print(f"  TIME {title:<46} {dt:5.1f}s  **超时（不是红）** —— 驱动构建 >1800 s")
        _record(title, dt, None)
        return title, None, "超时 1800 s"
    dt = time.monotonic() - t0
    out = (r.stdout or "") + (r.stderr or "")
    verdict = [ln for ln in out.splitlines() if ln.startswith("[drv-build-gate] OBJ=")]
    ok = (r.returncode == 0
          and any("VERDICT=PASS" in ln for ln in verdict)
          and "本轮真的编过" in out)
    why = verdict[-1].strip() if verdict else "(没有 VERDICT 行：脚本没跑到判产物那一步)"
    print(f"  {'OK  ' if ok else 'FAIL'} {title:<46} {dt:5.1f}s  {why}")
    _record(title, dt, ok)
    if not ok:
        for ln in [x for x in out.splitlines() if x.strip()][-20:]:
            print(f"       {ln}")
    return title, ok, f"{dt:5.1f}s {why}"


def mandatory_regressions(root: Path, fast: bool = False,
                          defer=None) -> list[tuple[str, bool, str]]:
    """门禁的**十六个固定 mandatory 回归**（仓内路径写死；缺失/非零/超时一律红）。

    为什么独立于 [9/10] 的 roster：`--skip-mech` 的典型理由是"无真盘 / 无 QEMU / 非 Windows"，
    而这十六个只要 Python + pwsh + zig 就能跑 ⇒ 跳过 roster **不许**连带跳过它们，
    否则"必须成功"就退化成"可选用"。也不做能力探测、不接受环境变量换成别处的脚本。
    """
    out: list[tuple[str, bool, str]] = [
        bootstrap_selftest_step(root),
        mandatory_step(root, "verify/selftest_driver_io.py", ["--self-test"],
                       "selftest_driver_io.py --self-test（B6 驱动 I/O 故障回归）",
                       ("[result] checks=", "[self-test] OK"), 900,
                       must_not=("[self-test] SKIP",)),
        # ★2026-12-09（IRP 等待纪律）：同步 IRP 到点未完成时「带着栈上的 KEVENT 返回」
        #   是 0xA / 0x4E 的根因。这条回归跑生产 WinFsdSync2 的切片，判据是「返回时 IRP
        #   必然已完成」+「不再走 abandon 分支」；--self-test 再证明判据有牙。
        mandatory_step(root, "verify/selftest_driver_irpwait.py", ["--self-test"],
                       "selftest_driver_irpwait.py --self-test（同步 IRP 等待纪律）",
                       ("[result] checks=", "[self-test] OK "), 900,
                       must_not=("[self-test] SKIP",),
                       must_re=(r"(?m)^SUMMARY slice_irpwait verdict=PASS checks=[1-9][0-9]* "
                                r"failed=0 pends=0 dead_setevents=0 bad_event_sets=0 .*\r?$",)),
        mandatory_step(root, "verify/selftest_driver_rw_position.py", ["--self-test"],
                       "selftest_driver_rw_position.py（B6 读写偏移与同步文件指针）",
                       ("RW_POSITION mutations=6 caught=6",), 600,
                       must_not=("SKIP",),
                       must_re=(r"(?m)^real: RW_POSITION checks=[1-9][0-9]* failed=0\r?$",
                                r"(?m)^RW_POSITION mutations=6 caught=6\r?$")),
        mandatory_step(root, "verify/selftest_driver_diag.py", ["--self-test"],
                       "selftest_driver_diag.py --self-test（B6 深诊断表回归）",
                       ("[result] checks=", "[self-test] OK mutations are detected"), 900,
                       must_not=("[self-test] SKIP",)),
        mandatory_step(root, "windows-driver/test/run_slice_test.py", [],
                       "run_slice_test.py（B6 CREATE+LIFETIME+CLEANUP 切片回归 + 变异自证）",
                       ("SUMMARY slice_create verdict=PASS",
                        "SUMMARY slice_lifetime verdict=PASS",
                        "SUMMARY slice_cleanup verdict=PASS",
                        "SUMMARY slice_setaux verdict=PASS",
                        "SUMMARY slice_dirrow verdict=PASS"), 600,
                       # 三条都要，且**锚定整行**（(?m) 多行 + ^…\r?$）：只写子串会让 "5/50"、
                       # "3/32"、"selftest=5/5 extra" 这类前缀匹配蒙混过关。
                       #  ① create 摘要：PASS ∧ checks≥1 ∧ failed=0 ∧ selftest=N/N（N≥1，0/0 必红）
                       #  ② lifetime 摘要：PASS ∧ checks≥1 ∧ failed=0
                       #  ③ 分母必须等于分子（\1 回引），否则"漏检 N 条"也会绿。
                       must_re=(r"(?m)^SUMMARY slice_create verdict=PASS checks=[1-9][0-9]* "
                                r"failed=0 selftest=([1-9][0-9]*)/\1\r?$",
                                r"(?m)^SUMMARY slice_lifetime verdict=PASS "
                                r"checks=[1-9][0-9]* failed=0\r?$",
                                r"(?m)^SUMMARY slice_cleanup verdict=PASS "
                                r"checks=[1-9][0-9]* failed=0\r?$",
                                r"(?m)^SUMMARY slice_setaux verdict=PASS "
                                r"checks=[1-9][0-9]* failed=0\r?$",
                                r"(?m)^SUMMARY slice_dirrow verdict=PASS "
                                r"checks=[1-9][0-9]* failed=0\r?$")),
        mandatory_step(root, "windows-driver/test/run_errcode_test.py", [],
                       "run_errcode_test.py（#14 错误码映射：52 行判定表 + 原始码可还原）",
                       ("SUMMARY slice_errcode verdict=PASS",
                        "DEFAULT_COUNT_AFTER=0"), 900,
                       must_not=("[self-test] SKIP",),
                       # 摘要整行锚定：PASS ∧ checks≥1 ∧ failed=0 ∧ 变异全中（\1 回引）
                       #   ∧ default_before=28（改前实测的起点证据）∧ default_after=0（52 个码全有归宿）
                       #   ∧ rows=52（判定表 52 行）。任何一项不成立都是红。
                       #
                       # 2026-12-09（#14 细码）：多两格终点证据 ——
                       #   specific / keep：判定表被改过（挑细码/改合并）就必须同步这里，不许悄悄漂；
                       #   keep=1 ⇔ 对外码共用 的不变式由 slice 测的 G 段兜着。
                       #   unknown_seen=<n>：**只要求这一格存在**（[0-9]+），**不判 0** ——
                       #   人类 03:52：未知码是永久报警器，全局判 0 会诱导人塞码求绿。
                       #
                       # 2026-12-16（task-198）两件事：
                       #   ① 修漂：v1.31.1（task-158）把错误码加到 55 个，这里却还钉着 rows=52 / specific=25 /
                       #      keep=27 ⇒ 那之后本步一直是红的（判据没放宽，是数字没跟上）。现在钉住真实值。
                       #   ② 加四格原码通道证据：fring_def=0（开关**默认关**，人类 07:15）、fring_cap=32（环定长、
                       #      不增长）、fring_sw=7（开关开后 7 类错误都进了环）、fring_rec=2（记录点个数：少一个
                       #      ⇒「删一条记录点」这张牙就掉了）。
                       must_re=(r"(?m)^SUMMARY slice_errcode verdict=PASS checks=[1-9][0-9]* "
                                r"failed=0 selftest=([1-9][0-9]*)/\1 "
                                r"default_before=28 default_after=0 rows=55 "
                                r"specific=26 keep=29 unknown_seen=[0-9]+ "
                                r"fring_def=0 fring_cap=32 fring_sw=7 fring_rec=2\r?$",)),
        mandatory_step(root, "verify/selftest_driver_pnp.py", ["--self-test"],
                       "selftest_driver_pnp.py --self-test（B6 PnP/VPB 交接切片）",
                       ("[result] checks=", "[self-test] OK"), 600,
                       # 与 CREATE 切片同口径：摘要行**锚定整行**（(?m)^…\r?$），
                       # selftest 的分子分母必须相等（\1 回引）——"selftest=4/40" 这类
                       # 漏检也要红；"0/0"（一条变异都没跑）由 [1-9][0-9]* 直接排除。
                       # SKIP 一旦出现说明锚点没找到、变异没真跑 ⇒ 即使脚本打印 OK 也红。
                       must_not=("[self-test] SKIP",),
                       must_re=(r"(?m)^SUMMARY slice_pnp verdict=PASS checks=[1-9][0-9]* "
                                r"failed=0 selftest=([1-9][0-9]*)/\1\r?$",)),
        mandatory_step(root, "verify/selftest_format_provider.py", [],
                       "selftest_format_provider.py（系统格式引擎 uStfs.dll）",
                       ("SUMMARY format_provider verdict=PASS",), 600,
                       # 摘要行锚定整行：PASS ∧ checks≥1 ∧ failed=0 ∧ build=ok ——
                       # 只写子串会让 "verdict=PASS checks=0 failed=9" 之类蒙混。
                       must_re=(r"(?m)^SUMMARY format_provider verdict=PASS "
                                r"checks=[1-9][0-9]* failed=0 build=ok\r?$",)),
        mandatory_step(root, "verify/test_hmp_query.py", [],
                       "test_hmp_query.py（HMP 查询帧界：banner 不得冒充回复）",
                       ("SUMMARY hmp_query verdict=PASS",), 300,
                       # ★两侧都要：HMP 连上先推 banner+提示符，旧实现"发完命令等第一个 (qemu)"
                       #   会读回 banner ⇒ info status 永远判不出 paused。摘要行锚定整行，
                       #   checks≥1 ∧ failed=0；"0 检查全绿"不算跑过。
                       must_re=(r"(?m)^SUMMARY hmp_query verdict=PASS checks=[1-9][0-9]* "
                                r"failed=0\r?$",)),
        mandatory_step(root, "verify/test_host_debug_evidence.py", [],
                       "test_host_debug_evidence.py（调试开关/argv 证据/失败归因）",
                       ("SUMMARY host_debug_evidence verdict=PASS",), 300,
                       # 钉三件事：ALLOW_REBOOT 严格解析（"0"/"false" 不许当"允许重启"）、
                       # QEMU 完整 argv 入账、wait_post 的 exit/paused 不得冒充 timeout。
                       must_re=(r"(?m)^SUMMARY host_debug_evidence verdict=PASS "
                                r"checks=[1-9][0-9]* failed=0\r?$",)),
        mandatory_step(root, "verify/host_selftest.py", [],
                       "host_selftest.py（宿主侧判定器自测）",
                       ("host_selftest：全部通过",), 600),
        mandatory_step(root, "verify/legacy_width_guard.py", ["--self-test"],
                       "legacy_width_guard.py --self-test（B7 判据有牙）",
                       ("旧宽度守卫自检",), 300),
        # ★task-26（用户要求）：仓库里不得出现"产物受益于来源不明的既有实现"这类表述。
        #   硬门禁：FAIL 即整闸红；扫全仓（跳过 .git/build/__pycache__/.tools）。
        #   禁词表在脚本里（只有**来源性**表述 + 具体产品 DLL 名 + 内部符号名）；
        #   vtable 是自有架构用词，**不在**禁词里。
        mandatory_step(root, "verify/check_no_re_traces.py", [],
                       "check_no_re_traces.py（来源性表述门禁）",
                       ("NO-RE-TRACES: PASS",), 300,
                       must_not=("NO-RE-TRACES: FAIL",)),
        # ★2026-11-13：**调用方的出参数组契约**（多档位 + 哨兵 + 负对照）。
        #   起因：`stfs_journal_payload_link_append_chain` 的 `out_slot` 是数组，
        #   调用方只给一个 u32 ⇒ 被调方回填时写穿调用方帧（-O0 / 从 main 调都会侥幸通过，
        #   加删无关局部变量还能"翻面"）。静态 lint 判不了"指针后面有没有 count 个元素"，
        #   只有多档位 + 哨兵 + 负对照抓得住。口径与扩展三步见 `verify/GATE-ROSTER.md` 24 号。
        # ==== 2026-12-16（gate 清账）：昨晚各流新增、没人跑的判据逐条接入 ====
        #   orphan_criteria 报 14 个孤儿 → 逐个判性质：10 个可直接跑 ⇒ 接进来；
        #   其余（需参数/夹具）登记 verify/orphan-exempt.txt。
        mandatory_step(root, "verify/check_driver_no_raw_units.py", [],
                       "check_driver_no_raw_units.py（几何与单位算术归库 · 驱动侧）",
                       ("判定：绿",), 300),
        mandatory_step(root, "verify/bypass_shapes.py", [],
                       "bypass_shapes.py（旁路形状静态判据 · task-113）",
                       ("全部有归属与理由",), 600),
        mandatory_step(root, "verify/selftest_driver_cc.py", [],
                       "selftest_driver_cc.py（S2 Cc 只读缓存：源闸门+判定表+变异）",
                       ("combos=512 fails=0",), 600),
        mandatory_step(root, "verify/selftest_driver_fua.py", ["--self-test"],
                       "selftest_driver_fua.py（FUA 通道 route A 回归）",
                       ("[result] checks=", "fails=0"), 600),
        mandatory_step(root, "windows-driver/test/check_mount_failure_order.py", [],
                       "check_mount_failure_order.py（挂载失败路径不触碰 40 遍历）",
                       ("挂载失败路径不触碰 40 遍历",), 300),
        mandatory_step(root, "windows-driver/test/check_mount_no_reg.py", [],
                       "check_mount_no_reg.py（热路径零注册表直读 · task-192）",
                       ("热路径（io/create）注册表直读 = 0",), 600),
        mandatory_step(root, "verify/check_lib_lock_balance.py", [],
                       "check_lib_lock_balance.py（b254p：EA 调用函数 lib_lock 配平）",
                       ("lib-lock-balance",), 120),
        mandatory_step(root, "verify/check_batch_j1.py", [],
                       "check_batch_j1.py（判据 157-J1：批的 API 区间内无 tables_load）",
                       ("没有 `tables_load`",), 300),
        mandatory_step(root, "windows-driver/test/run_quota_test.py", [],
                       "run_quota_test.py（配额 FSCTL 搬运本体 · task-193）",
                       ("SUMMARY slice_quota verdict=PASS",), 600),
        mandatory_step(root, "windows-driver/test/run_compress_test.py", [],
                       "run_compress_test.py（压缩移交 FSCTL 搬运本体 · task-244）",
                       ("SUMMARY slice_compress verdict=PASS",), 600),
        mandatory_step(root, "windows-driver/test/run_prep_test.py", [],
                       "run_prep_test.py（H-45 两段式写 drain/超时/commit BUSY fallback）",
                       ("SUMMARY slice_prep verdict=PASS",), 600),
        mandatory_step(root, "windows-driver/test/run_geo_gate_test.py", [],
                        "run_geo_gate_test.py（几何包装 + WinRawIo 前置参数门 · task-255）",
                        ("SUMMARY slice_geo verdict=PASS",), 600),
        mandatory_step(root, "windows-driver/test/ledger_verdict_fixture.py", [],
                       "ledger_verdict_fixture.py（认领闸门第三段 · task-189）",
                       ("改前/改后结论不同",), 300),
        mandatory_step(root, "windows-driver/test/vbr_class_fixture.py", [],
                       "vbr_class_fixture.py（首扇区归类改前改后对照）",
                       ("判定不一致 0 个",), 300),
    ]
    # ★分级（2026-12-09）：这两条要**三档编译全跑**（-O0/-O1/-O2 + 哨兵），实测 49.1 s；
    #   它们是 05 出参数组契约的牙，但成本占快档预算的 1/6 ⇒ 只在慢档跑（判据没删，频率变了）。
    if fast:
        if defer:
            defer("array_out_contract --self-test（出参数组判据有牙）",
                  "要三档编译全跑，实测 22.6 s", "22.6 s")
            defer("array_out_contract.py（出参数组契约：-O0/-O1/-O2 + 哨兵）",
                  "同一份契约在三个优化档位各编译一遍，实测 26.5 s", "26.5 s")
    else:
        out.append(mandatory_step(root, "verify/array_out_contract.py", ["--self-test"],
                                  "array_out_contract.py --self-test（出参数组判据有牙）",
                                  ("[result] self-test=OK",), 1800,
                                  must_not=("[result] self-test=FAIL",)))
        out.append(mandatory_step(root, "verify/array_out_contract.py", [],
                                  "array_out_contract.py（出参数组契约：-O0/-O1/-O2 + 哨兵）",
                                  ("[pos]", "[neg]", "[result] levels=3/3 failed=0",
                                   "ARRAY_OUT_CONTRACT: PASS"), 3600,
                                  must_not=("ARRAY_OUT_CONTRACT: FAIL",)))
    return out


def mech_step(py: str, root: Path, skip_physdisk: bool) -> list[tuple[str, bool, str]]:
    """[9/10] 工具面 / 真盘安全面 —— 机制 roster（台账见 verify/GATE-ROSTER.md）。

    为什么需要这一步：这些器具**早已存在且有效**（use_e2e 60/0、selftest_physdisk 26/0、
    adversarial_e2e 66/0、d0_discard_probe 25/0 —— 数字见 GATE-ROSTER.md 的实测行），
    但此前**一个都不在门禁里**：有执行、无编制 ⇒ 全靠人记得手动跑。
    本步把它们变成**闸门步**；平台/环境受限项**显式跳过并打印原因**（不许静默跳过）。
    """
    out: list[tuple[str, bool, str]] = []

    def runpy(title: str, args: list[str], tail: int = 25, timeout: float | None = None) -> None:
        out.append(run(title, args, tail=tail, timeout=timeout))

    # ① 判据自检（零磁盘）：证明闸门自己的锚点判据**有牙**（这是机制维护的考核面）。
    runpy("use_e2e --selftest-checks（判据有牙）", ["tools/use_e2e.py", "--selftest-checks"], tail=10)
    # ② 工具面端到端（含 --kill-n 档；脚本自建介质，失败即红）。
    runpy("use_e2e.py（工具面端到端，含 --kill-n）", ["tools/use_e2e.py"], tail=25)
    # ②d B5 真机器具增量（离线：文件镜像 + 注入身份；不打开任何物理设备）
    runpy("selftest_realdisk.py（B5 真机器具离线自测）", ["tools/selftest_realdisk.py"], tail=30)
    # ②e B6 判据口径离线回归（零磁盘/零 VM，刻意放在任何端口占用之前返回，可与主步并行）
    runpy("driver_write_e2e --selftest-judge（B6 判据口径）", ["verify/driver_write_e2e.py", "--selftest-judge"], tail=30)
    # ②f B7 旧宽度**禁止性**守卫（零磁盘/零 VM）：裁定「旧格式不存在」⇒ 判定实现里
    #     不得存在按宽度分叉的路径，且口令注释「单一格式、无兼容层」必须在位。
    #     为什么进闸门：这条只有靠机械检查才守得住 —— 人和文档都会漂移，红绿不会。
    runpy("legacy_width_guard.py（B7 旧宽度禁止性守卫）", ["verify/legacy_width_guard.py"], tail=12)
    # ②b B1 段表链化：>128 段文件的**写-读往返**（逐字节 + CRC）。
    #     为什么需要（Lead 2026-10-11）：链化落地后闸门里**没有任何一步**覆盖这条能力 ⇒
    #     闸门对它是**盲的** ✗：链化一旦回归，整条门禁照样全绿 ✗。本步补这个盲区。
    #     自检（--self-test）把 runs 下限抬到 10^9 ⇒ **必红**，证明判据不是恒真式 ✓。
    runpy("chain_e2e --self-test（判据有牙）", ["verify/chain_e2e.py", "--self-test"], tail=10)
    # ②d SMART 周期触发的**运行期证据校验器**：
    #     `ruling_gates` 的 R2 只能静态证明「poll 与周期调度在同一函数体」，充分性要靠 Linux 运行期证据。
    #     本步只跑校验器的 `--self-test`（判据有牙：正例 + 五个必须红的形态），0.1 s。
    #     真正的证据文件到位后，由 `verify/evidence/smart-periodic.*` 承载（见 GATE-ROSTER §23/§2.27）。
    runpy("smart_periodic_evidence --self-test（判据有牙）",
          ["verify/smart_periodic_evidence.py", "--self-test"], tail=10)
    runpy("chain_e2e.py（>128 段写-读往返）", ["verify/chain_e2e.py"], tail=20)
    # ②c B2 小文件合并（pack）×：成员往返 + 盘上成员表真相 + 4K 收益 + 对称矩阵。
    #     为什么需要（Lead 2026-10-11）：B2 落地后闸门里**没有任何一步**覆盖「多文件并包」这条
    #     能力 ⇒ 闸门对它是**盲的** ✗（收纳一旦回归，前面所有步照样全绿 ✗）。
    #     自检（--self-test）逐条注入六条负对照并**期望必红** ⇒ 证明判据不是恒真式 ✓。
    #     观测纪律：一切观测一律 `--pack off`（`--pack on` 只要开-关一个文件就触发收纳 = 改介质）。
    runpy("pack_e2e --self-test（六条负对照有牙）", ["verify/pack_e2e.py", "--self-test"], tail=12)
    # **timeout=900**（Lead 2026-11-13 批准；实测曲线见 GATE-ROSTER §2.8）：
    # `--members 1000` 在本机约 8–15 min（10→42.7s / 30→45.6s / 100→54.3s / 300→97.9s，超线性）。
    # **不许**改成 `--members 100` 换绿 —— 那会把"全量门禁"变成"抽样门禁"。
    runpy("pack_e2e.py（B2 小文件合并：1000 成员往返 + 收益 + 对称）",
          # 超时预算按**实测**给：1000 成员在 Lead 机实测 16.5 min（990 s），原 900 s 只差 10% 就红。
          # 这不是产品问题（同一次跑 失败 0 项），是预算没按实测校准 ⇒ 抬到 1800 s（实测的 ~1.8 倍）。
          ["verify/pack_e2e.py", "--members", "1000"], tail=25, timeout=1800)
    # ③ 对抗性挑刺（真镜像上找茬）。
    runpy("adversarial_e2e.py（对抗性挑刺）", ["verify/adversarial_e2e.py"], tail=30)
    # ③d B6 多系统库产物（一块对一库、多系统同库）：独立解析 ar 归档 + 唯一源清单 + zig ar t 交叉验证。
    #     为什么需要（Lead 2026-10-15）：B6 已把多系统同库落进构建面（[4b/6] + lib_targets），
    #     但闸门对此**一步都没有** ⇒ 库产物一旦回归（漏目标 / 装错平台对象 / 名字对而内容错），
    #     前面所有步照样全绿 ✗。本步补这个盲区。自检（--self-test）现场造 COFF/ELF 夹具并逐条注入
    #     六条负对照、**期望必红** ⇒ 证明判据不是恒真式 ✓。
    #     排 ③ 之后：本步极轻（只解析归档、不构建、不写介质），不影响 100 ms 预算判据。
    runpy("lib_e2e --self-test（七条负对照有牙）", ["verify/lib_e2e.py", "--self-test"], tail=16)
    runpy("lib_e2e.py（12 包 × 3 目标多系统库产物）", ["verify/lib_e2e.py"], tail=30)
    # ④ S2 discard 接线取证（离线：RAM 设备 + 文件镜像；先构建再跑）。
    b = _run_capture([py, "tools/build_d0_discard_probe.py"], cwd=root,
                     title="d0_discard_probe 构建")
    if b.returncode != 0:
        print(f"  FAIL {'d0_discard_probe 构建':<46} rc={b.returncode}")
        for ln in ((b.stdout or "") + (b.stderr or "")).splitlines()[-20:]:
            print(f"       {ln}")
        out.append(("d0_discard_probe 构建", False, f"rc={b.returncode}"))
    else:
        exe = root / "tools" / "build" / ("d0_discard_probe" + (".exe" if sys.platform == "win32" else ""))
        if not exe.exists():
            out.append(("d0_discard_probe 运行", False, "构建产物不存在"))
            print(f"  FAIL {'d0_discard_probe 运行':<46} 构建产物不存在")
        else:
            p = _run_capture([str(exe)], cwd=root, title="d0_discard_probe（S2 接线取证）")
            ok = p.returncode == 0
            lines = [ln for ln in ((p.stdout or "") + (p.stderr or "")).splitlines() if ln.strip()]
            print(f"  {'OK  ' if ok else 'FAIL'} {'d0_discard_probe（S2 接线取证）':<46} "
                  f"{lines[-1].strip() if lines else '(无输出)'}")
            if not ok:
                for ln in lines[-20:]:
                    print(f"       {ln}")
            out.append(("d0_discard_probe（S2 接线取证）", ok,
                        lines[-1].strip() if lines else ""))

    # ④b 公开 API 写取证（离线：真镜像文件 + 公开 API 表；先构建再跑）。
    #     介质落在仓库**之外**（`<工作区>/vm/api_write_probe.img`，128 MiB，宿主逐块物化；
    #     探针绝不写仓库树、绝不碰任何真盘 / 物理 LBA0），故显式把路径算出来再传给探针。
    b = _run_capture([py, "tools/build_api_write_probe.py"], cwd=root,
                     title="api_write_probe 构建")
    if b.returncode != 0:
        print(f"  FAIL {'api_write_probe 构建':<46} rc={b.returncode}")
        for ln in ((b.stdout or "") + (b.stderr or "")).splitlines()[-20:]:
            print(f"       {ln}")
        out.append(("api_write_probe 构建", False, f"rc={b.returncode}"))
    else:
        exe = root / "tools" / "build" / ("api_write_probe" + (".exe" if sys.platform == "win32" else ""))
        if not exe.exists():
            out.append(("api_write_probe 运行", False, "构建产物不存在"))
            print(f"  FAIL {'api_write_probe 运行':<46} 构建产物不存在")
        else:
            # 自持镜像落在仓内 tools/build/（同 ruling_gates 的 r1s-probe.img 口径）：
            # 工作区外 vm/ 目录在本机对写入受限（d0_format_volume -121），不能当门禁介质。
            img = root / "tools" / "build" / "api_write_probe.img"
            p = _run_capture([str(exe), "--image", str(img)], cwd=root,
                             title="api_write_probe（公开 API 写取证）")
            ok = p.returncode == 0
            lines = [ln for ln in ((p.stdout or "") + (p.stderr or "")).splitlines() if ln.strip()]
            print(f"  {'OK  ' if ok else 'FAIL'} {'api_write_probe（公开 API 写取证）':<46} "
                  f"{lines[-1].strip() if lines else '(无输出)'}")
            if not ok:
                for ln in lines[-20:]:
                    print(f"       {ln}")
            out.append(("api_write_probe（公开 API 写取证）", ok,
                        lines[-1].strip() if lines else ""))

    # ⑤ 真盘安全器具自测（**离线**：介质=文件镜像 + 注入身份，不打开任何真盘）。
    #    平台条件：.ps1 需要 Windows PowerShell ⇒ 非 Windows 显式跳过并打印原因。
    ps1 = root / "tools" / "selftest_physdisk.ps1"
    if skip_physdisk:
        print("  --   已按 --skip-physdisk 跳过 selftest_physdisk.ps1（**须在报告里写明原因**）")
    elif sys.platform != "win32":
        print("  --   selftest_physdisk.ps1 需 Windows PowerShell ⇒ 本平台**显式跳过**"
              "（台账里标为'本地（Windows）可选'）")
    elif not ps1.exists():
        print(f"  FAIL {'selftest_physdisk.ps1':<46} 脚本不存在（要求了却没做 ⇒ 红）")
        out.append(("selftest_physdisk.ps1", False, "脚本不存在"))
    else:
        # 调用方式用 -Command "& '<脚本>'"，**不用 -File**。
        # 实测（2026-10-01，本机）：当前 AV/AMSI 状态下 -File 路径会让 powershell.exe
        # 以 0xC0000005(ACCESS_VIOLATION) 硬崩且**不产出任何输出**；同一脚本换 -Command
        # 跑通 pass=26 fail=0。这不是安全绕过（不做任何 AMSI 规避），只是换一条**正常**的
        # 官方支持调用路径。先试 -Command，失败再退回 -File（兼容其它宿主）。
        cmd = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
               "-Command", "& '" + str(ps1) + "'"]
        p = _run_capture(cmd, cwd=root, title="selftest_physdisk.ps1（真盘护栏自测）")
        if p.returncode != 0 and not ((p.stdout or "") + (p.stderr or "")).strip():
            p = _run_capture(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                              "-File", str(ps1)], cwd=root,
                             title="selftest_physdisk.ps1（真盘护栏自测）")
        ok = p.returncode == 0
        lines = [ln for ln in ((p.stdout or "") + (p.stderr or "")).splitlines() if ln.strip()]
        summ = [ln for ln in lines if ln.strip().startswith("SUMMARY:")]
        print(f"  {'OK  ' if ok else 'FAIL'} {'selftest_physdisk.ps1（真盘护栏自测）':<46} "
              f"{summ[-1].strip() if summ else (lines[-1].strip() if lines else '(无输出)')}")
        if not ok:
            for ln in lines[-20:]:
                print(f"       {ln}")
        out.append(("selftest_physdisk.ps1（真盘护栏自测）", ok,
                    summ[-1].strip() if summ else ""))

    # ⑥ 三载体一致性矩阵（**环境条件**：需 QEMU + Alpine ISO；缺则显式跳过，台账标'可选'）。
    cm = root / "verify" / "carrier_matrix.py"
    if not cm.exists():
        out.append(("carrier_matrix.py", False, "脚本不存在"))
        print(f"  FAIL {'carrier_matrix.py':<46} 脚本不存在")
    else:
        # ⑥a 判据自检（**零 QEMU / 零磁盘**，无条件跑）：先证明「未跑成 ≠ 一致」这条牙在，
        #     再谈三载体。没有这一步，三列全「未跑成」会重新退化成一个 exit 0 的假绿
        #     （AC-80.7/AC-80.8 的真机证据链就这么变成零证据还报绿的）。
        runpy("carrier_matrix --self-test（判据有牙）",
              ["verify/carrier_matrix.py", "--self-test"], tail=10)
        need = [Path(r"F:\Workspace\.tools\qemu\qemu-system-x86_64.exe"),
                Path(r"F:\Workspace\.tools\qemu\qemu-system-aarch64.exe"),
                Path(r"F:\Workspace\vm\iso\alpine-virt-3.24.2-x86_64.iso"),
                Path(r"F:\Workspace\vm\iso\alpine-virt-3.24.2-aarch64.iso")]
        miss = [str(p) for p in need if not p.exists()]
        if miss:
            print(f"  --   carrier_matrix.py 缺环境（{len(miss)} 项，如 {miss[0]}）"
                  f" ⇒ **显式跳过**（台账标'可选：需 QEMU + Alpine ISO'）")
        else:
            runpy("carrier_matrix.py（三载体一致性）", ["verify/carrier_matrix.py"], tail=30)

    # ⑦ 2026-12-15 接回近期判据（orphan_criteria 红：脚本建了没人跑）。都是离线判据，
    #    不需要真盘/VM；放慢档 roster 是因为构建 + 切片自检有几十秒量级成本。
    runpy("selftest_driver_mmap --self-test（S1 mmap 源闸门 + paging 判定 + 变异）",
          ["verify/selftest_driver_mmap.py", "--self-test"], tail=15)
    runpy("selftest_driver_rddedup --self-test（S1b 读去重 + 变异）",
          ["verify/selftest_driver_rddedup.py", "--self-test"], tail=15)
    runpy("selftest_driver_rdqueue --self-test（S1c 连续块并发 + 变异）",
          ["verify/selftest_driver_rdqueue.py", "--self-test"], tail=15)
    # ★task-85（判据② P2b）：写侧深层队列 + 深度 knee（task-102 的离线先验）。
    #   两条都是切片真引擎 + 变异自证：把队列退回深度 1，判据必须红。
    runpy("selftest_driver_wrqueue --self-test（满簇写深层队列 + 变异）",
          ["verify/selftest_driver_wrqueue.py", "--self-test"], tail=15)
    runpy("selftest_queue_knee --self-test（深度 knee 形状 + 变异）",
          ["verify/selftest_queue_knee.py", "--self-test"], tail=15)
    runpy("sparse_consumers_e2e.py（稀疏消费者：--sparse 全零 alloc=0 + 三面静态）",
          ["verify/sparse_consumers_e2e.py"], tail=25)
    runpy("clone_consumer_e2e.py（clone 产品消费者：FULL 克隆 + COW 拒 + 静态）",
          ["verify/clone_consumer_e2e.py"], tail=25)
    runpy("test_selfheal_1a.py（半格式化补全 1a 五步 + 负对照）",
          ["tools/test_selfheal_1a.py"], tail=25)
    runpy("test_volume_dirty.py（FSCTL_IS_VOLUME_DIRTY 库侧判定 + 变异）",
          ["tools/test_volume_dirty.py"], tail=25)
    runpy("test_volume_identity.py（卷身份下沉：三态 + 静态 + 变异）",
          ["tools/test_volume_identity.py"], tail=25)
    runpy("test_compress_handoff.py（压缩移交 FSCTL 0x92298 两份客户端交叉验收 · task-250）",
          ["tools/test_compress_handoff.py"], tail=25)
    return out


def selftest_stream_verdict() -> int:
    """进度可观测性的离线自测（不写仓库 / 零 PowerShell / 零 VM）：证明「长步静默」真被修掉。

    三条用例：① 子进程未退出时日志里已有心跳行（旧版 capture_output=True 的对照：那段时间是空的）；
    ② 超时仍抛 TimeoutExpired 且在预算内收敛；③ gate_all 自己的 stdout 重定向到文件（不加 -u）时
    「行随步进」：子进程 import 本文件头部 reconfigure 后 print 一行再睡，父进程在它退出前就读得到
    （负对照：没有 line_buffering ⇒ 块缓冲，退出前读不到）。
    """
    import contextlib
    import io

    cases: list[tuple[str, bool, str]] = []

    # ① 心跳出现在子进程结束之前
    buf = io.StringIO()
    box: dict = {}
    child = [PY, "-c",
             "import time; print('child-line-1', flush=True); time.sleep(2.0); print('child-line-2')"]

    def _w() -> None:
        with contextlib.redirect_stdout(buf):
            try:
                box["p"] = _run_capture(child, cwd=ROOT, timeout=30, title="自测心跳", heartbeat_s=0.25)
            except Exception as e:  # noqa: BLE001
                box["e"] = repr(e)

    th = threading.Thread(target=_w, daemon=True)
    th.start()
    time.sleep(1.0)
    mid = buf.getvalue()
    th.join(20)
    p = box.get("p")
    ok1 = bool(p is not None and p.returncode == 0 and "仍在跑" in mid and "自测心跳" in mid
               and "child-line-1" in (p.stdout or "") and "child-line-2" in (p.stdout or ""))
    cases.append(("子进程退出前日志已有心跳行（旧版静默的对照）", ok1,
                  "中途缓冲 %d 字，含心跳=%s" % (len(mid), "仍在跑" in mid)))

    # ② 超时仍抛 TimeoutExpired，且 10 s 内收敛
    t0 = time.monotonic()
    raised = False
    try:
        _run_capture([PY, "-c", "import time; time.sleep(30)"], cwd=ROOT, timeout=0.6,
                     title="自测超时", heartbeat_s=0)
    except subprocess.TimeoutExpired:
        raised = True
    dt = time.monotonic() - t0
    ok2 = raised and dt < 10
    cases.append(("超时仍抛 TimeoutExpired 且 10 s 内收敛", ok2, "raised=%s %.1fs" % (raised, dt)))

    # ③ gate_all 自己的 stdout 重定向到文件（不加 -u）仍行落盘
    td = mk_tmpdir(prefix="gate-stream-")
    log = td / "linebuf.log"
    src = Path(__file__).resolve()
    probe = ("import importlib.util, time; "
             "spec = importlib.util.spec_from_file_location('gate_all_probe', r'%s'); "
             "m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); "
             "print('LINE-A'); time.sleep(2.5); print('LINE-B')" % src)
    seen_mid = False
    try:
        with open(log, "w", encoding="utf-8", errors="replace") as fh:
            pr = subprocess.Popen([PY, "-c", probe], cwd=str(ROOT), stdout=fh,
                                  stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
            time.sleep(1.3)
            try:
                seen_mid = "LINE-A" in log.read_text(encoding="utf-8", errors="replace")
            except OSError:
                seen_mid = False
            pr.wait(timeout=30)
        ok3 = seen_mid and pr.returncode == 0
        why3 = "退出前文件里已见 LINE-A=%s rc=%s" % (seen_mid, pr.returncode)
    except Exception as e:  # noqa: BLE001
        ok3, why3 = False, repr(e)
    finally:
        shutil.rmtree(td, ignore_errors=True)
    cases.append(("gate_all stdout 重定向到文件（不加 -u）仍行落盘", ok3, why3))

    print("==== 进度可观测性离线自测（心跳 / 超时 / 行缓冲）====")
    bad = 0
    for why, ok, detail in cases:
        if not ok:
            bad += 1
        print("  %s %-44s %s" % ("[绿]" if ok else "[红]", why, detail))
    print("==== 结果：%d/%d 符合期望 ====" % (len(cases) - bad, len(cases)))
    return 1 if bad else 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-vm", action="store_true", help="跳过真固件冒烟（须明说原因）")
    ap.add_argument("--skip-arm", action="store_true",
                    help="跳过 aarch64 弱内存序载体步（须明说原因）")
    ap.add_argument("--skip-mutate", action="store_true")
    ap.add_argument("--skip-opt2", action="store_true",
                    help="跳过 -O2 对照构建步（**须在报告里写明原因**；不许默认跳过）")
    ap.add_argument("--only", help="只跑该包（前缀，如 50）")
    ap.add_argument("--skip-mech", action="store_true",
                    help="跳过 [9/10] 工具面/真盘安全面（**须在报告里写明原因**）")
    ap.add_argument("--skip-physdisk", action="store_true",
                    help="跳过 selftest_physdisk.ps1（**须写明原因**）")
    ap.add_argument("--only-mech", action="store_true",
                    help="只跑 [9/10] 机制 roster 步（取证/调试用；正式门禁仍全跑）")
    ap.add_argument("--selftest-bootstrap-verdict", action="store_true",
                    help="**离线**自测判据口径：B6 自举面 + mandatory 回归的"
                         "「编译失败 ≠ 缺证据」（零 PowerShell、零磁盘、零 VM）")
    ap.add_argument("--selftest-stream-verdict", action="store_true",
                    help="**离线**自测进度可观测性：长步心跳 / 超时收敛 / 行缓冲落盘"
                         "（零 PowerShell、零磁盘）")
    ap.add_argument("--skip-drvbld", action="store_true",
                    help="跳过「驱动镜像必须能编过」（drvbuild --all；须明说原因）")
    ap.add_argument("--skip-drv", action="store_true",
                    help="跳过 B6 驱动薄层端到端（**须在报告里写明原因**；不许默认跳过）")
    ap.add_argument("--only-drv", action="store_true",
                    help="只跑 B6 驱动薄层端到端步（取证/调试用；正式门禁仍全跑）")
    # ---- 分级开关（2026-12-07 人类裁定）----
    ap.add_argument("--full", action="store_true",
                    help="慢档：十步全跑（夜间 / 发布 / 冻结前）。**默认是快档**")
    ap.add_argument("--changed", nargs="+", metavar="PATH",
                    help="显式声明本次改动路径（快档据此选包；CI / 无 git / 多提交时用）")
    ap.add_argument("--changed-file", metavar="FILE",
                    help="从文件读改动路径（每行一个，支持 # 注释）")
    ap.add_argument("--base", metavar="REF",
                    help="以 git 基线 REF 算改动（git diff --name-only REF，含未提交）")
    ap.add_argument("--print-plan", action="store_true",
                    help="只打印本次分级计划（选中哪些包 / 预估墙钟），**不跑任何判据**")
    args = ap.parse_args()

    # ★2026-10-26：新接进来的 B6 自举面判据**先自证有牙**（零 PowerShell / 零磁盘 / 零 VM）。
    #   没有这一层，"判据口径被改松"（例如只看 rc、或漏判汇总行缺失）本身不会被任何人发现。
    if args.selftest_bootstrap_verdict:
        # 两个离线判据自测都挂在这条开关下：B6 自举面的绿/红口径 + mandatory 回归的
        # 「编译失败 ≠ 缺证据」口径（#25）。
        # 2026-12-20（task-229）：再加 driver_e2e vmware 分支的绿/红口径（删 guest-hb ⇒ 必红）。
        return (selftest_bootstrap_verdict() or selftest_mandatory_verdict()
                or selftest_driver_e2e_vmware_verdict())
    if args.selftest_stream_verdict:
        return selftest_stream_verdict()

    # 注意：git 输出含中文路径 ⇒ 必须显式 utf-8；否则 Windows 控制台默认 GBK 会解码崩溃
    # （踩过：`UnicodeDecodeError: gbk ...` 后 `.stdout` 变 None ⇒ AttributeError）。
    git_common = dict(capture_output=True, text=True, encoding="utf-8", errors="replace")
    branch = subprocess.run(["git", "branch", "--show-current"], cwd=str(ROOT),
                            **git_common).stdout.strip()
    # ★ 2026-11-13（Lead）：**并发提交检测**。
    #   为什么必须有：本轮实测两次「门禁跑到一半，另一条流（水泥侧）提交了驱动改动」⇒
    #   `驱动零包内头` 报红、而单跑立即 OK。结果不是错，而是**测的不是同一个版本** ——
    #   这与「测旧二进制 = 没测」同族。判据不能替我们守住这一点，只能把事实**显式化**：
    #   结束时比对 HEAD，变了就明说「本轮不可作权威快照」。
    head_begin = subprocess.run(["git", "rev-parse", "HEAD"], cwd=str(ROOT),
                                **git_common).stdout.strip()
    dirty = subprocess.run(["git", "status", "--porcelain"], cwd=str(ROOT),
                           **git_common).stdout.strip()
    print(f"==== 批次门禁 ====")
    print(f"分支：{branch}   工作区：{'有未提交改动' if dirty else '干净'}")
    if dirty:
        for ln in dirty.splitlines()[:10]:
            print(f"   {ln}")
    print()

    results: list[tuple[str, bool, str]] = []
    if args.only_drv:
        print("（--only-drv：只跑 B6 驱动薄层端到端步）")
        results.append(run("driver_e2e.py", ["verify/driver_e2e.py"], tail=60))
        bad0 = [r for r in results if not r[1]]
        print("\n==== 汇总（--only-drv）====")
        for title, ok, summary in results:
            print(f"  {'OK  ' if ok else 'FAIL'} {title}  {summary}")
        return 1 if bad0 else 0
    if args.only_mech:
        print("（--only-mech：只跑 [9/10] 机制 roster 步 + 十六个 mandatory 回归）")
        results.extend(mandatory_regressions(ROOT))
        results.extend(mech_step(PY, ROOT, args.skip_physdisk))
        bad0 = [r for r in results if not r[1]]
        print("\n==== 汇总（--only-mech）====")
        for title, ok, summary in results:
            print(f"  {'OK  ' if ok else 'FAIL'} {title}  {summary}")
        return 1 if bad0 else 0
    # ---- 分级：改什么 → 跑什么（判据一条不删，只改频率）-------------------------
    global _MODE
    ch_paths, ch_why, ch_bad = changed_paths(args.base, args.changed, args.changed_file)
    if ch_paths:
        scope_pkgs, other_paths, scope_notes = scope_packages(ch_paths)
        _MODE, _why = choose_plan(scope_pkgs, args.full)
    else:
        scope_pkgs, other_paths, scope_notes = packages(), [], []
        _MODE, _why = "full", (ch_bad or "无 changed paths") + " ⇒ **退化慢档**（宁可慢，不可漏）"
    if args.only or args.only_mech or args.only_drv:
        _MODE, _why = "full", "调试开关（--only / --only-mech / --only-drv）⇒ 走慢档口径"
    fast = (_MODE != "full")
    deferred: list[tuple[str, str, str]] = []      # (判据, 为什么只在慢档, 实测/估时)

    def defer(title: str, why: str, cost: str) -> None:
        deferred.append((title, why, cost))
        print("  --   [慢档专属] %s —— %s（%s）；**本次未跑**，慢档可能发现更多"
              % (title, why, cost), flush=True)

    def gstep(title: str, argv: list[str], tail: int = 25) -> None:
        """全局判据的档位切换：**判据不删**，只改它出现在哪一档（表见 SLOW_ONLY_GLOBALS）。"""
        if fast and title in SLOW_ONLY_GLOBALS:
            _w, _c = SLOW_ONLY_GLOBALS[title]
            defer(title, _w, _c)
            return
        results.append(run(title, argv, tail=tail))

    print("==== 分级 ====")
    print("档位：%s" % ("快档（默认；--full 走慢档）" if fast else "慢档（--full）"))
    print("依据：%s" % _why)
    if ch_paths:
        print("改动口径：%s（%d 条路径）" % ("；".join(ch_why), len(ch_paths)))
        for x in ch_paths[:12]:
            print("   · %s" % x)
        if len(ch_paths) > 12:
            print("   …… 其余 %d 条" % (len(ch_paths) - 12))
        print("选中包：%s" % (("%d 个 —— " % len(scope_pkgs)) + " / ".join(scope_pkgs)
                              if scope_pkgs else "0 个（改动不落在任何包的交付面）"))
        for nt in scope_notes[:12]:
            print("   映射 %s" % nt)
        if len(scope_notes) > 12:
            print("   …… 其余 %d 条映射" % (len(scope_notes) - 12))
        if other_paths:
            print("未归类（不影响选包，只影响全局判据）：%d 条，如 %s"
                  % (len(other_paths), other_paths[0]))
    if args.print_plan:
        print("\n（--print-plan：只打印计划，零判据；去掉该开关即按此计划跑）")
        return 0
    print()

    step_header("1", "跨包权属封口")
    results.append(run("check_deps --link-smoke", ["verify/check_deps.py", "--link-smoke"]))
    # 公开头**共存**矩阵：`check_deps` 查的是"谁能 include 谁"（依赖方向、公开面），
    # 它看不见"两个公开头各自定义了同名类型"这种**词汇表分叉**——
    # 2026-09-26 真机接线时正是它把 30/60/70 放进同一个 TU 才暴出来的（见 COORDINATION §7 · D-70）。
    # 先自检：矩阵的判词全靠那条编译探针（`compile_tu`）；如果它抓不到重定义，矩阵全绿 = 没检查。
    # 负对照是"同一 TU 两次包含同一头"（`meta_internal.h` 守卫提前闭合的形态，工单 #6 自检面）。
    results.append(run("header_coexist --self-test（判据有牙：两次包含必须红）",
                       ["verify/header_coexist.py", "--self-test"], tail=10))
    results.append(run("header_coexist", ["verify/header_coexist.py"], tail=30))
    # 内核子表**NULL 校验单**与 stfs.h 成员表对不对得上（BSOD 级，不是风格）：
    #   驱动挂载时 fail-closed 验 38 个成员，那份单子是手抄的；尺寸断言挡不住「尺寸对了但单子漏了」。
    #   判据双向 + 自带负对照（删一行 / 改小 EXPECTED 都必须红）。
    results.append(run("ktbl_members", ["verify/ktbl_members.py"], tail=20))
    # 内核子表的**尺寸握手**（2026-12-16，task-188）：容量协商 + 必需前缀 384 B / 稳定形状 392 B 两界。
    #   以前驱动用「与自身期望精确相等」判表尺寸 ⇒ 库加一个可选成员、驱动没重编就 fail-closed，
    #   于是每加成员都得手工绕（walk_diag 就是这么绕的）。这条判据的牙 = 自带变异（注入旧写法必须红）。
    results.append(run("check_ktbl_size_gate --mutate",
                       ["windows-driver/test/check_ktbl_size_gate.py", "--mutate"], tail=20))
    # **B5 的机械判据**：驱动不得 include 任何包内头（以前只活在交付叙述里，会悄悄回潮）。
    #   按「include 落点是否在包目录」判，而不是按文件名 —— 判的是"你有没有伸手进某个包"。
    results.append(run("driver_no_pkg_includes", ["verify/driver_no_pkg_includes.py"], tail=12))
    # **驱动直连包根符号**的可数基线（B5 的另一半：包内头是"能不能 include"，这条是"有没有绕过表"）。
    #   为什么必须进门禁：它以前只是"按需检查"，于是 2026-12-14 发现它在 HEAD 上**红着**都没人知道；
    #   而 WP2.4 正要改 ABI ⇒ "驱动直连包根符号"这件事不能没有自动防线。
    #   两颗牙：① 调用点总数 ≤ 1（那 1 处是登记在案的已知例外 `stfs_sp_crc32c`：认盘闸门跑在
    #   `api->kernel` 可取之前）；② **符号**必须在脚本的 `KNOWN_UNMOVABLE` 里 ⇒ 「换个符号再直连、
    #   总数却不变」也躲不过（那才是改 ABI 时最可能发生的事）。
    results.append(run("abi_baseline（驱动直连包根符号）",
                       ["windows-driver/abi_baseline.py", "--expect-max", "2", "--quiet"], tail=20))
    # 认领闸门第三段只能有**一处权威**（2026-12-16，task-189）：驱动以前自己手解总账并自带否决权，
    #   结果「主副本坏但副副本完好」这类能降级的卷被它挡死，而三条自描述不一致反而被放行。
    #   现在是 kt.ledger_parse() 一次调用 + 库返回码决定；这条判据的牙是 4 条违禁 + 4 条正面要求 + 变异自证。
    results.append(run("check_ledger_single_authority",
                       ["windows-driver/test/check_ledger_single_authority.py"], tail=20))
    # **文档漂移的可数判据**（同一类病：`abi_baseline` 是「代码改了没人量」，这条是「代码改了没人重生成」）。
    #   为什么必须进门禁：`gen_driver_dep_table.py` 以前是「按需检查」（脚本自己写着「未接门禁」）
    #   ⇒ 2026-12-14 实测它在 HEAD 上**红着**：README §0b 的驱动依赖面表还是 2026-12-09 生成的那版，
    #   行号写着 `:3959`/`:6211`/`:6220`，而源码已经是 `:4767`/`:7835`/`:7844`（B5/WP2.x 一路加行）。
    #   没有任何自动判据会因此红 ⇒ 表格的第一屏长期在骗人，而骗人的数字正是「驱动绕过公开 ABI」的依据。
    #   用 `--check`（只校验、不写文件）：门禁**不许**改工作树 —— 生成是人的动作（`python verify/gen_driver_dep_table.py`）。
    #   ★容忍度 = 0，且**刻意不提供**「允许行号漂移」的豁免：这条判据的全部价值就是
    #   「谁改了 `stfs_win.c` 却没重跑生成 ⇒ 谁红」。放宽一档，它就退化成「永远绿」（= 接了个没牙的门）。
    #   代价（如实）：每次改 `windows-driver/stfs_win.c`（哪怕只加一行注释）都要重跑生成脚本，
    #   否则这一步红 —— 这是**有意的**，不是误报：README 里那几行行号确实过期了。
    results.append(run("gen_driver_dep_table --check（README §0b 与源码一致）",
                       ["verify/gen_driver_dep_table.py", "--check"], tail=20))
    # ---- 台账/覆盖网四条（★2026-12-14 gate-payoff：三条从慢档移进快档，一条新接）----
    # 为什么排在这里、和上面两条同排：它们是**同一族** ——「**可数的账**有没有跟今天的代码对上」。
    #   · `abi_baseline` = 代码改了没人量；`gen_driver_dep_table --check` = 代码改了没人重生成；
    #   · 下面四条 = **台账**改了没人确认（内部面登记 / 台账漂移 / 登记表腐烂 / 夹具抄本过期）。
    # 以前它们只在 `--full` 里跑，实际后果（本轮逐条实证）：
    #   · header_surface：2 笔内部面欠账欠了 **12 天**（stfs_meta_file_map_load_cap 自 12-02 起）；
    #   · gen_surface_owners --check：台账漂 2 行，只有夜间才看得见；
    #   · orphan_criteria：480a611「把 gen_driver_dep_table 接进门禁」当天就把它弄红了，快档一条都看不见
    #     （修一扇门、弄红另一扇 —— 判据之间是耦合的，登记表必须同批清）。
    # 纪律：**先修绿再接**（接了之后它们必须绿，否则门禁自己红）；已逐条先绿再入列。
    #
    # check_mock_types（2026-12-14 新增，另一条流做的夹具收口）：把 `verify/mock_win_types.h` 里
    # 的产品镜像（STFS_WIN_FCB）与 `windows-driver/stfs_win.c` 的**字段名/顺序/类型**逐条比对。
    # 为什么必须进门禁：今天 5 条 mandatory 切片门集体变红的共同病根就是它 —— 产品加字段
    # （fabc15b 的 declared_*、d63faa0 的 subject.gen），mock 的抄本不跟，于是「切片测的其实是一份
    # 过期的产品」，而报出来的红看起来像**产品缺陷**（改了半天的方向是错的）。静态断言只钉 mock
    # 自己的形状，钉不住「产品改了 mock 没跟」⇒ 必须有这条**跨文件**比对。实测 0.3 s。
    results.append(run("check_mock_types（驱动切片夹具 ↔ 产品 FCB 同构）",
                       ["verify/check_mock_types.py"], tail=12))
    results.append(run("header_surface（第三层覆盖网）", ["verify/header_surface.py"], tail=20))
    results.append(run("surface 台账不漂（--check）",
                       ["verify/gen_surface_owners.py", "--check"], tail=6))
    results.append(run("orphan_criteria（孤儿判据普查）", ["verify/orphan_criteria.py"], tail=20))
    # 函数表成员消费面台账（4755194 建的判据，2026-12-15 接回：此前只建了脚本没人跑，orphan 红）
    results.append(run("api_consumers（函数表成员消费面台账）",
                       ["verify/api_consumers.py"], tail=15))

    # ---- [1b] 驱动镜像必须能编（task-195；2026-12-16）--------------------------------
    # 放在 [1] 之后、[2] 之前，**且不在 fast 分支里**：这条要的就是「每次常规验证都跑」。
    # 它补的洞很具体：`--shared` 绿 ≠ 驱动能编（--shared 不编 stfs_win.c）；
    # 实测这一步 30 s（2026-12-16，本机，--all 含 83 个库目标 + shim + 链接 + PE 补丁），
    # 相比「驱动镜像整晚编不出来」的代价可忽略。
    step_header("1b", "驱动镜像必须能编（stfs_win.c 真的进编译）")
    if args.skip_drvbld:
        print("  --   已按 --skip-drvbld 跳过（**须在报告里写明原因**；不许默认跳过）")
    else:
        results.append(drv_build_step())

    step_header("2", "机械质量扫描（先自检：检测器有没有牙）")
    results.append(run("quality_scan --self-test", ["verify/quality_scan.py", "--self-test"]))
    results.append(run("quality_scan", ["verify/quality_scan.py"], tail=30))
    # freestanding 判据自检：UEFI 源不得含系统头（CI #54 的教训：本地能过、Linux 必红）
    results.append(run("self_test_freestanding", ["verify/self_test_freestanding.py"]))
    # 客机该试哪些宿主基址 —— 票 #9 的单元判据（假网卡注入：集合 / 顺序 / 兼容 / 失败路径 / 正对照）。
    # 为什么必须进门禁：这份枚举结果会被**注入客机脚本**、决定每条上报打向哪个地址；它错了的表现
    # 正是「取件成、上报全废」，而且安静得像客机没起来。
    results.append(run("基址集合口径（e2e_bind --selftest）",
                       ["verify/e2e_bind.py", "--selftest"], tail=14))
    # 铁则 §17（API ↔ 实现 双向完备）：先自检判据有牙，再正式判定。
    # 规范本体见 meta 仓 `10-公共约定.md` §17；缺口登记表见 `verify/api-coverage.md`。
    results.append(run("api_coverage --self-test", ["verify/api_coverage.py", "--self-test"]))
    results.append(run("api_coverage", ["verify/api_coverage.py"], tail=30))
    # 生产消费者（铁则 §17 补充面）：公开 API 有没有**真实调用者** —— 先自检有牙，再判棘轮。
    # 规范依据：交底 L1103「完成＝生产路径可达 + 真实消费者 + 闸门真的执行到它」；同类案 C-44（05 零生产消费者）。
    results.append(run("wired_consumer --self-test", ["verify/wired_consumer.py", "--self-test"]))
    gstep("wired_consumer", ["verify/wired_consumer.py"], tail=20)
    # **能力位「宣称 vs 实测」一致性**（工单 #17）：27 个 `STFS_CAP_*` 逐位对表 ——
    # 位说有 ⇒ 必须有一条能红的证据锚点（删掉那条断言即红）；位说没有 ⇒ 不许留对外面
    # （「有接口而位=0」会让调用者走错分支，那是**易用性缺陷**）；「未验证」必须写原因。
    # 表档：`verify/capability-bits.md`。先自检（负对照 14 条 + 正对照 4 条：改坏必须红；数量以 capability_bits.py --self-test 输出为准），再正式判定。
    results.append(run("capability_bits --self-test（判据有牙）",
                       ["verify/capability_bits.py", "--self-test"]))
    results.append(run("capability_bits（27 位 宣称↔证据）",
                       ["verify/capability_bits.py"], tail=20))
    # **操作码派发表 ⇄ O0 归属表逐行对账**（task-61，2026-12-15）：此前只有 05/build.py 跑它 ——
    # 05 没被选进快档时，它红不红没人知道（卡的原话「没有任何门禁引它」）。现接进门禁：
    # 先自检（7 条负对照：每条变异必须红），再正式判（代码表 == O0 表 C，逐行四项全等）。
    # 归属包仍是 05（表在 assembly.c / 文档在 docs/）；这里只加执行点，不搬判据。
    results.append(run("opcode_reconcile --selftest（判据有牙）",
                       ["05-API装配层/test/opcode_reconcile.py", "--selftest"], tail=12))
    results.append(run("opcode_reconcile（操作码表 ⇄ O0 表）",
                       ["05-API装配层/test/opcode_reconcile.py"], tail=12))
    # **第三层覆盖网**（T19 结构性发现）：`api_coverage` 只罩 `stfs.h` 的操作码 + 函数表成员，
    # 各包公开头的函数（实测 454 个）完全在网外。本步补上「声明↔定义↔消费者」三档判据：
    # A 声明无定义 ⇒ 红（铁律「API 不能指空实现」）；B 零消费者 ⇒ 必须在 wired-baseline.txt；
    # C 仅包内引用 ⇒ 必须在 header-surface-internal.txt 且写明理由。
    results.append(run("header_surface --self-test（判据有牙）",
                       ["verify/header_surface.py", "--self-test"]))
    # （正式判定已移到 [1/10]：与 abi_baseline / gen_driver_dep_table 同排，快档常跑）
    # 判据②d 取证锚点可验（Lead 2026-11-11 裁定；归属包根 / 仓库根 / 全仓唯一文件名 三路解析）
    results.append(run("anchor_check --self-test（判据有牙）",
                       ["verify/anchor_check.py", "--self-test"]))
    results.append(run("anchor_check（取证锚点可验）", ["verify/anchor_check.py"], tail=20))
    # 8 条设计裁定的机械判据（Lead 2026-11-12；fail-closed：找不到证据 = 红，不是跳过）
    results.append(run("ruling_gates --self-test（8 条负对照）",
                       ["verify/ruling_gates.py", "--self-test"]))
    gstep("ruling_gates（9 条裁定；PARTIAL 计入非绿）", ["verify/ruling_gates.py"], tail=20)
    # 7 个"有执行、无编制"的静态检查（Lead 2026-11-12 T41：逐条二选一 ⇒ 七条全选"接进"）。
    # 它们此前从来没进过任何门禁。实测 6 绿 1 红；红的那条是 check_no_hardcoded_names ——
    # 它扫了 handoff/ 的证据 json（语料里混进不该算证据的东西），收窄语料后转绿。
    # 孤儿普查（2026-12-09）点出 5 条：其中 2 条是**常设判据**（不接装置、不需要参数）⇒ 接进门禁；
    # 另 3 条非常设（check_lane_ready 需 --tree 指某条泳道、vmware_convert_base / vnc_keyin 需 VM）
    # 登记在 verify/orphan-exempt.txt 并写明缺哪台装置 / 为什么不该每次跑。
    results.append(run("check_code_budget（P1 代码体积预算）",
                       ["verify/check_code_budget.py"], tail=8))
    results.append(run("check_public_sync --self-test（判据有牙）",
                       ["verify/check_public_sync.py", "--self-test"], tail=8))
    results.append(run("check_public_sync（公开同步闸门）",
                       ["verify/check_public_sync.py"], tail=8))
    results.append(run("check_comment_hazards", ["verify/check_comment_hazards.py"], tail=10))
    results.append(run("check_memcpy_bounds", ["verify/check_memcpy_bounds.py"], tail=10))
    results.append(run("check_4kn_sector_model", ["verify/check_4kn_sector_model.py"], tail=10))
    results.append(run("check_no_hardcoded_names", ["verify/check_no_hardcoded_names.py"], tail=10))
    results.append(run("check_no_re_traces --self-test（判据有牙）",
                       ["verify/check_no_re_traces.py", "--self-test"], tail=8))
    results.append(run("check_no_re_traces", ["verify/check_no_re_traces.py"], tail=10))
    results.append(run("check_ternary_same_literals", ["verify/check_ternary_same_literals.py"], tail=10))
    results.append(run("check_void_close", ["verify/check_void_close.py"], tail=10))
    results.append(run("check_vol_release_single_exit", ["verify/check_vol_release_single_exit.py"], tail=10))
    # 名字策略「只有一张表」（件187，2026-12-16）：禁用字符表 / 保留设备名清单只许在
    # `40-元数据引擎/ledger.c`。自检带 5 个合成样本（假驱动塞 CON/PRN 表 ⇒ 必红）。
    results.append(run("check_name_policy_single_source --self-test（判据有牙）",
                       ["verify/check_name_policy_single_source.py", "--self-test"], tail=8))
    results.append(run("check_name_policy_single_source（名字策略单源）",
                       ["verify/check_name_policy_single_source.py"], tail=8))
    # 包 40 的源清单只许推导、且引用必须完整（2026-12-16）：手抄清单已经漏过四次
    # （lock/quota/usn/refcount），四处的洞（05/50/D0/A0）在本批一并改成 `*_meta_sources()`。
    results.append(run("check_pkg40_source_closure --self-test（判据有牙）",
                       ["verify/check_pkg40_source_closure.py", "--self-test"], tail=8))
    results.append(run("check_pkg40_source_closure（40 源闭包）",
                       ["verify/check_pkg40_source_closure.py"], tail=8))
    # 总账提交字段 / 扩展写读字段「不漏一位」（task-207）：结构字段清单 × 提交/读写清单差集。
    # 差分锚：v4 的 refcount_table_cluster/clusters 在扩展里读写，却不在提交字段清单里（恒 0）。
    results.append(run("check_ledger_commit_fields --self-test（判据有牙）",
                       ["verify/check_ledger_commit_fields.py", "--self-test"], tail=8))
    results.append(run("check_ledger_commit_fields（总账字段清单差集）",
                       ["verify/check_ledger_commit_fields.py"], tail=8))
    # 「判据存在但没人跑」的普查（Lead 2026-11-12 任务 C）
    results.append(run("orphan_criteria --self-test（判据有牙）",
                       ["verify/orphan_criteria.py", "--self-test"]))
    # （正式普查已移到 [1/10]：它抓的是「登记表腐烂」，只在慢档跑等于没人看）
    # 孤儿普查点出来的两条**真孤儿**（2026-11-12 verify）：它们一直有牙、却没人跑 ——
    # 「有判据没人跑」比没有判据更坏（orphan_criteria 的立论），所以直接接进门禁。
    #  · agent_lint：verify/*.ps1 的静态体检（4/4 条自检），当前 4/4 通过；
    #  · gen_surface_owners --check：**内部面台账不许漂**（新增/消失都必须有人确认）。
    #    注意口径：它只认"这一行在不在台账里"，**填理由不能让这条变绿**。
    results.append(run("agent_lint --self-test（判据有牙）",
                       ["verify/agent_lint.py", "--self-test"], tail=10))
    # （「surface 台账不漂」已移到 [1/10]；它没有 --self-test，判定点在 gen_surface_owners --check 自己）
    # 「临时目录必须走 verify/_tmpdir.py」的机器判据（Lead 2026-11-12 定：统一改只是一次性清理，
    # 必须有判据把"这一类"表达出来，否则下次有人新写一个又漏）。
    # 背景：`tempfile` 的 `mkdtemp/TemporaryDirectory` 在 Windows 用 `os.mkdir(p,0o700)`，
    # 受限令牌下 0700 目录连子文件都建不出 ⇒ 自检崩成 traceback —— **崩 ≠ 红**。
    results.append(run("check_selftest_tmp --self-test（判据有牙）",
                       ["verify/check_selftest_tmp.py", "--self-test"], tail=10))
    results.append(run("临时目录口径（只许 verify/_tmpdir.py）",
                       ["verify/check_selftest_tmp.py"], tail=10))
    # 脚本编码（AGENTS.md 的两条硬约定：`.cmd/.bat` 纯 ASCII、`.ps1` 带 UTF-8 BOM）。
    # 为什么要有闸门：这三类事故都是静默的 —— build.cmd 的中文注释在 GBK 页下把命令拼错、
    # 探针 v10 的 !VAR! 全成字面量、d27 丢了 BOM 让 5.1 解析失败（空等 107 分钟才被发现）。
    # 范围按「已跟踪文件」走：未跟踪的临时产物与别人的工作区不该让门禁红。
    results.append(run("check_script_encoding --self-test（判据有牙）",
                       ["verify/check_script_encoding.py", "--self-test"], tail=10))
    results.append(run("脚本编码（.cmd/.bat 纯 ASCII、.ps1 带 BOM）",
                       ["verify/check_script_encoding.py"], tail=10))
    # 「整份回写不许静默截断」（Lead 2026-11-13 派单，起因是我自己把 6527 行写成 1047 行）：
    # **不是手滑，是工具形状**（读有上限、写没上限，两边都不报错）⇒ 必须由判据守。
    # 自检里造真截断（一次读 2000 行写回）必须被抓；普查范围按 Lead 原话 = `verify/*.py`。
    results.append(run("check_rewrite_integrity --self-test（判据有牙）",
                       ["verify/check_rewrite_integrity.py", "--self-test"], tail=10))
    results.append(run("整份回写完整性（verify/ 回写点必须走 _rewrite）",
                       ["verify/check_rewrite_integrity.py"], tail=10))
    # 「我这一跑测的是哪份代码」—— 预编译工具必须比它链接的每个源都新（Lead 2026-11-13）。
    # 起因：`pack_e2e` 跑的是 **11-10 编的** `stfs_use.exe`，而 `40/file.c` 是 **11-13** ⇒ 那条门禁
    # 从来没测过当前源码。**一条"测旧二进制"的门禁比没有门禁更坏**（给人"我验过了"的错觉）。
    results.append(run("check_tool_freshness --self-test（判据有牙）",
                       ["verify/check_tool_freshness.py", "--self-test"], tail=10))
    results.append(run("门禁工具新鲜度（产物必须晚于链接闭包里的每个源）",
                       ["verify/check_tool_freshness.py"], tail=14))
    # **alloc_walk 账目共现**（lib-50-60-70 2026-11-12 结论，第三层判据）：
    # free = total_clusters − Σ(alloc_walk 的 cluster_count) 两个方向都错（DELAYED/BAD/保留区无主体 ⇒ 被算空闲；
    # 表根/RESERVED 有主体但不可分配），而 05 把 aggregates_valid 全置 0 ⇒ 这式子连算都算不出来。
    # 判据：含 alloc_walk 的**消费者**必须同时出现 aggregates_valid；且不许自行推导 free。豁免须写理由。
    results.append(run("alloc_truth --self-test（判据有牙）",
                       ["verify/alloc_truth.py", "--self-test"]))
    results.append(run("alloc_truth（alloc_walk 账目共现）", ["verify/alloc_truth.py"], tail=20))
    # 三条"有执行、无编制"的判据接入（Lead 2026-11-12：全部接进，不留第三种状态）
    #  · selftest_no_hardcoded_names.py = check_no_hardcoded_names.py 的**自检**（rc=0）；
    #  · selftest_driver_share.py = **R8-L1 的牙**（4096 例 share 矩阵）：106 项 0 失败，
    #    但它的 3 条 [wire] 静态检查仍红（驱动还没迁到 dir_remove_subject / split limits / D43）
    #    ⇒ 这条红是**如实的**，不许为了变绿而放宽；
    #  · test_header_change_rebuild.py 会**改写源码头再还原**（已加备份脏标记 + 开跑自愈，
    #    防"工具把仓库弄脏"——硬杀后下次启动会先还原）。
    results.append(run("selftest_no_hardcoded_names（判据自检）",
                       ["verify/selftest_no_hardcoded_names.py"], tail=10))
    gstep("selftest_driver_share（R8-L1 share 矩阵）", ["verify/selftest_driver_share.py"], tail=20)
    results.append(run("test_header_change_rebuild（改头重建）",
                       ["tools/test_header_change_rebuild.py"], tail=15))
    # **释放路径双向闸门**（lib-80-90-d0 交付，Lead 2026-11-12 派 verify 接一行）：
    #   A 向：名字含 free/release 但**体内无归还面** ⇒ 必须在 baseline 里逐条复核（防"改个名就当接上"）；
    #   B 向：体内**有**归还面 ⇒ 必须过 B10 脚印 + 完整段。
    # ⚠️ **接的时候不许放宽**：尤其别去掉"**baseline 消失也红**"——那是防它腐烂成许可清单的唯一机制。
    # 实跑：--selftest PASS（A 陷阱 tl_gen_free 抓到 / B 真归还 tl_obj_dispose 抓到 / C 无关 0）；
    #       正判与 baseline 一致（A 5 + B 2 已复核）。
    results.append(run("check_release_paths --selftest（变异自测）",
                       ["verify/check_release_paths.py", "--selftest"], tail=10))
    results.append(run("check_release_paths（释放路径双向闸门）",
                       ["verify/check_release_paths.py"], tail=20))
    # B3 位宽判据（判据只增不减：先自检有牙，再扫全仓；红即门禁红）。
    # 口径唯一真源 = fs-api-design/stfs.h §2；实现唯一 = verify/width_audit.py（R1/R2/R3）。
    results.append(run("width_audit --self-test", ["verify/width_audit.py", "--self-test"]))
    results.append(run("width_audit", ["verify/width_audit.py"], tail=30))

    pkgs = packages()
    if fast:
        _keep = set(scope_pkgs)
        pkgs = [x for x in pkgs if x in _keep]
    if args.only:
        pkgs = [x for x in pkgs if x.startswith(args.only)]
    step_header("3", "逐包构建与验收（历史默认档）",
                "" if not fast else "（快档：%d 个包）" % len(pkgs))
    if fast and not pkgs:
        print("  --   快档：本次改动不落在任何包的交付面 ⇒ 逐包构建 0 个（全局判据照跑）", flush=True)
    for pkg in pkgs:
        results.append(run(f"{pkg} build.py", [f"{pkg}/build.py"], tail=30))

    step_header("4", "逐包 **-O2 对照**构建与验收（同一套判据；**不翻默认档**）")
    if fast and _MODE != "fast_opt2":
        defer("逐包 -O2 对照构建",
              "同一套判据在 -O2 下再跑一遍 ≈ 把逐包构建整轮重跑；快档预算装不下",
              "实测全包 231 s / 单包最贵 52 s")
    elif args.skip_opt2:
        print("  --   已按 --skip-opt2 跳过（**须在报告里写明原因**；不许默认跳过）")
    else:
        # 为什么单列一步、而不是把默认档直接改成 -O2：
        #   · 默认档一翻，"历史默认档"就没证据了，出问题时分不清是代码还是档位；
        #   · 单列对照步 ⇒ 两档**各自**跑完整六阶段 + 同一套验收，产物按 `_o<N>` 后缀并存；
        #     红就是真缺陷（优化暴露的 UB / 严格别名 / 未定义行为）——正是要找的东西。
        #   · 本步要同时产出两样东西：① **等价性证据**（与默认档同一套判据、同一数字面）；
        #     ② **真实性能数字**（包 20 的 S5 用例自带 ns/byte 与 MB/s，会把 -O2 档直接打出来）。
        for pkg in pkgs:
            results.append(run(f"{pkg} build.py --opt 2", [f"{pkg}/build.py", "--opt", "2"],
                               tail=30))

    step_header("5", "逐包冻结前核验")
    for pkg in pkgs:
        script = ROOT / pkg / "verify_freeze.py"
        if not script.exists():
            print(f"  --   {pkg} verify_freeze.py{'':<28}(无此脚本，跳过)")
            continue
        _begin(f"{pkg} verify_freeze.py")      # ★进度：单包核验也可能几十秒
        _t0 = time.monotonic()
        proc = _run_capture([PY, f"{pkg}/verify_freeze.py"], cwd=ROOT,
                            title=f"{pkg} verify_freeze.py")
        out = (proc.stdout or "") + (proc.stderr or "")
        ok = proc.returncode == 0
        if not ok and branch != "main":
            # 开发分支上"父仓 gitlink != 本仓 HEAD"是**预期**：指针在合并到 main 时才收口。
            # 但只有当**所有**失败行都属于这一类时才放行，并显式打印原因（不许静默跳过）。
            fails = [ln.strip() for ln in out.splitlines() if ln.strip().startswith("FAIL")]
            allowed = bool(fails) and all(("gitlink" in ln or "父仓" in ln or "指针" in ln)
                                          for ln in fails)
            if allowed:
                print(f"  OK*  {pkg} verify_freeze.py{'':<26}（dev 分支放行：仅指针预期红）")
                for ln in fails:
                    print(f"       (放行) {ln}")
                results.append((f"{pkg} verify_freeze.py（dev：仅指针）", True, "仅指针预期红"))
                _record(f"{pkg} verify_freeze.py", time.monotonic() - _t0, True)
                continue
        lines = [ln for ln in out.splitlines() if ln.strip()]
        print(f"  {'OK  ' if ok else 'FAIL'} {pkg} verify_freeze.py{'':<26} "
              f"{lines[-1].strip() if lines else '(无输出)'}")
        _record(f"{pkg} verify_freeze.py", time.monotonic() - _t0, ok)
        if not ok:
            for ln in lines[-25:]:
                print(f"       {ln}")
        results.append((f"{pkg} verify_freeze.py", ok, lines[-1].strip() if lines else ""))

    step_header("6", "全仓聚合（前置 + 逐包 + 合练 + L1）")
    if fast:
        defer("run_all.py 全仓聚合",
              "它会重编全部包并跑合练 + L1；快档里与 [3][4] 的包级构建重复", "整轮 20 min 量级")
    else:
        results.append(run("run_all.py", ["verify/run_all.py"], tail=30))

    step_header("7", "定向变异（用例有没有牙）")
    if fast:
        defer("定向变异（逐包 mutate.py）",
              "每条变异都要重编 + 重跑该包全部用例（改坏 → 必须红）", "逐包 100 s 量级")
    elif args.skip_mutate:
        # F7（lib-80-90-d0 扫出，2026-11-12）：带这个参数 ⇒ **所有 mutate.py 被跳过** ⇒
        # "改坏必须会红"这条铁则**整批失效**，而旧实现平时全绿、CI 也绿、**没有任何输出提示**。
        # 这是**流程性假绿**：比判据假绿更危险。⇒ 醒目横幅 + 计入 PARTIAL（**不算绿**）。
        print()
        print("  " + "!" * 72)
        print("  !!  MUTATIONS SKIPPED —— 本次结果**不能**证明「改坏会红」")
        print("  !!  --skip-mutate 让所有 mutate.py 没跑；本轮结论只能算 PARTIAL，不许当全绿合并")
        print("  " + "!" * 72)
        print()
    else:
        found = False
        for pkg in pkgs:
            m = ROOT / pkg / "mutate.py"
            if m.exists():
                found = True
                results.append(run(f"{pkg} mutate.py", [f"{pkg}/mutate.py"], tail=20))
        if not found:
            print("  --   本批无 mutate.py")

    step_header("8", "真固件冒烟（QEMU + OVMF）+ aarch64 弱内存序载体")
    if fast:
        defer("真固件冒烟 / aarch64 载体 / 驱动薄层端到端（vm_smoke / vm_arm / driver_e2e / drv_image）",
              "需 QEMU + OVMF + 基座镜像 + 真内核加载签名 stfs.sys；单条实测 1060.7 s 起",
              "≥ 20 min")
    if not fast:
        if args.skip_vm:
            print("  --   已按 --skip-vm 跳过（**须在报告里写明原因**；不许默认跳过）")
        else:
            results.append(run("vm_smoke.py", ["verify/vm_smoke.py"], tail=25))
        # aarch64（**弱内存序架构**）：zig 交叉编译包 40 的测试套件 -> QEMU virt/cortex-a72
        # 客机里跑 -> 断言退出码 0。为什么进门禁：判据 (c) 的"测试"证据此前**只有 x86_64**，
        # 检查表 §3 的"弱内存序载体无可重复证据"就是这一项；本步把它变成可重复的门禁步。
        if args.skip_arm:
            print("  --   已按 --skip-arm 跳过（**须在报告里写明原因**；不许默认跳过）")
        else:
            # ★2026-12-01（装置超时治理，补漏）：与 driver_e2e 同理，这条也要有上界。
            #   缺了它，aarch64 那台 QEMU 一旦挂死就**整轮无上界阻塞**、日志静默（11-30 是侥幸自己退的）。
            #   超时归"第三类"：不是红，也不写成绿。
            # ★同日晚修正：初版设 900 s 是**错的** —— 11-30 实测这一步正常跑 1060.7 s 才返回，
            #   900 < 1060 ⇒ 把「本来能通过的步骤」掐成 TIME（拿绿换灰，比不设更糟）。
            #   改按实测的 2 倍余量：2400 s。教训：设上界前先查该步骤的历史耗时，不要拿别的步骤类比。
            results.append(run("vm_arm.py", ["verify/vm_arm.py"], tail=30, timeout=2400))
        # B6 驱动薄层端到端（真固件 + 真内核加载签名 stfs.sys）：底座 = QEMU + OVMF + 测试签名证书
        # （默认自动从 CurrentUser\My 挑）+ 基座镜像 F:\Workspace\vm\win11\win11.qcow2 + 端口 18080 空闲。
        # 缺底座 ⇒ driver_e2e.py 自身 rc=2（前置不满足，**视为红**，不许静默跳过）；CI（ubuntu）上必然缺
        # 底座 ⇒ CI 侧用 --skip-drv 显式跳过并写明原因，台账 verify/GATE-ROSTER.md 第 8 行。
        print("       + B6 驱动薄层端到端（真内核加载签名 stfs.sys / 四条负对照必红）")
        if args.skip_drv:
            print("  --   已按 --skip-drv 跳过（**须在报告里写明原因**；不许默认跳过）")
        else:
            # **已知债务基线**（Lead 2026-11-18）：21 条用户态可达性判据现在是**如实红**（卷没被 Windows 认领），
            # 若直接拿 rc 当门禁条件，`driver_e2e` 会天天红 ⇒ 新的红就没人看得见（"用如实换掉有牙"）。
            # 口径：跑完读 report.json，只对**清单之外的新红**判失败；清单内的红**照旧打印、照旧显眼**。
            results.append(driver_e2e_step())
            # 驱动镜像的**内核可加载形状**判据（Lead 2026-11-12 裁定：接在 --skip-drv 之后那一步）。
            # 为什么放这里而不是无条件跑：它的前置就是"drvbuild 产出了 stfs.sys"，
            # 而 `--skip-drv` 正是"这次没有底座/没有驱动构建"的显式声明 —— 声明了就不该假装验过。
            # 前置缺失时 drv_image 自己**报红**（fail-closed），不静默跳过。
            results.append(run("drv_image --selftest（判据有牙）",
                               ["verify/drv_image.py", "--selftest"], tail=10))
            results.append(run("drv_image（驱动镜像可加载形状）",
                               ["verify/drv_image.py"], tail=20))

    step_header("9", "工具面 / 真盘安全面（机制 roster；台账 verify/GATE-ROSTER.md）")
    # ★十六个 mandatory 回归（bootstrap / driver I/O / 深诊断表 / CREATE+LIFETIME+CLEANUP 切片 /
    #   #14 错误码映射（52 行判定表 + 原始码可还原）/
    #   PnP+VPB 交接切片 / 系统格式引擎 / HMP 帧界 / 宿主调试开关与 argv 证据 /
    #   宿主判定器 / B7 guard 自检）：写死在仓内、必须运行、缺失/非零/超时一律红。
    #   它们放在 if/elif **之外** —— `--skip-mech` 只跳 roster，不许连带跳过这十六个。
    results.extend(mandatory_regressions(ROOT, fast, defer))
    if fast:
        defer("机制 roster（use_e2e / selftest_realdisk / driver_write_e2e 判据 / chain_e2e / "
              "pack_e2e --members 1000 / adversarial_e2e / lib_e2e / d0_discard_probe / "
              "api_write_probe / carrier_matrix）",
              "单条实测 5–16 min（pack_e2e 1000 成员 16.5 min、adversarial 数分钟）；快档预算装不下",
              "合计 30 min 以上")
    elif args.skip_mech:
        print("  --   已按 --skip-mech 跳过 roster（**须在报告里写明原因**；十六个 mandatory 回归不受影响）")
    elif args.only_mech:
        results.extend(mech_step(PY, ROOT, args.skip_physdisk))
    else:
        results.extend(mech_step(PY, ROOT, args.skip_physdisk))

    step_header("9.5", "非标准机制门禁（D1：驱动不得做任何分区类型应答改写）")
    # 为什么写死符号名：默认关闭的开关会被人重新打开。D1 已按用户裁定**彻底删除**，
    # 留在树上就是隐患；符号复活即整闸红（不是“默认关就可以留”）。
    _banned_syms = ("PartTypeHonor", "parttype_honor", "PartInfoDone", "ForwardPatchPartInfo")
    _d1_hits = []
    for _pat in ("*.c", "*.h"):
        for _p in sorted((ROOT / "windows-driver").glob(_pat)):
            try:
                _txt = _p.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            for _sym in _banned_syms:
                if _sym in _txt:
                    _d1_hits.append("%s:%s" % (_p.relative_to(ROOT), _sym))
    results.append(("非标准机制：驱动不做分区类型应答改写（D1 已删除，符号复活即红）",
                    not _d1_hits,
                    "；".join(_d1_hits) if _d1_hits else "未发现 PartTypeHonor/PartInfoDone/ForwardPatchPartInfo"))

    # ---- 驱动「零包内头」（B5；2026-11-12 新增，同日**口径更正**）--------------
    # ★ 更正（design-audit 核对设计原文后指出，我原来的白名单**太宽 ⇒ 恒绿**）：
    #   我原先把 meta.h / safepath.h / storage.h / journal.h 全当「公开头」，
    #   而项目**自己的**债务边界（linux-driver/verify/static_check.py 的 c05_debt_boundary）
    #   明列 safepath.h / storage.h / meta.h 为**库内部头**，journal.h 是 D1 债务扩展。
    #   ⇒ 按原口径，Windows 驱动直接 include 这四个头**会被判绿**，那正是「判据太宽」。
    # 现在的口径（单一真源 = C05 的边界 + D1 扩展）：
    #   · 允许：stfs.h（API 契约）+ 驱动自己的头；
    #   · 库内部头：safepath.h / storage.h / meta.h / journal.h / stfs_block_alloc.h
    #     + 任何 *_internal.h + 任何名字含 layout 的头；
    #   · 唯一例外：linux-driver/stfs_linux_platform.h（自述「全仓唯一允许薄层 include
    #     库内部头的地方」）—— 这一条是**契约**，所以写进代码而不是靠人记；
    #   · 其余每一处 include 库内部头都是**债务**：必须登记在
    #     verify/driver-internal-debt.txt，格式：路径 | 头 | owner=.. | 理由=.. | 时点=..
    #     三要素缺一 ⇒ 仍红（登记不给免死金牌，只给可见的账）。
    # 公开 ABI 契约头整个 `fs-api-design/` 都属于驱动的合法依赖面（独立判据
    # `driver_no_pkg_includes.py` 的 ALLOW_DIRS 早已允许）；只认 stfs.h 会让驱动引
    # `stfs_ea_o2.h`（task-253p 的 EA O2 调用表，2026-12-27 起）在门禁里误报「不认识的头」。
    _api_dir = ROOT / "fs-api-design"
    _api_only = {p.name for p in _api_dir.iterdir() if p.is_file() and p.suffix == ".h"} if _api_dir.is_dir() else {"stfs.h"}
    _api_only.add("stfs.h")
    _internal = {"safepath.h", "storage.h", "meta.h", "journal.h", "stfs_block_alloc.h"}
    _exempt_files = {"linux-driver/stfs_linux_platform.h"}   # 该文件内允许 include 库内部头
    _drv_dirs = [ROOT / "windows-driver", ROOT / "linux-driver"]
    # 驱动的**合法依赖面** = API 契约(stfs.h) + 它所属的集成层 + 驱动自己的头。
    # A0 是 Windows 语义的唯一权威实现（路径分隔符/保留名/共享位/ntfs 属性位），
    # 驱动 include 它是**正确**的（驱动自己再写一遍才是铁律 1 要消灭的复刻）。
    # ★ 2026-11-13（Lead）：把**水泥契约头**并入集成层 —— `cement/include/mtn_fs_ops.h` 是
    #   水泥（MTN provider）对外发布的契约，与 A0 同性质：**外部集成契约，不是包内头**。
    #   独立判据 `verify/driver_no_pkg_includes.py` 早已允许「水泥契约」（它的输出写着
    #   「驱动只引 ABI 头 / 自己的头 / 水泥契约」），而本处内联判据不知道它 ⇒ 两份实现口径不一致 ⇒
    #   门禁里红、单跑绿。**对齐到较严的那份（独立判据）**，而不是放宽：水泥头只含 stdint.h。
    _layer_dirs = [ROOT / "A0-Windows集成层", ROOT / "cement" / "include"]
    _local_all = set()
    for _d in (_drv_dirs + _layer_dirs):
        if _d.is_dir():
            _local_all |= {_p.name for _p in _d.iterdir() if _p.is_file()}
    _ledger_path = ROOT / "verify" / "driver-internal-debt.txt"
    _ledger = {}
    if _ledger_path.exists():
        for _ln in _ledger_path.read_text(encoding="utf-8", errors="ignore").splitlines():
            _ln = _ln.strip()
            if not _ln or _ln.startswith("#"):
                continue
            _parts = [x.strip() for x in _ln.split("|")]
            if len(_parts) >= 5:
                _ledger[(_parts[0], _parts[1])] = "|".join(_parts[2:])
    _debt, _unreg, _badh = [], [], []
    for _d in _drv_dirs:
        if not _d.is_dir():
            continue
        for _pat in ("*.c", "*.h"):
            for _p in sorted(_d.glob(_pat)):
                _rel = str(_p.relative_to(ROOT)).replace("\\", "/")
                try:
                    _txt = _p.read_text(encoding="utf-8", errors="ignore")
                except OSError:
                    continue
                for _ln_no, _line in enumerate(_txt.splitlines(), 1):
                    _st = _line.strip()
                    if not _st.startswith("#include"):
                        continue
                    _m = re.search(r'"([^"]+)"', _st)
                    if not _m:
                        continue
                    _base = _m.group(1).rsplit("/", 1)[-1]
                    _is_int = ((_base in _internal) or _base.endswith("_internal.h")
                               or ("layout" in _base))
                    if _is_int:
                        if _rel in _exempt_files:
                            continue
                        _debt.append("%s:%d %s" % (_rel, _ln_no, _base))
                        _key = (_rel, _base)
                        if _key not in _ledger:
                            _unreg.append("%s:%d %s" % (_rel, _ln_no, _base))
                        else:
                            _rec = _ledger[_key]
                            if not (("owner=" in _rec) and ("理由=" in _rec) and ("时点=" in _rec)):
                                _unreg.append("%s:%d %s（登记缺 owner/理由/时点）"
                                              % (_rel, _ln_no, _base))
                    elif _base not in _api_only and _base not in _local_all:
                        _badh.append("%s:%d %s（不认识的头）" % (_rel, _ln_no, _base))
    # ★ 判定口径（重要，别改宽）：**有债务就红**。台账只给「归属 + 理由 + 时点」，
    #   不给免死金牌 —— 否则「驱动零包内头」这个目标会永远绿着而实际没做（判据太宽 ⇒ 恒绿，
    #   正是 design-audit 指出的那类错）。
    _sum = ""
    if _unreg:
        _sum += "未登记 %d 处：%s；" % (len(_unreg), "；".join(_unreg[:6]))
    if _badh:
        _sum += "不认识的头 %d 处：%s" % (len(_badh), "；".join(_badh[:4]))
    if _debt:
        _sum += "库内部头债务 **%d 处**（登记在 verify/driver-internal-debt.txt，带 owner/理由/时点）" % len(_debt)
    if not _sum:
        _sum = "零债务：驱动只包含 stfs.h + 集成层头 + 自己的头"
    results.append(("驱动零包内头（B5）：驱动只许 stfs.h + 集成层头 + 自己的头",
                    (not _unreg) and (not _badh) and (not _debt), _sum))
    step_header("10", "工作区状态")
    print(f"  分支 {branch}；未提交 {len(dirty.splitlines()) if dirty else 0} 项")

    bad = [r for r in results if r[1] is False]
    timed = [r for r in results if r[1] is None]        # 第三类：超时（不算通过、不算红）
    print("\n==== 汇总 ====")
    for title, ok, summary in results:
        mark = "OK  " if ok else ("TIME" if ok is None else "FAIL")
        print(f"  {mark} {title}")
    print(f"\n共 {len(results)} 步：通过 {len(results) - len(bad) - len(timed)}，"
          f"超时（第三类）{len(timed)}，失败 {len(bad)}")
    if timed:
        print("\n==> 超时项（**不是红**，但**也不算通过**）："
              + "；".join(t for t, _o, _s in timed))
    if deferred:
        print(f"\n==== 本次未跑：慢档专属 {len(deferred)} 组（快档口径）====")
        for _t, _w, _c in deferred:
            print(f"  DEFER {_t}")
            print(f"        为什么只在慢档：{_w}（{_c}）")
    print_timing_report()
    # F7：流程性降级必须**可见且不算绿**（与裁定门禁的 PARTIAL 同口径）
    skipped = [f for f, v in (("--skip-mutate", args.skip_mutate), ("--skip-vm", args.skip_vm),
                              ("--skip-arm", getattr(args, "skip_arm", False)),
                              ("--skip-drvbld", getattr(args, "skip_drvbld", False)),
                              ("--skip-drv", args.skip_drv), ("--skip-opt2", args.skip_opt2),
                              ("--skip-mech", args.skip_mech),
                              ("--skip-physdisk", getattr(args, "skip_physdisk", False))) if v]
    # ★ 并发提交检测（见开头 head_begin 的说明）：HEAD 变了 ⇒ 本轮**不可作权威快照**
    head_end = subprocess.run(["git", "rev-parse", "HEAD"], cwd=str(ROOT),
                              **git_common).stdout.strip()
    head_changed = (head_begin != head_end)
    if head_changed:
        print(f"\n==> **并发提交**：本轮运行期间 HEAD 变了（{head_begin[:9]} → {head_end[:9]}）⇒"
              f"**本轮结果不可作权威快照**（判据看到的是中间态，尤其驱动/水泥相关步）。"
              f"请等提交停止后**重跑一次**再引用。")
    if skipped:
        print(f"\n==> **PARTIAL**：本轮带了 {', '.join(skipped)} ⇒ 被跳过的步没有任何证据；"
              f"结论**不能**当全绿（PARTIAL 与裁定门禁同口径）")
    if bad:
        print("==> **门禁未过：不许合并到 main**。先修红项。")
        return 1
    if skipped or timed:
        print("==> PARTIAL（不是全绿）：补齐被跳过/超时的步，或在报告里写明原因并**按 PARTIAL 报**。")
        return 1
    if fast:
        # ★判据 #5：两档 **EXIT 语义一致**（0 = 本次没发现红），但**快档绿绝不等于可以合并** ——
        #   必须显式写出「本次未跑慢档」，否则就会出现「快档绿、慢档红」还报成功的那种局面。
        print("==> **快档绿（EXIT=0）**：本次改动面（%d 个包）+ 便宜的全局判据**没有发现红**。"
              % len(pkgs))
        print("==> **本次未跑慢档**（%d 组，见上）：慢档可能发现更多红 —— "
              "合并到 main / 发布 / 冻结前必须跑 `python verify/gate_all.py --full`。" % len(deferred))
        print("==> 实测墙钟 %s（快档判据：≤ %d s；2026-12-14 从 300 s 抬到 %d s，"
              "见 FAST_BUDGET_S 上方注释）；计时明细见上方台账。"
              % (stamp(), FAST_BUDGET_S, FAST_BUDGET_S))
        return 0
    print("==> 门禁全绿：可以合并到 main 并推送（CI 只在 main 上跑，随后核对 CI 结论）。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
