#!/usr/bin/env python3
"""gate_all.py —— 批次门禁：**合并到 main 之前必须全绿**的东西，串成一条命令。

为什么要有它：主分支（`main`）要求**稳态**——只接收通过门禁的合并。
门禁散在好几条命令里时，人（或 AI 流）容易只跑其中一条就宣布"绿了"。
把它机械化成一条命令 + 一张汇总表，是"不许静默跳过"的落地面。

顺序（**任一步红即继续跑完以出完整汇总，但退出码非 0**）：

  1. `check_deps.py --link-smoke`   跨包权属封口 A~F（含合并链接冒烟与自检）
     `header_coexist.py`            公开头**共存**矩阵（两两同 TU 能否编译）
                                    —— 查的是"词汇表有没有分叉"，与权属封口互补
     `ktbl_members.py`             内核子表 NULL 校验单 ↔ stfs.h 成员表（手抄单会漏，
                                    漏一个 = 用到了但没验 = 空指针 BSOD）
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
     + 十四个 **mandatory 回归**（写死仓内路径、必须运行、缺失/非零/超时一律红、
       **`--skip-mech` 也跳不过**）：selftest_driver_bootstrap.ps1 / selftest_driver_io.py --self-test /
       selftest_driver_diag.py --self-test / run_slice_test.py（CREATE+lifetime）/
       selftest_driver_pnp.py --self-test / selftest_format_provider.py / test_hmp_query.py /
       test_host_debug_evidence.py / host_selftest.py / legacy_width_guard.py --self-test
 10. 工作区状态提示                   分支名 / 未提交改动（提醒别把脏树当稳态）

用法：
    python verify/gate_all.py                 # 全跑（推荐，串行）
    python verify/gate_all.py --skip-vm       # 没有 QEMU/OVMF 时（**要明说**，不许默认跳过）
    python verify/gate_all.py --skip-mutate
    python verify/gate_all.py --skip-opt2     # 跳过 -O2 对照步（**须在报告里写明原因**）
    python verify/gate_all.py --only 50       # 只跑 50 的包级两项 + 全局（调试用）
    python verify/gate_all.py --only-mech     # 只跑 [9/10] 机制 roster 步（取证/调试用）
    python verify/gate_all.py --selftest-bootstrap-verdict
                                              # 只跑 B6 自举面那一步的**判据离线自测**（零 PowerShell）
python verify/gate_all.py --only-drv      # 只跑 B6 驱动薄层端到端步（取证/调试用）
python verify/gate_all.py --skip-drv      # 跳过 B6 驱动薄层端到端（**须在报告里写明原因**，不许默认跳过）
    python verify/gate_all.py --skip-mech     # 跳过 [9/10]（**须在报告里写明原因**，不许默认跳过）

⚠️ **串行**：同一工作区并发构建会产生假红（WinError 5/145、zig UnableToWriteArchive）。
   本脚本自身不并发；**同时不要另开别的构建**。
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent          # stoa-impl
PY = sys.executable
# Windows 控制台默认 GBK：打印中文/替换字符会 UnicodeEncodeError 直接崩掉门禁本身
# （踩过两次：git 输出解码、以及本行的 print）。统一把输出流设为 UTF-8 + replace。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
# 与 run_all.py 完全一致（见该文件同名常量）：数字双位前缀，或 A0/B0/C0
PKG_DIR_RE = re.compile(r"^(?:\d{2}|[A-D]0)-")

# ---- 门禁 mandatory 回归（十四个固定仓内脚本；缺失 / 非零 / 超时一律红）----
# 见 mandatory_regressions()：bootstrap、driver I/O 故障回归、深诊断表回归、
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


def run(title: str, args: list[str], cwd: Path = ROOT, tail: int = 25,
        timeout: float | None = None) -> tuple[str, bool | None, str]:
    """跑一条命令；返回 (标题, 是否成功, 摘要)。失败时给出尾部输出以便定位。

    **三态**（维护者 2026-11-13 裁定）：`True` 绿 / `False` 红 / **`None` = 超时（第三类）**。
    超时**不算通过**、也**不算红**：它只说明"这一步在本机跑不完"，不说明被测代码错。
    判词必须这么写，否则下一个人会把"跑不完"当成"产品坏了"去改错方向。
    """
    t0 = time.monotonic()
    try:
        proc = subprocess.run([PY, *args], cwd=str(cwd), capture_output=True, text=True,
                              encoding="utf-8", errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired:
        dt = time.monotonic() - t0
        summary = (f"{dt:5.1f}s  **超时（不是红）** —— 本项实测 n=1000 约 8–15 min，"
                   f"超时不等于被测代码错")
        print(f"  TIME {title:<46} {summary}")
        return title, None, summary
    dt = time.monotonic() - t0
    ok = proc.returncode == 0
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

    为什么需要（维护者 2026-11-18）：`task-10` 让 21 条用户态可达性判据从"移交"改回**实测**，
    而当前 0x7F/存在性缺口下它们必然全红。如果直接拿 rc 当门禁条件，`driver_e2e` 会**天天红**，
    "新的红"就淹没在旧红里 —— 那是**用"如实"换掉了"有牙"**。

    口径（两条同时成立）：
      ① **读数永远在**：report.json 里 21 条 + 2 条目标判据原样、可追溯、带相位；
      ② **门禁仍有牙**：基线内的红**打印但不算回归**；**基线之外的红 ⇒ 失败**。
    基线每一条都必须写 `why` + `clears_when`（`verify/baseline_driver_e2e.json`）。
    """
    rep = ROOT / "verify" / ".driver-e2e-report"
    shutil.rmtree(rep, ignore_errors=True)
    # ★2026-12-01（装置超时治理，第 8 项）：必须给这条**装置级**超时。
    #   起因：gate_all 对 driver_e2e 从不传 timeout ⇒ 客机一卡就独占整条门禁 61.7 分钟，
    #   而"卡住"与"慢"外观一致，现场只能靠人看着杀进程。
    #   现在两层兜底：① 步骤内部见到客机退出/零请求会自己提前结束（见 driver_e2e.py wait_post）；
    #                   ② 这里再给一道 4200 s 的硬闸，超时归"第三类"（不是红，也不写成绿）。
    title, ok, summary = run("driver_e2e.py", ["verify/driver_e2e.py", "--report-dir",
                                               str(rep)], tail=40, timeout=4200)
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


