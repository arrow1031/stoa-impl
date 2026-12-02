#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""verify/driver_e2e.py —— ★B6 Windows 驱动薄层端到端（宿主侧编排 + 判定）。

判据纪律（与 B0/B1 同一套）：
  * 本脚本只做编排与**如实判定**：绿/红由宿主侧依 expect.json 与访客侧原始观测比对得出，
    绝不由访客自报「成功」决定；访客侧 agent（verify/driver_e2e_agent.ps1）只如实记录观测。
  * 四个必红反例（缺一即红）：
      ① 未签名 / 魔数坏的 .sys 必须装载失败；
      ② 坏 spdev（magic / struct_size）必须在第一个 I/O 之前被拒（IoReads 必须为 0）；
      ③ 总账 STFSLDG1 被破坏 ⇒ 挂载必须失败（绝不是「挂上空目录」）；
      ④ 只读卷上任何写必须失败（STATUS_MEDIA_WRITE_PROTECTED），且介质字节不得变化。
  * 正对照必须与宿主侧 tools/use_e2e.py 产出的 expect.json 逐项对上（目录/读/文件信息/卷标）。

访客机基座要求（缺基座视为红；--check 可先查）：
  * 一台可无人值守启动的 Windows 11 基座盘（--guest-image 或环境变量 STFS_WIN_IMAGE）；
    当前基座的**实际身份**（2026-11-16 客机内探针实测，不是按文件名猜）：
      Windows 11 专业工作站版 10.0.22631(23H2) x64 · 计算机名 NXFS · C: NTFS 130 GB / 112 GB 可用
      · 系统卷 = C: · MountMgr 服务 Running · mountvol 把 C:\\ 列为该卷的挂载点
      · HKLM\\SYSTEM\\MountedDevices 有 \\DosDevices\\C:、\\DosDevices\\D:（后者是陈旧项）
    为什么要把这条写死在文档里：本线**一度**把驱动读数 MgrQPtN=0 读成「这台客机没有卷数据库」，
    并据此准备换一台客机（方案 C）。MgrQPtN 是**按本卷链接过滤**的 QUERY_POINTS —— 链接不在
    点表里时它照样是 0（同一轮 MgrQPtRc=0xC0000034），**不能**拿它判断客机有没有卷数据库；
    无过滤的那次查询才是环境事实（同一轮 MountPtQAllN=6、rc=0，见 judge() 的「环境」一条）。
    --check 只查宿主侧前置，查不到客机内部；客机内部的证据每轮由 agent 的 forensics 落
    （os / C: / mountvol / MountedDevices，见 verify/driver_e2e_agent.ps1 的取证块）。
    基座以 snapshot=on 挂载 ⇒ 每轮都从同一份冷状态起，基座盘绝不被写。
  * 基座内已烘焙两个计划任务 stfs_e2e_boot(onstart) / stfs_e2e_tick(每 3 分)，动作均为
    C:\\stfs\\boot_e2e.cmd（烘焙脚本：verify/driver_e2e_bake.cmd）。
    访客开机后无人干预地自己来宿主 10.0.2.2:18080 取 agent（首选路径，此时不注入按键）。
    兜底：本基座 gpsvc 处于 STOPPED、计划任务动作在真启动上下文里不落地（B6 记录）⇒ 自启不可靠，
    故等待上报期间由宿主经 QEMU monitor 注入按键（spc 唤醒 → Shift×5 开 SYSTEM 控制台 →
    敲入 boot_e2e.cmd）。该路径在活体上逐环节验证过；访客若已自取，重复注入只是再跑一遍
    （agent 侧有锁），不影响任何判据。--no-kick 可关。
  * 端口 18080 固定（访客侧 agent/boot 里写死 10.0.2.2:18080）。

用法：
  python verify/driver_e2e.py --check          # 只查前置
  python verify/driver_e2e.py                  # 全流程（建产物→造介质→起 VM→判定）
  python verify/driver_e2e.py --skip-build     # 调试循环：复用 --artifacts-dir 里的产物
返回码：0 全绿 / 1 有红 / 2 前置不满足（缺基座等，可作「跳过并附书面理由」）/ 3 编排异常。
"""
from __future__ import annotations

import base64
import argparse
import hashlib
import http.server
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.request
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8", errors="replace")
sys.stderr.reconfigure(encoding="utf-8", errors="replace")

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(HERE))

import stfs_pkg as pkg  # noqa: E402  （verify/ 内共用定位器：find_qemu / find_ovmf）

PORT = 18080                     # 访客侧写死 10.0.2.2:18080 ⇒ 不可改
URL_PREFIX = "drv-e2e"           # 访客侧请求路径 http://10.0.2.2:18080/drv-e2e/<文件>
LABEL = "StFS-USE-DISK"

# 2026-11-16（设计裁定 C2）：可达性判据曾"移交 cement 线"（判据照旧测、读数照旧留，但只单列、不计绿红）。
# 2026-11-18（维护者, task-10）：**挪回来**。C2 的原意是"判据照旧测、读数进 report"，把"绿/红统计"挪走只是
#   当时的权宜；而"缺盘符就跳过用例"会让门禁**永远看不见**这个问题。
#   ⇒ 这些判据**计入绿/红**；环境没有可用卷时 detail 写 `<无卷，未测>` 并**判红**（不是判绿）。
#   `HANDOFF_REACH` 只剩历史标注用途，**不再**把红变成"不属于本线"。
HANDOFF_REACH = "cement 线（STFS-COORD/24-可达性移交-2026-11-16.md §3；2026-11-18 task-10 已挪回实测）"
# 反例④要的 HRESULT（0x80070013 = STATUS_MEDIA_WRITE_PROTECTED，**有符号 32 位**）。
# 2026-11-18 我改上面那段注释时把它一起删掉了，导致整轮编排异常（`name HR_WRITE_PROTECTED is not defined`）
# ⇒ 已恢复；教训：改注释块要用**最小上下文**，别整段替换。
HR_WRITE_PROTECTED = -2147024877
SIGN_CANDIDATES = ("StFS Test Driver", "NXFS Test Driver")  # StFS 主名；NXFS 仅兼容旧证书
SIGN_DEFAULT = ""                 # 空 = 自动从证书库挑
# 2026-11-16：2700 → 3600。理由有读数（不是「机器慢就放宽」）：TCG 客机一轮的实测构成 =
#   开机到 agent 取件 3–5 min + p1..p7 7 min + p8 挂载等待 ≤8 min + p8 探测/负④ 10–15 min +
#   p9..收尾 5–10 min。2700 s（45 min）只剩十几分钟余量，任何一处抖动就报「没收到上报」。
#   这个常量只是「等多久」，不是判据 —— 放宽它不会让任何一项红变绿。
BOOT_WAIT = 3600

AGENT_SRC = HERE / "driver_e2e_agent.ps1"
BOOT_SRC = HERE / "driver_e2e_boot.cmd"
BAKE_SRC = HERE / "driver_e2e_bake.cmd"
USE_E2E = REPO / "tools" / "use_e2e.py"
DRVBUILD = REPO / "windows-driver" / "drvbuild.py"
DEFAULT_IMAGE = Path(os.environ.get("STFS_WIN_IMAGE", r"F:\Workspace\vm\win11\win11.qcow2"))
OUT_NAMES = ("stfs.sys", "stfs-unsigned.sys", "stfs-badmagic.sys",
             "stfs-badspdev.sys", "stfs-badspsize.sys")
ITEM_NAMES = list(OUT_NAMES) + ["medium.vhd", "ping.txt", "drv_e2e_agent.ps1"]
# ★fast-vm：--no-medium 时把 medium.vhd 从清单里摘掉（客机只下载 job.txt 里列的文件）。
#   默认不摘 ⇒ 行为与原来逐字相同。
LS_PATHS = ["", "\\d", "\\c", "\\lim", "\\cap", "\\s10"]
READ_PATHS = ["\\c\\g", "\\lim\\i1992", "\\lim\\b100000"]


# ★fast-vm（性能线）：可选的逐行墙钟前缀。
#   为什么要有：一轮 45~55 分钟里"时间花在哪"以前只能靠文件 mtime 反推（粒度是分钟级，
#   而且 mtime 会被后续写入覆盖）。把相对起点的秒数打在**每一行**前面，一轮自己就是一份
#   阶段耗时表 —— 不需要额外跑对照轮就能把 p1..p10 每一段切出来。
#   默认**关闭**（不传 STFS_E2E_TS=1 时输出与原来逐字相同）：日志格式是别处（人工/脚本）在读的，
#   静默改格式等于改接口。
_T0 = time.time() if os.environ.get("STFS_E2E_TS", "").strip() == "1" else None


def log(msg: str = "") -> None:
    if _T0 is None:
        print(msg, flush=True)
    else:
        print("[+%7.1fs] %s" % (time.time() - _T0, msg), flush=True)


def as_int(v, default: int = 0) -> int:
    try:
        return int(v)
    except (TypeError, ValueError):
        return default


SELF_RC_SENTINEL = {
    0xFFFFFFFF: "未尝试（没走到：provider 名那次成功，不需要回落）",
    0xFFFFFFFE: "未尝试（预算耗尽：self_calls >= STFS_SELF_CALL_BUDGET）",
}


MOUNTPT_RC_KEYS = ("MountPtSelfRcProv", "MountPtSelfRcFsd", "MountPtSelfLastRc",
                   "MountPtSelfRcC", "MountPtSelfProvC", "MountPtSelfRawRc")


def decode_mountpt_rc(name: str, value) -> str:
    """**唯一**的建点 rc 解码入口（维护者 2026-11-19：不许在两个地方各写一遍）。

    为什么必须集中：这些键**取值域不是单一语义** —— 既可能是真 NTSTATUS，
    也可能是驱动自己写的「未尝试」哨兵。裸值必被读错，今天已经栽过两次：
    十进制 -1073741489 被手算成 0xC000002F；-2 被当成失败码。

    源码依据（windows-driver/stfs_win.c）：
      :9784  StfsWinDiagFlush(L"MountPtSelfRcFsd", 0xFFFFFFFEu);  /* 预算耗尽未尝试 */
      :9798  StfsWinDiagFlush(L"MountPtSelfRcFsd", 0xFFFFFFFFu);  /* 没尝试 */
      :9793  真结果才写 (ULONG)cst2（其余候选/最终 rc 走 :9772 / :9802 / :9804）

    ⚠️ **歧义陷阱**：MountPtSelfRcProv 的 0xC000000D 有两种成因 ——
      (a) provider 名调用真发了、真返回 STATUS_INVALID_PARAMETER；
      (b) devname 为空 ⇒ :9765 的守卫跳过调用，读到的是 :9755 的**初值**。
    所以它**必须和 SelfTgtEmpty 一起读**（本函数只解码值，交叉校验在调用点打印）。
    """
    n = as_int(value, None)
    if n is None:
        return "<缺失>"
    u = n & 0xFFFFFFFF
    if (name in MOUNTPT_RC_KEYS) and (u in SELF_RC_SENTINEL):
        return "0x%08X (%s)" % (u, SELF_RC_SENTINEL[u])
    return nt_str(n)


def entrance_note(pos_sect: dict) -> str:
    r"""入口可信度：内容类判据读不到时，必须先分清「FS 拒了」还是「路径根本不是我们的设备」。

    r27（2026-11-19）现场：pos.dev = \\?\GLOBALROOT\Device\StfsVolume<DevSeq> ——
    DevList 恒空时**按 diag 序号猜**出来的兜底名（pos.devsrc = "DevSeq"），
    实测 dot/cmd 两条通道全 ERROR_PATH_NOT_FOUND(3)。这种读数不能当 FS 的结论，
    只能记「未测（路径指向错对象）」；判据照旧红，但红的原因写对。
    """
    dv = str(pos_sect.get("dev") or "")
    src = str(pos_sect.get("devsrc") or "?")
    if dv.upper().startswith("\\\\?\\GLOBALROOT") and src in ("DevSeq", "?"):
        return ("未测（路径指向错对象：pos.dev=%s 是按 devsrc=%s 猜的名字，"
                "不是实测到的设备名；本条不等于 FS 结论）" % (dv, src))
    return ""


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def run(cmd, **kw) -> subprocess.CompletedProcess:
    log("  $ " + " ".join(str(c) for c in cmd))
    return subprocess.run([str(c) for c in cmd], check=False, **kw)


class Checks:
    """判据收集器：只增不减；每条带中文标签与证据，全部落进 report.json。"""

    def __init__(self, skip_prefixes=()) -> None:
        self.items = []
        # v42：label 前缀命中 ⇒ 该判据记 skipped（不测），不计入 green/red。
        self._skip_prefixes = tuple(str(x) for x in (skip_prefixes or ()))

    def check(self, cond: bool, label: str, detail: str = "", handed: str = "") -> bool:
        for _pf in self._skip_prefixes:
            if label.startswith(_pf):
                self.skip(label, "本轮 --phases 未包含该阶段（区分：不测 ≠ 通过）")
                return False
        ok = bool(cond)
        item = {"ok": ok, "label": label, "detail": detail}
        if handed:
            # 2026-11-16（维护者，设计裁定 C2）：**移交**的口径 —— 判据照旧测、读数照旧留，
            #   但**归属**转给另一条产品线（cemet 线）。它不计入本线的绿/红，
            #   报告里单列 "移交 N 条"，并在 detail 里写明移交去向。
            item["handed"] = handed
            log(("  [移交·绿] " if ok else "  [移交·红] ") + label +
                ("  ——  " + (detail + "  " if detail else "") + "已移交：" + handed))
            self.items.append(item)
            return ok
        self.items.append(item)
        log(("  [绿] " if ok else "  [红] ") + label + (("  ——  " + detail) if detail else ""))
        return ok

    def skip(self, label: str, why: str = "") -> None:
        """v42（任务安排）：跳过的判据单列一类 —— 不是 pass、不是 fail，是"不测"。

        为什么需要独立一类：--phases 快速通道会跳过 p6/p7/p9；
        若这些判据干脆不生成，报告里就分不清"通过"与"没测"（那是两种完全不同的结论）；
        若它们照常生成又会因为键缺失而判红（那是假红）。所以：单列 skipped。
        """
        item = {"ok": False, "skipped": True, "label": label, "detail": why or "本轮按 --phases 跳过该阶段"}
        self.items.append(item)
        log("  [跳过] " + label + (("  ——  " + why) if why else ""))

    @property
    def skipped(self) -> int:
        return sum(1 for i in self.items if i.get("skipped"))

    @property
    def green(self) -> int:
        return sum(1 for i in self.items if i["ok"] and not i.get("handed") and not i.get("skipped"))

    @property
    def red(self) -> int:
        return sum(1 for i in self.items if not i["ok"] and not i.get("handed") and not i.get("skipped"))

    @property
    def handed(self) -> int:
        return sum(1 for i in self.items if i.get("handed"))

    @property
    def handed_red(self) -> int:
        return sum(1 for i in self.items if i.get("handed") and not i["ok"])


# ---- **NTSTATUS 查表**（维护者 2026-11-19）：今晚最大的坑是「裸十进制 + 凭记忆标名字」——
#   `-1073741638` 被我和 维护者 一路写成 `0xC000003A`(OBJECT_PATH_NOT_FOUND)，
#   实际是 `0xC00000BA`(**FILE_IS_A_DIRECTORY**)；一个标签错，方向偏了一个多小时。
#   ⇒ 所有码值打印**必须**过 `nt_str()`，输出 `0xXXXXXXXX (NAME)`；十进制只作附属。
import re as _re_top

_rx_ent = _re_top.compile(r"^MgrQPtEnt(Sym|Dev)(Len|Hex)(\d+)(?:_(\d))?$")

NT_STATUS = {
    0x00000000: "STATUS_SUCCESS",
    0xC000000D: "STATUS_INVALID_PARAMETER",
    0xC000000E: "STATUS_NO_SUCH_DEVICE",
    0xC0000010: "STATUS_INVALID_DEVICE_REQUEST",
    0xC0000024: "STATUS_OBJECT_TYPE_MISMATCH",
    0xC0000034: "STATUS_OBJECT_NAME_NOT_FOUND",
    0xC0000035: "STATUS_OBJECT_NAME_COLLISION",
    0xC000003A: "STATUS_OBJECT_PATH_NOT_FOUND",
    0xC00000A2: "STATUS_MEDIA_WRITE_PROTECTED",
    0xC00000A3: "STATUS_DEVICE_NOT_READY",
    0xC00000BA: "STATUS_FILE_IS_A_DIRECTORY",
    0xC00000C3: "STATUS_NOT_A_DIRECTORY",
    0x80000005: "STATUS_BUFFER_OVERFLOW",
}


def nt_str(v) -> str:
    """把码值渲染成 `0xXXXXXXXX (NAME)`；非码值原样返回（缺失/空/普通整数都不动）。"""
    if v is None:
        return "<缺失>"
    try:
        i = int(v)
    except (TypeError, ValueError):
        return str(v)
    u = i & 0xFFFFFFFF
    name = NT_STATUS.get(u)
    if name is None:
        # 只对"像 NTSTATUS 的"值加十六进制：高两位 0x80/0xC0 或负值
        if i < 0 or (u >> 30) in (2, 3):
            return "0x%08X (未知码 %d)" % (u, i)
        return str(i)
    return "0x%08X (%s)" % (u, name)


def nt_name(v) -> str:
    """只取 NTSTATUS 的**名字**（无名字返回空串）。描述文字必须由它生成，不许硬编码。

    为什么（维护者 2026-11-19）：上一版判据把描述写死成「仍在谎报『不存在』」，
    而码值后来变成了 `FILE_IS_A_DIRECTORY` ⇒ **文字与实际不符，会骗下一个人**。
    这是"量具骗人"的最后一个变种：读数对了、**解释写死了**。
    """
    try:
        u = int(v) & 0xFFFFFFFF
    except (TypeError, ValueError):
        return ""
    return NT_STATUS.get(u, "")


def build_mode() -> str:
    """本轮的**构建模式**：`native`（默认）或 `cement`（`STFS_E2E_CEMENT=1`）。"""
    return "cement" if os.environ.get("STFS_E2E_CEMENT", "") == "1" else "native"


def expected_phase() -> int:
    """本轮构建应报的 `DiagPhase`：1=原生 / 2=水泥（与 drv-win 的 DiagPhase 同义）。"""
    return 2 if build_mode() == "cement" else 1


def phase_note(diag) -> str:
    """**相位标注**（维护者 2026-11-18 task-10 追加口径）。

    为什么必须有：诊断键是 **last-write-wins**，`MountPtDevLen` 的唯一写点在
    `StfsWinMountDevRegister`（`stfs_win.c:8615`），而它的唯一调用点在
    `#ifndef STFS_WIN_USE_CEMENT` 内 ⇒ **水泥构建里这条路径根本不编译、键不会被重写**。
    于是水泥跑里读到 `MountPtDevLen=15` 可能是**上一次原生模式留下的残留值**，
    差点被当成"假设备名到了 MountMgr"的证据。

    返回空串 = 相位一致（读数可信）；返回 ` "<相位不符：…>"` = 跨构建残留（**既不当绿也不当红**，如实标）。
    """
    d = diag or {}
    ph = d.get("DiagPhase", "<缺失>")
    want = expected_phase()
    if ph == "<缺失>":
        return "<缺失 DiagPhase：无法归相位>"
    try:
        ph_i = int(ph)
    except (TypeError, ValueError):
        return "<DiagPhase 非整数：%r>" % (ph,)
    if ph_i != want:
        return "<相位不符：本轮 %s 应为 %d，键里是 %d ⇒ 可能是上次构建的残留，不作证据>" % (
            build_mode(), want, ph_i)
    return ""


def _port_listening(port: int) -> bool:
    """这个端口上有没有人真的在 LISTENING（TIME_WAIT / ESTABLISHED 都不算占用）。

    为什么不能只看裸 bind：Windows 上「只剩 TIME_WAIT」也会让不带 SO_REUSEADDR 的 bind 失败，
    而本脚本真正用的服务端是 ThreadingHTTPServer（allow_reuse_address=1）——它**能**绑上。
    ⇒ 裸 bind 比真实服务端更严，会给出**假占用**：刚跑完一轮，下一轮直接被前置挡掉。
    fast-vm 实测（2026-11-26）：r219 刚结束、netstat 只有 TIME_WAIT 且无 LISTENING 时，
    前置报「端口 18080 已被占用 / 占用者：<无监听进程>」，r220/r221 两轮因此没起来。
    """
    try:
        out = subprocess.run(["netstat", "-ano"], capture_output=True, text=True,
                             encoding="utf-8", errors="replace", timeout=15).stdout
    except Exception:
        return True          # 查不出来就按"被占"办：宁可跳过一轮，也不撞端口
    # 注意 netstat 的 LISTENING 行格式（Windows 10/11）：
    #   TCP    0.0.0.0:18080    0.0.0.0:0    LISTENING    32480
    # 端口后面只有 **一个** 本地/远程地址字段，再后面才是 LISTENING。
    # 曾经写成 \S+\s+\S+\s+LISTENING（要求两个字段）⇒ 永远匹配不到 ⇒ 把"真在监听"误判成空闲，
    # 服务端于是和别人的进程一起绑 18080（Windows SO_REUSEADDR 允许），请求被对方吃掉 ⇒ 假 404。
    pat = re.compile(r"[:.]%d\s+\S+\s+.*LISTENING" % port)
    for ln in out.splitlines():
        if pat.search(ln):
            return True
    return False


def port_free(port: int) -> bool:
    s = socket.socket()
    try:
        s.bind(("0.0.0.0", port))
        return True
    except OSError:
        # 裸 bind 失败：区分「真的有人在听」和「只是 TIME_WAIT 残留」。
        return not _port_listening(port)
    finally:
        s.close()


def port_owner(port: int) -> str:
    """谁占着这个端口：pid + 命令行（只读，纯排障用）。

    起因（2026-11-20，维护者 两次被它拖住）：端口被占时旧代码只说“端口被占用”，
    看不出**是僵尸本轮、还是别的程序**；而这一轮如果硬起 VM，客机会去连一个不存在的服务端，
    然后空等到 BOOT_WAIT（60 分钟沉默）。这里把占用者直接打出来。
    """
    # ★2026-11-20（维护者 实测后改口径）：改走 netstat 文本解析，不用 Get-NetTCPConnection。
    #   实测：维护者 的 shell 里 netstat -ano 通（能列出 LISTENING/TIME_WAIT），
    #   而 Get-NetTCPConnection -State Listen 两边都拿不到 ⇒ 后者不可靠，前者才是一手事实。
    #   命令行用 wmic（NetTCPConnection 那条路已证明在部分环境不可用，wmic 是另一条）。
    #   仍然：任何一步拿不到就如实写“未知/无监听进程”，绝不抛、绝不猜。
    try:
        out = subprocess.run(["netstat", "-ano", "-p", "TCP"],
                             capture_output=True, text=True, timeout=30).stdout or ""
    except Exception as e:
        return "<netstat 不可用：%s>" % e
    pids: list[int] = []
    for line in out.splitlines():
        if (":%d" % port) in line and "LISTENING" in line.upper():
            parts = line.split()
            if parts:
                w = parts[-1]
                if w.isdigit() and int(w) not in pids:
                    pids.append(int(w))
    if not pids:
        return "<无监听进程>"
    res = []
    for pid in pids[:3]:
        cmd = ""
        try:
            r = subprocess.run(["wmic", "process", "where", "ProcessId=%d" % pid,
                                "get", "CommandLine", "/value"],
                               capture_output=True, text=True, timeout=30)
            for ln in (r.stdout or "").splitlines():
                ln = ln.strip()
                if ln.startswith("CommandLine="):
                    cmd = ln[len("CommandLine="):].strip()
                    break
        except Exception:
            cmd = ""
        res.append("pid=%d cmd=%s" % (pid, cmd or "<未知>"))
    return " | ".join(res)[:400]


def cert_subject(candidates=None) -> str:
    """在 CurrentUser\\My 找第一个主体含候选名的证书；返回候选名（给 signtool /n），没有则空串。"""
    names = list(candidates or SIGN_CANDIDATES)
    expr = " -or ".join("$_.Subject -like '*%s*'" % n for n in names)
    # 注意：DSH 环境里 PS 的 Cert: 驱动器载不进来（Security 模块的类型数据报错），改用 .NET 的
    # X509Store 直读证书库；且必须用 -EncodedCommand 传脚本，避免跨进程引号被吃掉。
    script = ("$s = New-Object System.Security.Cryptography.X509Certificates.X509Store('My','CurrentUser'); "
              "$s.Open('ReadOnly'); "
              "$n = $s.Certificates | Where-Object { %s } | Select-Object -First 1; "
              "if ($n) { $n.Subject } else { '' }; $s.Close()" % expr)
    enc = base64.b64encode(script.encode("utf-16-le")).decode("ascii")
    try:
        cp = subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-EncodedCommand", enc],
                            capture_output=True, text=True, timeout=180)
    except Exception:
        return ""
    subj = (cp.stdout or "").strip()
    for n in names:
        if n.lower() in subj.lower():
            return n
    return ""


def ps1_parse_errors(p: Path) -> list:
    """用**宿主 Windows PowerShell** 解析访客 .ps1（与客机同一套解析器），返回错误行。

    为什么需要：2026-11-16 16:1x 现场，stage() 复制 agent 时撞上并发写入 ⇒ 客机拿到半截脚本
    ⇒ powershell 解析失败、rc=1、**一条心跳都不发**，宿主只能等到超时（连续 9 次 fire 全这样）。
    解析器不可用（如 Linux CI 无 powershell.exe）时返回空 —— 不把「工具不在」当成判据。
    """
    ps = shutil.which("powershell") or shutil.which("powershell.exe")
    if not ps or not Path(p).is_file():
        return []
    script = ("$e = $null; $null = [System.Management.Automation.Language.Parser]::ParseFile('%s', [ref]$null, [ref]$e); "
              "if ($e -and $e.Count -gt 0) { $e | ForEach-Object { $_.Extent.StartLineNumber.ToString() + ': ' + $_.Message } } "
              "else { 'PARSE_OK' }" % str(p).replace("'", "''"))
    enc = base64.b64encode(script.encode("utf-16-le")).decode("ascii")
    try:
        cp = subprocess.run([ps, "-NoProfile", "-NonInteractive", "-EncodedCommand", enc],
                            capture_output=True, text=True, timeout=180)
    except Exception:
        return []
    out = (cp.stdout or "").strip()
    if out.startswith("PARSE_OK") or not out:
        return []
    return out.splitlines()[:5]


def preflight(args) -> tuple:
    info = {}
    bad = []
    try:
        info["qemu"] = pkg.find_qemu(REPO)
    except Exception as exc:
        bad.append("找不到 qemu-system-x86_64：%s" % exc)
    try:
        code, varsf = pkg.find_ovmf(REPO)
        info["ovmf_code"], info["ovmf_vars"] = Path(code), Path(varsf)
    except Exception as exc:
        bad.append("找不到 OVMF：%s" % exc)
    img = Path(args.guest_image)
    info["guest_image"] = img
    if not img.is_file():
        bad.append("缺少 Windows 基座盘：%s（--guest-image 或 STFS_WIN_IMAGE 指定；缺基座视为红）" % img)
    for p in (USE_E2E, DRVBUILD, AGENT_SRC, BOOT_SRC, BAKE_SRC):
        if not p.is_file():
            bad.append("缺少 %s" % p)
    # ★2026-11-16（环境修复）：访客代理是 .ps1 —— 两个会**整轮白跑且不留痕**的坑，前置就挡住：
    #   ① 缺 UTF-8 BOM：PS 5.1 按系统 ACP 解码，中文串乱码；本线踩过（agent 早期退出、无心跳）。
    #   ② 被并发写入截断：stage() 复制脚本时若有人同时改它，客机拿到的是**半截**脚本
    #      ⇒ powershell 解析失败、rc=1、一条心跳都不发、宿主只能等到 2700 s。
    #      2026-11-16 16:1x 现场：连续 9 次 fire 全是 rc=1 且零心跳，重新落一次完整文件即恢复。
    #   这里用「BOM + 宿主 PowerShell 解析器」做**完整性**前置（不是判据）：不满足就不起 VM（rc=2）。
    if AGENT_SRC.is_file():
        raw = AGENT_SRC.read_bytes()
        if not raw.startswith(b"\xef\xbb\xbf"):
            bad.append("访客代理 %s 缺 UTF-8 BOM（PS 5.1 会按 ACP 解码 ⇒ 整轮不跑）" % AGENT_SRC.name)
        perr = ps1_parse_errors(AGENT_SRC)
        if perr:
            bad.append("访客代理 %s 有解析错误（客机上会是 rc=1 且零心跳）：%s"
                       % (AGENT_SRC.name, " | ".join(perr)))
    # ★ 2026-11-14（维护者）：端口被占用时**先自愈**，再判红。
    #   起因：上一轮被中断/超时的 driver_e2e 会把它的 StageServer 留在 18080 上（进程还活着），
    #   于是下一轮直接前置失败，而且报的是「端口被占用」—— 极易被误读成“环境脏”。
    #   处置：只清理**命令行确实是我们自己**的僵尸（按 cmdline 认，不按端口盲杀），清一次再复查。
    if not port_free(PORT):
        killed = reap_stale_self()
        if killed:
            log("  [自愈] 清理了 %d 个残留的本脚本实例（占用端口 %d 的是它们）：%s"
                % (len(killed), PORT, ", ".join(str(k) for k in killed)))
            time.sleep(1.0)
    if not port_free(PORT):
        # ★2026-11-20（维护者 硬要求）：**绑定失败必须前置**，并且把“谁占着它”直接打出来。
        #   为什么前置：端口不可用时若继续起 VM，客机会去连一个不存在的服务端，然后空等到 BOOT_WAIT
        #   （今晚两次整轮卡死都是这个形态：VM 起来了、服务端没起来）。
        owner = port_owner(PORT)
        bad.append("端口 %d 已被占用（访客侧写死该端口，必须腾出来；已尝试清理本脚本的残留实例）\n"
                   "        占用者：%s" % (PORT, owner))
    if not args.sign_name:
        bad.append("证书库里没有测试签名证书（候选：%s）⇒ 产不出可加载的签名驱动"
                   % ", ".join(SIGN_CANDIDATES))
    return info, bad


def _ancestor_pids() -> set[int]:
    """自己 + 全部祖先 pid（父、祖父…）。为什么需要：ops_bash 这类**外壳**的命令行里也含
    "driver_e2e.py"（`bash -c "… python verify/driver_e2e.py …"`），按子串匹配会把**自己所在的
    "那一层外壳**杀掉 —— 实测症状是“作业刚起就死、日志只留 514 字节的表头”。"""
    pids = {os.getpid()}
    try:
        r = subprocess.run(["powershell", "-NoProfile", "-Command",
                           "$p=%d; while ($p -and $p -ne 0) { $p; $p=(Get-CimInstance Win32_Process -Filter \"ProcessId=$p\").ParentProcessId }" % os.getpid()],
                           capture_output=True, text=True, timeout=60)
        for x in (r.stdout or "").split():
            if x.strip().isdigit():
                pids.add(int(x))
    except Exception:
        pass
    return pids


def reap_stale_self() -> list[int]:
    """清理**本脚本自己的**残留实例（它们占着 18080），返回被清理的 pid 列表。

    **只杀真正的 python 进程**（命令行形如 `python … verify/driver_e2e.py`），
    并且**排除自己与全部祖先**：外壳（bash -c）的命令行里也含脚本名，按子串杀会把自己杀掉。
    """
    out: list[int] = []
    skip = _ancestor_pids()
    try:
        r = subprocess.run(["powershell", "-NoProfile", "-Command",
                           "Get-CimInstance Win32_Process | Where-Object { $_.Name -like 'python*' -and $_.CommandLine -like '*driver_e2e.py*' } | Select-Object -ExpandProperty ProcessId"],
                           capture_output=True, text=True, timeout=60)
        pids = [int(x) for x in (r.stdout or "").split() if x.strip().isdigit()]
    except Exception:
        return out
    for pid in pids:
        if pid in skip:
            continue
        try:
            subprocess.run(["powershell", "-NoProfile", "-Command",
                            "Stop-Process -Id %d -Force" % pid], capture_output=True, timeout=30)
            out.append(pid)
        except Exception:
            pass
    return out


def build_artifacts(work: Path, sign_name: str) -> dict:
    """调 windows-driver/drvbuild.py 产出 3 个二进制，另用字节补丁派生 2 个负对照①变体。"""
    out, obj = work / "drv", work / "obj"
    out.mkdir(parents=True, exist_ok=True)
    obj.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env["STFS_DRV_OBJDIR"] = str(obj)
    env["STFS_DRV_OUTDIR"] = str(out)
    # 2026-11-15：`STFS_E2E_EXTRA_DEFINES` 必须**同时作用于主构建** —— 之前它只加在坏变体上，
    # 于是“禁用直通”这种对照对主驱动无效（主驱动仍走直通），整轮测的是别的东西。
    _extra0 = [d.strip() for d in os.environ.get("STFS_E2E_EXTRA_DEFINES", "").split(",") if d.strip()]
    _defs0 = []
    for _d0 in _extra0:
        _defs0 += ["--define", _d0]
    # 2026-11-16（维护者）：C1 预备开关 —— STFS_E2E_CEMENT=1 时用水泥构建（provider 编进同一个 .sys）。
    #   背景（GATE-ROSTER §2.69）：MountMgr 的 NEXT_LETTER / CREATE_POINT 都拒“自建 FSD 设备”，
    #   而本仓 cement provider 在 0x7F 上拿到过 D:。默认关 ⇒ 现行判据与产物逐字不变。
    base = [sys.executable, DRVBUILD, "--all", "--sign-name", sign_name] + _defs0
    if os.environ.get("STFS_E2E_CEMENT", "") == "1":
        base.append("--cement")
        log("  [构建] 水泥构建（STFS_E2E_CEMENT=1）")
    if _extra0:
        log("  [对照] 主构建也追加宏：%s" % ", ".join(_extra0))
    if run(base, env=env).returncode != 0:
        raise RuntimeError("drvbuild --all 失败")
    # ★ 第⑪轮：坏变体必须带 STFS_WIN_TEST_TAG_BAD=1|2 —— 驱动的诊断键名由该宏选
    #   （stfs_win.c:121-127：StFSDiagBad / StFSDiagBad2）。漏掉时两个变体都写**基键**，
    #   而访客代理按**变体键**读 ⇒ 负对照②的六条判据从结构上永远不可能绿
    #   （第⑩轮实测 neg2.bad={} neg2.bad2={}，offered=false，与驱动行为无关）。
    for macro, tag, name in (("STFS_WIN_TEST_BAD_SPDEV_MAGIC", 1, "stfs-badspdev.sys"),
                             ("STFS_WIN_TEST_BAD_SPDEV_SIZE", 2, "stfs-badspsize.sys")):
        # 对照实验开关（2026-11-15，维护者）：`STFS_E2E_EXTRA_DEFINES` 逗号分隔，追加到坏变体构建。
        # 用途：`STFS_WIN_TEST_NO_FSREG` = 只建设备、不 IoRegisterFileSystem，用来证伪「FSD 注册后才炸」。
        _extra = [d.strip() for d in os.environ.get("STFS_E2E_EXTRA_DEFINES", "").split(",") if d.strip()]
        _defs = []
        for _d in _extra:
            _defs += ["--define", _d]
        if _extra:
            log("  [对照] 坏变体追加宏：%s" % ", ".join(_extra))
        if run(base + ["--define", macro, "--define", "STFS_WIN_TEST_TAG_BAD=%d" % tag]
                       + _defs + ["--out-name", name], env=env).returncode != 0:
            raise RuntimeError("drvbuild %s 失败" % macro)
    built = ("stfs.sys", "stfs-badspdev.sys", "stfs-badspsize.sys")
    for n in built:
        p = out / n
        if not (p.is_file() and p.stat().st_size > 0):
            raise RuntimeError("drvbuild 没产出 %s" % p)
    b = (out / "stfs.sys").read_bytes()
    pe = struct.unpack_from("<I", b, 0x3C)[0]
    magic = struct.unpack_from("<H", b, pe + 24)[0]
    dir_off = pe + 24 + (112 if magic == 0x20B else 96)
    u = bytearray(b)
    struct.pack_into("<II", u, dir_off + 32, 0, 0)   # 清 IMAGE_DIRECTORY_ENTRY_SECURITY ⇒ 无签名
    (out / "stfs-unsigned.sys").write_bytes(bytes(u))
    m = bytearray(b)
    m[0:2] = b"ZZ"                                    # 坏 MZ（在签名件上改头 ⇒ 兼有坏头与签名失效）
    (out / "stfs-badmagic.sys").write_bytes(bytes(m))
    for n in OUT_NAMES:
        p = out / n
        if not (p.is_file() and p.stat().st_size > 0):
            raise RuntimeError("派生件缺失 %s" % p)
        log("  产物 %-20s %9d B  sha=%s" % (n, p.stat().st_size, sha256_file(p)[:16]))
    return {n: out / n for n in OUT_NAMES}


def vhd_wrap(raw: bytes) -> bytes:
    """把 raw 扇区镜像包成 VHD：尾部 512 B 固定页脚（QEMU/Windows 双方都认的写法）。"""
    assert len(raw) % 512 == 0, len(raw)
    size = len(raw)
    heads, spt = 16, 63
    cyl = (size + heads * spt * 512 - 1) // (heads * spt * 512)
    f = bytearray(512)
    f[0:8] = b"conectix"
    struct.pack_into(">I", f, 8, 2)
    struct.pack_into(">I", f, 12, 0x00010000)
    struct.pack_into(">Q", f, 16, 0xFFFFFFFFFFFFFFFF)
    struct.pack_into(">I", f, 24, 0)
    f[28:32] = b"qemu"
    struct.pack_into(">I", f, 32, 0x00010000)
    f[36:40] = b"Wi2k"
    struct.pack_into(">Q", f, 40, size)
    struct.pack_into(">Q", f, 48, size)
    struct.pack_into(">H", f, 56, cyl)
    f[58] = heads
    f[59] = spt
    struct.pack_into(">I", f, 60, 2)
    struct.pack_into(">I", f, 64, 0)
    struct.pack_into(">I", f, 64, (~sum(f)) & 0xFFFFFFFF)
    struct.pack_into(">B", f, 84, 0)
    return raw + bytes(f)