def packages() -> list[str]:
    """与 `run_all.py` **同一套包发现规则**（`^(?:\\d{2}|[A-D]0)-`）——它含 `A0`/`B0`/`C0`/`D0`。

    为什么必须对齐：曾出现 `gate_all` 只认数字前缀 ⇒ **`B0` 不会被门禁构建**，
    而 `run_all` 会构建它；两处口径不一致会让"门禁全绿"名不副实。
    """
    return sorted(p.name for p in ROOT.iterdir()
                  if p.is_dir() and PKG_DIR_RE.match(p.name) and (p / "build.py").exists())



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
    try:
        p = subprocess.run(cmd, cwd=str(root), capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=600)
        # 与 selftest_physdisk 同一处置（2026-10-01 实测）：极端 AV/AMSI 状态下 -Command
        # 路径可能被拦；只有"rc≠0 且零输出"时才退回 -File（换一条官方调用路径，不做任何规避）。
        if p.returncode != 0 and not ((p.stdout or "") + (p.stderr or "")).strip():
            p = subprocess.run([exe, "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                                "-File", str(ps1)], cwd=str(root), capture_output=True, text=True,
                               encoding="utf-8", errors="replace", timeout=600)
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
        return title, False, "脚本缺失"
    t0 = time.monotonic()
    try:
        r = subprocess.run([PY, rel, *argv], cwd=str(root), capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired:
        print(f"  FAIL {title:<46} 超时 {timeout} s ⇒ 红")
        return title, False, f"超时 {timeout} s"
    dt = time.monotonic() - t0
    out = (r.stdout or "") + (r.stderr or "")
    missing = [m for m in must if m not in out]
    banned = [m for m in must_not if m in out]
    unmet = [rx for rx in must_re if not re.search(rx, out)]
    ok = r.returncode == 0 and not missing and not banned and not unmet
    why = f"rc={r.returncode}"
    if missing:
        why += " 缺证据=%r（该模式没真执行到）" % missing[0]
    if banned:
        why += " 出现禁用标记=%r（自证被跳过/未真跑）" % banned[0]
    if unmet:
        why += " 未满足正则=%r（数量不自洽，如变异没全中）" % unmet[0]
    print(f"  {'OK  ' if ok else 'FAIL'} {title:<46} {dt:5.1f}s  {why}")
    if not ok:
        for ln in [x for x in out.splitlines() if x.strip()][-20:]:
            print(f"       {ln}")
    return title, ok, f"{dt:5.1f}s {why}"


def mandatory_regressions(root: Path) -> list[tuple[str, bool, str]]:
    """门禁的**十四个固定 mandatory 回归**（仓内路径写死；缺失/非零/超时一律红）。

    为什么独立于 [9/10] 的 roster：`--skip-mech` 的典型理由是"无真盘 / 无 QEMU / 非 Windows"，
    而这十四个只要 Python + pwsh + zig 就能跑 ⇒ 跳过 roster **不许**连带跳过它们，
    否则"必须成功"就退化成"可选用"。也不做能力探测、不接受环境变量换成别处的脚本。
    """
    return [
        bootstrap_selftest_step(root),
        mandatory_step(root, "verify/selftest_driver_io.py", ["--self-test"],
                       "selftest_driver_io.py --self-test（B6 驱动 I/O 故障回归）",
                       ("[result] checks=", "[self-test] OK"), 900,
                       must_not=("[self-test] SKIP",)),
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
                        "SUMMARY slice_cleanup verdict=PASS"), 600,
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
                                r"checks=[1-9][0-9]* failed=0\r?$")),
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
        # ★2026-11-13：**调用方的出参数组契约**（多档位 + 哨兵 + 负对照）。
        #   起因：`stfs_journal_payload_link_append_chain` 的 `out_slot` 是数组，
        #   调用方只给一个 u32 ⇒ 被调方回填时写穿调用方帧（-O0 / 从 main 调都会侥幸通过，
        #   加删无关局部变量还能"翻面"）。静态 lint 判不了"指针后面有没有 count 个元素"，
        #   只有多档位 + 哨兵 + 负对照抓得住。口径与扩展三步见 `verify/GATE-ROSTER.md` 24 号。
        mandatory_step(root, "verify/array_out_contract.py", ["--self-test"],
                       "array_out_contract.py --self-test（出参数组判据有牙）",
                       ("[result] self-test=OK",), 1800,
                       must_not=("[result] self-test=FAIL",)),
        mandatory_step(root, "verify/array_out_contract.py", [],
                       "array_out_contract.py（出参数组契约：-O0/-O1/-O2 + 哨兵）",
                       ("[pos]", "[neg]", "[result] levels=3/3 failed=0",
                        "ARRAY_OUT_CONTRACT: PASS"), 3600,
                       must_not=("ARRAY_OUT_CONTRACT: FAIL",)),
    ]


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
    #     为什么需要（维护者 2026-10-11）：链化落地后闸门里**没有任何一步**覆盖这条能力 ⇒
    #     闸门对它是**盲的** ✗：链化一旦回归，61 步照样全绿 ✗。本步补这个盲区。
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
    #     为什么需要（维护者 2026-10-11）：B2 落地后闸门里**没有任何一步**覆盖「多文件并包」这条
    #     能力 ⇒ 闸门对它是**盲的** ✗（收纳一旦回归，前面所有步照样全绿 ✗）。
    #     自检（--self-test）逐条注入六条负对照并**期望必红** ⇒ 证明判据不是恒真式 ✓。
    #     观测纪律：一切观测一律 `--pack off`（`--pack on` 只要开-关一个文件就触发收纳 = 改介质）。
    runpy("pack_e2e --self-test（六条负对照有牙）", ["verify/pack_e2e.py", "--self-test"], tail=12)
    # **timeout=900**（维护者 2026-11-13 批准；实测曲线见 GATE-ROSTER §2.8）：
    # `--members 1000` 在本机约 8–15 min（10→42.7s / 30→45.6s / 100→54.3s / 300→97.9s，超线性）。
    # **不许**改成 `--members 100` 换绿 —— 那会把"全量门禁"变成"抽样门禁"。
    runpy("pack_e2e.py（B2 小文件合并：1000 成员往返 + 收益 + 对称）",
          # 超时预算按**实测**给：1000 成员在 维护者 机实测 16.5 min（990 s），原 900 s 只差 10% 就红。
          # 这不是产品问题（同一次跑 失败 0 项），是预算没按实测校准 ⇒ 抬到 1800 s（实测的 ~1.8 倍）。
          ["verify/pack_e2e.py", "--members", "1000"], tail=25, timeout=1800)
    # ③ 对抗性挑刺（真镜像上找茬）。
    runpy("adversarial_e2e.py（对抗性挑刺）", ["verify/adversarial_e2e.py"], tail=30)
    # ③d B6 多系统库产物（一块对一库、多系统同库）：独立解析 ar 归档 + 唯一源清单 + zig ar t 交叉验证。
    #     为什么需要（维护者 2026-10-15）：B6 已把多系统同库落进构建面（[4b/6] + lib_targets），
    #     但闸门对此**一步都没有** ⇒ 库产物一旦回归（漏目标 / 装错平台对象 / 名字对而内容错），
    #     前面所有步照样全绿 ✗。本步补这个盲区。自检（--self-test）现场造 COFF/ELF 夹具并逐条注入
    #     六条负对照、**期望必红** ⇒ 证明判据不是恒真式 ✓。
    #     排 ③ 之后：本步极轻（只解析归档、不构建、不写介质），不影响 100 ms 预算判据。
    runpy("lib_e2e --self-test（七条负对照有牙）", ["verify/lib_e2e.py", "--self-test"], tail=16)
    runpy("lib_e2e.py（12 包 × 3 目标多系统库产物）", ["verify/lib_e2e.py"], tail=30)
    # ④ S2 discard 接线取证（离线：RAM 设备 + 文件镜像；先构建再跑）。
    b = subprocess.run([py, "tools/build_d0_discard_probe.py"], cwd=str(root),
                       capture_output=True, text=True, encoding="utf-8", errors="replace")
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
            p = subprocess.run([str(exe)], cwd=str(root), capture_output=True, text=True,
                               encoding="utf-8", errors="replace")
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
    b = subprocess.run([py, "tools/build_api_write_probe.py"], cwd=str(root),
                       capture_output=True, text=True, encoding="utf-8", errors="replace")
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
            img = root.parent / "vm" / "api_write_probe.img"
            p = subprocess.run([str(exe), "--image", str(img)], cwd=str(root), capture_output=True,
                               text=True, encoding="utf-8", errors="replace")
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
        p = subprocess.run(cmd, cwd=str(root), capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        if p.returncode != 0 and not ((p.stdout or "") + (p.stderr or "")).strip():
            p = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass",
                                "-File", str(ps1)], cwd=str(root), capture_output=True,
                               text=True, encoding="utf-8", errors="replace")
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
    return out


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
                    help="**离线**自测 B6 自举面这一步的判据口径（零 PowerShell、零磁盘、零 VM）")
    ap.add_argument("--skip-drv", action="store_true",
                    help="跳过 B6 驱动薄层端到端（**须在报告里写明原因**；不许默认跳过）")
    ap.add_argument("--only-drv", action="store_true",
                    help="只跑 B6 驱动薄层端到端步（取证/调试用；正式门禁仍全跑）")
    args = ap.parse_args()

    # ★2026-10-26：新接进来的 B6 自举面判据**先自证有牙**（零 PowerShell / 零磁盘 / 零 VM）。
    #   没有这一层，"判据口径被改松"（例如只看 rc、或漏判汇总行缺失）本身不会被任何人发现。
    if args.selftest_bootstrap_verdict:
        return selftest_bootstrap_verdict()

    # 注意：git 输出含中文路径 ⇒ 必须显式 utf-8；否则 Windows 控制台默认 GBK 会解码崩溃
    # （踩过：`UnicodeDecodeError: gbk ...` 后 `.stdout` 变 None ⇒ AttributeError）。
    git_common = dict(capture_output=True, text=True, encoding="utf-8", errors="replace")
    branch = subprocess.run(["git", "branch", "--show-current"], cwd=str(ROOT),
                            **git_common).stdout.strip()
    # ★ 2026-11-13（维护者）：**并发提交检测**。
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
        print("（--only-mech：只跑 [9/10] 机制 roster 步 + 十四个 mandatory 回归）")
        results.extend(mandatory_regressions(ROOT))
        results.extend(mech_step(PY, ROOT, args.skip_physdisk))
        bad0 = [r for r in results if not r[1]]
        print("\n==== 汇总（--only-mech）====")
        for title, ok, summary in results:
            print(f"  {'OK  ' if ok else 'FAIL'} {title}  {summary}")
        return 1 if bad0 else 0
    print("[1/10] 跨包权属封口")
    results.append(run("check_deps --link-smoke", ["verify/check_deps.py", "--link-smoke"]))
    # 公开头**共存**矩阵：`check_deps` 查的是"谁能 include 谁"（依赖方向、公开面），
    # 它看不见"两个公开头各自定义了同名类型"这种**词汇表分叉**——
    # 2026-09-26 真机接线时正是它把 30/60/70 放进同一个 TU 才暴出来的（见 COORDINATION §7 · D-70）。
    results.append(run("header_coexist", ["verify/header_coexist.py"], tail=30))
    # 内核子表**NULL 校验单**与 stfs.h 成员表对不对得上（BSOD 级，不是风格）：
    #   驱动挂载时 fail-closed 验 38 个成员，那份单子是手抄的；尺寸断言挡不住「尺寸对了但单子漏了」。
    #   判据双向 + 自带负对照（删一行 / 改小 EXPECTED 都必须红）。
    results.append(run("ktbl_members", ["verify/ktbl_members.py"], tail=20))
    # **B5 的机械判据**：驱动不得 include 任何包内头（以前只活在交付叙述里，会悄悄回潮）。
    #   按「include 落点是否在包目录」判，而不是按文件名 —— 判的是"你有没有伸手进某个包"。
    results.append(run("driver_no_pkg_includes", ["verify/driver_no_pkg_includes.py"], tail=12))

    print("[2/10] 机械质量扫描（先自检：检测器有没有牙）")
    results.append(run("quality_scan --self-test", ["verify/quality_scan.py", "--self-test"]))
    results.append(run("quality_scan", ["verify/quality_scan.py"], tail=30))
    # freestanding 判据自检：UEFI 源不得含系统头（CI #54 的教训：本地能过、Linux 必红）
    results.append(run("self_test_freestanding", ["verify/self_test_freestanding.py"]))
    # 铁则 §17（API ↔ 实现 双向完备）：先自检判据有牙，再正式判定。
    # 规范本体见 meta 仓 `10-公共约定.md` §17；缺口登记表见 `verify/api-coverage.md`。
    results.append(run("api_coverage --self-test", ["verify/api_coverage.py", "--self-test"]))
    results.append(run("api_coverage", ["verify/api_coverage.py"], tail=30))
    # 生产消费者（铁则 §17 补充面）：公开 API 有没有**真实调用者** —— 先自检有牙，再判棘轮。
    # 规范依据：交底 L1103「完成＝生产路径可达 + 真实消费者 + 闸门真的执行到它」；同类案 C-44（05 零生产消费者）。
    results.append(run("wired_consumer --self-test", ["verify/wired_consumer.py", "--self-test"]))
    results.append(run("wired_consumer", ["verify/wired_consumer.py"], tail=20))
    # **第三层覆盖网**（T19 结构性发现）：`api_coverage` 只罩 `stfs.h` 的操作码 + 函数表成员，
    # 各包公开头的函数（实测 454 个）完全在网外。本步补上「声明↔定义↔消费者」三档判据：
    # A 声明无定义 ⇒ 红（铁律「API 不能指空实现」）；B 零消费者 ⇒ 必须在 wired-baseline.txt；
    # C 仅包内引用 ⇒ 必须在 header-surface-internal.txt 且写明理由。
    results.append(run("header_surface --self-test（判据有牙）",
                       ["verify/header_surface.py", "--self-test"]))
    results.append(run("header_surface（第三层覆盖网）", ["verify/header_surface.py"], tail=20))
    # 判据②d 取证锚点可验（维护者 2026-11-11 裁定；归属包根 / 仓库根 / 全仓唯一文件名 三路解析）
    results.append(run("anchor_check --self-test（判据有牙）",
                       ["verify/anchor_check.py", "--self-test"]))
    results.append(run("anchor_check（取证锚点可验）", ["verify/anchor_check.py"], tail=20))
    # 8 条设计裁定的机械判据（维护者 2026-11-12；fail-closed：找不到证据 = 红，不是跳过）
    results.append(run("ruling_gates --self-test（8 条负对照）",
                       ["verify/ruling_gates.py", "--self-test"]))
    results.append(run("ruling_gates（9 条裁定；PARTIAL 计入非绿）", ["verify/ruling_gates.py"], tail=20))
    # 7 个"有执行、无编制"的静态检查（维护者 2026-11-12 T41：逐条二选一 ⇒ 七条全选"接进"）。
    # 它们此前从来没进过任何门禁。实测 6 绿 1 红；红的那条是 check_no_hardcoded_names ——
    # 它扫了 handoff/ 的证据 json（语料里混进不该算证据的东西），收窄语料后转绿。
    results.append(run("check_comment_hazards", ["verify/check_comment_hazards.py"], tail=10))
    results.append(run("check_memcpy_bounds", ["verify/check_memcpy_bounds.py"], tail=10))
    results.append(run("check_no_hardcoded_names", ["verify/check_no_hardcoded_names.py"], tail=10))
    results.append(run("check_ternary_same_literals", ["verify/check_ternary_same_literals.py"], tail=10))
    results.append(run("check_void_close", ["verify/check_void_close.py"], tail=10))
    results.append(run("check_vol_release_single_exit", ["verify/check_vol_release_single_exit.py"], tail=10))
    # 「判据存在但没人跑」的普查（维护者 2026-11-12 任务 C）
    results.append(run("orphan_criteria --self-test（判据有牙）",
                       ["verify/orphan_criteria.py", "--self-test"]))
    results.append(run("orphan_criteria（孤儿判据普查）", ["verify/orphan_criteria.py"], tail=20))
    # 孤儿普查点出来的两条**真孤儿**（2026-11-12 verify）：它们一直有牙、却没人跑 ——
    # 「有判据没人跑」比没有判据更坏（orphan_criteria 的立论），所以直接接进门禁。
    #  · agent_lint：verify/*.ps1 的静态体检（4/4 条自检），当前 4/4 通过；
    #  · gen_surface_owners --check：**内部面台账不许漂**（新增/消失都必须有人确认）。
    #    注意口径：它只认"这一行在不在台账里"，**填理由不能让这条变绿**。
    results.append(run("agent_lint --self-test（判据有牙）",
                       ["verify/agent_lint.py", "--self-test"], tail=10))
    results.append(run("surface 台账不漂（--check）",
                       ["verify/gen_surface_owners.py", "--check"], tail=6))
    # 「临时目录必须走 verify/_tmpdir.py」的机器判据（维护者 2026-11-12 定：统一改只是一次性清理，
    # 必须有判据把"这一类"表达出来，否则下次有人新写一个又漏）。
    # 背景：`tempfile` 的 `mkdtemp/TemporaryDirectory` 在 Windows 用 `os.mkdir(p,0o700)`，
    # 受限令牌下 0700 目录连子文件都建不出 ⇒ 自检崩成 traceback —— **崩 ≠ 红**。
    results.append(run("check_selftest_tmp --self-test（判据有牙）",
                       ["verify/check_selftest_tmp.py", "--self-test"], tail=10))
    results.append(run("临时目录口径（只许 verify/_tmpdir.py）",
                       ["verify/check_selftest_tmp.py"], tail=10))
    # 「整份回写不许静默截断」（维护者 2026-11-13 任务安排，起因是我自己把 6527 行写成 1047 行）：
    # **不是手滑，是工具形状**（读有上限、写没上限，两边都不报错）⇒ 必须由判据守。
    # 自检里造真截断（一次读 2000 行写回）必须被抓；普查范围按 维护者 原话 = `verify/*.py`。
    results.append(run("check_rewrite_integrity --self-test（判据有牙）",
                       ["verify/check_rewrite_integrity.py", "--self-test"], tail=10))
    results.append(run("整份回写完整性（verify/ 回写点必须走 _rewrite）",
                       ["verify/check_rewrite_integrity.py"], tail=10))
    # 「我这一跑测的是哪份代码」—— 预编译工具必须比它链接的每个源都新（维护者 2026-11-13）。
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
    # 三条"有执行、无编制"的判据接入（维护者 2026-11-12：全部接进，不留第三种状态）
    #  · selftest_no_hardcoded_names.py = check_no_hardcoded_names.py 的**自检**（rc=0）；
    #  · selftest_driver_share.py = **R8-L1 的牙**（4096 例 share 矩阵）：106 项 0 失败，
    #    但它的 3 条 [wire] 静态检查仍红（驱动还没迁到 dir_remove_subject / split limits / D43）
    #    ⇒ 这条红是**如实的**，不许为了变绿而放宽；
    #  · test_header_change_rebuild.py 会**改写源码头再还原**（已加备份脏标记 + 开跑自愈，
    #    防"工具把仓库弄脏"——硬杀后下次启动会先还原）。
    results.append(run("selftest_no_hardcoded_names（判据自检）",
                       ["verify/selftest_no_hardcoded_names.py"], tail=10))
    results.append(run("selftest_driver_share（R8-L1 share 矩阵）",
                       ["verify/selftest_driver_share.py"], tail=20))
    results.append(run("test_header_change_rebuild（改头重建）",
                       ["tools/test_header_change_rebuild.py"], tail=15))
    # **释放路径双向闸门**（lib-80-90-d0 交付，维护者 2026-11-12 派 verify 接一行）：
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

    print("[3/10] 逐包构建与验收（历史默认档）")
    pkgs = packages()
    if args.only:
        pkgs = [p for p in pkgs if p.startswith(args.only)]
    for pkg in pkgs:
        results.append(run(f"{pkg} build.py", [f"{pkg}/build.py"], tail=30))

    print("[4/10] 逐包 **-O2 对照**构建与验收（同一套判据；**不翻默认档**）")
    if args.skip_opt2:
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

    print("[5/10] 逐包冻结前核验")
    for pkg in pkgs:
        script = ROOT / pkg / "verify_freeze.py"
        if not script.exists():
            print(f"  --   {pkg} verify_freeze.py{'':<28}(无此脚本，跳过)")
            continue
        proc = subprocess.run([PY, f"{pkg}/verify_freeze.py"], cwd=str(ROOT), capture_output=True,
                              text=True, encoding="utf-8", errors="replace")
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
                continue
        lines = [ln for ln in out.splitlines() if ln.strip()]
        print(f"  {'OK  ' if ok else 'FAIL'} {pkg} verify_freeze.py{'':<26} "
              f"{lines[-1].strip() if lines else '(无输出)'}")
        if not ok:
            for ln in lines[-25:]:
                print(f"       {ln}")
        results.append((f"{pkg} verify_freeze.py", ok, lines[-1].strip() if lines else ""))

    print("[6/10] 全仓聚合（前置 + 逐包 + 合练 + L1）")
    results.append(run("run_all.py", ["verify/run_all.py"], tail=30))

    print("[7/10] 定向变异（用例有没有牙）")
    if args.skip_mutate:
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

    print("[8/10] 真固件冒烟（QEMU + OVMF）+ aarch64 弱内存序载体")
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
        # **已知债务基线**（维护者 2026-11-18）：21 条用户态可达性判据现在是**如实红**（卷没被 Windows 认领），
        # 若直接拿 rc 当门禁条件，`driver_e2e` 会天天红 ⇒ 新的红就没人看得见（"用如实换掉有牙"）。
        # 口径：跑完读 report.json，只对**清单之外的新红**判失败；清单内的红**照旧打印、照旧显眼**。
        results.append(driver_e2e_step())
        # 驱动镜像的**内核可加载形状**判据（维护者 2026-11-12 裁定：接在 --skip-drv 之后那一步）。
        # 为什么放这里而不是无条件跑：它的前置就是"drvbuild 产出了 stfs.sys"，
        # 而 `--skip-drv` 正是"这次没有底座/没有驱动构建"的显式声明 —— 声明了就不该假装验过。
        # 前置缺失时 drv_image 自己**报红**（fail-closed），不静默跳过。
        results.append(run("drv_image --selftest（判据有牙）",
                           ["verify/drv_image.py", "--selftest"], tail=10))
        results.append(run("drv_image（驱动镜像可加载形状）",
                           ["verify/drv_image.py"], tail=20))

    print("[9/10] 工具面 / 真盘安全面（机制 roster；台账 verify/GATE-ROSTER.md）")
    # ★十四个 mandatory 回归（bootstrap / driver I/O / 深诊断表 / CREATE+LIFETIME+CLEANUP 切片 /
    #   PnP+VPB 交接切片 / 系统格式引擎 / HMP 帧界 / 宿主调试开关与 argv 证据 /
    #   宿主判定器 / B7 guard 自检）：写死在仓内、必须运行、缺失/非零/超时一律红。
    #   它们放在 if/elif **之外** —— `--skip-mech` 只跳 roster，不许连带跳过这十四个。
    results.extend(mandatory_regressions(ROOT))
    if args.skip_mech:
        print("  --   已按 --skip-mech 跳过 roster（**须在报告里写明原因**；十四个 mandatory 回归不受影响）")
    elif args.only_mech:
        results.extend(mech_step(PY, ROOT, args.skip_physdisk))
    else:
        results.extend(mech_step(PY, ROOT, args.skip_physdisk))

    print("[9.5/10] 非标准机制门禁（D1：驱动不得做任何分区类型应答改写）")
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
    _api_only = {"stfs.h"}
    _internal = {"safepath.h", "storage.h", "meta.h", "journal.h", "stfs_block_alloc.h"}
    _exempt_files = {"linux-driver/stfs_linux_platform.h"}   # 该文件内允许 include 库内部头
    _drv_dirs = [ROOT / "windows-driver", ROOT / "linux-driver"]
    # 驱动的**合法依赖面** = API 契约(stfs.h) + 它所属的集成层 + 驱动自己的头。
    # A0 是 Windows 语义的唯一权威实现（路径分隔符/保留名/共享位/ntfs 属性位），
    # 驱动 include 它是**正确**的（驱动自己再写一遍才是铁律 1 要消灭的复刻）。
    # ★ 2026-11-13（维护者）：把**水泥契约头**并入集成层 —— `cement/include/mtn_fs_ops.h` 是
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
    print("[10/10] 工作区状态")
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
    # F7：流程性降级必须**可见且不算绿**（与裁定门禁的 PARTIAL 同口径）
    skipped = [f for f, v in (("--skip-mutate", args.skip_mutate), ("--skip-vm", args.skip_vm),
                              ("--skip-arm", getattr(args, "skip_arm", False)),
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
    print("==> 门禁全绿：可以合并到 main 并推送（CI 只在 main 上跑，随后核对 CI 结论）。")
    return 0


if __name__ == "__main__":
    sys.exit(main())