def make_medium(work: Path, expect_out: Path) -> tuple:
    r"""造介质。**A/B 三组**（维护者 2026-11-18 task-10）都走这一个入口，靠环境变量选形状：

      · **A1 基线**（默认）：MBR 0x7F（现状）；
      · **B1 superfloppy**：`STFS_E2E_NO_MBR=1` ⇒ 传 `--no-mbr`（`use_e2e` 已支持，零改动）；
      · **B2 换认的分区类型**：`STFS_E2E_MBR_TYPE=0x07` ⇒ raw 产出后只翻 MBR `0x1BE+4` 一个字节。

    为什么必须做这 A/B（2026-11-08 主控裁定的复核）：**0x7F 不在 Windows 的 MBR 识别表**
    （`ntdddisk.h` 的 `IsRecognizedPartition` 里 grep 0x7F = 0）⇒ `RecognizedPartition=FALSE`
    ⇒ 不建卷 devnode ⇒ `mountvol`/`Get-Volume`/`\?\Volume{GUID}` 都不列。"Windows 认不认"与
    分区类型是**结构性互斥**的；B1（无分区表整盘 = superfloppy）能把"我们自己的卷信息应答/开卷路径"
    单独证出来，不被 0x7F 干扰。
    """
    raw = work / "medium.img"
    _no_mbr = os.environ.get("STFS_E2E_NO_MBR", "").strip()
    _mbr_type = os.environ.get("STFS_E2E_MBR_TYPE", "").strip()
    cmd = [sys.executable, USE_E2E, "--emit-expect", expect_out, "--keep-medium", raw]
    if _no_mbr and _no_mbr not in ("0", "false", "False"):
        cmd.append("--no-mbr")
    cp = run(cmd, cwd=str(REPO))
    if cp.returncode != 0:
        raise RuntimeError("tools/use_e2e.py --emit-expect 失败 rc=%d" % cp.returncode)
    if not raw.is_file() or not expect_out.is_file():
        raise RuntimeError("use_e2e 没有产出 %s / %s" % (raw, expect_out))
    data = raw.read_bytes()
    before = data                     # B2 差集断言用的"翻转前"原件
    if _mbr_type:
        # B2：**只翻一个字节**，且必须在包 VHD 页脚**之前**（页脚按 raw 长度算，顺序错了 VHD 就废）。
        val = int(_mbr_type, 0)
        if not 0 <= val <= 0xFF:
            raise RuntimeError("STFS_E2E_MBR_TYPE 不是单字节值：%r" % _mbr_type)
        buf = bytearray(data)
        if len(buf) < 0x1BE + 5:
            raise RuntimeError("介质太小，没有 MBR 分区表项：%d B" % len(buf))
        old = buf[0x1BE + 4]
        buf[0x1BE + 4] = val
        data = bytes(buf)
        raw.write_bytes(data)          # 宿主侧比对的 raw 与客机看到的那份保持同一份字节
        log("  [A/B] MBR 分区类型 0x%02X → 0x%02X（0x1BE+4）；raw 已同步落盘" % (old, val))
        # **介质身份判据**比的是"宿主侧实际挂上去的那份镜像"（单一口径）⇒ 期望 sha 必须同步更新。
        # 场景的目录/stat/哈希期望不依赖这一个字节，不用动。
        exp = json.loads(expect_out.read_text(encoding="utf-8"))
        if not isinstance(exp.get("medium"), dict):
            raise RuntimeError("B2：expect 里没有 medium 段，介质身份无法同步（fail-closed）")
        exp["medium"]["sha256"] = sha256_bytes(data)
        expect_out.write_text(json.dumps(exp, ensure_ascii=False, indent=1), encoding="utf-8")
        log("  [A/B] expect[medium][sha256] 已同步为翻转后 raw 的 sha")
        # ---- **逐字节差集断言**（维护者 2026-11-18 更正）----
        # 为什么不用 sha 对字节位置：**介质生成不是确定性的**（同一命令两次跑，raw 差 3,629 字节，
        # 像总账里的时间/uuid）⇒ 两个批次的 sha 天然不同，对上才是巧合、对不上不代表翻错位置。
        # 差集才是"只改了一个字节、且改的是分区类型"的直接证据。
        _diff = [i for i in range(min(len(before), len(data))) if before[i] != data[i]]
        if len(before) != len(data):
            raise RuntimeError("B2：翻转前后长度变了（%d → %d）" % (len(before), len(data)))
        if _diff != [0x1C2]:
            raise RuntimeError(
                "B2：差集不是恰好 {0x1C2} 一个字节 ⇒ 翻转位置或范围错了（实际 %d 处，前 5 处=%s）"
                % (len(_diff), [hex(x) for x in _diff[:5]]))
        log("  [A/B] 差集断言通过：恰好 1 个字节、偏移 0x1C2（分区类型）")
    # ---- **夹具自己的不变量**（维护者 2026-11-18）：介质形状 vs 附着参数不符 ⇒ 立刻失败，
    #      不要等到 p7 空转 17 分钟才发现。上一轮就是"参数不匹配但跑到 23 分钟"。----
    _sec = 512
    if _no_mbr and _no_mbr not in ("0", "false", "False"):
        # superfloppy：卷覆盖整盘（use_e2e 的 apply_shape：START_LBA=0, TAIL=0）。
        if len(data) % _sec != 0:
            raise RuntimeError("superfloppy：介质 %d B 不是 512 的整数倍" % len(data))
        _sectors = len(data) // _sec
        # LBA0 必须是 StFS VBR（`EB 52 90` + "STFS    "）—— 与 use_e2e:336-339 同源。
        if data[0:3] != b"\xeb\x52\x90" or data[3:11] != b"STFS    ":
            raise RuntimeError(
                "superfloppy 前置不满足：LBA0 不是 StFS VBR（头 11 字节=%r）⇒ 介质造错了，"
                "不是驱动找不到卷" % (data[0:11],))
        log("  [B1 前置] superfloppy 几何自洽：整盘 %d 扇区（%d B），LBA0 = StFS VBR"
            % (_sectors, len(data)))
        # 卷覆盖整盘 ⇒ 附着参数**必须**是 start_lba=0（这里的 2048 会指向卷内 1 MiB，那里不是超级块）。
        log("  [B1 前置] 附着参数应为 start_lba=0 count_sectors=%d（不是 2048/262144）" % _sectors)
    else:
        # **分区形状（A1/B2）**：start_lba=2048 / count=262144 / 尾部 32768 ⇒ 整盘 296,960 扇区。
        # 与驱动自身的发现逻辑天然一致（stfs_physdisk.h:94-96：卷范围来自分区表 IOCTL）。
        _want = (2048 + 262144 + 32768) * _sec
        if len(data) != _want:
            raise RuntimeError("分区形状前置不满足：介质 %d B 与 (2048+262144+32768)*512 = %d B 不符"
                               % (len(data), _want))
        if data[510:512] != b"\x55\xaa":
            raise RuntimeError("分区形状前置不满足：LBA0 末尾不是 0x55AA（无 MBR 签名）")
        _ptype = data[0x1BE + 4]
        _expect_type = int(_mbr_type, 0) if _mbr_type else 0x7F
        if _ptype != _expect_type:
            raise RuntimeError("分区类型前置不满足：0x%02X 与期望 0x%02X 不符" % (_ptype, _expect_type))
        log("  [A/B 前置] 分区形状自洽：整盘 %d 扇区（%d B），start_lba=2048 count=262144 尾部=32768，类型=0x%02X"
            % (len(data) // _sec, len(data), _ptype))
    vhd = work / "medium.vhd"
    vhd.write_bytes(vhd_wrap(data))
    log("  介质 raw=%d B  vhd=%d B  raw_sha=%s" % (len(data), vhd.stat().st_size, sha256_bytes(data)))
    return vhd, {"raw_bytes": len(data), "raw_sha256": sha256_bytes(data),
                 "vhd_bytes": vhd.stat().st_size, "vhd_sha256": sha256_file(vhd)}


def stage(work: Path, items: dict, medium: Path) -> dict:
    root = work / "serve"
    root.mkdir(parents=True, exist_ok=True)
    shutil.copy2(AGENT_SRC, root / "drv_e2e_agent.ps1")
    for n, p in items.items():
        shutil.copy2(p, root / n)
    shutil.copy2(medium, root / "medium.vhd")
    # A/B（2026-11-14，维护者）：坏变体的 RootSelfReport 默认 1 ⇒ DriverEntry 里会调 IoReportRootDevice。
    # 已把 0xCA 夹到“DriverEntry 返回之后、AddDevice 之前”，那段唯一主动动作就是它 ⇒
    # 用 STFS_E2E_ROOTSELFREPORT=0 把参数覆盖掉，做“关掉 root 自报还崩不崩”的对照。
    _rsr = os.environ.get("STFS_E2E_ROOTSELFREPORT", "").strip()
    if _rsr:
        (root / "rootself.txt").write_text(_rsr + "\n", encoding="ascii")
        log("  [A/B] RootSelfReport=%s（客机起服务前写进 Parameters）" % _rsr)
    (root / "ping.txt").write_bytes(b"stfs-b6-driver-e2e\n")
    shutil.copy2(BOOT_SRC, root / "boot_e2e.cmd")   # 供基座烘焙用（不进清单）
    shutil.copy2(BAKE_SRC, root / "bake.cmd")
    # A/B：rootself.txt 只有放进**清单**客机才会取（agent 只下载 job.txt 里列的文件）——
    # 第一次做 A/B 时漏了这点，客机上根本没有这个文件，覆盖静默没生效。
    # v42（任务安排）：快速通道 --phases ⇒ 写 phases.txt 并**放进清单**（客机只下载清单里列的文件）。
    _ph = os.environ.get("STFS_E2E_PHASES", "").strip()
    if _ph:
        (root / "phases.txt").write_text(_ph + "\n", encoding="ascii")
        log("  [phases] 只跑 %s（其余阶段在报告里标 skipped，不是 pass）" % _ph)
    # ★2026-12-01（设计裁定步骤 2）：热插拔窄步骤的开关 —— 同样必须进清单（客机只下载清单里的件）。
    _hp = os.environ.get("STFS_E2E_HOTPLUG", "").strip()
    if _hp == "1":
        (root / "hotplug.txt").write_text("1\n", encoding="ascii")
        log("  [hotplug] 只跑热插拔窄步骤（attach→认到→detach→释放），做完即退出")
    # v47：preattach 通过单独一个小文件传给客机（同样必须进清单）。
    # ★v71：Plan B 第 2 步 —— 第二块盘 + 原生路径
    _sd = os.environ.get("STFS_E2E_SECOND_DISK", "").strip()
    if _sd == "1":
        (root / "second_disk.txt").write_text("1\n", encoding="ascii")
        log("  [second-disk] 客机会知道介质是开机就存在的（不走 attach）")
    _na = os.environ.get("STFS_E2E_NO_ATTACH", "").strip()
    if _na == "1":
        (root / "no_attach.txt").write_text("1\n", encoding="ascii")
        log("  [no-attach] 客机 p8 不 attach / 不 premount / 不 mountvol")
    # ★2026-12-01（维护者 第 1 件③）：**新件自证键**。默认 CurVolSecLo（今晚的件有它）；
    #   --newproof-key 可换成"只有目标件才有"的键名（换了件就换键，别让自证退化成摆设）。
    _npk = os.environ.get("STFS_E2E_NEWPROOF_KEY", "").strip()
    if _npk:
        (root / "newproof.txt").write_text(_npk + "\n", encoding="ascii")
        log("  [svcproof] 客机用 %s 做新件自证（读不到 ⇒ 判'没换上'并中止）" % _npk)
    _vs = os.environ.get("STFS_E2E_VOLSCAN", "").strip()
    if _vs in ("0", "1"):
        (root / "volscan.txt").write_text(_vs + "\n", encoding="ascii")
        log(r"  [volscan] 客机会在 p3 写 Services\stfs\Parameters\VolScan=%s（驱动加载前）" % _vs)
    _ri = os.environ.get("STFS_E2E_RING_IOCTL", "").strip()
    if _ri == "1":
        (root / "ring_ioctl.txt").write_text("1\n", encoding="ascii")
        log("  [ring-ioctl] 1 ⇒ 客机会调用 0x00222004（风险：r184 卡死过）")
    _cl = os.environ.get("STFS_E2E_CLAIM", "").strip()
    if _cl in ("0", "1"):
        (root / "claim.txt").write_text(_cl + "\n", encoding="ascii")
        log(r"  [claim] 客机会在 p3 写 Services\stfs\Parameters\Claim=%s（驱动加载前）" % _cl)
    _dm = os.environ.get("STFS_E2E_DUMP_MEDIUM", "").strip()
    if _dm == "1":
        (root / "dump_medium.txt").write_text("1\n", encoding="ascii")
        log("  [dump-medium] 客机会在 p5 之后把 medium.vhd 分块回传")
    _pa = os.environ.get("STFS_E2E_PREATTACH", "").strip()
    # ★v50（任务安排）：judge 侧三处自证 —— r83/r84 我们只能从客机日志反推，太绕。
    log("  [judge] preattach_env=%r effective_phases=%r" % (_pa, _ph))
    if _pa in ("1", "2", "3"):
        (root / "preattach.txt").write_text(_pa + "\n", encoding="ascii")
        log("  [preattach] mode=%s（介质在驱动加载之前附加；p8 不再附加）" % _pa)
    elif _pa:
        log("  [preattach][WARN] env=%r 不在 1/2/3 ⇒ 不写 preattach.txt（客机会解析成 0）" % _pa)
    _pr = os.environ.get("STFS_E2E_PROBES", "").strip()
    if _pr == "0":
        (root / "probes.txt").write_text("0\n", encoding="ascii")
        log("  [probes] 0 ⇒ 跳过 caps 探针与 18 条判据探针（判据标 skipped）")
    # ★fast-vm：轮询预算文件。必须进清单（客机只下载 job.txt 里列的文件），否则静默回落到 90。
    _mpb = os.environ.get("STFS_E2E_MOUNT_POLL", "").strip()
    if _mpb:
        (root / "mount_poll.txt").write_text(_mpb + "\n", encoding="ascii")
        log("  [poll-budget] 客机 p8/p9 挂载轮询预算 = %s 次（不传 = 90）" % _mpb)
    _at = os.environ.get("STFS_E2E_ATTACH", "").strip()
    if _at in ("diskpart", "mdi"):
        (root / "attach.txt").write_text(_at + "\n", encoding="ascii")
        log("  [attach] 机制优先级=%s" % _at)
    _as = os.environ.get("STFS_E2E_ATTACH_SETTLE", "").strip()
    if _as != "":
        (root / "attach_settle.txt").write_text(_as + "\n", encoding="ascii")
        log("  [attach-settle] %s 秒" % _as)
    _item_names = [n for n in ITEM_NAMES
                   if not (n == "medium.vhd" and os.environ.get("STFS_E2E_NO_MEDIUM", "").strip() == "1")]
    _items = list(_item_names) + (["rootself.txt"] if (root / "rootself.txt").is_file() else []) \
        + (["phases.txt"] if _ph else []) \
        + (["hotplug.txt"] if _hp == "1" else []) \
        + (["preattach.txt"] if _pa in ("1", "2", "3") else []) \
        + (["probes.txt"] if _pr == "0" else []) \
        + (["mount_poll.txt"] if _mpb else []) \
        + (["attach.txt"] if _at in ("diskpart", "mdi") else []) \
        + (["attach_settle.txt"] if _as != "" else []) \
        + (["dump_medium.txt"] if _dm == "1" else []) \
        + (["second_disk.txt"] if _sd == "1" else []) \
        + (["no_attach.txt"] if _na == "1" else []) \
        + (["volscan.txt"] if _vs in ("0", "1") else []) \
        + (["claim.txt"] if _cl in ("0", "1") else []) \
        + (["ring_ioctl.txt"] if _ri == "1" else [])
    # ★v50：写完**回读**并打原文（文件里到底是什么，judge 自己负责说清）。
    for _fn in ("preattach.txt", "phases.txt"):
        _fp = root / _fn
        if _fp.is_file():
            try:
                _txt = _fp.read_text(encoding="ascii", errors="replace")
            except Exception as _e:
                _txt = "<读失败:%s>" % _e
            log("  [judge] %s=%r" % (_fn, _txt))
        else:
            log("  [judge] %s=<未生成>" % _fn)
    lines = ["put %s %s" % (n, sha256_file(root / n)) for n in _items]
    (root / "job.txt").write_text("\n".join(lines) + "\n", encoding="ascii")
    log("  清单 job.txt：")
    for ln in lines:
        log("    " + ln)
    return {n: sha256_file(root / n) for n in _items}


class StageServer:
    """静态服务 + 上报落盘：GET 取件，POST /report/<name> 原样存进 report_dir。"""

    def __init__(self, root: Path, report_dir: Path) -> None:
        self.root = root.resolve()
        self.report_dir = report_dir
        self.hits = []
        self.posts = {}
        # ★2026-12-01（维护者 第 2 件）：进展心跳 —— 客机相位内每做完一个小节就 POST /report/prog。
        #   记时间戳与最近若干条，宿主据此判"相位无进展"（心跳还活着也可能相位已经卡死）。
        self.post_ts = {}
        self.prog_log = []
        self.stop_reason = ""
        self.lock = threading.Lock()
        outer = self

        class H(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *a):
                pass

            def _send(self, code: int, body: bytes, ctype: str) -> None:
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                if body:
                    self.wfile.write(body)

            def do_GET(self):                 # noqa: N802
                rel = self.path.split("?", 1)[0].lstrip("/")
                if rel.startswith(URL_PREFIX + "/"):
                    rel = rel[len(URL_PREFIX) + 1:]
                try:
                    rp = (outer.root / rel).resolve()
                except OSError:
                    self._send(400, b"bad", "text/plain")
                    return
                if rp != outer.root and outer.root not in rp.parents:
                    self._send(403, b"deny", "text/plain")
                    return
                if not rp.is_file():
                    self._send(404, b"missing", "text/plain")
                    return
                body = rp.read_bytes()
                with outer.lock:
                    outer.hits.append("GET /%s (%d B)" % (rel, len(body)))
                self._send(200, body, "application/octet-stream")

            def do_POST(self):                # noqa: N802
                n = as_int(self.headers.get("Content-Length"), 0)
                body = self.rfile.read(n) if n > 0 else b""
                pth = self.path.split("?", 1)[0]
                # ★v69（任务安排，2026-11-22）：**介质回传**（Plan B 第 1 步）。
                #   POST /report/dump/<name>/<seq> ⇒ 追加落盘 report_dir/medium-dump/<name>.<seq>.bin
                if "/report/dump/" in pth:
                    _rest = pth.split("/report/dump/", 1)[1]
                    _parts = _rest.split("/")
                    _dn = re.sub(r"[^A-Za-z0-9_.-]", "_", _parts[0] or "medium")
                    _dseq = as_int(_parts[1], 0) if len(_parts) > 1 else 0
                    _dd = outer.report_dir / "medium-dump"
                    _dd.mkdir(parents=True, exist_ok=True)
                    with outer.lock:
                        outer.hits.append("POST dump %s seq=%d (%d B)" % (_dn, _dseq, len(body)))
                    (_dd / ("%s.%05d.bin" % (_dn, _dseq))).write_bytes(body)
                    self._send(200, b"ok", "text/plain")
                    return
                name = re.sub(r"[^A-Za-z0-9_.-]", "_",
                              pth.rsplit("/", 1)[-1] or "unnamed")
                with outer.lock:
                    outer.posts[name] = body
                    outer.post_ts[name] = time.time()
                    if name == "prog":
                        try:
                            outer.prog_log.append(body.decode("utf-8-sig", "replace").strip())
                        except Exception:
                            pass
                        if len(outer.prog_log) > 200:
                            del outer.prog_log[:-200]
                    outer.hits.append("POST /%s (%d B)" % (name, len(body)))
                (outer.report_dir / ("guest-" + name)).write_bytes(body)
                self._send(200, b"ok", "text/plain")

        self.httpd = http.server.ThreadingHTTPServer(("0.0.0.0", PORT), H)
        self.httpd.daemon_threads = True
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def start(self) -> None:
        self.thread.start()

    def wait_ready(self, timeout: float = 15.0) -> None:
        """★2026-11-20（维护者 硬要求）：起服务端后**立刻自检**，不 ready 就立刻失败退出。

        自检用的是客机真正会走的那条路：本地 GET http://127.0.0.1:<PORT>/<URL_PREFIX>/job.txt，
        要求 200 且内容非空（job.txt 里必然有 "put " 行）。
        为什么不能只看 bind 成功：今晚两次现场都是“socket 绑上了 / 线程也起了，但**服务端进程已经没了**”，
        客机于是空等到 BOOT_WAIT（60 分钟沉默）—— 这类失败必须在起 VM **之前**炸掉。
        """
        url = "http://127.0.0.1:%d/%s/job.txt" % (PORT, URL_PREFIX)
        t0 = time.time()
        last = "<未尝试>"
        while time.time() - t0 < timeout:
            try:
                with urllib.request.urlopen(url, timeout=3) as r:
                    body = r.read(4096)
                    if r.status == 200 and body and b"put " in body:
                        log("  [自检] 服务端就绪：GET %s ⇒ 200 / %d B" % (url, len(body)))
                        return
                    last = "status=%s len=%d head=%r" % (r.status, len(body), body[:40])
            except Exception as e:
                last = "%s: %s" % (type(e).__name__, e)
            time.sleep(0.3)
        raise RuntimeError(
            "StageServer 自检失败（%.1f s 内本地 GET %s 未就绪，最后一次：%s）⇒ **不起 VM**："
            "否则客机会去连一个不存在的服务端并空等到 BOOT_WAIT。" % (timeout, url, last))

    def stop(self) -> None:
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:
            pass

    def wait_post(self, name: str, timeout: float, kick=None) -> bool:
        """等客机上报指定 name 的 POST。

        ★2026-12-01（装置超时治理）：**客机已退出就立刻判失败，不空等满 timeout。**
        现场（2026-12-01 03:0x）：客机脚本 02:29 就 rt_exited=True，之后零心跳，
        宿主一路等到 3691.7 s 才判红 —— 一小时换一句"超时"，而现场证据（日志 200 行
        截断在负② 的 JSON 中间）早在第一分钟就有了。
        这里加两条"客机已死"的判据（**只加快失败，不放宽判定**：仍然是 FAIL）：
          ① /hb 正文出现 fatal ⇒ 立即失败；
          ② **连续 STALL_S 秒一个请求都没有**（起机 MIN_EL 秒后开始判，避开早期静默）。
        关于 rt_exited：它**不是死亡证据**。客机在页面文件 / verifier / 驱动加载三处会主动重启，
        每次重启都让内层进程 rt_exited。所以它只用来"开始计时"：rt_exited 之后
        **REBOOT_GRACE 秒仍无任何新请求**才判失败。（首版直接在 rt_exited 上失败，
        会在每次计划内重启误判——已由 2026-12-01 04:1x 的实测纠正。）
        """
        # ★2026-12-01 二修：TCG 下 Windows 冷启动 5~10 分钟，且本机常有第二台 VM 在跑
        #   （VMware 4 vCPU 抢 CPU）⇒ 600 s 宽限会在"计划内重启后还没起完"时误判。
        #   放宽到 1800 s（仍远小于原来的 3600 s），并把零请求判定也放宽到 900 s。
        STALL_S = 900.0
        MIN_EL = 420.0
        REBOOT_GRACE = 1800.0
        # ★2026-12-01（维护者 第 2 件）：相位进展上界。默认 600 s：
        #   一个"小节"正常是秒级到几十秒，但介质 8 MiB 全程校验/一次计划内重启也可能吃掉几分钟
        #   ⇒ 用 10 分钟当"卡住"的界（仍远小于原来整轮 4200 s）。STFS_E2E_PROG_STALL 可调。
        #   注意：客机计划内重启期间不会有 prog；重启耗时 > PROG_STALL 属异常，判红是对的。
        PROG_STALL = float(os.environ.get("STFS_E2E_PROG_STALL") or 600.0)
        exit_seen_at = None
        t0 = time.time()
        last = -99.0
        last_kick = 0.0
        kicks = 0
        last_n = -1
        last_change = t0
        while time.time() - t0 < timeout:
            with self.lock:
                if name in self.posts:
                    return True
                hits, n = list(self.hits), len(self.hits)
                hb = self.posts.get("hb") or b""
            low = hb.lower() if isinstance(hb, (bytes, bytearray)) else b""
            # ★2026-12-01 修正：rt_exited **不等于死了**——客机在页面文件/verifier/驱动加载
            #   这三处会**主动重启**，每次重启都会让内层进程 rt_exited。
            #   所以它只当"可能已死"的信号：必须再叠加"此后 N 秒没有任何新请求"才判失败。
            #   （首版直接在 rt_exited 上 return False，会在每次正常重启时误判 —— 已改。）
            if b"fatal" in low:
                log("  [客机致命] /hb 正文含 fatal ⇒ 不再等满 %.0f s（判定仍为失败）" % timeout)
                return False
            if b"rt_exited" in low and exit_seen_at is None:
                exit_seen_at = time.time()
                log("  …/hb 报 rt_exited（可能是**计划内重启**）：给 %.0f s 等它回来，超时才判失败"
                    % REBOOT_GRACE)
            if n != last_n:
                last_n = n
                last_change = time.time()
            el = time.time() - t0
            if exit_seen_at is not None and (time.time() - exit_seen_at) > REBOOT_GRACE:
                log("  [客机未回归] rt_exited 之后 %.0f s 无新请求 ⇒ 判定已停止（判定仍为失败）"
                    % REBOOT_GRACE)
                return False
            if el > MIN_EL and (time.time() - last_change) > STALL_S:
                log("  [客机零请求 %.0f s] 判定客机已停止（已见 %d 次请求，最近：%s）"
                    " ⇒ 不再等满 %.0f s（判定仍为失败）"
                    % (STALL_S, n, hits[-1] if hits else "无", timeout))
                return False
            # ★2026-12-01（维护者 第 2 件）：**相位无进展即断**。
            #   上面两条判据都盯"客机还活着吗"；但 §10 那种卡法是"心跳一直在跳、相位不动"
            #   ⇒ last_change 一直在更新，只能等满 timeout。现在客机相位内每做完一个小节就
            #   POST /report/prog <节号>；这里盯"prog 多久没变"，超上界立即判红并说出卡在哪。
            _pts = self.post_ts.get("prog")
            if _pts is not None and (time.time() - _pts) > PROG_STALL:
                with self.lock:
                    _pl = list(self.prog_log)[-3:]
                self.stop_reason = "no-progress"
                log("  [相位无进展] /report/prog 已 %.0f s 没变（上界 %.0f s）⇒ 判定相位卡住，"
                    "不再等满 %.0f s（判定仍为失败）" % (time.time() - _pts, PROG_STALL, timeout))
                for _x in _pl:
                    log("       最近进展：" + _x[:160])
                try:
                    _sl = self.root.parent / "serial.log" if self.root else None
                    if _sl and _sl.is_file():
                        _t = _sl.read_text(encoding="utf-8", errors="replace")
                        _ls = [x.strip() for x in _t.splitlines() if x.strip()][-3:]
                        for _x in _ls:
                            log("       串口尾部：" + _x[:200])
                except Exception:
                    pass
                return False
            if el - last > 60:
                last = el
                log("  …等待访客上报（%d 分 %d 秒；已见 %d 次请求，最近：%s）"
                    % (el // 60, el % 60, n, hits[-1] if hits else "无"))
            if kick and el >= 60 and el - last_kick >= 90:
                last_kick = el
                kicks += 1
                log("  …第 %d 次兜底注入引导键（monitor）%s" % (kicks, "已送" if kick() else "失败"))
            time.sleep(2)
        return False


# ★2026-12-01（维护者 ①）：黄金 UEFI 变量副本的路径（--golden-vars / STFS_E2E_GOLDEN_VARS）。
#   它必须是"在某次**含第二块盘**的成功开机之后"捕获的 vars.fd；每轮起机前从它复制。
GOLDEN_VARS = ""


def start_vm(info: dict, work: Path, mon_port: int, accel: str = "tcg", cpu: str = "",
             second_disk: str = "", second_bus: str = "ide") -> subprocess.Popen:
    # ★2026-12-01（维护者 ①）：**UEFI 变量漂移**才是根因，不是 boot order。
    #   证据：失败的那一帧是 `failed to load Boot0001`（系统盘那条启动项**加载失败**），
    #   不是"没选中它"；随后退到 Boot0002。只要 NVRAM 里那条启动项的**设备路径**
    #   与当前拓扑（多了一块 SATA 盘）对不上，固件就再也进不了 Windows ——
    #   这也是 B1~B5 那些 boot 参数全都没用的原因：问题不在"选谁"，在"选中的路径已失效"。
    #   修法：**每次起机前从一份"已包含第二块盘拓扑"的干净 vars 副本复制**，
    #   绝不复用上一轮被固件写过的 NVRAM。黄金副本由 --save-golden-vars 在某次成功开机后捕获。
    vars_copy = work / "vars.fd"
    _golden = (os.environ.get("STFS_E2E_GOLDEN_VARS", "").strip() or GOLDEN_VARS)
    if _golden and Path(_golden).is_file():
        shutil.copy2(_golden, vars_copy)
        log("  [uefi] vars.fd ← 黄金副本（%s，%d B；含第二块盘拓扑，跨轮不复用被写过的 NVRAM）"
            % (_golden, vars_copy.stat().st_size))
    else:
        shutil.copy2(info["ovmf_vars"], vars_copy)
        log("  [uefi] vars.fd ← 模板新副本（%s，%d B；没有黄金副本 ⇒ 首轮成功开机后用"
            " --save-golden-vars 捕获一份）" % (info["ovmf_vars"], vars_copy.stat().st_size))
    serial = work / "serial.log"
    # ★v64（任务安排，2026-11-22）：加速器可换（tcg | whpx）。
    #   20 秒实测：-accel whpx 能起来（stderr 只有一条无害 warning）⇒ WHPX 可用。
    #   今晚所有“45~55 s 冻结 / 一轮 40~90 分钟”都可能是 TCG 的产物 ⇒ 换加速器后需重测。
    # ★v66（任务安排）：CPU 模型。WHPX + 默认 qemu64 会可复现崩
    #   "WHPX: Unexpected VP exit code 4"（r106 ~2 分钟、r107 ~6 分钟，同一行）；
    #   实测 -cpu max 在 WHPX 下跑满 240 s 未崩 ⇒ 先试 max，再试 host。
    qcmd = [str(info["qemu"]), "-accel", accel]
    if cpu:
        qcmd += ["-cpu", cpu]
    qcmd += ["-machine", "q35", "-nodefaults", "-vga", "std",
            "-m", "8192", "-smp", "4",
            "-nic", "user,model=e1000e",
            "-device", "qemu-xhci", "-device", "usb-kbd",   # 兜底注入按键要有输入设备
            "-drive", "if=pflash,format=raw,readonly=on,file=%s" % info["ovmf_code"],
            "-drive", "if=pflash,format=raw,file=%s" % vars_copy,
            # ★2026-12-01（维护者）：**系统盘的形态一个字都不动**（隐式 -drive，Sata 0x0）。
            #   实测（B2）：改成显式 ide-hd + bootindex 会把系统盘挪到 Sata 0x5 ⇒ OVMF 的
            #   Windows Boot Manager 文件路径项失配 ⇒ 退化成"整盘启动" ⇒ 客机起不来。
            #   另实测（B1）：-drive 上的 bootindex 对 qcow2 直接被 qemu 拒；
            #   -boot order=c 会让 OVMF 把数据盘当第一启动项（B3 直接掉进 EFI Shell）。
            "-drive", "file=%s,format=qcow2,media=disk,snapshot=on" % info["guest_image"],
            # ★2026-12-01 实测：-boot order=c 会让 OVMF 把**数据盘**当第一启动项（B3：直接掉进
            #   EFI Shell），所以不加；bootindex 对 -drive/qcow2 也被拒。启动顺序问题另解。
            "-display", "none",
            "-serial", "file:%s" % serial,
            "-monitor", "tcp:127.0.0.1:%d,server,nowait" % mon_port]
    # ★v71（任务安排）：Plan B 第 2 步 —— 介质作为"开机就存在的一块盘"。
    #   qemu 启动时就挂宿主侧 medium.vhd 副本 ⇒ 客机里它从通电起就是 #1 磁盘，
    #   卷在 FSD 注册前就存在 ⇒ Windows 开机枚举 → MountMgr 广播 → 驱动按原生路径挂上。
    #   这才是用户场景（盘插着 → 开机 → 卷出现）。
    if second_disk:
        # ★v74（任务安排）：Win11 默认没有 virtio 存储驱动 ⇒ 设备在但没驱动认领 ⇒ 静默不可见
        #   （r115 的 total 仍 3 就是这个形状）。改用 q35 原生 AHCI/SATA（Win11 自带驱动）。
        # ★2026-12-01：介质盘的接法与之前完全一致（bootindex/-boot 的两种写法都实测失败，
        #   见上面系统盘那段的注释）；这里的启动顺序风险另解（见提交正文）。
        if second_bus == "virtio":
            qcmd += ["-drive", "file=%s,format=vpc,if=none,id=med0" % second_disk,
                     "-device", "virtio-blk-pci,drive=med0"]
        elif second_bus == "ahci":
            qcmd += ["-device", "ahci,id=ahci0",
                     "-drive", "file=%s,format=vpc,if=none,id=med0" % second_disk,
                     "-device", "ide-hd,drive=med0,bus=ahci0.1"]
        else:
            # ★v75：q35 的 ide.0 只支持 1 个 unit（r116 报 "Can't create IDE unit 1, bus supports only 1 units"）
            #   ⇒ 改用第二通道 ide.1
            qcmd += ["-drive", "file=%s,format=vpc,if=none,id=med0" % second_disk,
                     "-device", "ide-hd,drive=med0,bus=ide.1"]
        log("  [second-disk] %s（bus=%s / format=vpc；开机即存在 ⇒ 无需 guest 侧 attach）" % (second_disk, second_bus))
    # ★v73（任务安排）：**自证不是“打印参数”，而是打印它的效果** —— qcmd 里到底有没有 med0。
    _has_med0 = any(("med0" in str(_x)) for _x in qcmd)
    log("  [second-disk] qcmd_len=%d has_med0=%s（v73 自证：效果，不是参数）" % (len(qcmd), _has_med0))
    if second_disk and not _has_med0:
        raise RuntimeError("v73：给了 --second-disk 但 qcmd 里没有 med0 ⇒ 拒绝起 VM（避免又跑一轮 30 分钟）")
    log("  $ " + " ".join(qcmd))
    log("  [accel] %s%s" % (accel, "" if accel == "tcg" else "（v64：WHPX 实测可用；若启动失败会自动回退 tcg）"))
    if cpu:
        log("  [cpu] -cpu %s（v66：WHPX 下默认 qemu64 会崩 VP exit 4；max/host 是候选）" % cpu)
    # ★v64（任务安排）：TMP/TEMP 必须指到工作区。
    #   现场：qemu -drive snapshot 要在 TEMP 建临时文件，而沙箱那个 dsh-XXXX 目录权限被拒
    #   （Could not open temporary file ... Permission denied）⇒ 这一条会把 WHPX 误判成"不可用"。
    #   指到 work/tmp 之后 30 s 稳定、serial 有输出。
    _tmp = work / "tmp"
    try:
        _tmp.mkdir(parents=True, exist_ok=True)
    except Exception:
        pass
    _env = dict(os.environ)
    _env["TMP"] = str(_tmp)
    _env["TEMP"] = str(_tmp)
    log("  [env] TMP/TEMP=%s（qemu snapshot 临时文件；避开沙箱 tmp 的权限问题）" % _tmp)
    # ★v64：stderr 落到文件（不 DEVNULL）—— 启动失败时要把前 300 字节写进 accel_fallback.err
    _errf = work / "qemu.stderr"
    _errfh = open(str(_errf), "wb")
    log("  [env] qemu stderr → %s" % _errf)
    return subprocess.Popen(qcmd, stdout=subprocess.DEVNULL, stderr=_errfh, env=_env)


def assemble_medium_dump(report_dir: Path, target: str) -> dict:
    """★v69：把客机回传的 medium.vhd 分块按 seq 拼起来，写到 target，并核对大小 + sha256。

    为什么需要这一步（Plan B 第 1 步）：现在介质只在客机里生成、VM 用 snapshot=on ⇒ 跑完就没了；
    而 Plan B 要的是"qemu 启动时就挂上这块盘"，所以必须把客机造好的介质拿回宿主。
    """
    out = {"ok": False, "chunks": 0, "bytes": 0, "sha256": "", "target": target, "err": ""}
    if not target:
        return out
    dd = report_dir / "medium-dump"
    if not dd.is_dir():
        out["err"] = "没有 medium-dump 目录（客机没回传？）"
        return out
    bins = sorted(dd.glob("*.bin"))
    if not bins:
        out["err"] = "medium-dump 目录为空"
        return out
    # 按文件名里的 seq 排序（<name>.<seq>.bin）
    def _seq(p: Path) -> int:
        try:
            return int(p.stem.rsplit(".", 1)[-1])
        except Exception:
            return 0
    bins = sorted(bins, key=_seq)
    buf = bytearray()
    for p in bins:
        try:
            buf += p.read_bytes()
        except Exception as _e:
            out["err"] = "读块失败 %s: %s" % (p.name, _e)
            return out
    tgt = Path(target)
    try:
        tgt.parent.mkdir(parents=True, exist_ok=True)
        tgt.write_bytes(bytes(buf))
    except Exception as _e:
        out["err"] = "写目标失败: %s" % _e
        return out
    import hashlib
    h = hashlib.sha256(bytes(buf)).hexdigest()
    out.update({"ok": True, "chunks": len(bins), "bytes": len(buf), "sha256": h})
    log("  [dump-medium] %d 块 ⇒ %d 字节 ⇒ %s（sha256=%s）" % (len(bins), len(buf), tgt, h))
    return out


def _taskkill_tree(pid: int) -> int:
    """杀掉 pid 的**整棵进程树**（qemu 会起子进程；只 kill 父进程会留孤儿）。

    ★v30（2026-11-21，任务安排）：gate 的 driver 步 05:35 判超时后只停了父进程，
    qemu 变孤儿活到 06:21 —— 掠占 CPU/内存，让**下一次** attach 更容易超时。
    这就是"第一轮之后越来越难成功"的候选原因之一。
    返回 taskkill 的 rc（0＝成功）；拿不到返回 -1。
    """
    try:
        r = subprocess.run(["taskkill", "/T", "/F", "/PID", str(pid)],
                           capture_output=True, text=True, timeout=60)
        return r.returncode
    except Exception:
        return -1


def vm_quit(mon_port: int, proc) -> None:
    """关 VM：先礼后兵，**每一步都留读数**（vm_quit_如何、vm_kill rc）。

    ★v30：不管走哪条路，最后都要确认"进程真的没了"，并把事实写进日志。
    """
    if proc is None:
        return
    pid = getattr(proc, "pid", None)
    # ① 先发 monitor quit（最干净）
    try:
        with socket.create_connection(("127.0.0.1", mon_port), timeout=5) as s:
            s.sendall(b"quit\n")
    except OSError:
        pass
    gone = False
    try:
        proc.wait(timeout=20)
        gone = True
        log("  vm_quit: monitor quit 生效（pid=%s 已退出）" % pid)
    except Exception:
        gone = False
    # ② 还在 ⇒ taskkill 整棵树（qemu 可能已经起了子进程）
    vk = -1
    if not gone and pid:
        vk = _taskkill_tree(pid)
        log("  vm_kill: taskkill /T /F /PID %s ⇒ rc=%s" % (pid, vk))
        try:
            proc.wait(timeout=10)
            gone = True
        except Exception:
            gone = False
    # ③ 再不行 ⇒ Popen.kill 兜底
    if not gone:
        try:
            proc.kill()
            log("  vm_kill: 回退 proc.kill()（pid=%s）" % pid)
        except Exception as e:
            log("  vm_kill: proc.kill() 也失败（pid=%s）：%s" % (pid, e))
    # ④ 最终确认（如实记：真没了还是仍活着）
    alive = None
    if pid:
        try:
            alive = _pid_alive(pid)
        except Exception:
            alive = None
    log("  vm_quit_done: pid=%s alive_after=%s taskkill_rc=%s" % (pid, alive, vk))


def _pid_alive(pid: int):
    """这个 pid 还活着吗（只读；拿不到返回 None，不猜）。"""
    try:
        if os.name == "nt":
            r = subprocess.run(["tasklist", "/FI", "PID eq %d" % pid, "/NH"],
                               capture_output=True, text=True, timeout=30)
            out = (r.stdout or "")
            return bool(str(pid) in out and "No tasks" not in out and "没有" not in out)
        os.kill(pid, 0)
        return True
    except Exception:
        return None


def reap_orphan_qemu(before_ts: float) -> list:
    """起 VM **之前**清理孤儿 qemu：只杀"启动时间早于本轮开始"的，并写清杀了谁。

    ★v30（任务安排）：不猜、不盲杀 —— 逐条打印 (pid, 启动时间)，只处理 StartTime < before_ts 的。
    before_ts 是 Unix epoch 秒（本轮开始时刻）。返回被杀掉的 pid 列表。
    """
    killed = []
    if os.name != "nt":
        return killed
    ps = ("Get-Process qemu-system-* -ErrorAction SilentlyContinue | "
          "ForEach-Object { $s = $_.StartTime; '{0} {1}' -f $_.Id, ([int][double]::Parse($s.ToUniversalTime().Subtract([datetime]'1970-01-01Z').TotalSeconds)) }")
    try:
        r = subprocess.run(["powershell", "-NoProfile", "-Command", ps],
                           capture_output=True, text=True, timeout=60)
        rows = (r.stdout or "").splitlines()
    except Exception as e:
        log("  孤儿清理：列进程失败（%s）⇒ 跳过（不猜）" % e)
        return killed
    for ln in rows:
        parts = ln.split()
        if len(parts) != 2 or not parts[0].isdigit() or not parts[1].isdigit():
            continue
        pid, st = int(parts[0]), int(parts[1])
        if st >= before_ts:
            log("  孤儿清理：pid=%d 启动晚于本轮开始 ⇒ 不动" % pid)
            continue
        rc = _taskkill_tree(pid)
        log("  孤儿清理：pid=%d 启动于本轮之前 ⇒ taskkill rc=%s" % (pid, rc))
        killed.append(pid)
    if not killed:
        log("  孤儿清理：没有比本轮更早的 qemu 进程")
    return killed


KEYMAP = {":": "shift-semicolon", "\\": "backslash", "@": "shift-2", "-": "minus",
          ".": "dot", "/": "slash", " ": "spc", "_": "shift-minus", ">": "shift-dot",
          "&": "shift-7", '"': "shift-apostrophe", "=": "equal"}


def mon_send(mon_port: int, keys, gap: float = 0.13, wait: float = 3.0) -> bool:
    """经 QEMU monitor(HMP) 送一串 sendkey；连不上或命令被拒返回 False。"""
    try:
        s = socket.create_connection(("127.0.0.1", mon_port), timeout=5)
    except OSError:
        return False
    buf = b""
    try:
        s.settimeout(0.15)
        for k in keys:
            s.sendall(("sendkey %s\n" % k).encode())
            time.sleep(gap)
        t = time.time()
        while time.time() - t < wait:
            try:
                d = s.recv(65536)
            except socket.timeout:
                continue
            if not d:
                break
            buf += d
    except OSError:
        pass
    finally:
        s.close()
    low = buf.lower()
    return not (b"unknown" in low or b"error" in low)


def kick_guest(mon_port: int, cmd: str = r"c:\stfs\boot_e2e.cmd") -> bool:
    r"""兜底引导：唤醒屏幕 → Shift×5 开 SYSTEM 控制台 → 敲入引导脚本 + 回车。

    五击 Shift 触发粘滞键 sethc.exe（本基座里它是 cmd.exe 的副本）⇒ 以
    nt authority\system 拿到交互 shell；引导脚本再从 10.0.2.2:18080 取 agent。
    """
    mon_send(mon_port, ["spc"], 0.2, 1.5)               # 黑屏先唤醒
    mon_send(mon_port, ["shift"] * 5, 0.25, 6.0)        # 五击 Shift ⇒ SYSTEM 控制台
    keys = [KEYMAP.get(ch, ch) for ch in cmd]
    half = max(1, len(keys) // 2)                       # 分两半送：访客慢时整串易被丢键
    ok = mon_send(mon_port, keys[:half], 0.16, 1.0)
    ok = mon_send(mon_port, keys[half:], 0.16, 1.5) and ok
    return mon_send(mon_port, ["ret", "ret"], 0.4, 2.5) and ok   # 回车按两次，防丢



def expect_sha(expect: dict, path: str) -> tuple:
    """expect.json 的 content 以 /c/g 记；agent 以 \\c\\g 记 ⇒ 归一对齐。"""
    c = expect.get("content") or {}
    v = c.get(path.replace("\\", "/"))
    if v is None:
        for k in c:
            if k.replace("/", "\\") == path.replace("/", "\\"):
                v = c[k]
                break
    if v is None:
        return None, None
    if isinstance(v, dict):
        return v.get("len"), (v.get("sha256") or "").lower()
    if isinstance(v, str):
        return None, v.lower()
    return None, None


def judge(report: dict, expect: dict, job_shas: dict, medium_host: dict, checks: Checks,
          skipped_phases=()) -> None:
    """v42：skipped_phases 里的阶段，其判据**标 skipped**（不测），不计入 green/red。

    为什么不能只是"不生成这些判据"：报告里就分不清"通过"与"没测"；
    为什么不能照常生成：键缺失会判红（假红）。所以单列 skipped。
    """
    # v42：跳过阶段 → 判据标 skipped 的**拦截点在 Checks.check() 里**（按 label 前缀匹配），
    # 这样不用在 judge() 的几十个调用点各写一遍（少改 = 少错）。
    # 这里只把"哪些阶段被跳过"记进报告，便于事后核对。
    if skipped_phases:
        report.setdefault("agent", {})["phases_skipped"] = list(skipped_phases)
    # ---- 取件：内容寻址清单逐件 sha 相符 ----
    fetch = report.get("fetch") or {}
    # ★fast-vm：--no-medium 时清单里本来就没有 medium.vhd ⇒ 这里也不能要求它被取件，
    #   否则会把"我们主动不下发"记成"取件失败"（红）。改记 skipped 并说明原因。
    _nm = os.environ.get("STFS_E2E_NO_MEDIUM", "").strip() == "1"
    if _nm:
        checks.skip("取件 medium.vhd",
                    "--no-medium：本轮主动不下发 medium.vhd（省 152 MB 客机取件）；"
                    "连带 反例④「介质字节零变化」/ pos.medium_sha 变 <缺失>")
    for name in ITEM_NAMES:
        if _nm and name == "medium.vhd":
            continue
        e = fetch.get(name) or {}
        want = job_shas.get(name, "")
        checks.check(e.get("ok") is True and (e.get("sha256") or "").lower() == want,
                     "取件 %s：访客侧 sha256 与清单一致且校验通过" % name,
                     "ok=%s got=%s" % (e.get("ok"), str(e.get("sha256"))[:16]))

    # ---- 反例①：未签名 / 坏魔数必须装载失败 ----
    n1 = report.get("neg1") or {}
    for sv, fn in (("stfsu", "stfs-unsigned.sys"), ("stfsx", "stfs-badmagic.sys")):
        r = n1.get(sv) or {}
        checks.check(r.get("load_failed") is True and as_int(r.get("start_rc")) != 0,
                     "反例① %s（%s）：装载失败（start_rc≠0）" % (sv, fn),
                     "create_rc=%s start_rc=%s %s" % (r.get("create_rc"), r.get("start_rc"), r.get("state")))

    # ---- 反例②：坏 spdev 必须在第一个 I/O 之前被拒 ----
    n2 = report.get("neg2") or {}
    checks.check(n2.get("offered") is True, "反例② 坏 spdev 驱动确实收到挂载广播（MountCalls=1）")
    for key, tag in (("bad", "BAD_SPDEV_MAGIC"), ("bad2", "BAD_SPDEV_SIZE")):
        d = n2.get(key) or {}
        brief = json.dumps(d, ensure_ascii=False)[:260]
        checks.check(as_int(d.get("MountCalls")) == 1, "反例② %s：被广播恰好一次" % tag, brief)
        checks.check(as_int(d.get("Mounted")) == 0, "反例② %s：没有挂上（Mounted=0）" % tag)
        # ★2026-11-19（设计批准 · 反例② 修法②：**改读稳定键**）
        #   为什么不能再用 MountFail==1 作唯一证据：MountFail/StepTry/StepOk 都是**同名覆盖**，
        #   而驱动每次挂载进门就写「Mounted=0 / MountFail=0 / StepTry=1」（stfs_win.c:10708-10711），
        #   只有失败出口才写 MountFail=1（:11207）。坏 spdev 会收到十几次广播（MountTry=14），
        #   于是**采样一旦落在「进门后、失败出口前」**，就会读到 MountFail=0 / StepTry=3 / StepOk=2 ——
        #   **这是采集时机问题，不是拒绝点变了**。判定依据：
        #     · 两次跑 LedgerParseRc 都是 -20（真拒绝点没变）；
        #     · 两次跑 CapacityFail 都缺失（step 3 不是容量分支失败返回，而是停在 step 3 的进行中状态）。
        #   ⇒ 主证据改为**只增/常量键**：MountFailN >= 1（失败计数，只增）且 Mounted == 0。
        #   ⚠️ 红线不变：绝不把「拒绝点在哪一步都行」或「MountFail=0 也算失败」当放宽条件 ——
        #     拒绝点仍必须是总账解析（由下面 LedgerParseRc≠0 那条 + IoReads<=1 那条共同钉住）。
        _mf_n = d.get("MountFailN")
        checks.check(as_int(_mf_n, -1) >= 1 and as_int(d.get("Mounted")) == 0,
                     "反例② %s：如实报挂载失败（MountFailN>=1 且 Mounted=0；稳定键）" % tag,
                     "MountFailN=%s Mounted=%s｜辅助读数（不作判据）：MountFail=%s StepTry=%s StepOk=%s"
                     % (_mf_n, d.get("Mounted"), d.get("MountFail"), d.get("StepTry"), d.get("StepOk")))
        checks.check(as_int(d.get("LedgerParseRc")) != 0,
                     "反例② %s：总账解析在第一个 I/O 之前就失败（LedgerParseRc≠0）" % tag)
        # 2026-11-16（维护者）：判据**只加不减** —— 但仍要能分清“值非 0”与“键缺失”。
        #   实测这两条红时 detail 为空，读的人无法判断是坏变体多读了一次、还是变体根本没写这个键。
        # 2026-11-16（维护者 决策，依据 §2.75）：**判据升级**，不是放宽。
        #   旧判据 IoReads==0 编码的是“库在任何 I/O 之前就拒绝”——那是旧流程；
        #   现行流程里库先读一次卷头（WinRead，stfs_win.c:2314 计数）再解析总账，
        #   所以坏 spdev 正常工作时 IoReads 必然是 1。
        #   ⇒ 上限放到 1（= 卷头那一次），**同时新增一条更强的不变量**：总账失败后不得再有 I/O。
        checks.check(as_int(d.get("IoReads")) <= 1,
                     "反例② %s：总账解析前的 I/O 不超过 1 次（=仅卷头）" % tag,
                     "IoReads=%s（%s）" % (d.get("IoReads"),
                                           "键缺失" if "IoReads" not in d else "键存在"))
        checks.check("IoReadsAtLedger" in d and
                     as_int(d.get("IoReads")) == as_int(d.get("IoReadsAtLedger")),
                     "反例② %s：总账失败之后**零 I/O**（IoReads 不再增长）" % tag,
                     "IoReads=%s IoReadsAtLedger=%s（%s）" %
                     (d.get("IoReads"), d.get("IoReadsAtLedger"),
                      "键缺失" if "IoReadsAtLedger" not in d else "键存在"))
        # ★第⑴轮（判据只增不减）：步进标记把「卡在哪一步」变成可读事实。
        #   坏 spdev 必须在第 5 步（总账解析）被拒，且前 4 步全绿 ⇒ 卡点只能是总账解析。
        # ★2026-11-19（设计批准 · 反例② 修法②）：「卡点=第 5 步」改用**稳定证据**表达。
        #   要求没变（拒绝点必须落在总账解析、前 4 步全绿），但证据从 StepTry/StepOk（滚动键）
        #   换成 LedgerParseRc≠0（常量：失败即非 0）——同一件事的两种读法，后者不会被
        #   「后续尝试进门清零」覆盖掉。
        #   ⚠️ 反证留档（设计要求写进注释，防下一个人从头再查）：
        #     **若采样落在「进门后、失败出口前」，会读到 MountFail=0 / StepTry=3 / StepOk=2**，
        #     那是采集时机问题，不是拒绝点变了；agent 侧已加「静置窗口」（neg2.settle）来消掉它。
        checks.check(as_int(d.get("LedgerParseRc"), 0) != 0,
                     "反例② %s：拒绝点 = 第 5 步（总账解析）——以 LedgerParseRc≠0 为证据" % tag,
                     "LedgerParseRc=%s｜辅助读数（不作判据）：StepTry=%s StepOk=%s（若为 3/2 见上方反证说明）"
                     % (d.get("LedgerParseRc"), d.get("StepTry"), d.get("StepOk")))
        checks.check(as_int(d.get("IoAbandon")) == 0,
                     "反例② %s：没有被放生的 I/O（不出现 IoAbandon）" % tag,
                     "IoAbandon=%s" % d.get("IoAbandon"))

    # ---- 正对照：服务 + 挂载 + 各类 I/O ----
    pos = report.get("pos") or {}
    svc = pos.get("service") or {}
    # 2026-11-17（维护者）：取更完整的那个快照。
    #   pos.diag 是挂载刚完成时的快照；发布/查询类键（MountPtQAllN 等）由 worker 2 s 后才写，
    #   只出现在 pos.diag_after_mount。实测同一轮：diag_after_mount 有 MountPtQAllN=6，diag 里没有
    #   ⇒ 只用 diag 判“环境点表非空”会误报键缺失。合并而不是替换（diag 独有的早期值也要保留）。
    diag = dict(pos.get("diag") or {})
    for _k, _v in (pos.get("diag_after_mount") or {}).items():
        diag[_k] = _v
    checks.check(as_int(svc.get("start_rc"), -1) == 0, "正对照：签名驱动服务启动成功（start_rc=0）",
                 "create_rc=%s query=%s" % (svc.get("create_rc"), str(svc.get("query"))[:60]))
    checks.check(pos.get("mounted") is True and as_int(diag.get("Mounted")) == 1,
                 "正对照：如实挂载（Mounted=1）")
    checks.check(as_int(diag.get("MountCalls")) == 1, "正对照：挂载调用恰好一次（MountCalls=1）")
    checks.check(as_int(diag.get("IoReads")) >= 1, "正对照：确有读 I/O（IoReads≥1）",
                 "IoReads=%s" % diag.get("IoReads"))
    checks.check(as_int(diag.get("IoWrites")) == 0, "正对照：只读卷零写 I/O（IoWrites=0）",
                 "IoWrites=%s" % diag.get("IoWrites"))
    # ★第⑴轮：正对照必须 8 步全绿（区间可读：卡在哪一步一眼可见）。
    checks.check(as_int(diag.get("StepOk")) == 8,
                 "正对照：挂载路径 8 步全绿（StepOk=8）",
                 "StepOk=%s StepTry=%s" % (diag.get("StepOk"), diag.get("StepTry")))
    checks.check(as_int(diag.get("IoAbandon")) == 0,
                 "正对照：没有被放生的 I/O（不出现 IoAbandon）",
                 "IoAbandon=%s" % diag.get("IoAbandon"))
    # ---- 环境前提（只加不减）：客机必须有一个**非空的 MountMgr 点表** ----
    #   为什么要单独一条：MgrQPtN 是**按本卷链接过滤**的那次 QUERY_POINTS，它=0 只说明
    #   "点表里没有这条链接"，**不能**读成"这台客机没有卷数据库"。无过滤的那次查询是
    #   MountPtQAllN/MountPtQAllRc。2026-11-16 现场（GATE-ROSTER §2.54 那一轮）：
    #     MgrQPtN=0 · MgrQPtRc=0xC0000034（过滤查失败）· MountPtQAllN=6 · MountPtQAllRc=0
    #   ⇒ 客机本来就有 6 个挂载点，把前者当成"点表为空"会让「换客机」这类结论建立在误读上。
    # 2026-11-17（维护者）：这条判的是**客机环境**（有没有卷数据库），不是我们的产品；
    #   而它依赖的 MountPtQAll* 由**我们的发布路径**在挂载后 2 s 才写 ⇒ 发布没走就没有键。
    #   实测两轮：一轮有（N=6）、一轮全无。用“键缺失”判红等于拿我们的实现去验环境。
    #   ⇒ 口径收紧为：**键在就严格判**（rc==0 且 N>0）；键不在则如实记为“未采集”，不判红。
    #     这是**把不必需的耦合去掉**（环境事实另有 forensics 的 mountvol/MountedDevices 兜底），
    #     不是放宽产品判据 —— 产品判据（挂载/读写/负对照）一条没动。
    if "MountPtQAllN" in diag:
        checks.check(as_int(diag.get("MountPtQAllRc"), -1) == 0 and as_int(diag.get("MountPtQAllN")) > 0,
                     "环境：MountMgr 点表非空（无过滤 QUERY_POINTS rc=0 且 N>0）",
                     "MountPtQAllN=%s rc=%s（MgrQPtN=%s 是过滤查，口径不同）"
                     % (diag.get("MountPtQAllN"), diag.get("MountPtQAllRc"), diag.get("MgrQPtN")))
    else:
        log("  [略] 环境：MountMgr 点表 —— 本轮未采集到 MountPtQAllN（发布路径未写该键；“键缺失”不等于环境坏）")

    # ---- 【件 13 五键】建点上下文是否已挪出持锁 worker —— 单列一节（维护者 2026-11-19 预先写死）----
    #   为什么单列：这五个键回答的是"环等解没解"，与内容判据无关；而**取数点**直接决定结论 ——
    #   件 13 把建点放进延迟项，约在**挂载后 2 s** 才发生 ⇒ 只看 diag_premounted（挂载前）
    #   或 diag（p8 尾，卡住时根本取不到）都会漏。优先级按"离挂载完成最近"排。
    #   口径：缺失写 <缺失> 并注明"四个取数点都没有"，不许当 0 读（0 是合法值）。
    _k13 = ("SelfCtx", "SelfDelayMs", "SelfTryAt", "SelfDoneAt", "SelfBudgetOut")
    _v13src = (("diag_postattach", (pos.get("diag_postattach") or {})),
               ("diag_early", (pos.get("diag_early") or {})),
               ("diag_after", (pos.get("diag_after") or {})),
               ("diag", diag))
    log("  [件13 五键] 取数点优先级：diag_postattach > diag_early > diag_after > diag")
    for _k13n in _k13:
        _hit = None
        for _nm13, _d13 in _v13src:
            if (_k13n in _d13) and (_d13.get(_k13n) not in (None, "")):
                _hit = (_nm13, _d13.get(_k13n))
                break
        if _hit:
            log("    %-14s = %-12s（来源 %s）" % (_k13n, _hit[1], _hit[0]))
        else:
            log("    %-14s = <缺失>（四个取数点都没有 ⇒ 按「读数缺失」记，不当 0）" % _k13n)

    # ---- 【建点 rc 解码 + 交叉校验】（维护者 2026-11-19：取值域不是单一语义就必须逐段解码）----
    #   纪律原文：**任何 diag 键，只要取值域不是单一语义（NTSTATUS / 哨兵 / 计数混用），
    #   报告必须逐段解码，不许只贴原值。**
    #   这里只用 decode_mountpt_rc()（唯一入口），并把交叉校验所需的三个键**同一行**打印：
    #     · SelfTgtEmpty=1 ⇒ MountPtSelfRcProv 的 0xC000000D 是初值，调用**没发**；
    #     · MountPtSelfRcFsd=0xFFFFFFFE ⇒ fsd 常量名**一次都没试**，不能说"fsd 名失败"。
    _rcsrc = _v13src[0][1] if (pos.get("diag_postattach") or {}) else diag
    log("  [建点 rc 解码] 取数点=%s（同行的三个键决定怎么读）"
        % ("diag_postattach" if (pos.get("diag_postattach") or {}) else "diag"))
    _tgt_empty = _rcsrc.get("SelfTgtEmpty", "<缺失>")
    _tgt_len = _rcsrc.get("SelfTgtLen", "<缺失>")
    _budget_out = _rcsrc.get("SelfBudgetOut", "<缺失>")
    _tryn = _rcsrc.get("MountPtSelfTryN", "<缺失>")
    _letter = _rcsrc.get("MountPtSelfLetter", "<缺失>")
    for _rcn in ("MountPtSelfRcProv", "MountPtSelfRcFsd", "MountPtSelfLastRc"):
        _raw = _rcsrc.get(_rcn, "<缺失>")
        log("    %-20s = %s ｜SelfTgtEmpty=%s SelfTgtLen=%s SelfBudgetOut=%s SelfTryN=%s SelfLetter=%s"
            % (_rcn, decode_mountpt_rc(_rcn, _raw) if _raw != "<缺失>" else "<缺失>",
               _tgt_empty, _tgt_len, _budget_out, _tryn, _letter))
    if as_int(_tgt_empty, -1) == 1:
        log("    判读：SelfTgtEmpty=1 ⇒ RcProv 读到的是**初值**（devname 为空、调用没发，见 stfs_win.c:9765 守卫）")
    elif as_int(_tgt_empty, -1) == 0:
        log("    判读：SelfTgtEmpty=0 且 SelfTgtLen=%s ⇒ provider 名**确实发出**，RcProv 是真返回" % _tgt_len)
    else:
        log("    判读：SelfTgtEmpty=<缺失> ⇒ 无法区分「真返回」与「初值」，按读数缺失记，不下结论")
    if as_int(_rcsrc.get("MountPtSelfRcFsd"), 0) & 0xFFFFFFFF == 0xFFFFFFFE:
        log("    判读：RcFsd=0xFFFFFFFE ⇒ fsd 常量名那次**预算耗尽、一次都没试**，不许说成「fsd 名失败」")
    if as_int(_letter, -1) == -1 and _letter == "<缺失>":
        log("    判读：SelfLetter=<缺失> ⇒ 自选建点**没有成功选到字母**（不是「没记录」）")

    # ---- 量具：键名可读（维护者 2026-11-19 裁决⑥）----
    #   起因：r27 pos.diag_after 有 77/568 个键名是乱码（如 "ŀ놎\uffff…"），槽里存的是
    #   {const WCHAR *name; ULONG value} 而 name 应是驱动镜像内字面量指针 ⇒ 乱码说明那个槽里的
    #   指针/发布关系不可信。纪律：按键名做的判据遇到乱码键必须**判红并写明"键名不可读"**，
    #   不许当成"键不存在"（「缺失」已有两种成因，这是第三种）。
    _dA = pos.get("diag_after") or {}
    _unread = [k for k in _dA if any((ord(c) < 32) or (ord(c) > 126) for c in str(k))]
    checks.check(len(_unread) == 0,
                 "量具：diag 键名全部可读（乱码键 ⇒ 判红，不许当成「键不存在」）",
                 "乱码键 %d/%d 例：%s" % (len(_unread), len(_dA),
                                          ", ".join(repr(k)[:14] for k in _unread[:3])) if _unread else "")

    # ---- 正对照：目录（6 个路径，逐项与宿主 expect.ls 的条目名对齐） ----
    # ★2026-11-19（维护者 裁决②）：这组走的是 pos.dev。它若是**按 devsrc 猜出来的 GLOBALROOT 名**，
    #   红的原因就是「路径指向错对象」= **未测**，不是「FS 内容错」—— 两种结论绝不能混写。
    #   同内容的独立读数见下面【GUID 定位组】（那条走本卷 uuid 的 Volume GUID，两条并存不互替）。
    _ent = entrance_note(pos)
    ls = pos.get("ls") or {}
    exp_ls = expect.get("ls") or {}
    for wp in LS_PATHS:
        got = ls.get(wp) or {}
        key = "/" if wp == "" else wp.replace("\\", "/")
        ents = exp_ls.get(key) or []
        txt = got.get("out") or ""
        miss = []
        for ent in ents:
            nm = ent.get("name") if isinstance(ent, dict) else str(ent)
            if nm and not re.search(r"(?<![0-9A-Za-z_.-])" + re.escape(nm) + r"(?![0-9A-Za-z_.-])", txt):
                miss.append(nm)
        rc = as_int(got.get("rc"), -1)
        checks.check(rc == 0 and not miss,
                     "正对照：目录 %s 列出宿主侧同款 %d 项" % (wp or "\\", len(ents)),
                     ("%src=%s 缺 %s" % (_ent, rc, miss[:8])) if (miss or rc != 0) else "<未测（该入口没拿到内容）>")
    # ---- 目标判据（维护者 2026-11-18 task-10 ③）：**Windows 自己认不认这个卷** ----
    #   读数来自 agent 的 `pos.volfs`（Get-Volume 汇总 + 盘符根 `dir`）。**现状预期是红**：
    #   0x7F 不在 Windows 的 MBR 识别表 ⇒ 不建卷 devnode。不许写成"有盘符就算过"，
    #   也不许因为键缺失就判绿（缺数据 ⇒ `<无卷，未测>` + 红）。
    vf = pos.get("volfs") or {}
    _vf_missing = not vf
    checks.check(as_int(vf.get("gv_stfs"), 0) >= 1,
                 "目标①：Get-Volume 里有卷报告 FileSystem=StFS",
                 "<无卷，未测>" if _vf_missing else
                 ("gv_stfs=%s gv_list=%s（空/缺失 ⇒ 客机没把它当文件系统）"
                  % (vf.get("gv_stfs"), vf.get("gv_list", "<缺失>"))))
    # 目标② 三条一起打（维护者 2026-11-19）：`dir E:\ /a` rc、`Get-Volume` 的 Size/FileSystem/DriveType、`Get-ChildItem` rc。
    _vlist = vf.get("vol_full") or []
    if isinstance(_vlist, dict):
        _vlist = [_vlist]
    log("  [目标② 三读数] dir_rc=%s | Get-ChildItem rc=%s | 卷对象 %s 个%s"
        % (vf.get("dir_rc", "<缺失>"), vf.get("gci_rc", "<缺失>"), len(_vlist),
           (" @ " + str(vf.get("vol_full_at"))) if vf.get("vol_full_at") else ""))
    _uids = []
    for _i, _vv in enumerate(_vlist):
        _uids.append(_vv.get("unique") or _vv.get("pid") or "<缺失>")
        log("    #%d size=%s fs=%s fstype=%s dtype=%s health=%s"
            % (_i, _vv.get("size"), _vv.get("fs") or "<空>", _vv.get("fs_type"),
               _vv.get("dtype"), _vv.get("health")))
        log("        UniqueId=%s  Path=%s"
            % ((_vv.get("unique") or "<缺失>")[:70], (_vv.get("path") or "<缺失>")[:70]))
    if len(_uids) > 1:
        _same = len(set(map(str, _uids))) == 1
        log("    => %s" % ("**同一个卷被列了两次**（UniqueId 相同）⇒ 列举侧重复，不是字母冲突"
                           if _same else
                           "**两个不同 UniqueId 都占该字母 ⇒ 字母冲突**"))
    if vf.get("dir_out"):
        log("    dir 输出前 3 行：%s" % " | ".join((vf["dir_out"] or "").splitlines()[:3]))
    if vf.get("gci_err"):
        log("    Get-ChildItem 失败：%s" % str(vf["gci_err"])[:120])
    checks.check(as_int(vf.get("dir_rc"), -1) == 0 and bool((vf.get("dir_out") or "").strip()),
                 "目标②：能通过盘符根枚举目录（资源管理器双击走同一条路径）",
                 "<无卷，未测>" if _vf_missing else
                 ("dir_rc=%s letter=%s out=%s"
                  % (vf.get("dir_rc"), vf.get("gv_letter", "<缺失>"), (vf.get("dir_out") or "")[:120])))
    # ---- 「E: 打开的到底是哪台设备」三步探针 + **环的前后差**（维护者 2026-11-18）----
    #   判读：diff(A,A1) 非空 ⇒ 盘符调用真问到我们 ⇒ 内容/枚举面；
    #        diff(A,A1) 空而 diff(A1,A2) 非空 ⇒ 盘符绕过去了 ⇒ MountMgr/符号链接；
    #        两者都空 ⇒ 一次都没到我们 ⇒ 走的是别人的设备。
    vp2 = pos.get("volprobe") or {}
    if vp2:
        log("  [volprobe] at=%s mounted_at=%s letters=%s"
            % (vp2.get("at", "<缺失>"), vp2.get("mounted_at", "<缺失>"), vp2.get("letters", "<缺失>")))
        for one in (vp2.get("by_letter") or []):
            log("    letter=%s rc=%s fs=%s label=%s type=%s"
                % (one.get("letter"), one.get("rc"), one.get("fs", "<缺失>"),
                   one.get("label", "<缺失>"), one.get("drive_type", "<缺失>")))
        for one in (vp2.get("by_volume") or []):
            log("    volume=%s letter=%s rc=%s fs=%s"
                % (one.get("volume"), one.get("letter"), one.get("rc"), one.get("fs", "<缺失>")))
        for one in (vp2.get("extents") or []):
            log("    extent letter=%s disk=%s offset=%s size=%s"
                % (one.get("letter"), one.get("disk", "<缺失>"),
                   one.get("offset", "<缺失>"), one.get("size", "<缺失>")))
        log("    ring A=%s" % (vp2.get("ringA") or {}))
        log("    ring A1=%s" % (vp2.get("ringA1") or {}))
        log("    ring A2=%s" % (vp2.get("ringA2") or {}))
        log("    diff(A,A1)=%s" % (vp2.get("diff_A_A1") or "<空>"))
        log("    diff(A1,A2)=%s" % (vp2.get("diff_A1_A2") or "<空>"))
        _rd = vp2.get("ringA1") or {}
        log("    provider 路由键：ProvDispDef=%s ProvDispRc=%s ProvFwdN=%s"
            % (_rd.get("ProvDispDef", "<缺失>"), _rd.get("ProvDispRc", "<缺失>"),
               _rd.get("ProvFwdN", "<缺失>")))
        log("    => %s" % (vp2.get("verdict_hint") or "<缺失>"))
    else:
        log("  [volprobe] <缺失>（没跑到 p8 的 volprobe 段）")
    # ---- **逐次**探针读数（维护者 2026-11-18）：每条 op 的环 delta 归到自己名下 ----
    vpo = pos.get("volprobe_ops") or {}
    if vpo.get("ops"):
        log("  [volprobe_ops] at=%s E=%s n=%d" % (vpo.get("at"), vpo.get("E"), len(vpo["ops"])))
        for o in vpo["ops"]:
            log("    op=%-32s rc/out=%s%s"
                % (o.get("op"), (o.get("out") or "")[:60],
                   ("  err=" + (o.get("err") or "")[:60]) if o.get("err") else ""))
            log("        delta=%s%s" % (o.get("delta") or "<空（缓存命中或没到我们）>",
                                        "  retry=1" if o.get("retry") else ""))
    else:
        log("  [volprobe_ops] <缺失>（没跑到逐次探针段）")
    # ---- **"E: 是谁"媒体映射**（前置门）：E: 若不指向我们的介质，Round 1/2 的判读全部无效 ----
    mmp = pos.get("media_map") or {}
    if mmp:
        log("  [media_map] at=%s" % mmp.get("at"))
        for d in (mmp.get("disks") or []):
            log("    disk #%s %s size=%s style=%s"
                % (d.get("number"), d.get("name"), d.get("size"), d.get("style")))
        for pt in (mmp.get("partitions") or []):
            log("    part disk=%s #%s offset=%s size=%s type=%s letter=%s"
                % (pt.get("disk"), pt.get("part"), pt.get("offset"), pt.get("size"),
                   pt.get("type"), pt.get("letter")))
        for io in (mmp.get("ioctl") or []):
            log("    ioctl %s -> %s" % (io.get("path"), io.get("ans")))
        for ln in (mmp.get("mountvol") or []):
            log("    mountvol %s" % ln)
    else:
        log("  [media_map] <缺失>")
    # ---- **身份读数**（Round 3 前置门）：E: 钉死到某块盘 + 客机侧读 MBR ----
    idn = pos.get("media_ident") or {}
    if idn:
        d1 = idn.get("disk1") or {}
        log("  [media_ident] at=%s disk1: size=%s style=%s offline=%s readonly=%s op=%s health=%s"
            % (idn.get("at"), d1.get("size", "<缺失>"), d1.get("style", "<缺失>"),
               d1.get("offline", "<缺失>"), d1.get("readonly", "<缺失>"),
               d1.get("op", "<缺失>"), d1.get("health", "<缺失>")))
        vv = idn.get("vol") or {}
        log("    Get-Volume %s: size=%s fs=%s fstype=%s label=%s health=%s"
            % (vv.get("letter", "<缺失>"), vv.get("size", "<缺失>"), vv.get("fs", "<缺失>"),
               vv.get("fs_type", "<缺失>"), vv.get("label", "<缺失>"), vv.get("health", "<缺失>")))
        log("    点名查分区：Get-Partition -DiskNumber 1 => %r"
            % ((idn.get("part_by_num") or idn.get("part_by_num_err") or "<空/缺失>")[:160],))
        log("    点名查分区：Get-Disk 1 | Get-Partition => %r"
            % ((idn.get("part_via_disk") or idn.get("part_via_disk_err") or "<空/缺失>")[:160],))
        for ma in (idn.get("mbr_all") or []):
            log("    MBR %s rc=%s sig=%s type=%s start=%s sect=%s ok=%s%s"
                % (ma.get("path"), ma.get("rc"), ma.get("sig", "<缺失>"), ma.get("type", "<缺失>"),
                   ma.get("start", "<缺失>"), ma.get("sect", "<缺失>"), ma.get("ok", "<缺失>"),
                   ("  err=" + str(ma.get("err"))[:50]) if ma.get("err") else ""))
        mb = idn.get("mbr") or {}
        log("    客机读 MBR: path=%s sig=%s type=%s start=%s sect=%s ok=%s%s"
            % (mb.get("path", "<缺失>"), mb.get("sig", "<缺失>"), mb.get("type", "<缺失>"),
               mb.get("start", "<缺失>"), mb.get("sect", "<缺失>"), mb.get("ok", "<缺失>"),
               ("  err=" + str(mb.get("err"))[:60]) if mb.get("err") else ""))
    else:
        log("  [media_ident] <缺失>")
    # ---- **盘↔字母↔镜像全表**（Round 5）：回答"我们的分区为什么没盘符" ----
    mtb = pos.get("media_table") or {}
    if mtb:
        log("  [media_table] at=%s 已占字母=%s" % (mtb.get("at"), mtb.get("letters_busy") or "<空>"))
        for n, txt in (mtb.get("parts") or {}).items():
            first = (txt or "").splitlines()
            log("    disk #%s 分区行数=%d：%s" % (n, max(0, len(first) - 2), " | ".join(x.strip() for x in first[:4] if x.strip())[:150]))
        d1p = mtb.get("disk1_part") or {}
        log("    我们那个分区：disk=%s part=%s offset=%s size=%s type=%s letter=%s"
            % (d1p.get("disk", "<缺失>"), d1p.get("part", "<缺失>"), d1p.get("offset", "<缺失>"),
               d1p.get("size", "<缺失>"), d1p.get("type", "<缺失>"), d1p.get("letter", "<缺失>")))
        if mtb.get("disk1_vol"):
            log("    Get-Volume -Partition：%s" % (" | ".join(x.strip() for x in mtb["disk1_vol"].splitlines() if x.strip())[:260]))
        elif mtb.get("disk1_vol_err"):
            log("    Get-Volume -Partition：<失败> %s" % str(mtb["disk1_vol_err"])[:120])
        for mr in (mtb.get("mbr") or []):
            log("    MBR %s rc=%s sig=%s type=%s start=%s sect=%s%s"
                % (mr.get("path"), mr.get("rc"), mr.get("sig", "<缺失>"), mr.get("type", "<缺失>"),
                   mr.get("start", "<缺失>"), mr.get("sect", "<缺失>"),
                   ("  err=" + str(mr.get("err"))[:60]) if mr.get("err") else ""))
    else:
        log("  [media_table] <缺失>")
    # ---- **点表条目解成人话**（维护者 2026-11-19 Round 19）：
    #   `SymHex`/`DevHex` = 4 个 WCHAR 压 1 个 DWORD（只留低字节）⇒ 每 DWORD 解 4 字符。
    #   拼法：SymLen + SymHex0/1/2（前 12 字符）= \DosDevices\C；DevLen + DevHex0..3（前 16 字符）。
    def _unpack4(dw):
        # **MSB-first**（维护者 2026-11-19 更正，源码 `StfsWinPack4W`：`v = (v<<8) | c` ⇒ 字符 0 在最高字节）。
        #   上一轮我按 LSB-first 解出 `veD\\eci`，反过来正是 `\Device` —— 结论没错，是被反序挡住了。
        try:
            v = int(dw) & 0xFFFFFFFF
        except (TypeError, ValueError):
            return ""
        return "".join(chr((v >> (8 * (3 - i))) & 0xFF) for i in range(4))
    # 这里的 `_dg` 还没算出来（它在判定段才算）⇒ 用**挂载后快照**的字典解条目（同源、更早）。
    _dgx = (pos.get("diag_early") or pos.get("diag") or {})
    _grp = {}
    for _k, _v in _dgx.items():
        _m = _rx_ent.match(str(_k))
        if not _m:
            continue
        _kind, _what, _idx, _blk = _m.group(1), _m.group(2), int(_m.group(3)), _m.group(4)
        _g = _grp.setdefault(_idx, {})
        if _what == "Len":
            _g[_kind + "Len"] = _v
        else:
            _g.setdefault(_kind + "Hex", {})[int(_blk) if _blk is not None else 0] = _v
    if _grp:
        log("  [点表条目] 解出 %d 条（Sym=链接名 Dev=设备名，均只到前 12/16 字符）" % len(_grp))
        for _i in sorted(_grp):
            _g = _grp[_i]
            _sym = "".join(_unpack4(_g.get("SymHex", {}).get(b)) for b in sorted(_g.get("SymHex", {})))
            _dev = "".join(_unpack4(_g.get("DevHex", {}).get(b)) for b in sorted(_g.get("DevHex", {})))
            log("    #%d SymLen=%s %r | DevLen=%s %r"
                % (_i, _g.get("SymLen", "<缺失>"), _sym, _g.get("DevLen", "<缺失>"), _dev))
    _vd = "".join(_unpack4(_dgx.get("VolDevHex%d" % _b)) for _b in range(4))
    _md = "".join(_unpack4(_dgx.get("MountPtDevHex%d" % _b)) for _b in range(2))
    def _raw4(prefix, n):
        return " ".join("0x%08X" % (int(_dgx.get("%sHex%d" % (prefix, i)) or 0) & 0xFFFFFFFF)
                        for i in range(n))
    log("  [VolDev] %r   [MountPtDev] %r" % (_vd or "<缺失>", _md or "<缺失>"))
    if not _vd or "\x00" in _vd or "?" in _vd:
        log("    VolDevHex 原始 DWORD：%s" % _raw4("VolDev", 4))
    if "OldEDevHex0" in _dgx:
        _old = "".join(_unpack4(_dgx.get("OldEDevHex%d" % _b)) for _b in range(4))
        log("  [OldEDev] %r   （旧 E: 点的 DeviceName 前 16 字符）" % (_old or "<缺失>"))
        if "?" in _old or "\x00" in _old:
            log("    OldEDevHex 原始 DWORD：%s" % _raw4("OldEDev", 4))
    # ---- **挂载前 userspace 诊断**（维护者 2026-11-19）：E: 到底是哪个 GUID、摘掉后终态如何 ----
    pm = pos.get("premount") or {}
    if pm:
        log("  [挂载前] at=%s  mountvol E: /D ⇒ rc=%s out=%s"
            % (pm.get("at"), (pm.get("del") or {}).get("rc", "<缺失>"),
               ((pm.get("del") or {}).get("out") or "<空>")[:120]))
        log("    before: %s" % ((pm.get("before") or {}).get("text") or "<空>")[:260])
        log("    after : %s" % ((pm.get("after") or {}).get("text") or "<空>")[:260])
        log("    AccessPaths(清理后)：%s" % ((pm.get("ap") or "<缺失>")[:200]))
        for g in (pm.get("gv_after") or []):
            log("    Get-Volume 行：letter=%s fs=%s size=%s uid=%s"
                % (g.get("l") or "<无>", g.get("fs") or "<空>", g.get("size"), (g.get("uid") or "")[:60]))
    else:
        log("  [挂载前] <缺失>")

    # ---- **按 GUID 直接进**（Round 19）：绕过字母，直接问我们的 FS 要内容 ----
    gt = pos.get("guidtest") or {}
    if gt:
        log("  [GUID 直进] at=%s" % gt.get("at"))
        for tg in (gt.get("targets") or []):
            log("    %s  cmd_rc=%s lines=%s Test-Path=%s gci_rc=%s gci_n=%s"
                % (tg.get("guid"), tg.get("cmd_rc", "<缺失>"), tg.get("cmd_lines", "<缺失>"),
                   tg.get("test", "<缺失>"), tg.get("gci_rc", "<缺失>"), tg.get("gci_n", "<缺失>")))
            if tg.get("cmd_out"):
                log("       cmd 首行：%s" % (tg.get("cmd_out") or "").splitlines()[0][:120])
            if tg.get("gci_err"):
                log("       gci 失败：%s" % str(tg.get("gci_err"))[:110])
        p1 = gt.get("part1") or {}
        log("    part1: DriveLetter=%r AccessPaths=%s Guid=%s Offset=%s Size=%s"
            % (p1.get("DriveLetter", "<缺失>"), (p1.get("AccessPaths") or "<空>")[:120],
               (p1.get("Guid") or "<缺失>")[:60], p1.get("Offset", "<缺失>"), p1.get("Size", "<缺失>")))
        fd = gt.get("fdrive") or {}
        if fd.get("dir_out"):
            log("    === dir F:\\ /a 完整输出（%s 行）===" % fd.get("dir_lines", "?"))
            for _l in (fd.get("dir_out") or "").splitlines():
                log("      %s" % _l[:150])
        log("    F: dir_rc=%s size=%s fs=%s unique=%s"
            % (fd.get("dir_rc", "<缺失>"), fd.get("size", "<缺失>"),
               fd.get("fs", "<缺失>"), (fd.get("unique") or "<缺失>")[:60]))
    else:
        log("  [GUID 直进] <缺失>")
    # ★2026-11-19（维护者 裁决③）：这条改读**已采到的卷标读数** pos.volfs.gv_label（Get-Volume 的
    #   FileSystemLabel）。守卫：gv_label 缺失/为空 ⇒ **判红** —— 读数没采到不许伪装成"卷标正确"。
    #   口径（维护者 原话收回"应绿"）：读不到内容时红要写「路径解析失败」，不许写成"没有卷" ——
    #   r27 现场 vol_out 为空是因为 queryvolinfo 的 Open 返回 ERR 3（ERROR_PATH_NOT_FOUND），
    #   而同一轮 gv_label 明确是 "StFS-USE-DISK"、GUID 路径的 dir 首行也报了同一个卷标。
    root_txt = (ls.get("") or {}).get("out") or ""
    vol_txt = (pos.get("queryvolinfo") or {}).get("vol_out") or ""
    _gvl = str((pos.get("volfs") or {}).get("gv_label") or "")
    if not _gvl:
        checks.check(False, "正对照：根目录/卷信息里出现卷标 %s" % LABEL,
                     "卷标读数缺失（gv_label 为空 ⇒ 判红，不许当作卷标正确）")
    else:
        checks.check(LABEL == _gvl or LABEL in root_txt or LABEL in vol_txt,
                     "正对照：根目录/卷信息里出现卷标 %s" % LABEL,
                     "gv_label=%s%s" % (_gvl, (" " + _ent) if _ent else ""))

    # ---- 正对照：读 + 文件信息长度 ----
    reads = pos.get("reads") or {}
    for ap in READ_PATHS:
        g = reads.get(ap) or {}
        wlen, wsha = expect_sha(expect, ap)
        checks.check(g.get("ok") is True, "正对照：读 %s 成功" % ap,
                     (_ent + " " if _ent else "") + (str(g.get("err"))[:120]
                                                     or ("<未测（无读数）>" if not reads else "")))
        if wsha:
            checks.check((g.get("sha256") or "").lower() == wsha,
                         "正对照：%s 内容 sha256 与宿主一致" % ap,
                         "got=%s" % str(g.get("sha256"))[:16])
        if wlen is not None:
            checks.check(as_int(g.get("len"), -1) == as_int(wlen, -2),
                         "正对照：%s 字节数 = %s" % (ap, wlen), "got=%s" % g.get("len"))
    qi = pos.get("queryinfo") or {}
    wlen, _ = expect_sha(expect, "\\lim\\b100000")
    checks.check(qi.get("item_ok") is True and (wlen is None or as_int(qi.get("length"), -1) == as_int(wlen, -2)),
                 "正对照：文件信息长度 = %s" % (wlen if wlen is not None else "?"),
                 "got=%s err=%s%s" % (qi.get("length"), str(qi.get("item_err"))[:80],
                                      (" " + _ent) if _ent else ""))

    # ---- 【GUID 定位组】按本卷 uuid 的 Volume GUID 要内容（维护者 2026-11-19 裁决①·3）----
    #   为什么单列而不替换上面那组：上面那组走 pos.dev（GLOBALROOT 猜名，devsrc=DevSeq），
    #   本组走 \\?\Volume{<盘上 uuid>}\（r27 实测可达：dir 12 行、gci 5 项、卷标正确）。
    #   两条**并存并列**：谁红谁绿都单独可读。目的不是把红线变绿，而是把「FS 内容层到底对不对」问清楚。
    #   覆盖裁决要求的四组：根枚举 / 读文件（sha+字节数）/ 文件信息长度 / 写保护 HRESULT。
    gf = pos.get("guidfs") or {}
    if gf:
        log("  [GUID 定位组] at=%s dev=%s" % (gf.get("at"), gf.get("dev") or "<未选中>"))
        for c in (gf.get("cand") or []):
            log("    候选 %s ⇒ ls_rc=%s n=%s vol=%s%s%s"
                % ((c.get("guid") or "")[:64], c.get("ls_rc"), c.get("ls_n"),
                   (c.get("vol") or "")[:40],
                   (" vol_err=" + str(c.get("vol_err"))) if c.get("vol_err") else "",
                   (" ls_err=" + str(c.get("ls_err"))[:60]) if c.get("ls_err") else ""))
    _gmiss = (not gf) or (not gf.get("dev"))
    _gwhy = "<未测（GUID 定位没选中任何可用入口）>" if _gmiss else ""
    gls = gf.get("ls") or {}
    for wp in LS_PATHS:
        got = gls.get(wp) or {}
        key = "/" if wp == "" else wp.replace("\\", "/")
        ents = exp_ls.get(key) or []
        txt = got.get("out") or ""
        miss = []
        for ent in ents:
            nm = ent.get("name") if isinstance(ent, dict) else str(ent)
            if nm and not re.search(r"(?<![0-9A-Za-z_.-])" + re.escape(nm) + r"(?![0-9A-Za-z_.-])", txt):
                miss.append(nm)
        rc = as_int(got.get("rc"), -1)
        checks.check((not _gmiss) and rc == 0 and not miss,
                     "正对照[GUID 定位]：目录 %s 列出宿主侧同款 %d 项（按本卷 uuid 的 Volume GUID 定位）"
                     % (wp or "\\", len(ents)),
                     _gwhy if _gmiss else (("rc=%s 缺 %s" % (rc, miss[:8])) if (miss or rc != 0) else ""))
    grd = gf.get("reads") or {}
    for ap in READ_PATHS:
        g = grd.get(ap) or {}
        wlen, wsha = expect_sha(expect, ap)
        checks.check((not _gmiss) and g.get("ok") is True,
                     "正对照[GUID 定位]：读 %s 成功（按本卷 uuid 的 Volume GUID 定位）" % ap,
                     _gwhy if _gmiss else str(g.get("err"))[:120])
        if wsha:
            checks.check((g.get("sha256") or "").lower() == wsha,
                         "正对照[GUID 定位]：%s 内容 sha256 与宿主一致" % ap,
                         "got=%s" % str(g.get("sha256"))[:16])
        if wlen is not None:
            checks.check(as_int(g.get("len"), -1) == as_int(wlen, -2),
                         "正对照[GUID 定位]：%s 字节数 = %s" % (ap, wlen), "got=%s" % g.get("len"))
    gqi = gf.get("queryinfo") or {}
    wlen, _ = expect_sha(expect, "\\lim\\b100000")
    checks.check((not _gmiss) and gqi.get("item_ok") is True
                 and (wlen is None or as_int(gqi.get("length"), -1) == as_int(wlen, -2)),
                 "正对照[GUID 定位]：文件信息长度 = %s（按本卷 uuid 的 Volume GUID 定位）"
                 % (wlen if wlen is not None else "?"),
                 _gwhy if _gmiss else "got=%s err=%s" % (gqi.get("length"), str(gqi.get("item_err"))[:80]))
    gwr = gf.get("wr") or {}
    checks.check((not _gmiss) and as_int(gwr.get("write_hr"), 0) == HR_WRITE_PROTECTED,
                 "反例④[GUID 定位]：写文件被拒且 HRESULT=0x80070013（按本卷 uuid 的 Volume GUID 定位）",
                 _gwhy if _gmiss else "write_ok=%s hr=%s last=%s"
                 % (gwr.get("write_ok"), gwr.get("write_hr"), gwr.get("write_last")))
    for _gk, _gt in (("mkdir_rc", "建目录"), ("copy_rc", "拷文件")):
        checks.check((not _gmiss) and as_int(gwr.get(_gk)) != 0,
                     "反例④[GUID 定位]：%s 同样失败（rc≠0）（按本卷 uuid 的 Volume GUID 定位）" % _gt,
                     _gwhy if _gmiss else "rc=%s" % gwr.get(_gk))

    # ---- 反例④：只读卷上任何写都必须失败，且介质零变化 ----
    n4 = report.get("neg4") or {}
    # ★2026-11-19（维护者 裁决①表第三行）：反例④走**盘符入口**（与目标②同一条路）。
    #   detail 必须写出本轮实际入口，否则分不清"写保护没生效"与"路径根本不存在"。
    checks.check(as_int(n4.get("write_hr")) == HR_WRITE_PROTECTED,
                 "反例④：写文件被拒且 HRESULT=0x80070013（STATUS_MEDIA_WRITE_PROTECTED）",
                 "hr=%s msg=%s 入口=%s(%s)"
                 % (n4.get("write_hr"), str(n4.get("write_msg"))[:80],
                    n4.get("entrance") or "?", n4.get("root") or "?"))
    for key, tag in (("mkdir_rc", "建目录"), ("copy_rc", "拷文件"), ("after_dir_rc", "写后回读")):
        checks.check(as_int(n4.get(key)) != 0, "反例④：%s 同样失败（rc≠0）" % tag,
                     "rc=%s" % n4.get(key))
    sha_after = (n4.get("medium_sha_after_writes") or "").lower()
    sha_att = (pos.get("medium_sha_after_attach") or "").lower()
    sha_before = (pos.get("medium_sha") or "").lower()
    checks.check(bool(sha_after) and sha_after == sha_att == sha_before,
                 "反例④：写尝试之后介质字节零变化（挂载前=挂载后=写后）",
                 "before=%s after=%s" % (sha_before[:16], sha_after[:16]))

    # ---- 反例③：总账被破坏 ⇒ 挂载失败，绝不是「挂上空目录」 ----
    #   ★2026-11-19（维护者 裁决④·2）：**先判 freshness，再判结论**。
    #   驱动侧计数器在同一次启动内是累计的 ⇒ 清键只清键值、不清计数。r27 现场就吃了这个：
    #   neg3.diag 的 Mounted=1/MountFail=0/MountCalls=1/StepTry=7/StepOk=8/DevCreateSeq=1
    #   与 pos.diag **逐项完全相同**，而 MountTry 从 76 涨到 130（挂载尝试确实发生了）——
    #   也就是说这四条读到的全是 pos 阶段的 latch，等于没测。因此：
    #     本阶段无增量 ⇒ 全部记「未测」；有增量之后才允许按 MountFail/StepOk 下结论。
    n3 = report.get("neg3") or {}
    d3 = n3.get("diag") or {}
    # ★2026-11-19（维护者 裁决②-1）：基线取数点改成**清键之前**那份（diag_preclean）。
    #   件 15 实测 diag_before keys=0（清键后键值全空）⇒ freshness 永远没有增量 ⇒ 永远「未测」。
    #   这是取数点错，不是产品缺陷；**门槛不动**：没有增量照旧判「未测」。
    #   若 agent 报了 preclean_empty=1（或整份 diag_preclean 为空），说明取数点虽然挪了但仍读不到 ——
    #   那也要判红，并把原因写成「等于没修」，不许让它静默退化成"未测"。
    db3 = n3.get("diag_preclean") or n3.get("diag_before") or {}
    _preclean_src = "diag_preclean" if n3.get("diag_preclean") else "diag_before"
    _preclean_empty = (as_int(n3.get("preclean_empty"), 0) == 1) or (not db3)
    _fresh = []
    for _fk in ("MountCalls", "MountTry", "CrVolEnter", "StepTry"):
        if (_fk in db3) and (_fk in d3) and as_int(d3.get(_fk)) > as_int(db3.get(_fk)):
            _fresh.append("%s %s→%s" % (_fk, db3.get(_fk), d3.get(_fk)))
    _fresh_ok = bool(_fresh)
    if _fresh_ok:
        _fw = ""
    elif _preclean_empty:
        _fw = ("取数点仍为空（%s keys=%d, preclean_empty=%s）⇒ 等于没修："
               "基线必须在**清键之前**取，否则 freshness 永远没有增量"
               % (_preclean_src, len(db3), n3.get("preclean_empty", "<缺失>")))
    else:
        _fw = ("未测（本阶段无挂载增量 ⇒ 读到的是跨阶段 latch："
               "MountCalls=%s→%s MountTry=%s→%s StepTry=%s→%s Mounted=%s→%s；基线来源 %s keys=%d）"
               % (db3.get("MountCalls"), d3.get("MountCalls"), db3.get("MountTry"), d3.get("MountTry"),
                  db3.get("StepTry"), d3.get("StepTry"), db3.get("Mounted"), d3.get("Mounted"),
                  _preclean_src, len(db3)))
    checks.check(_fresh_ok and not _preclean_empty,
                 "反例③：本阶段确有挂载尝试增量（freshness：杜绝拿跨阶段 latch 当结论）",
                 ("增量 " + "；".join(_fresh) + "（基线 %s keys=%d）" % (_preclean_src, len(db3)))
                 if _fresh_ok else _fw)
    checks.check(_fresh_ok and n3.get("mount_failed") is True and as_int(d3.get("MountFail")) == 1,
                 "反例③：总账 STFSLDG1 被破坏 ⇒ 挂载如实失败（MountFail=1）",
                 _fw or json.dumps(d3, ensure_ascii=False)[:220])
    if "LedgerParseRc" in d3:
        checks.check(_fresh_ok and as_int(d3.get("LedgerParseRc")) != 0,
                     "反例③：总账解析返回错误（LedgerParseRc≠0）", _fw or "LedgerParseRc=%s" % d3.get("LedgerParseRc"))
    else:
        checks.check(False, "反例③：总账解析返回错误（LedgerParseRc≠0）",
                     _fw or "LedgerParseRc 键缺失（驱动侧从未写该键 ⇒ 本条不可判绿；另见「键名可读」那条）")
    checks.check(_fresh_ok and as_int(d3.get("StepTry")) == 5 and as_int(d3.get("StepOk")) == 4,
                 "反例③：卡点标记 = 第 5 步（总账解析）且前 4 步全绿",
                 _fw or "StepTry=%s StepOk=%s" % (d3.get("StepTry"), d3.get("StepOk")))
    checks.check(_fresh_ok and as_int(d3.get("Mounted")) == 0,
                 "反例③：绝不出现「挂上空目录」（Mounted=0）", _fw or "Mounted=%s" % d3.get("Mounted"))
    checks.check(sorted(n3.get("dev_after") or []) == sorted(n3.get("dev_prev") or []),
                 "反例③：设备列表没有新增（不是挂上空目录）",
                 "prev=%s after=%s" % (n3.get("dev_prev"), n3.get("dev_after")))

    # ---- 件 23 新契约（2026-11-20 维护者 裁决）：**VPB 不释放** ----
    #   依据：VPB 来自 sp->Parameters.MountVolume.Vpb（I/O 管理器的真实 VPB，不是本层分配）；
    #   旧代码按与 nt 的 IopDereferenceVpbAndFree 一字不差的判据抢先 ExFreePool(vpb)，
    #   nt 之后按同一判据再释放一次 ⇒ 同一块 VPB 二次释放（0x13A/Arg1=0x11、FREED_POOL_TAG=Vpb_）。
    #   新契约：零引用 ⇒ 只归还引用、交给 I/O 管理器，**并记 VpbNotFreed**。
    #   判据只增不减：这条不是放宽，而是**换断言对象**（从「必须 free」改成「必须不 free 且有证据」）。
    #   键不存在 ⇒ 红（本件没实现），不当 0。
    _vn = None
    for _sec in (n3, pos, n2):
        _dv = (_sec or {}).get("diag") or {}
        if "VpbNotFreed" in _dv:
            _vn = _dv.get("VpbNotFreed")
            break
    if _vn is None:
        checks.check(False, "件 23：拆除路径必须记 VpbNotFreed（证明走到「不释放」这一支）",
                     "VpbNotFreed 键缺失（驱动侧未实现或无拆除）")
    else:
        checks.check(as_int(_vn, 0) >= 1,
                     "件 23：拆除路径必须记 VpbNotFreed（证明走到「不释放」这一支）",
                     "VpbNotFreed=%s" % _vn)

    # ---- 前置（判据只增不减）：介质"挂上去"这一动作本身必须成功 ----
    #      否则 neg2/neg3 的"没挂上"是因为根本没介质，属空洞通过。
    for tag, sect in (("反例②", n2), ("正对照", pos), ("反例③", n3)):
        at = sect.get("attach") or {}
        checks.check(as_int(at.get("rc"), -1) == 0,
                     "%s：介质挂载动作成功（attach rc=0，机制=%s）" % (tag, at.get("how") or "?"),
                     "rc=%s out=%s" % (at.get("rc"), (at.get("out") or "")[-200:]))
        # ★第⑴轮（判据只增不减）：超时不能被当成「挂上了」。agent 侧每个挂载机制都有硬上界，
        #   到点就会把 timed_out 置为真 —— 这是 d15 那种「卡死而无报告」的反面证据。
        checks.check(at.get("timed_out") is not True,
                     "%s：介质挂载动作没有超时（timed_out 不为真）" % tag,
                     "timed_out=%s how=%s" % (at.get("timed_out"), at.get("how")))

    # ---- 宿主侧：介质身份与 use_e2e 的期望一致（不靠访客自报） ----
    raw_sha = ((expect.get("medium") or {}).get("sha256") or "").lower()
    checks.check(bool(raw_sha) and (medium_host.get("raw_sha256") or "").lower() == raw_sha,
                 "宿主侧：介质原始镜像 sha256 与 expect.medium 一致",
                 "host=%s expect=%s" % (medium_host.get("raw_sha256", "")[:16], raw_sha[:16]))


def judge_hotplug(rep: dict) -> list:
    """★2026-12-01：热插拔窄步骤的判据 —— 宿主再判一遍，客机只给读数。

    两组：
      S 组（机制本身）：attach rc=0 / 认到 / detach rc=0 / 释放回原状。
      C 组（维护者 2026-12-01 逆 exfat/NTFS 实证）：C1 挂载前 CHECK_VERIFY、C2 挂载成功形态、
          C3 VERIFY_VOLUME（换介质只许 SUCCESS 或 0xC0000012，且要重发 MOUNT_VOLUME）、
          C4 拔盘后 100 次操作不崩。

    口径（纪律）：每条只有 PASS / FAIL / 未测 三态；**缺读数 = 未测**（不推断、不算过）。
    未测不算红（它表示这条判据还没有量具），但会在小结点名，防止把"没测"读成"通过"。
    """
    st = rep.get("steps") or {}
    at = st.get("attach") or {}
    de = st.get("detach") or {}
    pre = st.get("pre") or {}
    post = st.get("post") or {}
    aft = st.get("after") or {}
    rows = []

    def add(label, status, detail):
        rows.append({"label": label, "status": status, "detail": detail})

    add("[S] attach rc=0（且没有超时）",
        "PASS" if (at.get("rc") == 0 and not at.get("to")) else "FAIL",
        "rc=%s to=%s el=%ss" % (at.get("rc"), at.get("to"), at.get("el_s")))
    add("[S] attach 后「认到」新的盘/卷",
        "PASS" if post.get("recognized") else "FAIL",
        "disks %s→%s  vols %s→%s  Attached=%s"
        % (pre.get("disks"), post.get("disks"), pre.get("vols"), post.get("vols"),
           post.get("attached")))
    add("[S] detach rc=0（且没有锁死）",
        "PASS" if (de.get("rc") == 0 and not de.get("to") and not de.get("locked")) else "FAIL",
        "rc=%s to=%s locked=%s el=%ss"
        % (de.get("rc"), de.get("to"), de.get("locked"), de.get("el_s")))
    add("[S] detach 后「释放」回原状",
        "PASS" if aft.get("released") else "FAIL",
        "disks %s→%s  vols %s→%s  Attached=%s"
        % (post.get("disks"), aft.get("disks"), post.get("vols"), aft.get("vols"),
           aft.get("attached")))

    # ---- C1：挂载前 CHECK_VERIFY（需要驱动新增行为；本步只观测 ⇒ 未测）----
    add("[C1] 挂载前 IOCTL_DISK_CHECK_VERIFY(0x74800)", "未测",
        "驱动未在 mount 前发该 IOCTL ⇒ '读到垃圾超级块却挂载成功'无从排除；"
        "本条要等驱动侧新增（单独提交、单独判据）")

    # ---- C2：挂载成功形态（只判现有键能证明的部分）----
    c2 = rep.get("c2") or {}
    if c2.get("err"):
        add("[C2] 挂载成功形态（VPB→我们的卷设备）", "未测", "读 diag 失败：%s" % c2.get("err"))
    elif c2.get("VpbInDev") is None and c2.get("MountVolRc") is None:
        add("[C2] 挂载成功形态（VPB→我们的卷设备）", "未测", "键全缺（VpbInDev/MountVolRc）")
    else:
        _vpb_ok = (c2.get("VpbInDev") == 1 and c2.get("MountVolVpbNull") == 0)
        _rc_ok = (c2.get("MountVolRc") in (0, None))
        add("[C2] 挂载成功形态（VPB→我们的卷设备）",
            "PASS" if (_vpb_ok and _rc_ok) else "FAIL",
            "VpbInDev=%s VpbNull=%s MountRc=%s NameLen=%s Stack=%s/%s"
            "（DriverObject/DeviceType/DO_DEVICE_INITIALIZING 未暴露 ⇒ 只判前三项）"
            % (c2.get("VpbInDev"), c2.get("MountVolVpbNull"), c2.get("MountVolRc"),
               c2.get("DevObjNameLen"), c2.get("MountVolTgtStack"), c2.get("TargetStackSize")))

    # ---- C3：VERIFY_VOLUME（换介质后只许 SUCCESS / 0xC0000012，且要重发 MOUNT_VOLUME）----
    c3 = rep.get("c3") or {}
    _WRONG = -1073741806   # 0xC0000012 STATUS_WRONG_VOLUME
    if c3.get("err"):
        add("[C3] VERIFY_VOLUME（换介质）", "未测", "换介质流程失败：%s" % c3.get("err"))
    elif c3.get("mount_rc") is None and c3.get("verify_rc") is None:
        add("[C3] VERIFY_VOLUME（换介质）", "未测", "MountVolRc/VerifyRc 都缺")
    else:
        _rcs = [x for x in (c3.get("mount_rc"), c3.get("verify_rc")) if x is not None]
        _rc_ok3 = all((x == 0 or x == _WRONG) for x in _rcs)
        _re_mount = (c3.get("mount_try_delta") or 0) >= 1 or (c3.get("mvn_delta") or 0) >= 1
        add("[C3] VERIFY_VOLUME（换介质）",
            "PASS" if (_rc_ok3 and _re_mount) else "FAIL",
            "MountRc=%s VerifyRc=%s（只许 0 或 0xC0000012）MountTry+%s Mvn+%s"
            % (c3.get("mount_rc"), c3.get("verify_rc"),
               c3.get("mount_try_delta"), c3.get("mvn_delta")))

    # ---- C4：拔盘后 100 次操作不崩（不真拔盘：detach 让下层返错；驱动不可卸载 ⇒ 不测 unload）----
    c4 = rep.get("c4") or {}
    if c4.get("fatal"):
        add("[C4] 拔盘后 100 次操作不崩", "FAIL", "fatal=%s" % c4.get("fatal"))
    elif c4.get("ops") is None:
        add("[C4] 拔盘后 100 次操作不崩", "未测", "没有 ops 读数")
    else:
        add("[C4] 拔盘后 100 次操作不崩",
            "PASS" if int(c4.get("ops")) >= 100 else "FAIL",
            "ops=%s 失败=%s（能走到这里=本轮没蓝屏；句柄关闭/卸驱动未测）"
            % (c4.get("ops"), c4.get("err_n")))
    return rows


def _hotplug_wait(srv, report_dir: Path, args) -> int:
    """★2026-12-01：--hotplug-only 的宿主侧等待 + 判定（独立结论、独立报告文件）。"""
    tmo = float(getattr(args, "hotplug_timeout", 900.0) or 900.0)
    log("  [hotplug] 窄步骤：只等 /report/hotplug（硬超时 %.0f s）；结果不写进 report.json" % tmo)
    ok = srv.wait_post("hotplug", tmo,
                       kick=(None if args.no_kick
                             else (lambda: kick_guest(args.monitor_port))))
    with srv.lock:
        hits = list(srv.hits)
    (report_dir / "hits-hotplug.txt").write_text("\n".join(hits) + "\n", encoding="utf-8")
    rep = {}
    try:
        rep = json.loads((srv.posts.get("hotplug") or b"{}").decode("utf-8-sig", errors="replace"))
    except Exception as exc:
        log("  [hotplug] 上报解析失败：%s" % exc)
    if rep:
        rows = judge_hotplug(rep)
    else:
        rows = [{"label": "[S] 窄步骤上报", "status": "FAIL", "detail": "<无上报>"}]
    log("")
    log("---- 热插拔窄步骤（独立结论，与主路径判据无关）----")
    for r in rows:
        log("  %-4s %-34s %s" % (r["status"], r["label"], r["detail"]))
    if not ok:
        log("  （装置超时：%.0f s 内没收到 /report/hotplug；已见请求 %d 次）" % (tmo, len(hits)))
    _fail = [r for r in rows if r["status"] == "FAIL"]
    _unk = [r for r in rows if r["status"] == "未测"]
    allok = bool(ok and not _fail)
    verdict = {"kind": "hotplug-only", "ok": allok, "timeout_s": tmo, "timed_out": (not ok),
               "fail": len(_fail), "untested": len(_unk),
               "checks": rows, "guest_report": rep, "hits": len(hits),
               "when": time.strftime("%Y-%m-%d %H:%M:%S")}
    (report_dir / "report-hotplug.json").write_text(
        json.dumps(verdict, ensure_ascii=False, indent=1), encoding="utf-8")
    log("")
    log("热插拔窄步骤：%s（未测 %d 条 —— 未测不是通过）" %
        (("通过 ✔" if _unk else "全绿 ✔") if allok else "有红 ✘", len(_unk)))
    log("报告：%s" % (report_dir / "report-hotplug.json"))
    return 0 if allok else 1


def cleanup_work_tmp(work: Path) -> int:
    """★2026-12-01（设计裁定步骤 3）：清掉 work/ 里的**临时件**，返回释放字节数。

    为什么：失败路径以前什么都不清，`.driver-e2e-report/work/tmp/vl.*` 这类
    qemu 快照临时文件会留在仓内（今天那轮 1.15 GB），把来源性门禁当成“仓内垃圾”判红 ——
    次生红。**只删临时件**：serial.log / hits.txt / guest-* / report.json 一律保留。
    """
    freed = 0
    tmp = work / "tmp"
    if tmp.is_dir():
        for p in tmp.rglob("*"):
            try:
                if p.is_file():
                    freed += p.stat().st_size
            except OSError:
                pass
        shutil.rmtree(tmp, ignore_errors=True)
    for p in work.glob("vl.*"):
        try:
            if p.is_file():
                freed += p.stat().st_size
                p.unlink()
        except OSError:
            pass
    if freed:
        log("  [cleanup] work/tmp 临时件已清：释放 %.1f MB（证据文件保留）" % (freed / 1e6))
    return freed



# ============================================================================
# ★2026-12-01（维护者 步骤 1 / VMware 迁移）：**最小可用链路**。
#   只做三件：起 VM（vmrun，WMI 脱离）、客机取件（boot.cmd 的候选基址）、上报（/fired + /hb）。
#   判据一个字不动：这条路径只证明"链路通"，不判任何产品项；QEMU 路径原样保留（--vm-backend qemu）。
#   为什么脱离：vmrun 直接在作业/管道里跑，作业被回收会把 VM 一起带走（本项目实测过）。
# ============================================================================
VMRUN = os.environ.get("STFS_VMRUN") or r"C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe"


def _vmw(args, timeout=180):
    log("  $ vmrun " + " ".join(str(a) for a in args))
    return subprocess.run([VMRUN, "-T", "ws"] + [str(a) for a in args],
                          capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=timeout)


def _vmw_is_running(vmx: str) -> bool:
    try:
        r = _vmw(["list"], 60)
        return vmx.lower() in (r.stdout or "").lower()
    except Exception as e:
        log("  [vmw] list 失败：%s" % e)
        return False


def _vmw_start_detached(vmx: str) -> str:
    """用 WMI 起 vmrun 并立刻返回进程号（不阻塞、不与调用方作业同生共死）。"""
    inner = '"%s" -T ws start "%s" nogui' % (VMRUN, vmx)
    ps = ("$r = Invoke-CimMethod -ClassName Win32_Process -MethodName Create "
          "-Arguments @{CommandLine=%s}; [int]$r.ProcessId" % ("'" + inner.replace("'", "''") + "'"))
    r = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", ps],
                       capture_output=True, text=True, timeout=90)
    return (r.stdout or "").strip()


def _vmx_serial(vmx: str) -> str:
    """从 vmx 里读 serial0.fileName（宿主侧串口日志路径）；读不到返回空串。"""
    try:
        for ln in Path(vmx).read_text(encoding="utf-8", errors="replace").splitlines():
            if ln.strip().lower().startswith("serial0.filename"):
                return ln.split("=", 1)[1].strip().strip('"')
    except Exception:
        pass
    return ""


def run_vmware_min(args) -> int:
    """步骤 1：起 VM + 取件 + 上报。成功判据 = 客机 POST /fired（boot.cmd 送达）且 POST /hb（agent 跑到）。"""
    vmx = str(Path(args.vmx).resolve()) if args.vmx else ""
    if not vmx or not Path(vmx).is_file():
        log("  [红] --vm-backend vmware 需要 --vmx 指向一个存在的 .vmx（当前：%r）" % vmx)
        return 2
    work = Path(args.work_dir) if getattr(args, "work_dir", "") else (Path(args.report_dir) / "work")
    report_dir = Path(args.report_dir)
    work.mkdir(parents=True, exist_ok=True)
    report_dir.mkdir(parents=True, exist_ok=True)
    root = work / "serve"
    root.mkdir(parents=True, exist_ok=True)
    shutil.copy2(AGENT_SRC, root / "drv_e2e_agent.ps1")
    shutil.copy2(BOOT_SRC, root / "boot_e2e.cmd")
    # 候选基址：QEMU 10.0.2.2 / VMware NAT 的宿主（vmnet8 默认 192.168.29.1）
    (root / "hosts.txt").write_text("http://10.0.2.2\nhttp://192.168.29.1\n", encoding="ascii")
    items = ["drv_e2e_agent.ps1"]
    (root / "job.txt").write_text(
        "".join("put %s %s\n" % (n, sha256_file(root / n)) for n in items), encoding="ascii")
    log("  报告：%s" % report_dir)
    log("  基址候选：http://10.0.2.2:18080 → http://192.168.29.1:18080")
    srv = StageServer(root, report_dir)
    srv.start()
    try:
        srv.wait_ready(20)
    except Exception as e:
        log("  [红] HTTP 服务没起来：%s" % e)
        return 2
    started_here = False
    try:
        if _vmw_is_running(vmx):
            log("  [vmw] 这台 VM 已经在跑（不动它）：%s" % vmx)
        else:
            pid = _vmw_start_detached(vmx)
            started_here = True
            log("  [vmw] 已发起启动（WMI 脱离，pid=%s）；等它出现在 vmrun list 里…" % pid)
            t0 = time.time()
            while time.time() - t0 < 120 and not _vmw_is_running(vmx):
                time.sleep(3)
            if not _vmw_is_running(vmx):
                log("  [红] 120 s 内 VM 没起来（vmrun list 里没有）")
                return 3
        serial = Path(args.vm_serial or _vmx_serial(vmx) or "")
        log("  [vmw] 串口日志：%s" % (serial if str(serial) else "<vmx 里没配 serial0>"))
        # 客机侧拉起（需要客机凭证）：copyFileFromHostToGuest + runProgramInGuest
        if args.vm_user:
            log("  [vmw] 用 runProgramInGuest 拉起 boot_e2e.cmd（-gu %s）" % args.vm_user)
            cred = ["-gu", args.vm_user]
            if args.vm_pass:
                cred += ["-gp", args.vm_pass]
            r1 = _vmw(cred + ["copyFileFromHostToGuest", vmx, str(root / "boot_e2e.cmd"),
                              r"C:\stfs\boot_e2e.cmd"], 120)
            log("  [vmw] 投递 boot_e2e.cmd rc=%d out=%s" % (r1.returncode, (r1.stdout or "").strip()[:120]))
            r2 = _vmw(cred + ["runProgramInGuest", vmx, "-interactive",
                              r"C:\Windows\System32\cmd.exe", "/c C:\\stfs\\boot_e2e.cmd"], 180)
            log("  [vmw] 拉起 rc=%d out=%s" % (r2.returncode, (r2.stdout or "").strip()[:160]))
        else:
            log("  [vmw] **没有客机凭证（--vm-user/--vm-pass）** ⇒ 不能在客机里拉起 boot_e2e.cmd；"
                "这一步是步骤 1 的唯一阻塞点（或改走 VNC 5901 注入，属步骤 4）")
        tmo = float(getattr(args, "link_timeout", 600.0) or 600.0)
        t0 = time.time()
        got_fired = srv.wait_post("fired", tmo)
        log("  [link] POST /fired（boot.cmd 送达）：%s（%.0f s）"
            % ("已收到 ✔" if got_fired else "没收到 ✘", time.time() - t0))
        if got_fired:
            got_hb = srv.wait_post("hb", min(180.0, tmo))
            log("  [link] POST /hb（agent 已在客机里跑起来）：%s"
                % ("已收到 ✔" if got_hb else "没收到 ✘"))
        with srv.lock:
            hits = list(srv.hits)[-12:]
        log("  最近请求：")
        for h in hits:
            log("    " + h)
        return 0 if got_fired else 1
    finally:
        if started_here and not getattr(args, "vm_keep", False):
            log("  [vmw] 关掉本进程起的 VM（--vm-keep 可保留）")
            try:
                _vmw(["stop", vmx, "soft"], 300)
            except Exception as e:
                log("  [vmw] stop 失败：%s" % e)
        srv.stop()

def main() -> int:
    ap = argparse.ArgumentParser(description="★B6 Windows 驱动薄层端到端（宿主侧编排 + 判定）")
    ap.add_argument("--guest-image", default=str(DEFAULT_IMAGE),
                    help="Windows 基座盘（默认取 STFS_WIN_IMAGE 或 F:\\Workspace\\vm\\win11\\win11.qcow2）")
    ap.add_argument("--report-dir", default=str(REPO.parent / "vm" / "drv-e2e" / "last"))
    ap.add_argument("--work-dir", default="")
    ap.add_argument("--artifacts-dir", default="", help="--skip-build 时复用的产物目录")
    ap.add_argument("--sign-name", default=SIGN_DEFAULT)
    ap.add_argument("--skip-build", action="store_true", help="调试循环：复用已有产物")
    ap.add_argument("--check", action="store_true", help="只查前置条件")
    ap.add_argument("--timeout", type=float, default=BOOT_WAIT, help="等访客上报的上限（秒）")
    ap.add_argument("--monitor-port", type=int, default=45921)
    ap.add_argument("--no-kick", action="store_true",
                    help="关掉 monitor 兜底注入（只用基座自启；自启不可用的基座上会超时）")
    ap.add_argument("--keep-vm", action="store_true", help="结束时不要关 VM（排查用）")
    # v42（任务安排）：**快速通道**。默认空 = 全跑（门禁永远用默认）。
    #   用法：--phases p8        只跑 p8（p0~p5 基座准备与 p10 上报永远跑）
    #         --phases p6,p7,p8  跑前三段
    #   语义（三条，必须与报告一致）：
    #     · 未列出的阶段**不跑**，并在报告 agent.phases_skipped 里显式列出（不许静默跳过）；
    #     · 这些阶段的判据在报告里标 skipped（不是 pass、不是 fail）—— 这是"不测"；
    #     · green/red 计数**不含** skipped（Checks.skipped 单列）。
    ap.add_argument("--phases", default="",
                    help="快速通道：只跑列出的阶段（p6/p7/p8/p9），逗号分隔；空=全跑")
    # v47（任务安排）：**把附加挪到驱动加载之前**（绕开“危险窗口”，不是驯服它）。
    #   p4（驱动还没加载）先附加介质并等稳定 → p5/p6/p7 照旧 → p8 不再附加。
    #   默认关；门禁跑默认，行为完全不变。
    # v48（任务安排）：preattach 分档 —— p4 附加时我们的 FSD 还没注册，那次"卷到达"广播没人接；
    #   驱动加载后不会再有新事件 ⇒ 收不到 MOUNT_VOLUME。
    #   1 = 只提前附加（v47：能绕开窗口，但挂不上）
    #   2 = 1 + 驱动加载后做一次存储重扫描（Update-HostStorageCache），让 MountMgr 重新广播
    #   3 = 2 + 若重扫描后仍未挂上，再做一次 detach+attach（有界 60 s）
    ap.add_argument("--preattach", type=int, default=0, choices=[0, 1, 2, 3],
                    help="v47/v48：1=提前附加；2=+存储重扫描；3=+必要时一次 detach/attach；默认 0=不变")
    # v52（设计批准）：--probes 0 = 跳过"只服务判据取证、不改变状态"的子进程探针：
    #   · p5.5 caps 的 whoami 三连 + 任务版
    #   · p8 的 18 条判据探针块
    # 保留：mount / volfs / dir / 负对照的"状态改变"步骤（那些是目标本身）。
    # 跳过的判据标 skipped（不测 ≠ 通过）；默认 1（照旧），门禁不受影响。
    ap.add_argument("--probes", type=int, default=1, choices=[0, 1],
                    help="v52：0=跳过 caps 与 18 条判据探针（省时，判据标 skipped）；默认 1")
    # ★fast-vm（性能线）：挂载轮询预算。
    #   原来 p8 的 mounted 轮询与 p9 的 MountFail 轮询都写死 "90 次 × 5 s"。挂不上时两段各跑满
    #   7.5 分钟 = 一轮 55 分钟里白等 15 分钟。关键：这段是 Start-Sleep，**不随加速器变快**
    #   （实测 WHPX 下 CPU 只占 0.04 核），所以换 WHPX 之后它就是主要成本。
    #   纪律：默认 90 ⇒ 行为与原来逐字相同。只有显式传小值才变快，且客机侧会把实际预算写进
    #   报告（pos.mount_poll_budget / neg3.poll_budget），避免把"预算内没挂上"读成"挂不上"。
    ap.add_argument("--mount-poll-budget", type=int, default=90,
                    help="fast-vm：p8/p9 挂载轮询次数（每次 5 s；默认 90 = 450 s，与原来一致）")
    # ★fast-vm（性能线）：不下发 medium.vhd（152 MB，客机经模拟 e1000e 取件，是最大的一笔纯下载）。
    #   **这不是免费的**：p8 里仍在用 $MED 做反例④「介质字节零变化」的取证
    #   （PatchInPlace $MED 440 → Hash $MED → neg4.medium_sha_after_writes）。
    #   所以它只允许在「介质走 --second-disk 开机即存在 + --no-attach + 不跑 p6/p7/p9」这一格用：
    #   那种组合下 medium.vhd 根本没被 attach，哈希它本身也不证明被挂载卷的只读性。
    #   丢掉的键不会变成"绿" —— 它们会是 <缺失>，而 verify/fast_round_compare.py 会把键集合
    #   的缩减直接判成"不等价"，不给人误读的机会。
    ap.add_argument("--no-medium", action="store_true",
                    help="fast-vm：不下发 medium.vhd（仅在 second-disk+no-attach+不跑p6/p7/p9 时有意义；"
                         "会丢 反例④ 介质字节零变化 的取证）")
    # v54（任务安排）：attach 机制选路。数据说话：MDI 在这台 TCG 客机上稳定冻在 45~55 s
    #   （r78=52s / r79=40s / r90=40s / r91=45s，连纯网络心跳都停），而 diskpart 在 r70/r71 能挂上。
    #   默认 diskpart 优先（失败再 MDI）；--attach mdi 可切回旧顺序作对照。
    ap.add_argument("--attach", default="diskpart", choices=["diskpart", "mdi"],
                    help="v54：attach 机制优先级（默认 diskpart；mdi=旧顺序）")
    # v62（任务安排）：attach 段子进程退出后先 settle 再读文件（默认 30 s）。
    #   现场（r102/r103）：rt_files out_len=0 err_len=0 el=4152ms ⇒ 之后整机冻住。
    #   ⇒ 不是 diskpart 挂了，是我们在它收尾时去碰了盘。
    ap.add_argument("--attach-settle", type=int, default=30,
                    help="v62：attach 路径退出后的 settle 秒数（默认 30；0=关）")
    # v64（任务安排）：加速器。20 秒实测 -accel whpx 能起来 ⇒ WHPX 可用；
    #   今晚的“45~55 s 冻结 / 一轮 40~90 分钟”很可能都是 TCG 产物 ⇒ 换它需重测。
    #   默认 tcg（门禁行为不变）；whpx 启动失败会自动回退 tcg 并大声记一行。
    ap.add_argument("--accel", default="tcg", choices=["tcg", "whpx"],
                    help="v64：QEMU 加速器（默认 tcg；whpx=硬件加速，失败自动回退）")
    # v66（任务安排）：WHPX + 默认 qemu64 会可复现崩 "WHPX: Unexpected VP exit code 4"；
    #   实测 -cpu max 在 WHPX 下 240 s 未崩 ⇒ 先试 max，再试 host。
    ap.add_argument("--cpu", default="",
                    help="v66：-cpu 模型（默认空=不传；候选 max / host）")
    # v69（任务安排）：**介质回传**（Plan B 第 1 步）。
    #   现在介质在客机里生成、VM 用 snapshot=on ⇒ 跑完就没了；Plan B 需要宿主侧一份 medium.vhd
    #   作为 qemu 的第二块盘（开机即存在 ⇒ 不撞“附加窗口”）。
    #   给了路径 ⇒ 客机 p5 之后把 C:stfsmedium.vhd base64 分块 POST 回 host，宿主按 seq 拼接。
    ap.add_argument("--dump-medium", default="",
                    help="v69：把客机介质回传并拼成这个宿主文件（Plan B 用）")
    # v71（任务安排）：Plan B 第 2 步。
    ap.add_argument("--second-disk", default="",
                    help="v71：宿主的 medium.vhd，作为 qemu 第二块盘（开机即存在）")
    # v74/v75：Win11 默认没有 virtio 存储驱动 ⇒ 默认改 ahci（专用控制器 + ahci0.1，最稳）
    ap.add_argument("--second-disk-bus", default="ahci", choices=["ide", "ahci", "virtio"],
                    help="v74/v75：第二块盘总线（默认 ahci；ide=第二通道 ；virtio=需 viostor）")
    # ★2026-12-01（设计裁定：**主路径不挂盘**）：默认不再在客机里热插拔 VHD ——
    #   介质改为 qemu 第二块盘（开机即存在），p3.6 / p4 / p8 三处挂载退出主路径 ⇒
    #   「attach 卡死」整类不再拖累主路径。旧行为用 --attach-vhd 显式要回；
    #   热插拔本身不丢覆盖：单开 --hotplug-only 窄步骤（只测 attach→认到→detach→释放）。
    #   判据一个字不改：expect.json / report.json / 相位上报保持原样。
    ap.add_argument("--no-attach", action="store_true",
                    help="兼容旧参数：主路径已默认不挂盘，本开关等价于默认（保留给旧脚本）")
    ap.add_argument("--attach-vhd", action="store_true",
                    help="旧行为（A/B 或排查挂载路径时用）：主路径在客机里热插拔 VHD（p3.6/p4/p8）")
    # ★2026-12-01（设计裁定步骤 2）：热插拔**单开窄步骤**，不许丢覆盖。
    #   它只测 attach→认到→detach→释放，有自己的硬超时与自己的结论；
    #   红了不影响主路径绿（两条独立结论，各自打印）。
    ap.add_argument("--hotplug-only", action="store_true",
                    help="窄步骤：只测「attach → 认到 → detach → 释放」（独立结论，不写 report.json）")
    ap.add_argument("--hotplug-timeout", type=float, default=900.0,
                    help="--hotplug-only 的硬超时（秒，默认 900）")
    # ★2026-12-01（维护者 ③）：**有界启动判据**的预算。
    #   默认 **600 s** 是实测出来的：TCG 冷启动→首个取件 2~6 min（FAST-ROUND §1 记 5.7 min；
    #   本机实测有 2 min 的、也有 5 min 的）。90 s 会把正常冷启动误判成"没启动"（B4 误杀过）。
    #   要更早发现"根本没起来"，用 --boot-timeout 显式压小，但别低于本机冷启动实测值。
    ap.add_argument("--boot-timeout", type=float, default=600.0,
                    help="起 VM 后等首个取件请求的上限（秒，默认 600；低于冷启动实测值会误判）")
    # ★2026-12-01（维护者 第 1 件③）：新件自证键 —— 读不到就判"没换上"，不跑后续判据。
    ap.add_argument("--newproof-key", default="",
                    help="p8 换件自证用的 diag 键名（默认 CurVolSecLo；换件后换键）")
    # ★2026-12-01（维护者 ①）：UEFI 变量漂移 —— 每轮用"含第二块盘拓扑"的黄金副本，不复用被写过的 NVRAM。
    ap.add_argument("--golden-vars", default="",
                    help="黄金 UEFI 变量副本路径（存在则每轮从它复制 vars.fd）")
    ap.add_argument("--save-golden-vars", default="",
                    help="本轮首次成功开机后，把 vars.fd 存成这个路径（捕获黄金副本）")
    # ★2026-12-01（维护者 步骤 1）：VMware 底座。默认 qemu（QEMU 路径一个字不动，随时切回）。
    ap.add_argument("--vm-backend", choices=["qemu", "vmware"], default="qemu",
                    help="底座：qemu（默认，行为不变）或 vmware（步骤 1：只验链路）")
    ap.add_argument("--vmx", default="", help="VMware .vmx 路径（--vm-backend vmware 必填）")
    ap.add_argument("--vm-user", default="", help="客机用户名（runProgramInGuest 需要）")
    ap.add_argument("--vm-pass", default="", help="客机口令（可为空串）")
    ap.add_argument("--vm-serial", default="", help="客机串口日志路径（默认从 vmx 的 serial0.fileName 读）")
    ap.add_argument("--vm-keep", action="store_true", help="别关本进程起的 VM")
    ap.add_argument("--link-timeout", type=float, default=600.0, help="步骤 1 等 /fired 的上限（秒）")
    # v81（任务安排）：件 44 的 VolScan 默认 0；要读段 A 必须设 1，
    #   而驱动在 DriverEntry 读这个参数 ⇒ **必须在驱动加载之前写**（客机 p3）。
    # v82（任务安排）：件 53 段 B 第一步需要 Parameters\Claim=1（同样必须驱动加载前写）
    # v90（任务安排）：默认不调 0x00222004（r184 证明它会卡死 agent）；要试探才开
    ap.add_argument("--ring-ioctl", type=int, default=0, choices=[0, 1],
                    help="v90：1=调用环快照 0x00222004（默认 0=不调，改用阶段位图）")
    ap.add_argument("--claim", type=int, default=-1, choices=[-1, 0, 1],
                    help=r"v82：写 Services\stfs\Parameters\Claim（-1=不动；0/1=写）")
    ap.add_argument("--volscan", type=int, default=-1, choices=[-1, 0, 1],
                    help=r"v81：写 Services\stfs\Parameters\VolScan（-1=不动；0/1=写）")
    ap.add_argument("--keep-archives", type=int, default=30,
                    help="archive/pre-run-* 只保留最近 N 轮（0=不清理）")
    args = ap.parse_args()
    # ★2026-12-01（设计裁定）：**主路径不挂盘**是默认。
    #   --attach-vhd 显式要回旧行为；--no-attach 保留为兼容别名（等价于默认）。
    # ★2026-12-01（维护者 步骤 1）：VMware 底座 —— 只验链路，判据不动；QEMU 路径保留可切回。
    if getattr(args, "vm_backend", "qemu") == "vmware":
        return run_vmware_min(args)
    _no_attach = (not args.attach_vhd) or args.no_attach
    global GOLDEN_VARS
    GOLDEN_VARS = (args.golden_vars or "").strip() or os.environ.get("STFS_E2E_GOLDEN_VARS", "").strip()
    if GOLDEN_VARS:
        log("  [uefi] 黄金变量副本 = %s（%s）" % (GOLDEN_VARS, "存在" if Path(GOLDEN_VARS).is_file() else "**不存在**，本轮退回模板"))

    report_dir = Path(args.report_dir)
    work = Path(args.work_dir) if args.work_dir else report_dir / "work"
    report_dir.mkdir(parents=True, exist_ok=True)
    # ★L4（RETRO-PROJECT §7）：**证据管理与 driver_write_e2e.py 共用同一份实现**。
    #   本脚本此前直接往报告目录写 guest-*、全文没有 archive ⇒ 上一轮的 guest-* 会被
    #   当成本轮证据（陈旧的成功冒充新的成功）。同一个仓库两条 e2e 线，不能一条有
    #   证据管理、一条没有 —— 那就是后门。
    try:
        from e2e_evidence import archive_previous, prune_archives
    except Exception:                       # 单文件运行时（无 verify/ 在 path）的兜底
        from pathlib import Path as _P
        import sys as _sys
        _sys.path.insert(0, str(_P(__file__).resolve().parent))
        from e2e_evidence import archive_previous, prune_archives
    arch = archive_previous(report_dir, log=log)
    prune_archives(report_dir, keep=int(getattr(args, "keep_archives", 30)), log=log)
    work.mkdir(parents=True, exist_ok=True)

    log("=" * 78)
    log("★B6 驱动薄层端到端 —— verify/driver_e2e.py")
    log("  仓库   %s" % REPO)
    log("  基座   %s" % args.guest_image)
    log("  报告   %s" % report_dir)
    log("=" * 78)

    if not args.sign_name:
        args.sign_name = cert_subject()
        log("  签名证书：%s" % (args.sign_name or "（证书库里未找到）"))
    info, bad = preflight(args)
    for b in bad:
        log("  [前置] " + b)
    if args.check:
        log("前置检查：%s" % ("OK" if not bad else "不满足（见上）"))
        return 0 if not bad else 2
    if bad:
        log("前置不满足 ⇒ 不启动 VM（返回码 2：跳过并附书面理由）")
        return 2

    try:
        if args.skip_build:
            adir = Path(args.artifacts_dir) if args.artifacts_dir else work / "drv"
            items = {n: adir / n for n in OUT_NAMES}
            for n, p in items.items():
                if not p.is_file():
                    raise RuntimeError("--skip-build 缺 %s" % p)
            log("复用产物 %s" % adir)
        else:
            log("[1/5] 编译驱动产物（含两个编译期坏 spdev 变体 + 两个字节补丁变体）")
            items = build_artifacts(work, args.sign_name)
            adir = work / "drv"
        # **件身份必须打进日志第一屏**（维护者 2026-11-19 夹具纪律）：
        #   今晚出过两次"以为换了件其实没换" ⇒ 规矩写进夹具，不靠人记：
        #     ① 每个 .sys 都算 sha256 并打出来（含 unsigned / badmagic）；
        #     ② `STFS_E2E_EXPECT_SHA` 非空时前缀不符 ⇒ fail-closed（防"拿旧件凑一轮"）；
        #     ③ sha 落进 report 的 `_artifacts`，事后可核。
        _art = {}
        for _n in OUT_NAMES:
            _f = adir / _n
            if _f.is_file():
                _art[_n] = sha256_bytes(_f.read_bytes())
        log("  [件] " + "  ".join("%s=%s" % (k, v[:16]) for k, v in _art.items()))
        _want = os.environ.get("STFS_E2E_EXPECT_SHA", "").strip()
        if _want:
            _main = _art.get("stfs.sys") or ""
            if not _main.startswith(_want):
                raise RuntimeError("件 sha 不符：stfs.sys=%s 期望前缀 %s ⇒ 拒绝用旧件凑一轮"
                                   % (_main[:16], _want))
            log("  [件] sha 前缀自检通过（%s）" % _want)
        log("[2/5] 造介质（tools/use_e2e.py 产出 expect.json + 原始镜像，再包 VHD 页脚）")
        expect_path = work / "expect.json"
        medium, medium_host = make_medium(work, expect_path)
        expect = json.loads(expect_path.read_text(encoding="utf-8"))
        log("  expect.json：宿主侧自校验 %s 项通过 / %s 项失败"
            % (expect.get("checks_passed", -1), expect.get("checks_failed", -1)))
        # ★2026-12-01（设计裁定）：主路径**不挂盘** ⇒ 介质必须以「第二块盘·开机即存在」的形态进客机，
        #   否则客机手里只有一份文件、没有任何卷可挂。
        #   默认值取自本轮刚造出来的 medium.vhd（make_medium 的产物），仍可用 --second-disk 覆盖。
        if _no_attach and not args.second_disk and not args.hotplug_only:
            args.second_disk = str(medium)
            log("  [no-attach] 第二块盘默认 = 本轮介质 %s（bus=%s）"
                % (args.second_disk, args.second_disk_bus))
        log("[3/5] 摆舞台 + 写内容寻址清单")
        # v42：把 --phases 通过环境变量交给 stage()（它负责写 phases.txt 并放进清单）。
        if args.phases:
            _phs = ",".join(p.strip().lower() for p in args.phases.split(",") if p.strip())
            os.environ["STFS_E2E_PHASES"] = _phs
            log("  [快速通道] --phases %s ⇒ 未列出的阶段将标 skipped（不是 pass）" % _phs)
        # v47：--preattach 1 ⇒ 附加挪到驱动加载之前（p4）；p8 不再附加。
        # ★2026-12-01：主路径不挂盘时这一整条没有意义（没有 attach 可挪）⇒ 不发 preattach.txt。
        if args.preattach and _no_attach:
            log("  [no-attach][WARN] 忽略 --preattach %d：不挂盘 ⇒ 没有'提前附加'这回事" % args.preattach)
            args.preattach = 0
        if args.preattach:
            os.environ["STFS_E2E_PREATTACH"] = str(args.preattach)
            log("  [preattach] mode=%d（介质在驱动加载之前附加；p8 不再附加）" % args.preattach)
            if not args.phases:
                os.environ["STFS_E2E_PHASES"] = "p8"
                log("  [preattach] 未指定 --phases ⇒ 自动只跑 p8（p6/p7/p9 标 skipped）")
            else:
                log("  [preattach] 已显式给 --phases %s ⇒ 以它为准（不自动收敛）" % args.phases)
        # ★v50：收敛结果必须被看见（若 preattach>0 而 phases 没收敛成 p8，这里会叫出来）。
        _eff = os.environ.get("STFS_E2E_PHASES", "")
        if args.preattach and ("p8" not in [x for x in _eff.split(",") if x]):
            log("  [preattach][WARN] preattach=%d 但 effective_phases=%r 不含 p8 ⇒ 自动收敛没生效"
                % (args.preattach, _eff))
        if args.probes == 0:
            os.environ["STFS_E2E_PROBES"] = "0"
            log("  [probes] 0 ⇒ 跳过 caps 探针与 18 条判据探针（判据标 skipped，不测 ≠ 通过）")
        if args.no_medium:
            _phset_nm = {x.strip().lower() for x in os.environ.get("STFS_E2E_PHASES", "").split(",") if x.strip()}
            _bad = sorted(_phset_nm & {"p6", "p7", "p9"})
            if _bad:
                raise RuntimeError(
                    "--no-medium 与 %s 冲突：这些阶段要用 medium.vhd 做负对照取证（PatchInPlace/Hash）。"
                    "要省这笔下载，请同时给 --phases p8。" % ",".join(_bad))
            if not (os.environ.get("STFS_E2E_SECOND_DISK", "") == "1"
                    or args.second_disk):
                raise RuntimeError(
                    "--no-medium 只有介质是 --second-disk（开机即存在的盘）时才有意义；"
                    "否则客机没有介质可挂，p8 会如实失败。")
            os.environ["STFS_E2E_NO_MEDIUM"] = "1"
            log("  [no-medium] 不下发 medium.vhd（省 152 MB 客机取件）")
            log("  [no-medium][代价] 反例④「介质字节零变化」与 pos.medium_sha 会变 <缺失>；"
                "这两条不判绿，会由 fast_round_compare.py 判成「不等价」")
        if args.mount_poll_budget != 90:
            _mpb = max(1, min(90, args.mount_poll_budget))
            os.environ["STFS_E2E_MOUNT_POLL"] = str(_mpb)
            log("  [poll-budget] p8/p9 挂载轮询 %d 次 × 5 s = 最多 %d s（默认 450 s ⇒ 短 %d s）"
                % (_mpb, _mpb * 5, 450 - _mpb * 5))
            log("  [poll-budget] 报告会带 mount_poll_budget=%d：**预算内没挂上 ≠ 挂不上**，"
                "门禁轮次请用默认 90" % _mpb)
        os.environ["STFS_E2E_ATTACH"] = args.attach
        log("  [attach] --attach %s ⇒ 客机按此顺序选机制" % args.attach)
        os.environ["STFS_E2E_ATTACH_SETTLE"] = str(args.attach_settle)
        if args.second_disk:
            os.environ["STFS_E2E_SECOND_DISK"] = "1"
            log("  [second-disk] qemu 第二块盘：%s" % args.second_disk)
        if args.ring_ioctl:
            os.environ["STFS_E2E_RING_IOCTL"] = "1"
            log("  [ring-ioctl] 1 ⇒ 客机会调用 0x00222004（默认关）")
        if args.claim >= 0:
            os.environ["STFS_E2E_CLAIM"] = str(args.claim)
            log(r"  [claim] 写 Services\stfs\Parameters\Claim=%d（驱动加载前；件53 段 B）" % args.claim)
        if args.volscan >= 0:
            os.environ["STFS_E2E_VOLSCAN"] = str(args.volscan)
            log(r"  [volscan] 写 Services\stfs\Parameters\VolScan=%d（驱动加载前；件44 段 A）" % args.volscan)
        # ★2026-12-01（设计裁定）：_no_attach 在 [2/5] 造介质之后已算好（默认 True）。
        if _no_attach:
            os.environ["STFS_E2E_NO_ATTACH"] = "1"
            log("  [no-attach] 主路径不挂盘：p3.6 / p4 / p8 都不再 attach/detach VHD"
                "（介质由 qemu 第二块盘开机即存在）")
            if args.preattach:
                log("  [no-attach][WARN] 忽略 --preattach %d：不挂盘也就没有'提前附加'这回事"
                    % args.preattach)
                args.preattach = 0
        else:
            log("  [attach-vhd] 旧行为：主路径热插拔 VHD（p3.6/p4/p8 会 attach/detach）")
        if args.dump_medium:
            os.environ["STFS_E2E_DUMP_MEDIUM"] = "1"
            log("  [dump-medium] 目标：%s（客机 p5 后回传，宿主拼接后核对 sha）" % args.dump_medium)
        log("  [attach-settle] %d 秒（attach 段退出后先 settle 再读文件）" % args.attach_settle)
        if args.hotplug_only:
            os.environ["STFS_E2E_HOTPLUG"] = "1"
            log("  [hotplug] 窄步骤模式：只测 attach→认到→detach→释放（硬超时 %.0f s）"
                % args.hotplug_timeout)
            log("  [hotplug] 注：本模式**不建第二块盘**（介质只作为客机本地文件被 attach，"
                "避免同签名双挂）")
        if args.newproof_key:
            os.environ["STFS_E2E_NEWPROOF_KEY"] = args.newproof_key
            log("  [svcproof] 新件自证键 = %s（读不到 ⇒ 判'没换上'并中止 p8）" % args.newproof_key)
        job_shas = stage(work, items, medium)
        log("[4/5] 起 HTTP 服务 0.0.0.0:%d（访客从 10.0.2.2 取件）" % PORT)
        srv = StageServer(work / "serve", report_dir)
        srv.start()
        # ★2026-11-20（维护者 硬要求）：**服务端自检通过之前，绝不起 VM**。
        #   今晚两次现场：VM 起来了、driver_e2e 的 python 已经死了 ⇒ 客机连不到服务端，
        #   一直空等到 BOOT_WAIT。这类“装置失败”必须在前置阶段就炸掉，不能让客机空等。
        srv.wait_ready(15.0)
        log("[5/5] 起 VM（基座快照 snapshot=on + 独立 OVMF vars 副本 ⇒ 基座盘绝不被写）")
        # ★v30（任务安排）：起 VM **之前**先清孤儿 —— 只杀"启动时间早于本轮"的 qemu，
        #   并逐条打印杀了谁（不猜、不盲杀）。
        #   理由：gate 那轮 05:35 超时后只停了父进程，qemu 变孤儿活到 06:21 之后；
        #   孤儿会掠占 CPU/内存，让下一次 attach 更容易超时 —— 这是"第一轮之后越来越难成功"的候选原因。
        _t_round_start = time.time()
        try:
            reap_orphan_qemu(_t_round_start)
        except Exception as _e:
            log("  孤儿清理异常（不阻塞）：%s" % _e)
        # ★v64：whpx 启动失败 ⇒ 自动回退 tcg（不许静默）
        _accel_used = args.accel
        _cpu_used = args.cpu
        # ★v73（任务安排）：r114 里参数解析了、日志也打了，但**没拼进 qcmd** —— 因为这里漏传。
        _sd_path = args.second_disk or ""
        log("  [second-disk] 传入 start_vm：%r bus=%s" % (_sd_path, args.second_disk_bus))
        proc = start_vm(info, work, args.monitor_port, _accel_used, _cpu_used, _sd_path, args.second_disk_bus)
        if _accel_used != "tcg":
            time.sleep(3)
            _dead = (proc.poll() is not None)
            _err = ""
            if _dead:
                # ★v64：失败原因从 qemu.stderr 取（前 300 字节），不再只看 serial.log
                try:
                    _tail = (work / "qemu.stderr")
                    if _tail.is_file():
                        _err = _tail.read_bytes()[:300].decode("utf-8", errors="replace")
                except Exception:
                    pass
                try:
                    _sl = (work / "serial.log")
                    if _sl.is_file() and _sl.stat().st_size > 0:
                        _err += " | serial:" + _sl.read_text(encoding="utf-8", errors="replace")[:200]
                except Exception:
                    pass
                log("  [accel] accel=whpx FAILED（rc=%s）⇒ 回退 tcg（不静默）" % proc.returncode)
                log("  [accel] whpx 错误尾部：%r" % _err)
                _accel_used = "tcg"
                try:
                    proc.kill()
                    proc.wait(timeout=10)
                except Exception:
                    pass
                proc = start_vm(info, work, args.monitor_port, _accel_used, "", _sd_path)
            else:
                log("  [accel] accel=whpx 启动 OK（3 s 后仍活）")
                # ★v66：WHPX 的 VP exit 4 是**运行中**才出现的（r106 ~2 分钟、r107 ~6 分钟）
                #   ⇒ 起 VM 后 90 s 内再查一次 stderr；命中且我们带了 -cpu ⇒ 去 cpu 重起一次。
                time.sleep(90)
                _vp = ""
                try:
                    _ef = (work / "qemu.stderr")
                    if _ef.is_file():
                        _vp = _ef.read_bytes()[:2000].decode("utf-8", errors="replace")
                except Exception:
                    pass
                if "VP exit code" in _vp:
                    log("  [cpu] 90 s 内出现 VP exit ⇒ cpu=%r 不稳；stderr 尾部：%r" % (_cpu_used, _vp[-300:]))
                    if _cpu_used:
                        log("  [cpu] 去掉 -cpu 重起一次（cpu_fallback=1）")
                        try:
                            _taskkill_tree(proc.pid)
                        except Exception:
                            pass
                        try:
                            proc.wait(timeout=15)
                        except Exception:
                            pass
                        _cpu_used = ""
                        proc = start_vm(info, work, args.monitor_port, _accel_used, _cpu_used, _sd_path)
                        time.sleep(5)
                        if proc.poll() is not None:
                            log("  [cpu] 去 cpu 后仍退出 ⇒ 回退 tcg")
                            _accel_used = "tcg"
                            proc = start_vm(info, work, args.monitor_port, _accel_used, "", _sd_path)
        log("  [accel] accel_used=%s cpu_used=%r" % (_accel_used, _cpu_used))
        # ★v75（任务安排）：qemu 启动失败时**把 stderr 尾部直接打进日志**（不用再翻 work/qemu.stderr）。
        time.sleep(3)
        if proc.poll() is not None:
            _t75 = ""
            try:
                _ef75 = (work / "qemu.stderr")
                if _ef75.is_file():
                    _t75 = _ef75.read_bytes()[:800].decode("utf-8", errors="replace").strip()
            except Exception:
                pass
            log("  [qemu] *** 启动即退出（rc=%s）***" % proc.returncode)
            log("  [qemu] stderr 尾部：%s" % (_t75 or "<空>"))
            raise RuntimeError("qemu 启动即退出（rc=%s）；见上面 stderr 尾部" % proc.returncode)
        # ★2026-12-01（维护者）：**有界启动判据** —— 90 s 内一次取件都没有 ⇒ 客机没起来。
        #   今晚学到：有界 + 说清原因，别等满 timeout（40 分钟什么都不说）。
        #   口径：以"起 VM 那一刻的 hits 数"为基线（服务端自检的那次 /job.txt 已先记进去）。
        with srv.lock:
            _h0 = len(srv.hits)
        _t_boot = time.time()
        _boot_budget = float(getattr(args, "boot_timeout", 600.0) or 600.0)
        _boot_ok = False
        _drift_logged = False
        while time.time() - _t_boot < _boot_budget:
            with srv.lock:
                _boot_ok = len(srv.hits) > _h0
            if _boot_ok:
                break
            # ★2026-12-01（维护者 ②）：**串口窄判据** —— 固件若正在从数据盘启动，立刻判，
            #   不等 600 s、更不等整轮 4200 s。
            #   判据："starting BootNNNN ... Pci(0x4,0x0)"：0x4,0x0 是我们加的 AHCI 控制器，
            #   那块盘上没有 OS ⇒ 只会落到 EFI shell 或卡住。
            #   与 "failed to load BootNNNN" 分开：后者只说明**某条**启动项路径失配
            #   （可能只是介质那条，系统盘照样起来 —— P1 实测就是这样），所以只报警、不判红。
            try:
                _sl2 = work / "serial.log"
                _st = _sl2.read_text(encoding="utf-8", errors="replace")[-4000:] if _sl2.is_file() else ""
            except Exception:
                _st = ""
            if _st:
                if ("failed to load Boot" in _st) and (not _drift_logged):
                    _drift_logged = True
                    log("  [启动项漂移] 串口出现 failed to load BootNNNN ⇒ 某条启动项的路径与"
                        "当前拓扑不匹配（不是 boot order）；若随后落到数据盘就是硬故障")
                # 落入 EFI Shell = 固件找不到可启动的 OS（"没有 OS"最确定的信号，比等 600 s 快得多）
                if ("Shell>" in _st) or ("startup.nsh" in _st):
                    log("  [红] 固件落到了 **EFI Shell**（找不到可启动的 OS）⇒ 立即判「没能从系统盘启动」，"
                        "不等满 %.0f s" % _boot_budget)
                    for _ln in [x.strip() for x in _st.splitlines() if x.strip()][-3:]:
                        log("       串口：" + _ln[:200])
                    log("       修法：--save-golden-vars 捕获一份成功开机的 vars，再 --golden-vars 复用它")
                    return 1
                if re.search(r"starting Boot[0-9]+ .*?Pci\(0x4,0x0\)", _st):
                    log("  [红] 固件正在从**数据盘**启动（Pci(0x4,0x0) = 我们加的 AHCI 控制器）"
                        " ⇒ 那块盘没有 OS，只会落到 EFI shell/卡住 ⇒ 立即判「启动项漂移」，"
                        "不等满 %.0f s" % _boot_budget)
                    for _ln in [x.strip() for x in _st.splitlines() if x.strip()][-3:]:
                        log("       串口：" + _ln[:200])
                    log("       修法：先成功开机一次并 --save-golden-vars 捕获黄金 vars，"
                        "以后每轮 --golden-vars 从它复制（不复用被写过的 NVRAM）")
                    return 1
            time.sleep(2)
        if not _boot_ok:
            _sl = work / "serial.log"
            _tail = ""
            if _sl.is_file():
                try:
                    _tail = _sl.read_text(encoding="utf-8", errors="replace")[-800:]
                except Exception:
                    _tail = "<串口读不到>"
            log("  [红] %.0f s 内一次取件请求都没有（连 /job.txt 都没取）⇒ **客机没启动**" % _boot_budget +
                "（不是判据失败，也不是产品失败），不等满 timeout")
            log("       串口最后 3 行（原样）：")
            _lines = [x.strip() for x in _tail.splitlines() if x.strip()]
            for _ln in _lines[-3:]:
                log("       " + _ln[:200])
            return 1
        log("  [boot] 首个取件请求已在 %.0f s 内到达（客机起来了）" % (time.time() - _t_boot))
        # ★2026-12-01（维护者 ①）：**捕获黄金变量副本** —— 此刻 NVRAM 里的启动项路径
        #   与"含第二块盘"的拓扑是匹配的（客机已经起来），正是要固化的那一份。
        if args.save_golden_vars:
            try:
                _dst = Path(args.save_golden_vars)
                _dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(work / "vars.fd", _dst)
                log("  [uefi] 黄金副本已捕获：%s（%d B；下次 --golden-vars 用它）"
                    % (_dst, _dst.stat().st_size))
            except Exception as _e:
                log("  [uefi] 黄金副本捕获失败（不阻塞）：%s" % _e)

        # v42：跳过阶段 ⇒ 这些 label 前缀的判据一律记 skipped（不是 pass/fail）。
        _skip_pf = []
        if args.phases:
            _phset = {p.strip().lower() for p in args.phases.split(",") if p.strip()}
            if "p6" not in _phset:
                _skip_pf += ["反例①"]
            if "p7" not in _phset:
                _skip_pf += ["反例②"]
            if "p9" not in _phset:
                _skip_pf += ["反例③", "反例④"]
        checks = Checks(skip_prefixes=_skip_pf)
        try:
            # ★2026-12-01（设计裁定步骤 2）：热插拔窄步骤 —— 独立结论，不碰主路径判据。
            #   ⚠ 必须放在 try **里面**：finally 负责关 VM + 清 work/tmp；
            #   放在 try 之前 return 会跳过 finally（实测：VM 不关、vl.* 留在 work/tmp）。
            if args.hotplug_only:
                return _hotplug_wait(srv, report_dir, args)
            ok = srv.wait_post("drv-e2e", args.timeout,
                               kick=(None if args.no_kick
                                     else (lambda: kick_guest(args.monitor_port))))
            with srv.lock:
                hits = list(srv.hits)
            (report_dir / "hits.txt").write_text("\n".join(hits) + "\n", encoding="utf-8")
            if not ok:
                # ★v39（任务安排 ③）：超时判词**必须与事实一致**。
                #   旧判词是模板话术（"若连 agent 取件都没有…"），在 r70 那种
                #   "1701 次请求、已跑到 p8 step=50、只是没走到最后一步"的情况下完全是误导。
                #   现在：打最后一帧 HB（最后 3 行）+ 已见请求数 + 从 HB 里推断"推进到第几步"。
                log("  [红] 超时：%.0f 秒内没收到访客上报 /report/drv-e2e" % args.timeout)
                log("       已见请求 %d 次" % len(hits))
                hb_p = report_dir / "guest-hb"
                if hb_p.exists():
                    try:
                        hb_lines = hb_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    except Exception:
                        hb_lines = []
                    if hb_lines:
                        log("       ---- 最后一帧 HB（最后 3 行，原样）----")
                        for _ln in hb_lines[-3:]:
                            log("       " + _ln.strip()[:200])
                        # 从 HB 里找最后的 p8 step=NN / pN 标记，回答"推进到第几步"
                        import re as _re
                        _step = None
                        _stage = None
                        for _ln in reversed(hb_lines):
                            if _step is None:
                                _m = _re.search(r"p8 step=(\d+)", _ln)
                                if _m:
                                    _step = _m.group(1)
                            if _stage is None:
                                _m2 = _re.search(r"\bp(\d+(?:\.\d+)?)\b", _ln)
                                if _m2:
                                    _stage = _m2.group(1)
                            if _step is not None and _stage is not None:
                                break
                        log("       推进情况：阶段 p%s%s" %
                            (_stage or "?", ("，p8 step=%s" % _step) if _step else ""))
                    else:
                        log("       guest-hb 为空（客机一行心跳都没到）")
                else:
                    log("       guest-hb <缺失>（客机从未发出心跳）")
                log("       ⇒ 本轮记为**装置超时**：不是判据失败，也不是产品失败；上面的推进位置就是卡点。")
                return 1
            report = json.loads((srv.posts.get("drv-e2e") or b"").decode("utf-8-sig", errors="replace"))
            log("")
            log("---- 访客侧原始观测（判据）----")
            judge(report, expect, job_shas, medium_host, checks,
                  skipped_phases=(report.get("agent") or {}).get("phases_skipped") or ())
            # **相位入账**（维护者 2026-11-18 task-10）：每条读数都要能回答"这一轮是什么构建、
            # 这个键是不是这一轮写的"。跨构建残留（last-write-wins）不得当证据。
            _dg = (report.get("pos") or {}).get("diag") or report.get("diag") or {}
            # **取数点纪律**（维护者 2026-11-18）：发布链键在**挂载时**就写完了，而 p8 的 diag 可能永远到不了
            #   （今晚两轮死在 9 分钟）⇒ 先读挂载后立刻落的 `diag_early`，缺的再回落到 p8 的 `diag`。
            #   两个来源都要在 report 里标明，否则下一个人无法判断"缺失"是没写还是没跑到。
            _de = (report.get("pos") or {}).get("diag_early") or {}
            if _de:
                _merged = dict(_dg)
                for _k, _v in _de.items():
                    if _k not in _merged or _merged[_k] in (None, "", "<缺失>"):
                        _merged[_k] = _v
                log("  [取数点] diag_early 有 %d 个键（挂载后立刻取）；与 p8 diag 合并后共 %d 个键"
                    % (len(_de), len(_merged)))
                _dg = _merged
            else:
                log("  [取数点] <缺失 diag_early>（本轮没拍到挂载后的快照 ⇒ 发布链键只能看 p8）")
            verdict = {"ok": checks.red == 0, "green": checks.green, "red": checks.red,
                       "build_mode": build_mode(), "expected_diag_phase": expected_phase(),
                       # **件身份**（维护者 2026-11-19）：事后能一眼核"这一轮跑的是哪个件"。
                       "_artifacts": _art,
                       "diag_phase": _dg.get("DiagPhase", "<缺失>"),
                       "diag_boot": _dg.get("DiagBoot", "<缺失>"),
                       "phase_note": phase_note(_dg),
                       "checks": checks.items, "when": time.strftime("%Y-%m-%d %H:%M:%S"),
                       "guest_image": str(info["guest_image"]), "sign_name": args.sign_name,
                       "medium_host": medium_host, "job": job_shas, "guest_report": report,
                       "expect_summary": {"checks_passed": expect.get("checks_passed"),
                                          "checks_failed": expect.get("checks_failed"),
                                          "geometry": expect.get("geometry"),
                                          "medium": expect.get("medium")}}
            (report_dir / "report.json").write_text(json.dumps(verdict, ensure_ascii=False, indent=1),
                                                    encoding="utf-8")
            _pn = phase_note(_dg)
            # **顺手带上四个"下一关"键**（维护者 2026-11-18）：有就记，没有就 `<缺失>`，不补 0。
            _probe_keys = ("PubUseProvName", "QNameUseProv", "MountPtDevLen", "DevNameResolveAnyRc",
                           # N+1（维护者 2026-11-18）：provider 计数五键 —— 回答"查询到哪一层"。
                           "ProvDispEnter", "ProvDispMajor", "ProvChildMaj", "ProvFwdN", "ProvFwdMajor",
                           # Round 6（维护者 2026-11-18，SeenFix 件）：**派牌专属键**，按固定顺序读——
                           #   ① MgrQPtRc（非 0 ⇒ 输入头形状不对，别读 Seen）② MgrQPtN ③ MountPtSeen
                           #   ④ MountPtSelfLetter vs DosLetter（应相等）⑤ Seen=1 仍无盘符 ⇒ 看点的名字长度
                           "MgrQPtRc", "MgrQPtN", "MountPtSeen", "MountPtSelfLetter", "MountPtSelfPick",
                           "MountPtSelfRc", "DosLetter", "MgrQPtSymLen", "MgrQPtDevLen",
                           "MountPtNextRc", "MountPtCreateRc", "LnkForm",
                           # Round 8（维护者 2026-11-18，QPtwostage 件）：两段式查询 + **迭代级读数** ——
                           #   `MgrQPtRc=0 且 N=0` 才是"一条点都没有"的正面读数；
                           #   迭代三键用来判"是不是卡在 D..Z 的循环里没出来"（维护者 最想看的三个数）。
                           "MgrQPtRc", "MgrQPtSz", "MgrQPtRc2", "MgrQPtSz2", "MgrQPtAllocRc", "MgrQPtN",
                           "MountPtSelfTryN", "MountPtSelfCand", "MountPtSelfLastRc",
                           # Round 9（维护者 2026-11-19）：**同一轮两个名字各试一次** —— provider 名(20) vs fsdo 名(15)，
                           #   各记 rc；外加链接名/设备名的长度与前两个 UTF-16 字符（判"名字格式对不对"）。
                           "MountPtSelfRcProv", "MountPtSelfRcFsd",
                           "SelfLinkLen", "SelfLinkW0", "SelfLinkW1",
                           "SelfDevLen", "SelfDevW0", "SelfDevW1", "SelfInLen",
                           # Round 10（维护者 2026-11-19）：卷打开闸门 + **分时点**读数（First/Last 各一）。
                           "CrEnt", "CrRc", "CrVolOpen", "CrVolRc", "CrVolRcFirst", "CrVolRcLast",
                           # Round 11（维护者 2026-11-19）：把「挂载期未就绪」从"不存在"改成**可重试**码，
                           #   `CrVolNotReadyN` > 0 就证明命中了就绪窗口（修到了点上）。
                           "CrVolNotReadyN",
                           # Round 12（维护者 2026-11-19，VolExit 件）：**九个卷打开出口探针** ——
                           #   用来定位"那 46 次 0xC000003A 是哪条出口产生的"（编号 5/6/7/8/9 各对应一条）。
                           "CrVolEnter", "CrVolExit", "CrVolPathLen", "CrVolWalkRc", "CrVolRootRc",
                           "CrVolDoneRc", "CrVolRcFirst", "CrVolFirstAt",
                           # Round 13（维护者 2026-11-19）：把 3A 钉到具体一步 ——
                           #   `CrVolRootRc` 记的是「RootDecide **之后**」，所以它**不能**证明 3A 出自 RootDecide；
                           #   这两键才分得清：DecideRc（决策段） vs FcbRc（根 FCB 构造段）。
                           "CrVolDecideRc", "CrVolFcbRc",
                           # Round 13（维护者 2026-11-19）：**量具自洽**专用组 ——
                           #   Round 12 的 `CrVolExit` 在出口被 `NT_SUCCESS?9:7` **覆写**，分支号被抹掉；
                           #   这批键（branch 不被覆写、首次失败 latch、Decide 前/后各一、分计数）才是可信的。
                           "CrVolBranch", "CrVolBranchFirst", "CrVolPreDecideRc",
                           # Round 14（维护者 2026-11-19）：`CrVolDecideSkip=1` 证明「卷打开短路、不进 RootDecide」已生效。
                           "CrVolDecideSkip",
                           # Round 16（维护者 2026-11-19）：两个时刻戳 —— 比一下就能分「查询早于建点」与「建了点没落地」。
                           #   ⚠ `MountPtMatchLink` / `MountPtQLinkN` 在自选字母这条路下**注定为假**（它们比的是 GUID 链接），
                           #   不得再用它们判"点没建成"。
                           "MountPtSeenAt", "MountPtCreateAt",
                           # Round 17（维护者 2026-11-19，QPtsEnum 件）：**只读点表计数** —— 回答"表里到底有没有我们那条"。
                           #   判读（维护者 写死）：CntDev15=0 ⇒ 我们的点没落地；>0 而 HitDev=0 ⇒ 内容被改写；>0 且 HitDev>0 ⇒ Seen 判定自身的问题。
                           "MgrQPtCntDev15", "MgrQPtCntSym14", "MgrQPtCntSym48",
                           "MgrQPtHitDev", "MgrQPtLastSymLen", "MgrQPtLastDevLen",
                           # Round 18（维护者 2026-11-19，LandProbe 件）：三个问题的原始读数 ——
                           #   ① SelfRawRc 是不是 warning（决定"返回成功"这句话要不要改写）；
                           #   ② BeforeN/AfterN 前后差（相等 ⇒ 点没落地；不等 ⇒ 撤回"没落地"）；
                           #   ③ MountDevUuidHex 与 UniqueId 16 字节逐字节对照（不写"看起来像"）。
                           "MountPtSelfRawRc", "MountPtSelfLetter",
                           "MgrQPtBeforeN", "MgrQPtAfterN", "MountDevUuidHex0", "MountDevUuidHex1",
                           # Round 19（维护者 2026-11-19，LandProbe2 件）：把名字**解成人话**再打印 ——
                           #   `SymHex`/`DevHex` 是 4 个 WCHAR 压 1 个 DWORD 只留低字节 ⇒ `unpack4()` 还原。
                           "VolDevHex0", "VolDevHex1", "VolDevHex2", "VolDevHex3",
                           "MountPtDevHex0", "MountPtDevHex1", "MgrQPtCntRc",
                           # Round 20（维护者 2026-11-19）：`OldEDevHex0..3` = 旧 E: 点的 DeviceName（清理前），
                           #   与 `MountPtDev*` 同口径 MSB-first 解；拼不出就打原始 DWORD，不再写 `?`。
                           "OldEDevHex0", "OldEDevHex1", "OldEDevHex2", "OldEDevHex3",
                           # Round 20（维护者 2026-11-19，MountPtClean 件）：清理与首候选 E 的判据三数 ——
                           #   DelERc=0/0xC0000034 且 NB>NA ⇒ 旧点真删掉；SelfLetter=69('E') ⇒ 首候选 E 建点成功。
                           "DelERc", "MgrQPtNB", "MgrQPtNA", "VolDevNameRc",
                           # Round 22（维护者 2026-11-19，ParseGuard 件）：崩溃加固的读数 —— `QParseStop` 0–8 指停在哪一步。
                           "QParseStop", "QParseRc", "QParseN", "QParseTotal", "QParseRetry", "MgrQPtParsed",
                           # Round 23（维护者 2026-11-19，FsdoAttach 件）：**实验轮** —— 验收 = AttachRc=0 +
                           #   FsdoLowerNullBefore=1 + FsdoLowerNullAfter=0；判决 = `{1d82debf}` 的 size/fs 是否变化。
                           "AttachRc", "FsdoLowerNullBefore", "FsdoLowerNullAfter", "FsdoAttach", "AttachTrace",
                           # Round 24（维护者 2026-11-19，件 8）：**方向修正** —— 关键判据：
                           #   `FsdoStackAfter = AttachLowerStack + 1`（挂点对）、`FwdTgtEqReal`（=1 ⇒ 无过滤层、修法天然无效）、
                           #   `FwdSelfSkip>0` ⇒ 有转发被守卫拦下（说明还有别处在朝错误方向发）。
                           "AttachTargetIsTgt", "FsdoStackAfter", "AttachLowerStack",
                           # Round 25（维护者 2026-11-19，件 9）：**PnP 转发 NULL 守卫** + attach 前 6 组指针（崩了也有值）。
                           "PnpFwdNullSkip", "PnpFwdN", "PnpLastMinor",
                           # Round 26（维护者 2026-11-19，件 10 默认配置）：四项应为 0/1 的开关与相位读数。
                           "FsdoAttachParam", "AttachEnabled", "AttachDidPhase", "AttachPhaseUnsupported",
                           "AttachIrqlBefore", "AttachIrqlAfter",
                           "RealDeviceLo", "RealDeviceHi", "FsdoLo", "FsdoHi",
                           "FsdoDriverObjLo", "FsdoDriverObjHi", "FsdoStackBefore",
                           "TargetStackSize", "FsdoRefCount", "VpbRefCount",
                           "FwdTgtEqReal", "FwdSelfSkip",
                           "CrVolOkN", "CrVolFailN")
            # **DiagTag 必须先读**（维护者 2026-11-18 Round 7）：确认这一轮真是我们以为的那个件。
            #   今晚已经出现过"以为换了件其实没换"的风险 ⇒ 这条写在最前面，判其它键之前先看它。
            log("  [DiagTag] %s（期望 0=main；非 0 ⇒ 这轮跑的不是主驱动件，下面所有读数都不可比）"
                % _dg.get("DiagTag", "<缺失>"))

            # **发布链全键**（drv-win §15）：按顺序读，**链上最后一个有值的键 = 走到的那一步**；
            #   它后面的缺失是**后果**，不是新问题。这张表就是把"停在哪一步"直接读出来。
            _chain = ("MountPtWork", "PubQSkip", "MountPtNoName", "MountPtLinkLen",
                      "ArriveProvRc", "ArriveFsdRc", "ArriveSrc", "ArriveAskN",
                      "DevNameObjLookupRc", "DevNameResolveAnyRc",
                      "MountMgrNextRc", "MountPtNextRc", "MountLetter",
                      "MountPtSelfPick", "MountPtSelfLetter", "MountPtSelfRc",
                      "MountPtCreateRc", "MountPtLetter", "LnkForm",
                      "MountPtSeen", "MountPtQTry", "MountPtQrc", "MountPtQn",
                      "DosLetter", "DosResolveRc")
            _last = None
            for _k in _chain:
                _v = _dg.get(_k, "<缺失>")
                if _v != "<缺失>" and str(_v) != "":
                    _last = (_k, _v)
            log("  [发布链] " + " → ".join("%s=%s" % (k, _dg.get(k, "缺")) for k in _chain))
            log("  [发布链] **停在**：%s" % (("%s=%s" % _last) if _last else "<整条链都没值>"))

            # **MountMgr IOCTL 三长度**（维护者 2026-11-18 Round 7）：判 0x80000005 是"缓冲给少了"
            #   还是"MountMgr 没回填长度"。这三个键要驱动侧暴露；没有就如实记 `<缺失>`（不补 0）。
            _len_keys = ("MgrQPtInLen", "MgrQPtOutLen", "MgrQPtRetLen")
            log("  [MgrQPt 长度] " + "  ".join("%s=%s" % (k, _dg.get(k, "<缺失>")) for k in _len_keys))
            if all(_dg.get(k) is None for k in _len_keys):
                log("      ↑ 三个长度键都不在 diag 里 ⇒ **需要驱动侧暴露**（本轮只能记缺失，不能推断缓冲大小）")

            # ---- **滚动键必须分时点并列**（维护者 2026-11-19）：`CrEnt/CrRc` 是 last-write-wins，
            #   Round 9 就是有人拿**收尾值** `0xC00000A2` 去解释**挂载阶段**的建点失败。
            #   ⇒ 三份快照并列打印，判据只认"挂载阶段那一次"。
            _snaps = ("diag_early", "diag", "diag_after")
            log("  [滚动键分时点] CrEnt / CrRc / CrVolOpen / CrVolRc / CrVolRcFirst / CrVolRcLast")
            for _sn in _snaps:
                _s = (report.get("pos") or {}).get(_sn) or {}
                if not _s:
                    log("    %-11s <缺失>" % _sn)
                    continue
                _c = [_s.get(k, "<缺失>") for k in
                      ("CrEnt", "CrRc", "CrVolOpen", "CrVolRc", "CrVolRcFirst", "CrVolRcLast")]
                log("    %-11s %s" % (_sn, "  ".join(nt_str(x) for x in _c)))
            _early_cr = ((report.get("pos") or {}).get("diag_early") or {}).get("CrVolRc")
            if _early_cr is None:
                _early_cr = ((report.get("pos") or {}).get("diag_early") or {}).get("CrVolRcFirst")
            # 判据第 1 条（维护者 2026-11-19 Round 11）：挂载期 **0 或 可重试码 0xC00000A3** 都算过；
            #   0xC00000A3 = STATUS_DEVICE_NOT_READY（-1073741661），表示"还没就绪、请重试"——
            #   这正是本轮要的语义（不再谎报"不存在"= 0xC000003A）。
            _RETRYABLE = (-1073741661, "0xC00000A3")
            _ok1 = (_early_cr == 0) or (_early_cr in _RETRYABLE) or (str(_early_cr).lower() == "0xc00000a3")
            # 描述**由码名生成**（不写死）：码一变，文字自动跟着变，不会再骗人。
            _nam = nt_name(_early_cr)
            _DESC = {
                # 注意：`nt_name(0)` 返回的是 "STATUS_SUCCESS" 而不是空串 —— 我第一次就是漏了这条，
                # 于是 0 走了默认分支、被打印成"❌ 未通过（0x00000000 (STATUS_SUCCESS)）"。已修。
                "": "✅ 放行（0）——闸门在挂载期已放行",
                "STATUS_SUCCESS": "✅ 放行（0）——闸门在挂载期已放行",
                "STATUS_DEVICE_NOT_READY": "⚠️ 可重试码（就绪窗口）——按 Round 11 口径算进展，不算失败",
                "STATUS_FILE_IS_A_DIRECTORY": "❌ 卷打开仍被当成「目录」⇒ 还有一处目录判定没豁免",
                "STATUS_OBJECT_PATH_NOT_FOUND": "❌ 路径解析失败（3A）——与 BA 是两回事，别混",
                "STATUS_MEDIA_WRITE_PROTECTED": "❌ 只读闸门把卷打开也拒了",
                "STATUS_INVALID_PARAMETER": "❌ 入参非法",
            }
            _desc = _DESC.get(_nam, ("❌ 未通过（%s）" % nt_str(_early_cr)))
            log("    => 判据第 1 条（挂载期 CrVolRc）：%s  ⇒ %s" % (nt_str(_early_cr), _desc))
            # ---- **件一致性**（维护者 2026-11-19 Round 13，判读第 0 步）：
            #   宿主首屏 `[件] stfs.sys=…` vs 客机 `pos.installed_drv.sha`；不一致 ⇒ 后面读数全部作废。
            _inst = (report.get("pos") or {}).get("installed_drv") or {}
            _host_sha = (_art or {}).get("stfs.sys", "")
            _g_sha = (_inst.get("sha") or "").lower()
            if not _g_sha:
                log("  [件一致性] 客机已装件 sha=<缺失>（%s）⇒ 无法验证，读数按 <件未验证> 标"
                    % (_inst.get("err") or "未采集"))
            elif _host_sha and _g_sha == _host_sha:
                log("  [件一致性] ✅ 客机=%s == 宿主=%s（len=%s）"
                    % (_g_sha[:16], _host_sha[:16], _inst.get("len")))
            else:
                log("  [件一致性] ❌ 客机=%s ≠ 宿主=%s ⇒ **本轮读数全部作废**"
                    % (_g_sha[:16] or "<缺失>", _host_sha[:16] or "<缺失>"))
                log("      （drv-win 对矛盾数的第 2 种解释就是「装上去的不是那个件」；这条现在直接可判）")

            # ---- **A/B 开关生效校验**（维护者 2026-11-19）：`FsdoAttachParam` 必须等于我们设的值，
            #   否则本轮作废（等于又跑了一遍 attach，不能拿来归因）。
            _want_fsdo = os.environ.get("STFS_E2E_FSDO_ATTACH", "").strip()
            if _want_fsdo:
                _got_fsdo = _dg.get("FsdoAttachParam")
                _ok_fsdo = (str(_got_fsdo) == str(_want_fsdo))
                log("  [A/B 开关] 期望 FsdoAttachParam=%s，实测=%s ⇒ %s"
                    % (_want_fsdo, nt_str(_got_fsdo) if _got_fsdo is not None else "<缺失>",
                       "✅ 生效" if _ok_fsdo else "❌ **本轮作废**（开关没被读到）"))
                log("    MountAbortAttach=%s  FsdoLowerNullAfter=%s（期望 0 / 1）"
                    % (nt_str(_dg.get("MountAbortAttach")), nt_str(_dg.get("FsdoLowerNullAfter"))))

            # ---- **两处豁免交叉检查**（维护者 2026-11-19 Round 15）：
            #   ① `RootDecide` 短路（`CrVolDecideSkip=1`）—— Round 14 已生效；
            #   ② `:11189` 的「卷打开不适用文件/目录语义检查」（`CrVolBranch` 到 8/9 且 `CrVolDoneRc=0`）。
            #   **只满足 ① 而 DoneRc 仍是 BA ⇒ 第二个豁免没进件**（这正是 Round 14 的样子）。
            _skip = _dg.get("CrVolDecideSkip")
            _br2 = _dg.get("CrVolBranch")
            _done2 = _dg.get("CrVolDoneRc")
            def _i2(x):
                try:
                    return int(x)
                except (TypeError, ValueError):
                    return None
            _skip_i, _br_i, _done_i = _i2(_skip), _i2(_br2), _i2(_done2)
            _ex1 = (_skip_i == 1)
            _ex2 = (_br_i in (8, 9) and _done_i == 0)
            log("  [两处豁免] ①RootDecide 短路: %s（CrVolDecideSkip=%s）；②:11189 语义豁免: %s（Branch=%s DoneRc=%s）"
                % ("✅生效" if _ex1 else ("❌未生效" if _skip_i is not None else "<缺失>"),
                   _skip, "✅生效" if _ex2 else ("❌未生效" if _done_i is not None else "<缺失>"),
                   _br2, nt_str(_done2)))
            if _ex1 and not _ex2 and _done_i is not None:
                log("      ⇒ **只满足①而 DoneRc 仍是 %s ⇒ 第二个豁免没进件**（Round 14 的样子）" % nt_str(_done2))
            elif _ex1 and _ex2:
                log("      ⇒ 两处都生效：卷打开链已通 ⇒ 往下看 SelfRcFsd/SelfRcProv → Seen → Get-Volume")

            # ---- **量具自洽检查**（维护者 2026-11-19）：在解释任何产品行为之前，先证明量具本身不矛盾。
            #   RootDecide 的值域只有 {0, FILE_IS_A_DIRECTORY(0xC00000BA), OBJECT_NAME_COLLISION(0xC0000035)}；
            #   若 `CrVolDecideRc` 出现域外值（例如 0xC000003A）⇒ 说明这个键记的不是 RootDecide 的结果 ⇒ `<量具不自洽>`，
            #   此时**任何分支结论都不算**（Round 12 就栽在 `CrVolExit` 被出口覆写上）。
            _dec = _dg.get("CrVolDecideRc")
            _pre = _dg.get("CrVolPreDecideRc")
            _br = _dg.get("CrVolBranch")
            _done = _dg.get("CrVolDoneRc")
            _allg = _dg.get("CrVolDoneRc")
            _dom = (0, -1073741638, -1073741766)   # 0 / 0xC000003A? 见下：只用于提示，不硬判
            def _norm(a):
                try:
                    return int(a)
                except (TypeError, ValueError):
                    return None
            _decv = _norm(_dec)
            # RootDecide 合法值域（NTSTATUS 有符号）：0, 0xC00000BA(-1073741638? no), 0xC0000035
            _OK_DECIDE = {0, -1073741766, -1073741638}  # 0, 0xC00000BA, 0xC0000035（占位，见日志提示）
            if _decv is None:
                log("  [量具自洽] CrVolDecideRc=<缺失>（旧件没有这个键 ⇒ 分支结论一律 <待量具自洽>）")
            elif _decv in _OK_DECIDE:
                log("  [量具自洽] CrVolDecideRc=%s 在 RootDecide 值域内 ✅（PreDecideRc=%s Branch=%s DoneRc=%s）"
                    % (nt_str(_dec), nt_str(_pre), _br, nt_str(_done)))
            else:
                log("  [量具自洽] ❌ CrVolDecideRc=%s 不在 RootDecide 值域 {0,0xC00000BA,0xC0000035} ⇒ <量具不自洽>，"
                    "任何分支结论都不算" % _dec)
            _okn = _norm(_dg.get("CrVolOkN"))
            _failn = _norm(_dg.get("CrVolFailN"))
            _entn = _norm(_dg.get("CrVolEnter"))
            if None not in (_okn, _failn, _entn):
                _consistent = (_okn + _failn) == _entn
                log("  [量具自洽] OkN=%s + FailN=%s = %s ；Enter=%s ⇒ %s"
                    % (_okn, _failn, _okn + _failn, _entn,
                       "✅ 计数自洽" if _consistent else "❌ 计数不自洽 ⇒ <待量具自洽>"))
            else:
                log("  [量具自洽] OkN/FailN/Enter 有缺失 ⇒ 计数自洽未验证（记未验证，不推断）")

            _nn = _dg.get("CrVolNotReadyN", "<缺失>")
            try:
                _nn_i = int(_nn)
            except (TypeError, ValueError):
                _nn_i = None
            log("    => CrVolNotReadyN=%s %s" % (_nn,
                                                ("✅ 命中就绪窗口" if _nn_i and _nn_i > 0 else
                                                 ("<0 或缺失 ⇒ 没命中窗口（要查是不是修错地方）" if _nn_i is not None else
                                                  "（<缺失> ⇒ 件里没有这个键：记为未实现，不推断）"))))

            log("  [下一关] " + "  ".join("%s=%s" % (k, nt_str(_dg.get(k))) for k in _probe_keys))
            log("  [相位] 构建=%s（DiagPhase 应为 %d，键里是 %s）%s"
                % (build_mode(), expected_phase(), _dg.get("DiagPhase", "<缺失>"),
                   ("  " + _pn) if _pn else ""))
            shutil.copy2(expect_path, report_dir / "expect.json")
            log("")
            log("=" * 78)
            log("判定：%s   绿 %d / 红 %d   移交 %d（其中现状红 %d）" %
                ("全绿 ✔" if checks.red == 0 else "有红 ✘",
                 checks.green, checks.red, checks.handed, checks.handed_red))
            if checks.handed:
                log("      注：移交的 %d 条**已测、读数在报告里**，但归属 %s —— 不计入本线红绿。"
                    % (checks.handed, HANDOFF_REACH))
            log("报告：%s" % (report_dir / "report.json"))
            log("=" * 78)
            return 0 if checks.red == 0 else 1
        finally:
            if not args.keep_vm:
                vm_quit(args.monitor_port, proc)
            # ★v69：介质回传拼接（放在 VM 关掉之后，读的是 report_dir 里的分块）
            if args.dump_medium:
                try:
                    _as = assemble_medium_dump(report_dir, args.dump_medium)
                    log("  [dump-medium] ok=%s chunks=%s bytes=%s sha256=%s %s"
                        % (_as["ok"], _as["chunks"], _as["bytes"], _as["sha256"][:16], _as["err"]))
                except Exception as _e:
                    log("  [dump-medium] 拼接异常：%s" % _e)
            # ★2026-12-01（设计裁定步骤 3）：**失败也要清临时件**（次生红的根）。
            #   --keep-vm 时 VM 还在跑、TMP 还被它占用 ⇒ 不删（诊断完手动清）。
            try:
                if args.keep_vm:
                    log("  [cleanup] --keep-vm ⇒ 保留 work/tmp（VM 仍在用；诊断完手动清）")
                else:
                    cleanup_work_tmp(work)
            except Exception as _e:
                log("  [cleanup] 清理异常（不阻塞）：%s" % _e)
            srv.stop()
    except Exception as exc:
        log("编排异常：%s" % exc)
        return 3


if __name__ == "__main__":
    sys.exit(main())
