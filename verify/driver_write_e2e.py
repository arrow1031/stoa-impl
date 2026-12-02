#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""verify/driver_write_e2e.py —— ★B6 Windows 驱动**写路径（RW）**端到端：宿主侧编排 + 判定。

与 verify/driver_e2e.py 的关系（判据只增不减）：
  * driver_e2e.py 的四个必红反例 + 正对照**一字不动**，仍由它跑；本脚本只做加法：
      ① RW 正向：创建 / 写入 / 读回 / 改名 / 改属性 / 截断（增补） / 删除；
      ② 同镜像**两模式对照**：不带 RwMount ⇒ 写仍被拒（0x80070013）；带 RwMount ⇒ 放行；
      ③ 宿主侧落盘核对：把访客交回的介质重新挂载，核对落盘状态与校验和（不信访客自报）。
  * 本脚本**不**建负面对照变体驱动（未签名/坏魔数/坏 spdev/坏总账）——那是 driver_e2e.py 的职责。
  * RO 反例④（driver_e2e.py L586-598）不迁走、不弱化：本脚本的 RO 探针是同一介质、两次装载的
    **模式对照**，与反例④是两件事，都保留。

判定纪律：访客侧 agent（driver_write_e2e_agent.ps1）只如实记录 rc/Last/HRESULT/诊断键读数；
绿/红全部由本脚本依 expect.json + 判据清单得出（见同目录 design.md §5）。

为什么必须重启：驱动在 DriverEntry 只读一次 Parameters\\RwMount（stfs_win.c:4270-4272, 1448-1495），
且 DriverUnload=NULL（装载后不可换模式、不可卸载）⇒ 先以 RO 装载取"写被拒"证据 → 写 RwMount=1 →
改注册表 opt-in → 重新挂载（同一次启动内，不重启）→ 以 RW 装载取"写通且落盘"证据。

★B6-102：RO→RW 的切模式**不再依赖重启**。驱动把 RwMount 的读取从 DriverEntry 下沉到
每次卷挂载（StfsWinRefreshRwOptin），于是"改注册表 + 摘盘 + 重新挂一次"即可切 RW。
起因是 run83/84/86/88 的一致现场：`shutdown /r` 之后 guest 再也不上线（HMP system_reset 也救不回）。
判据不变（RO 仍是未 opt-in 窗口、RW 仍是 opt-in 生效后的窗口），只多了三条把切换方式钉成事实的判据。

运行纪律：
  * 端口 18080 与 /drv-e2e/ 前缀由基座 boot_e2e.cmd 写死 ⇒ **本脚本与 driver_e2e.py 绝不可并行**；
    在 gate_all 里是**顺序兄弟步**（见 gate_all.md）。
  * 不碰物理盘：宿主只用 tools/build/stfs_use --image <raw>，绝不给 --disk/--expect-serial。

用法：
  python verify/driver_write_e2e.py --check                  # 只查前置
  python verify/driver_write_e2e.py                          # 全流程
  python verify/driver_write_e2e.py --skip-build             # 复用 --artifacts-dir
  python verify/driver_write_e2e.py --vm-backend vbox --vbox-vm StfsB6 \
      --vbox-descriptor F:/Workspace/.tools/virtualbox/disk0.vmdk \
      --vbox-disk-number 0                                      # Win11 真机 + 心跳后热插物理盘
  python verify/driver_write_e2e.py --verify-medium <vhd> --expect-json <json>   # 调试：只跑宿主核对，不起 VM
返回码：0 全绿 / 1 有红 / 2 前置不满足（可作"跳过并附书面理由"）/ 3 编排异常。
"""
from __future__ import annotations
from stfs_constants import STFS_IMAGE_NAME

import argparse
import base64
import datetime
import hashlib
import contextlib
import http.server
import io
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tarfile
import threading
import time
import uuid
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8", errors="replace")
sys.stderr.reconfigure(encoding="utf-8", errors="replace")

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(HERE))

import stfs_pkg as pkg  # noqa: E402  （verify/ 内共用定位器：find_qemu / find_ovmf）
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 任务安排）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir  # noqa: E402

PORT = 18080                     # 访客侧写死 10.0.2.2:18080 ⇒ 不可改
URL_PREFIX = "drv-e2e"           # 访客侧固定取件路径 http://10.0.2.2:18080/drv-e2e/<文件>
LABEL = "StFS-USE-DISK"
HR_WRITE_PROTECTED = -2147024877  # 0x80070013 STATUS_MEDIA_WRITE_PROTECTED
SIGN_CANDIDATES = ("StFS Test Driver", "NXFS Test Driver")  # StFS 主名；NXFS 仅兼容旧证书
SIGN_DEFAULT = ""
BOOT_WAIT = 3600                  # 访客整轮启动、取件、挂载与 RW 生命周期的上限；当前 RO→RW 为同进程切换

# ★ 基座 boot_e2e.cmd 里**写死**的文件名：写版 agent 必须以这个名字送出去（内容是本写版脚本）。
AGENT_URL_NAME = "drv_e2e_agent.ps1"
AGENT_SRC = HERE / "driver_write_e2e_agent.ps1"
BOOT_SRC = HERE / "driver_e2e_boot.cmd"
BAKE_SRC = HERE / "driver_e2e_bake.cmd"
USE_E2E = REPO / "tools" / "use_e2e.py"
BUILD_USE = REPO / "tools" / "build_stfs_use.py"
DRVBUILD = REPO / "windows-driver" / "drvbuild.py"
DEFAULT_IMAGE = Path(os.environ.get("STFS_WIN_IMAGE", "F:/Workspace/vm/win11/win11.qcow2"))

# ★P6：写版原本「只产一个可加载驱动」⇒ neg① 一类的反例连物证都没有。现在加一个**字节派生**的变体
#   （签名件的 MZ 头改成 ZZ）—— 镜像头非法，内核 loader 必须拒；不重复编译。
OUT_NAMES = ("stfs.sys", STFS_IMAGE_NAME, "stfs-badmagic.sys")
INF_NAME = "stfs.inf"
CAT_NAME = "stfs.cat"
DEVCON_NAME = "devcon.exe"
CERT_NAME = "nxfs-test-driver.cer"
ARTIFACT_NAMES = OUT_NAMES + (INF_NAME, CAT_NAME, DEVCON_NAME, CERT_NAME)
ITEM_NAMES = list(ARTIFACT_NAMES) + ["medium.vhd", "sf.vhd", "medium07.vhd", "gpt.vhd", AGENT_URL_NAME, "uStfs.dll", "ui-cred.txt"]
FMT_SERIAL = "STFSFMT"          # 第三块盘（空 raw）的 serial，供 guest 按 serial 定位
BLANK_NAME = "blank.vhd"
BLANK_BYTES = 256 * 1024 * 1024
USTFS_BUILD = REPO / "windows-format" / "build_uStfs.py"
USTFS_DLL = REPO / "windows-format" / "build" / "uStfs.dll"

REPORT_NAME = "drv-write-e2e"
MEDIUM_POST = "rw-medium"

# 介质几何：与 tools/use_e2e.py L67-72 一致（宿主回读必须用同一组数）
START_LBA = 2048
PART_SECTORS = 262144

# 载荷生成式（宿主与访客**各自独立**实现 —— 访客不许自证）
A_LEN, A_SPLIT, W_LEN = 6144, 1992, 8192
FILE_A0, FILE_A1, FILE_W = "wa_tmp", "wb_tmp", "wp_witness"
TARGET_WT_ISO = "2021-03-04T05:06:07Z"
SIG_OFFSET = 440
# 注：不再由 agent 打写版磁盘签名（改口径：C1 零变化证据 = 取件基准 sha == 探针后 sha，
# 判据不变；且本地 sha 始终匹配清单 ⇒ RW 阶段不重下介质）。SIG_BYTES 保留仅为文档对齐。
SIG_BYTES = bytes([0x9E, 0xD5, 0xC3, 0xA7])


def pat_a(n: int = A_LEN) -> bytes:
    return bytes([(i * 31 + 7) & 0xFF for i in range(n)])


def pat_w(n: int = W_LEN) -> bytes:
    return bytes([(i * 17 + 3) & 0xFF for i in range(n)])


def iso_to_ft(s: str) -> int:
    dt = datetime.datetime.strptime(s, "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=datetime.timezone.utc)
    ep = datetime.datetime(1601, 1, 1, tzinfo=datetime.timezone.utc)
    return int((dt - ep).total_seconds()) * 10000000


def log(msg: str = "") -> None:
    print(msg, flush=True)


def as_int(v, default: int = 0) -> int:
    try:
        return int(v)
    except (TypeError, ValueError):
        return default


def as_int_strict(v):
    """严格整数：缺失/类型不对/非数字 → None（**不等于 0**）。

    为什么必须单独一个：as_int(v, 0) 会把"字段缺失/读失败"伪装成真实 0，
    于是 `d_x >= max(1, n)` 的门槛被悄悄降到 1，delta 也会变成"有值减 0"的假绿。
    诊断类判据一律走本函数：拿不到就是拿不到（None ⇒ 判红），绝不当 0。
    """
    if v is None or isinstance(v, bool):
        return None
    try:
        return int(v)
    except (TypeError, ValueError):
        return None


# ============================================================================
# task-11-B/C：融合两项判据的**唯一实现点**（主流程与离线自测共用同一份逻辑）
# ============================================================================
# 为什么要把判定抽成纯函数：task-8 审计的两条收敛项都是「判据本身的口径问题」
#   B) caps.svc 的子串匹配过宽；C) 两条判据互相否决。
# 口径只写一遍，才能既被主流程用、又被 --selftest-judge 用**合成样本**钉住；
# 否则自测只是照抄一遍期望，等于制造第二份真相。

#: Windows 服务名允许出现的字符（大小写已折叠）。名字里出现空格/方括号等 ⇒ 那一行被
#: 日志或心跳前缀污染了（实测样本：'[hb] vhdmp~Running,vds~Running' —— 若只看 vds 这个
#: token，"vds 是完整且 Running"竟然成立，所以污染必须由**名字形态**这一侧抓住）。
SVC_NAME_CHARS = frozenset("abcdefghijklmnopqrstuvwxyz0123456789_.-$")

#: Windows 服务状态白名单（Get-Service 的 Status 取值）。不在白名单 ⇒ 取证串不可信。
SVC_STATUS_WHITELIST = (
    "running", "stopped", "start_pending", "stop_pending",
    "paused", "paused_pending", "continue_pending",
)


def parse_svc_tokens(svc):
    """把 agent 的 caps.svc 严格解析成 {名字: 状态}，并给出结构问题清单。

    agent 侧写法（driver_write_e2e_agent.ps1 的 caps 取证）：对 vhdmp,vds,VirtualDisk
    逐个拼「名字 + '~' + Status」，再用逗号 join ⇒ vhdmp~Running,vds~Running,...

    为什么要严格解析（task-8 审计 B1）：原来的 "VDS~RUNNING" in svc.upper() 是**子串**
    匹配 ⇒ prefixVDS~RUNNINGsuffix、vds~Running(BOGUS)、被日志/心跳污染拼接的串都能过。
    它证明不了「vds 是一个完整的 token，且它的状态就是 Running」。

    返回 (tokens, problems, vds_count)：
      * tokens    —— 名字小写 → 状态小写；重复名字只保留第一次（并记 problems）
      * problems  —— 结构问题（缺 ~ 分隔、字段为空、状态不在白名单、同名重复）
      * vds_count —— vds 出现的次数（>1 时可能掩盖一个 Stopped ⇒ 判据要求恰好 1）
    """
    tokens = {}
    problems = []
    vds_count = 0
    for raw in str(svc or "").split(","):
        tok = raw.strip()
        if not tok:
            continue                      # 尾逗号等空段：不是 token，也不算结构错误
        if "~" not in tok:
            problems.append("缺少~分隔:%r" % tok)
            continue
        name, status = tok.split("~", 1)
        name = name.strip().lower()
        status = status.strip().lower()
        if not name or not status:
            problems.append("字段为空:%r" % tok)
            continue
        if any(ch not in SVC_NAME_CHARS for ch in name):
            problems.append("名字含非法字符:%r" % tok)
            continue
        if status not in SVC_STATUS_WHITELIST:
            problems.append("状态不在白名单:%r" % tok)
            continue
        if name == "vds":
            vds_count += 1
        if name in tokens:
            problems.append("同名重复:%r" % name)
            continue
        tokens[name] = status
    return tokens, problems, vds_count


def judge_svc_caps(svc):
    """caps.svc 的三条判决（全 True 才算「vds 在跑」那条判据绿）。

    返回 (vds_running, structurally_ok, vds_unique, detail)；detail 落进报告并**带实际值**，
    判红时能直接看出是哪一段脏了。
    """
    tokens, problems, vds_n = parse_svc_tokens(svc)
    detail = "svc=%r 解析=%s 结构问题=%s vds次数=%d" % (
        str(svc or "")[:200], json.dumps(tokens, ensure_ascii=False), problems, vds_n)
    return (tokens.get("vds") == "running",
            bool(tokens) and not problems,
            vds_n == 1,
            detail)


#: 首次 attach 允许的**真机制**。already 不在其中：它表示「上一轮没真摘」，是双附加
#: 风险信号，不是一次挂载（最终 attach 判据里也是同样的口径，见 C1 RO 那段）。
FIRST_ATTACH_MECHANISMS = ("mount-diskimage", "diskpart", "task")


def judge_first_attach(how):
    """首次 attach 的两条**独立**判决：(机制已知, vds 未退化)。

    背景（task-8 审计 C1）：agent 的 AttachVhd 在 Mount-DiskImage 失败后会 fallback 到
    diskpart/task；而旧判据要求 attempts[0].how == mount-diskimage ⇒ fallback 成功时
    「最终 attach 判据绿、首次 how 判据红」，两条判据互相否决，跑不完也说不清。

    裁定（维护者 采纳方案 c）：
      * **机制判据**接受三种真机制 —— 它回答「这次挂载到底怎么发生的」；
      * **「vds 未退化」单列一条独立判据**，仍然只认 mount-diskimage —— 它回答
        「vds 停着时走的那条后退分支有没有发生」，命中即红并注明 vds 退化。
    两条各答一个问题，不再互相否决。

    注意：这**不是**放宽判据总量——旧版 1 条（== mount-diskimage）⇒ 新版 2 条
    （机制白名单 + vds 未退化），红点更细、判据总数增加（只增不减）。
    """
    h = str(how or "")
    return (h in FIRST_ATTACH_MECHANISMS, h == "mount-diskimage")


# ---- 非目标盘「跑前跑后全等」护栏（真机轮的最后一道闸）---------------------------
# 为什么不可省：驱动若认错盘，**唯一能发现的就是这条** —— 它不看驱动自述，只看盘上字节
# 变没变。与 judge_budget / judge_loop 同属“不可自证型判据”。
# 范围按**可见性**定（驱动只能写进客体可见的盘）：
#   VM 轮   ：本轮挂给客机的介质 + 空盘（≈900 MB）⇒ 整盘 sha256，默认启用；
#   真机轮 ：目标盘整盘 sha256；>100 GB 的非目标盘用“结构指纹 + 关键区”
#            （1 TB 整盘 >10 min，每轮做不现实）；系统盘的安全来自**身份闸根本不碰它**，
#            哈希只是兜底 —— 这条限度必须在 detail 里写明，不许让人误以为整盘核过。
CHUNK_MB_DEFAULT = 64
STRUCTURAL_MAX_GB = 100
STRUCTURAL_HEAD_BYTES = 512          # MBR / GPT 头
STRUCTURAL_VOL_HEAD = 64 * 1024      # 每卷前 64 KiB


def hash_file_chunks(path, chunk_mb: int = CHUNK_MB_DEFAULT) -> dict:
    """整盘/整文件 sha256 + 分段（分段是为了“哪一段变了”能指认）。"""
    chunk = int(chunk_mb) * 1024 * 1024
    h = hashlib.sha256()
    chunks = []
    total = 0
    with open(path, "rb") as f:
        i = 0
        while True:
            b = f.read(chunk)
            if not b:
                break
            h.update(b)
            chunks.append({"i": i, "len": len(b), "sha256": hashlib.sha256(b).hexdigest()})
            total += len(b)
            i += 1
    return {"sha256": h.hexdigest(), "bytes_read": total, "chunks": chunks,
            "chunk_mb": int(chunk_mb), "coverage": "full"}


def hash_structural(path, size: int) -> dict:
    """结构指纹 + 关键区（用于 >100 GB 的非目标盘）：MBR/GPT 头尾 + 卷首 64 KiB。"""
    ranges = []
    with open(path, "rb") as f:
        def _add(off, ln, why):
            if off < 0 or ln <= 0 or off >= size:
                return
            ln = min(ln, size - off)
            f.seek(off)
            b = f.read(ln)
            ranges.append({"off": off, "len": len(b), "why": why,
                           "sha256": hashlib.sha256(b).hexdigest()})
        _add(0, STRUCTURAL_HEAD_BYTES, "mbr/gpt-primary")
        _add(max(0, size - STRUCTURAL_HEAD_BYTES), STRUCTURAL_HEAD_BYTES, "gpt-backup/tail")
        _add(STRUCTURAL_HEAD_BYTES, 34 * 512, "gpt-entries")
        _add(STRUCTURAL_HEAD_BYTES + 34 * 512, STRUCTURAL_VOL_HEAD, "vol0-head")
    h = hashlib.sha256()
    for r in ranges:
        h.update(str(r["off"]).encode())
        h.update(r["sha256"].encode())
    return {"sha256": h.hexdigest(), "ranges": ranges, "coverage": "structural"}


def capture_other_disks(paths, target_paths, chunk_mb: int = CHUNK_MB_DEFAULT) -> dict:
    """拍一组“非目标盘”的哈希快照；空清单也带 enum_ok/total/target 供判据分辨两种空。"""
    targets = {str(Path(p)).lower() for p in (target_paths or [])}
    rows = []
    disk_total = 0
    for p in paths or []:
        pp = Path(p)
        if not pp.exists():
            continue
        disk_total += 1
        if str(pp).lower() in targets:
            continue
        try:
            size = pp.stat().st_size
            rows.append({"id": str(pp), "size": size, "target": False,
                         **hash_file_chunks(pp, chunk_mb)})
        except Exception as e:
            rows.append({"id": str(pp), "err": "%s: %s" % (type(e).__name__, e)})
    return {"enum_ok": True, "total_disks": disk_total, "target_disks": len(targets),
            "before": rows, "checklist": [str(x) for x in (paths or [])]}


def judge_other_disks(sha_ev, checks) -> None:
    """三条 fail-closed + 「两种空」分开判（合法的空必须能自证合法）。"""
    ev = sha_ev if isinstance(sha_ev, dict) else {}
    enum_ok = ev.get("enum_ok") is True
    total = as_int_strict(ev.get("total_disks"))
    tgt = as_int_strict(ev.get("target_disks")) or 0
    before = ev.get("before") or []
    after = ev.get("after") or []
    if not enum_ok or not total or total < 1:
        checks.check(False, "非目标盘：枚举成功且至少枚举到 1 个盘（否则不可判）",
                     "enum_ok=%r total_disks=%r" % (ev.get("enum_ok"), ev.get("total_disks")))
        return
    if not before and not after:
        ok = (total == tgt and tgt == 1)
        checks.check(ok,
                     "非目标盘：本轮只有目标盘（合法，无其他可见盘可写）" if ok
                     else "非目标盘：有 %d 个盘却枚举出 0 个非目标盘 ⇒ 排除逻辑坏了" % total,
                     "total_disks=%s target_disks=%s before=0 after=0" % (total, tgt))
        return
    bmap = {r.get("id"): r for r in before if isinstance(r, dict)}
    amap = {r.get("id"): r for r in after if isinstance(r, dict)}
    changed, cov_bad = [], []
    for _id, rb in bmap.items():
        ra = amap.get(_id)
        if ra is None:
            changed.append({"id": _id, "why": "after 缺失（跑后没拍到）"})
            continue
        if rb.get("coverage") != ra.get("coverage"):
            cov_bad.append("%s: before=%s after=%s" % (_id, rb.get("coverage"), ra.get("coverage")))
            continue
        if rb.get("sha256") != ra.get("sha256"):
            seq_b = rb.get("chunks") or rb.get("ranges") or []
            seq_a = ra.get("chunks") or ra.get("ranges") or []
            for cb in seq_b:
                key = cb.get("i", cb.get("off"))
                ca = next((x for x in seq_a if x.get("i", x.get("off")) == key), None)
                if ca is None or ca.get("sha256") != cb.get("sha256"):
                    changed.append({"id": _id, "chunk_index": key,
                                    "before": str(cb.get("sha256"))[:16],
                                    "after": str((ca or {}).get("sha256"))[:16]})
        if rb.get("coverage") == "full":
            if as_int_strict(rb.get("bytes_read")) != as_int_strict(rb.get("size")):
                cov_bad.append("%s: bytes_read=%s size=%s（覆盖自证不足）"
                               % (_id, rb.get("bytes_read"), rb.get("size")))
        elif rb.get("coverage") == "structural" and not rb.get("ranges"):
            cov_bad.append("%s: structural 但 ranges 为空" % _id)
    checks.check(not cov_bad, "非目标盘：覆盖自证通过（full=读满整盘；structural=关键区全部命中）",
                 "；".join(cov_bad[:3]) or "coverage 正常")
    checks.check(not changed, "非目标盘：跑前跑后 sha256 全等（未写坏别人的盘）",
                 "；".join("%s@%s %s→%s" % (str(c["id"])[-24:], c.get("chunk_index"),
                                           c.get("before"), c.get("after"))
                          for c in changed[:6]) or "全部一致")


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

    def __init__(self) -> None:
        self.items = []

    def check(self, cond: bool, label: str, detail: str = "") -> bool:
        ok = bool(cond)
        self.items.append({"ok": ok, "label": label, "detail": detail})
        log(("  [绿] " if ok else "  [红] ") + label + (("  ——  " + detail) if detail else ""))
        return ok

    def untested(self, label: str, detail: str = "") -> None:
        """★回顾第③条：**"未测到"必须与"测过但红"分开**。

        负对照的 attempted=False / volume-not-resolved / attempts=[] 根本打不到被测对象；
        把它们混进红里，等于让"没测"冒充"测过了"。这类结论记 ok=None（既非绿也非红），
        单独计数出现在 unverified_total 里，公开门槛同样要求它为 0。
        """
        self.items.append({"ok": None, "label": label, "detail": detail, "untested": True})
        log("  [未测到] " + label + (("  ——  " + detail) if detail else ""))

    @property
    def unverified(self) -> int:
        return sum(1 for i in self.items if i.get("ok") is None)

    @property
    def green(self) -> int:
        return sum(1 for i in self.items if i.get("ok") is True)

    @property
    def red(self) -> int:
        return sum(1 for i in self.items if i.get("ok") is False)


def acquire_vbox_lock(report_dir: Path, vm: str):
    """Hold an OS lock for one VirtualBox VM until this process exits."""
    if os.name != "nt":
        return None
    import msvcrt
    p = report_dir / (".vbox-" + re.sub(r"[^A-Za-z0-9_.-]+", "_", str(vm)) + ".lock")
    f = open(p, "a+b")
    try:
        f.seek(0)
        f.truncate(0)
        f.write((str(os.getpid()) + "\n").encode("ascii"))
        f.flush()
        f.seek(0)
        msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
    except Exception:
        f.close()
        raise RuntimeError("VirtualBox VM lock busy: %s" % p)
    import atexit
    def _release():
        try:
            f.seek(0)
            msvcrt.locking(f.fileno(), msvcrt.LK_UNLCK, 1)
        except Exception:
            pass
        try:
            f.close()
        except Exception:
            pass
    atexit.register(_release)
    return f


def port_free(port: int) -> bool:
    # ★TIME_WAIT 不占端口：bind 失败后再看有没有**能连上**的 listener；
    #   连不上 ⇒ 只是 TIME_WAIT/残留，放行下一轮（否则每轮结束都要等超时）。
    s = socket.socket()
    try:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(("0.0.0.0", port))
        return True
    except OSError:
        pass
    finally:
        try:
            s.close()
        except OSError:
            pass
    c = socket.socket()
    c.settimeout(0.4)
    try:
        return c.connect_ex(("127.0.0.1", port)) != 0
    except OSError:
        return True
    finally:
        c.close()


def cert_subject(candidates=None) -> str:
    """在 CurrentUser\\My 找第一个主体含候选名的证书；返回候选名（给 signtool /n），没有则空串。"""
    names = list(candidates or SIGN_CANDIDATES)
    expr = " -or ".join("$_.Subject -like '*%s*'" % n for n in names)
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


def preflight(args) -> tuple:
    info, bad = {}, []
    # QEMU-only prerequisites must not block the native VirtualBox backend.
    if getattr(args, "vm_backend", "qemu") == "qemu":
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
        bad.append("缺少 Windows 基座盘：%s（--guest-image 或 STFS_WIN_IMAGE；缺基座视为红）" % img)
    for p in (USE_E2E, BUILD_USE, DRVBUILD, AGENT_SRC, BOOT_SRC, BAKE_SRC):
        if not p.is_file():
            bad.append("缺少 %s" % p)
    if not port_free(PORT):
        bad.append("端口 %d 已被占用（访客侧写死该端口；且与 driver_e2e.py 绝不可并行）" % PORT)
    if not args.sign_name:
        bad.append("证书库里没有测试签名证书（候选：%s）⇒ 产不出可加载的签名驱动"
                   % ", ".join(SIGN_CANDIDATES))
    if getattr(args, "vm_backend", "qemu") == "vbox":
        try:
            _vbh = _vbox_import()
            info["vboxmanage"] = str(_vbh.VB)
        except Exception as exc:
            bad.append("VirtualBox 后端不可用：%s" % exc)
        if not str(getattr(args, "vbox_descriptor", "") or ""):
            bad.append("--vm-backend vbox 需要 --vbox-descriptor（目标盘描述符）")
        elif not Path(args.vbox_descriptor).is_file():
            bad.append("vbox 描述符不存在：%s" % args.vbox_descriptor)
    return info, bad


def derive_badmagic(src: Path, dst: Path) -> Path:
    """把镜像头 0..2 从 "MZ" 改成 "ZZ"：PE/MZ 头非法 ⇒ 内核 loader 必拒。

    签名也随之失效，但这不影响推论：本来就要它装不上。完全对齐 driver_e2e.py 里已经跑绿的 stfs-badmagic.sys 做法。
    """
    b = bytearray(src.read_bytes())
    if len(b) < 2:
        raise RuntimeError("%s 太短，无法派生坏 MZ 变体" % src)
    b[0:2] = b"ZZ"
    dst.write_bytes(bytes(b))
    log("  派生 %-18s %9d B  sha=%s（MZ→ZZ）" % (dst.name, dst.stat().st_size, sha256_file(dst)[:16]))
    return dst


def export_signing_certificate(sign_name: str, dst: Path) -> Path:
    """导出与 signtool 选中的公钥证书；只导出公开证书供 guest 建立测试信任。"""
    script = (
        "$ErrorActionPreference='Stop'; "
        "$c = Get-ChildItem -Path 'Cert:\\CurrentUser\\My' | "
        "Where-Object { $_.Subject -like '*" + sign_name.replace("'", "''") + "*' } | "
        "Sort-Object NotAfter -Descending | Select-Object -First 1; "
        "if ($null -eq $c) { throw 'signing certificate not found' }; "
        "Export-Certificate -Cert $c -FilePath '" + str(dst).replace("'", "''") + "' -Type CERT -Force | Out-Null"
    )
    enc = base64.b64encode(script.encode("utf-16-le")).decode("ascii")
    cp = subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-EncodedCommand", enc], capture_output=True, text=True, timeout=180)
    if cp.returncode != 0 or not dst.is_file() or dst.stat().st_size == 0:
        raise RuntimeError("导出签名公钥证书失败 rc=%s out=%s err=%s" % (cp.returncode, cp.stdout[-500:], cp.stderr[-500:]))
    log("  产物 %-20s %9d B  sha=%s（公开证书）" % (CERT_NAME, dst.stat().st_size, sha256_file(dst)[:16]))
    return dst


LAST_BUILD = {}


def build_artifacts(work: Path, sign_name: str, defines=None, ref="") -> dict:
    """调 windows-driver/drvbuild.py 产出驱动，并打包原生 provider INF。"""
    out, obj = work / "drv", work / "obj"
    out.mkdir(parents=True, exist_ok=True)
    obj.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env["STFS_DRV_OBJDIR"] = str(obj)
    env["STFS_DRV_OUTDIR"] = str(out)
    _repo = REPO
    _wt = None
    if ref:
        _wt = work / ("driverref-" + re.sub(r"[^0-9A-Za-z]+", "", str(ref))[:10])
        # ★2026-11-10：上一次失败的 driver-ref 会留下 worktree 目录，
        #   下一次 'worktree add' 直接 fatal: already exists ⇒ rc=3，
        #   而错误又被 git 进度条淹没，看起来像驱动问题。先清理再建。
        try:
            if _wt.exists():
                run(["git", "-C", str(REPO), "worktree", "remove", "--force", str(_wt)])
                shutil.rmtree(str(_wt), ignore_errors=True)
            run(["git", "-C", str(REPO), "worktree", "prune"])
        except Exception:
            shutil.rmtree(str(_wt), ignore_errors=True)
        _gr = run(["git", "-C", str(REPO), "worktree", "add", "--detach", str(_wt), str(ref)])
        if _gr.returncode != 0:
            raise RuntimeError("driver-ref: git worktree add %s 失败：%s" % (ref, (_gr.stderr or "")[-300:]))
        # ★2026-11-10：fs-api-design 是 **git submodule**，worktree 默认不检出子模块内容，
        #   于是 worktree 里缺 stfs.h ⇒ 54 个编译单元 fatal error ⇒ rc=3。
        #   注意：**不许**从主工作树直接复制该目录（那会让 48f9928 的驱动链接到
        #   “当前子模块状态”，构建产物既不对应当前 HEAD 也不对应 48f9928，
        #   对应关系就乱了，产物不可复现也没有可比性）。
        #   必须让这个 worktree 自己检出它 pin 的子模块版本。
        # 用**本地子模块仓库**作为来源，避免每次去 GitHub 拉（实测会卡住十几分钟无输出）。
        # 注意对应关系：本地仓库里必须有该 ref 所 pin 的那个子模块提交，
        # 否则 update 会明确失败（这正是我们要的——不许悄悄用别的版本）。
        _sub_local = REPO / "fs-api-design"
        _sub_gitdir = None
        # 本仓可能是 git **worktree**（nxfs-impl-wt-rename 就是 nxfs-impl 的 worktree），
        # 此时子模块的 .git 是个指针文件，真正仓库在 <主仓>/.git/worktrees/<wt>/modules/<name>。
        # 直接 clone 子模块**工作区**会失败；必须 clone 它的 git 目录。
        _dotgit = _sub_local / ".git"
        if _dotgit.is_file():
            try:
                _line = _dotgit.read_text(encoding="utf-8", errors="replace").strip()
                if _line.lower().startswith("gitdir:"):
                    _cand = (_sub_local / _line.split(":", 1)[1].strip()).resolve()
                    if _cand.is_dir():
                        _sub_gitdir = _cand
            except Exception:
                _sub_gitdir = None
        elif _dotgit.is_dir():
            _sub_gitdir = _sub_local
        if _sub_gitdir is not None:
            run(["git", "-C", str(_wt), "config", "submodule.fs-api-design.url", str(_sub_gitdir)])
        # ★2026-11-10：Git 默认禁止子模块用 file:// 传输（实测 fatal: transport 'file' not allowed），
        #   必须显式 -c protocol.file.allow=always，否则本地来源根本拉不动。
        _sm = run(["git", "-c", "protocol.file.allow=always", "-C", str(_wt),
                   "submodule", "update", "--init", "--recursive"])
        if _sm.returncode != 0:
            raise RuntimeError("driver-ref: 子模块检出失败（%s 的 fs-api-design 无法检出）：%s"
                               % (ref, ((_sm.stderr or "") + (_sm.stdout or ""))[-300:]))
        if not (_wt / "fs-api-design" / "stfs.h").exists():
            raise RuntimeError("driver-ref: 子模块已 init 但仍缺 fs-api-design/stfs.h（%s）" % ref)
        _repo = _wt
    _bcmd = [sys.executable, str(_repo / "windows-driver" / "drvbuild.py"), "--all", "--sign-name", sign_name]
    for _d in list(defines or []):
        _bcmd += ["--define", str(_d)]
    if run(_bcmd, env=env).returncode != 0:
        raise RuntimeError("drvbuild --all 失败")
    p = out / "stfs.sys"
    if not (p.is_file() and p.stat().st_size > 0):
        raise RuntimeError("drvbuild 没产出 %s" % p)
    log("  产物 %-20s %9d B  sha=%s" % ("stfs.sys", p.stat().st_size, sha256_file(p)[:16]))
    items = {"stfs.sys": p}
    # The kernel loader keys an already-loaded image by module name. Keep the
    # provider and FSD as distinct image names while sharing identical code.
    fsd = out / STFS_IMAGE_NAME
    shutil.copy2(p, fsd)
    items[STFS_IMAGE_NAME] = fsd
    log("  产物 %-20s %9d B  sha=%s" % (STFS_IMAGE_NAME, fsd.stat().st_size, sha256_file(fsd)[:16]))
    items["stfs-badmagic.sys"] = derive_badmagic(p, out / "stfs-badmagic.sys")
    inf = Path(_repo) / "windows-format" / INF_NAME
    if not inf.is_file() or inf.stat().st_size == 0:
        raise RuntimeError("缺少原生 provider 安装包 %s" % inf)
    inf_dst = out / INF_NAME
    # ★DriverVer 必须与构建号同源：Windows 用 INF 的 DriverVer 判断新旧；固定写死 ⇒ PnP 认为
    #   “已是最新” ⇒ 不替换驱动库文件 ⇒ 服务重启后仍加载旧二进制（B6 第五轮现场：映像 sha 前后相同、ProvBuildId 缺失）。
    #   这里在**构建产物**上自动改写：<今天日期>,1.<STFS_WIN_PROV_BUILD_ID>.0.0（不改仓库源 INF，便于审计）。
    try:
        _inf_text = inf.read_text(encoding="utf-8")
        # ★与 drvbuild 同源：优先读构建产出的 build_id.txt（371 + git 提交数），
        #   不再从源码常量取（源码常量只是脱机兜底）。
        _bidf = out / "build_id.txt"
        if _bidf.is_file():
            _bid = int(_bidf.read_text(encoding="ascii").strip())
        else:
            _sw = (REPO / "windows-driver" / "stfs_win.c").read_text(encoding="utf-8", errors="replace")
            _mb = re.search(r"#define\s+STFS_WIN_PROV_BUILD_ID\s+(\d+)u?", _sw)
            if not _mb:
                raise RuntimeError("stfs_win.c 里找不到 STFS_WIN_PROV_BUILD_ID，且无 build_id.txt")
            _bid = int(_mb.group(1))
        _dvline = "DriverVer   = %s,1.%d.0.0" % (time.strftime("%m/%d/%Y"), _bid)
        _new_inf, _nsub = re.subn(r"(?mi)^DriverVer\s*=.*$", _dvline, _inf_text, count=1)
        if _nsub != 1:
            raise RuntimeError("stfs.inf 必须恰好有一行 DriverVer")
        inf_dst.write_text(_new_inf, encoding="utf-8")
        log("  INF DriverVer → %s（与 BUILD_ID=%d 同源）" % (_dvline, _bid))
    except Exception as _e:
        raise RuntimeError("INF DriverVer 自动改写失败：%s" % _e)
    items[INF_NAME] = inf_dst
    log("  产物 %-20s %9d B  sha=%s" % (INF_NAME, inf_dst.stat().st_size, sha256_file(inf_dst)[:16]))
    # PnP 驱动包必须有与 INF/驱动内容匹配的目录文件；先生成，再用同一测试证书签名。
    inf2cat = Path(r"C:/Program Files (x86)/Windows Kits/10/bin/10.0.22621.0/x86/Inf2Cat.exe")
    if not inf2cat.is_file():
        raise RuntimeError("缺少 Inf2Cat.exe，无法生成 provider catalog")
    cat = out / CAT_NAME
    cp = run([str(inf2cat), "/driver:%s" % out, "/os:10_X64"], cwd=str(out))
    if cp.returncode != 0 or not cat.is_file():
        raise RuntimeError("Inf2Cat 生成 %s 失败 rc=%s" % (cat, cp.returncode))
    signtool = Path(r"C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64/signtool.exe")
    if not signtool.is_file():
        raise RuntimeError("缺少 signtool.exe，无法签名 provider catalog")
    cp = run([str(signtool), "sign", "/fd", "SHA256", "/a", "/s", "My", "/n", sign_name, str(cat)])
    if cp.returncode != 0:
        raise RuntimeError("signtool 签名 %s 失败 rc=%s" % (cat, cp.returncode))
    items[CAT_NAME] = cat
    log("  产物 %-20s %9d B  sha=%s（已签名）" % (CAT_NAME, cat.stat().st_size, sha256_file(cat)[:16]))
    cert = export_signing_certificate(sign_name, out / CERT_NAME)
    items[CERT_NAME] = cert
    devcon_src = Path(r"C:/Program Files (x86)/Windows Kits/10/Tools/10.0.22621.0/x64/devcon.exe")
    if not devcon_src.is_file():
        raise RuntimeError("缺少官方 devcon.exe，无法创建 root provider devnode")
    devcon_dst = out / DEVCON_NAME
    shutil.copy2(devcon_src, devcon_dst)
    items[DEVCON_NAME] = devcon_dst
    log("  产物 %-20s %9d B  sha=%s" % (DEVCON_NAME, devcon_dst.stat().st_size, sha256_file(devcon_dst)[:16]))
    for n in ARTIFACT_NAMES:
        q = out / n
        if not (q.is_file() and q.stat().st_size > 0):
            raise RuntimeError("派生件缺失 %s" % q)
    # ★目标构建号必须与实际构建的源码同源（--driver-ref 时读该 worktree 的 define/build_id）。
    _bid = None
    try:
        _bid = int((out / "build_id.txt").read_text(encoding="ascii").strip())
    except Exception:
        try:
            _swt = (_repo / "windows-driver" / "stfs_win.c").read_text(encoding="utf-8", errors="replace")
            _mm = re.search(r"#define\s+STFS_WIN_PROV_BUILD_ID\s+(\d+)u?", _swt)
            _bid = int(_mm.group(1)) if _mm else None
        except Exception:
            _bid = None
    LAST_BUILD.clear()
    LAST_BUILD.update({"build_id": _bid, "ref": str(ref or "")})
    log("  构建号=%r driver_ref=%r" % (_bid, str(ref or "")))
    if _wt is not None:
        run(["git", "-C", str(REPO), "worktree", "remove", "--force", str(_wt)])
    return {n: items[n] for n in ARTIFACT_NAMES}


def build_ustfs() -> Path:
    """构建格式化 provider uStfs.dll（工程自带构建器，绝不复制格式化逻辑）。"""
    if not USTFS_BUILD.is_file():
        raise RuntimeError("缺少 %s" % USTFS_BUILD)
    cp = run([sys.executable, str(USTFS_BUILD)], cwd=str(REPO))
    if cp.returncode != 0 or not USTFS_DLL.is_file():
        raise RuntimeError("build_uStfs.py 失败 rc=%s dll=%s" % (cp.returncode, USTFS_DLL))
    log("  uStfs.dll %d B sha=%s" % (USTFS_DLL.stat().st_size, sha256_file(USTFS_DLL)[:16]))
    return USTFS_DLL


def make_blank(work: Path) -> Path:
    """256 MiB 全零盘，封装为合法 fixed VHD（VBox 不能直接 attach raw 文件）。"""
    p = work / BLANK_NAME
    raw = b"\0" * BLANK_BYTES
    # VirtualBox registers media by both path and footer UUID.  Derive the UUID
    # from the absolute disposable path so rebuilding the same work file cannot
    # invalidate an attached/configured medium, while separate report directories
    # still receive distinct identities.
    blob = bytearray(vhd_wrap(raw))
    # The VHD footer starts at the final 512 bytes; absolute offsets 68/64
    # would silently modify the raw payload instead of the footer UUID/checksum.
    footer = -512
    uid = bytearray(hashlib.sha256(str(p.resolve()).encode('utf-8')).digest()[:16])
    uid[6] = (uid[6] & 0x0F) | 0x40
    uid[8] = (uid[8] & 0x3F) | 0x80
    blob[footer + 68:footer + 84] = bytes(uid)
    blob[footer + 64:footer + 68] = b"\0\0\0\0"
    blob[footer + 64:footer + 68] = struct.pack(">I", (~sum(blob[-512:])) & 0xFFFFFFFF)
    p.write_bytes(bytes(blob))
    log("  空盘 %s %d B（fixed VHD，raw=%d B）" % (p.name, p.stat().st_size, BLANK_BYTES))
    return p


UI_CRED_ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789"


def make_ui_cred(work: Path) -> dict:
    """生成**一次性**登录凭据：只落到 serve/ui-cred.txt（随 job.txt 走 sha），口令绝不进日志/report。"""
    import random
    rnd = random.SystemRandom()
    pwd = "".join(rnd.choice(UI_CRED_ALPHABET) for _ in range(14)) + "7"
    user = "Administrator"
    p = work / "serve" / "ui-cred.txt"
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text("user=%s\npass=%s\n" % (user, pwd), encoding="utf-8")
    return {"user": user, "pass": pwd, "path": str(p), "sha256": sha256_file(p)}


def find_login_ready(report_dir: Path, timeout: float, flag: str = "ui-login-ready") -> float:
    """等待本次调用期间新上传/更新的 guest 心跳，忽略历史归档文本。"""
    t0 = time.time()
    # guest-* files are append/copy archives and may contain many old runs.
    # Snapshot their metadata before waiting; only a new or changed archive can
    # satisfy this handshake, so a stale ui-login-ready cannot inject keys.
    baseline = {}
    try:
        for f in report_dir.glob("guest-*"):
            try:
                st = f.stat()
                baseline[f] = (st.st_mtime_ns, st.st_size)
            except OSError:
                pass
    except OSError:
        pass
    while time.time() - t0 < timeout:
        try:
            for f in report_dir.glob("guest-*"):
                if not f.is_file():
                    continue
                try:
                    st = f.stat()
                    marker = (st.st_mtime_ns, st.st_size)
                    if baseline.get(f) == marker:
                        continue
                    txt = f.read_text(encoding="utf-8", errors="replace")
                except OSError:
                    continue
                if flag in txt:
                    return time.time() - t0
        except OSError:
            pass
        time.sleep(3.0)
    return -1.0


def hmp_type_login(mon_port: int, user: str, pwd: str, mode: str = "password-only") -> dict:
    """HMP 逐键登录（**不打印任何按键/口令**，只回 typed/错误）。

    mode 决定表单形态 —— 不要盲打：
      password-only（默认，base 登录页已选中 Administrator，仅 password 字段）：
         ret/esc 清掉上一次的错误提示 → ctrl-a 全选密码框内容 → 输口令 → ret
      other-user（显式选择，双字段）：用户名 → tab → 口令 → ret
    typed 只表示"按键已发完"，**不代表登录成功**；是否真的登录由 guest 侧证据判定。
    """
    out = {"typed": False, "mode": mode, "steps": [], "errors": []}
    try:
        if not mon_send(mon_port, ["ctrl-alt-delete"], 0.2, 4.0):
            out["errors"].append("ctrl-alt-delete")
        time.sleep(3.0)
        pkeys = [KEYMAP.get(ch, ch) for ch in pwd]
        if mode == "other-user":
            ukeys = [KEYMAP.get(ch, ch) for ch in user]
            seq = ukeys + ["tab"] + pkeys + ["ret"]
            out["steps"] = ["cad", "user", "tab", "pass", "ret"]
        else:
            # 先清错：ret 提交空/旧内容会报错，esc 收起；随后 ctrl-a 选中密码框旧文本
            mon_send(mon_port, ["ret"], 0.2, 2.0)
            time.sleep(1.0)
            mon_send(mon_port, ["esc"], 0.2, 1.5)
            time.sleep(1.0)
            mon_send(mon_port, ["ctrl-a"], 0.2, 1.0)
            seq = pkeys + ["ret"]
            out["steps"] = ["cad", "clear-ret", "clear-esc", "ctrl-a", "pass", "ret"]
        half = max(1, len(seq) // 2)
        ok1 = mon_send(mon_port, seq[:half], 0.12, 1.0)
        ok2 = mon_send(mon_port, seq[half:], 0.12, 1.5)
        out["typed"] = bool(ok1 and ok2)
    except Exception as _e:
        out["errors"].append("%s: %s" % (type(_e).__name__, _e))
    return out


def hmp_screendump(mon_port: int, dst: Path) -> dict:
    """抓真实屏幕（host 侧证据；内容不进 report，只记大小/存在）。"""
    out = {"ok": False, "path": str(dst), "bytes": 0, "err": ""}
    try:
        s = socket.create_connection(("127.0.0.1", mon_port), timeout=5)
    except OSError as _e:
        out["err"] = "connect: %s" % _e
        return out
    try:
        s.settimeout(10.0)
        s.sendall(("screendump %s\n" % str(dst).replace("\\", "/")).encode())
        time.sleep(1.0)
        try:
            s.settimeout(1.0)
            s.recv(4096)
        except socket.timeout:
            pass
    except OSError as _e:
        out["err"] = "io: %s" % _e
    finally:
        s.close()
    if dst.is_file() and dst.stat().st_size > 1024:
        out["ok"] = True
        out["bytes"] = dst.stat().st_size
    else:
        out["err"] = out["err"] or "screendump-empty"
    return out


def judge_ui_cred(cred: dict, checks):
    """凭据闭环 + 真实屏幕证据（fail-closed；口令本身永不入判据文本）。"""
    cred = cred if isinstance(cred, dict) else {}
    checks.check(bool(cred.get("cred_sha256")) and cred.get("login_ready_s", -1) >= 0,
                 "UI 闭环：一次性凭据已随 job 暂存，且 guest 发来 ui-login-ready 心跳",
                 "sha=%s ready_s=%s" % (str(cred.get("cred_sha256"))[:16], cred.get("login_ready_s")))
    checks.check(cred.get("typed") is True,
                 "UI 闭环：host 已按选定表单模式发完登录按键（typed≠登录成功，不打印口令）",
                 "typed=%s mode=%s errs=%s" % (cred.get("typed"), cred.get("login_mode"), cred.get("type_errors")))
    checks.check(cred.get("capture_ready_s", -1) >= 0,
                 "UI 闭环：guest 同用户 helper 已导航+真实 UI 操作并发 ui-capture-ready（缺标志屏不计绿）",
                 "ready_s=%s" % (cred.get("capture_ready_s"),))
    checks.check(cred.get("screen_ok") is True and cred.get("capture_ready_s", -1) >= 0,
                 "UI 闭环：host 侧 screendump 抓到真实屏幕，且发生在 ui-capture-ready 之后",
                 "bytes=%s err=%s" % (cred.get("screen_bytes"), str(cred.get("screen_err"))[:100]))
    checks.check(cred.get("leak_free") is True,
                 "UI 闭环：口令未出现在 report/host-events 任何一处（泄漏即红）",
                 "leak=%s read_errors=%s" % (cred.get("leak_hits"), cred.get("leak_read_errors")))


# ---- A4 空盘的真实几何（task-37）：从 MBR 读，别复用别处常量 --------------------
def read_mbr_partition(img) -> dict:
    """从镜像第 0 扇区的 MBR 分区表读第一个有效分区：起始 LBA / 扇区数 / 类型。

    真 bug（A4 宿主回读全红的原因）：A4 空盘是**客机**建的（Initialize-Disk MBR +
    New-Partition -UseMaximumSize），Win11 把它放在 **LBA 128**；而宿主回读一直按
    RW 介质的 START_LBA=2048 去读 ⇒ 那个位置什么都没有 ⇒ LEDGER_SECONDARY_CORRUPT。
    **几何必须来自盘上事实（MBR），不能复用别处的常量。**
    返回 {ok, start_lba, sectors, type}；没有有效分区（superfloppy）则 ok=False。
    """
    out = {"ok": False, "start_lba": -1, "sectors": -1, "type": -1}
    try:
        with open(img, "rb") as f:
            sec0 = f.read(512)
    except OSError:
        return out
    if len(sec0) < 512 or sec0[510:512] != b"\x55\xAA":
        return out
    for i in range(4):
        e = sec0[446 + i * 16: 446 + (i + 1) * 16]
        if len(e) < 16 or e[4] == 0:
            continue
        start = int.from_bytes(e[8:12], "little")
        cnt = int.from_bytes(e[12:16], "little")
        if start <= 0 or cnt <= 0:
            continue
        out.update({"ok": True, "start_lba": start, "sectors": cnt, "type": e[4]})
        break
    return out


# ---- 主/副总账一致性（task-30；A4 的"卷可核身"安全前提）----------------------------
# 为什么需要：stfs_use probe 说"卷可核身"只代表**挂载得起来**；若半写窗口被静默成 0，
# 那"一致"只代表"没检查"。stfs_use recover 会打印 copies_differ（两份总账都有效但
# txn_id 不同 ⇒ 1），那才是"真的比对过"的证据。缺字段一律红（fail-closed）。
def crc32c_bytes(data) -> int:
    """CRC32C（Castagnoli，反射多项式 0x82F63B78）—— 与 stfs_sp_crc32c 同算法。"""
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if (crc & 1) else 0)
    return crc ^ 0xFFFFFFFF


def _find_zig_bin():
    env = os.environ.get("ZIG")
    if env and Path(env).exists():
        return str(env)
    for cand in (REPO / ".tools/ziglang/zig.exe", REPO.parent / ".tools/ziglang/zig.exe",
                 REPO / ".tools/ziglang/zig"):
        if cand.exists():
            return str(cand)
    return None


def _ledger_offsets() -> dict:
    """编译探针读 stfs_disk_ledger_t 的关键偏移（结构体一改自动跟上，不手数）。"""
    import tempfile
    zig = _find_zig_bin()
    if zig is None:
        return {}
    src_txt = "\n".join([
        "#include <stdio.h>",
        "#include <stddef.h>",
        "#include \"stfs_disk_layout.h\"",
        "int main(void){",
        "  printf(\"%zu %zu %zu %zu %zu\\n\",",
        "    offsetof(stfs_disk_ledger_t, secondary_lba),",
        "    offsetof(stfs_disk_ledger_t, txn_id),",
        "    offsetof(stfs_disk_ledger_t, crc32c),",
        "    sizeof(stfs_disk_ledger_t),",
        "    sizeof(((stfs_disk_ledger_t *)0)->txn_id));",
        "  return 0;",
        "}",
        "",
    ])
    with _tmpdir.tmpdir(prefix="stfs-ledger-") as td:
        src = Path(td) / "p.c"
        exe = Path(td) / ("p.exe" if os.name == "nt" else "p")
        src.write_text(src_txt, encoding="utf-8")
        cmd = [zig, "cc", "-std=c11", "-o", str(exe), str(src),
               "-I", str(REPO / "fs-api-design"), "-I", str(REPO / "20-兼容层与安全路径")]
        if subprocess.run(cmd, capture_output=True).returncode != 0:
            return {}
        out = subprocess.run([str(exe)], capture_output=True, text=True).stdout.split()
    try:
        sl, tx, cr, sz, txn_sz = (int(x) for x in out[:5])
        return {"secondary_lba": sl, "txn_id": tx, "crc32c": cr,
                "ledger_bytes": sz, "txn_bytes": txn_sz}
    except Exception:
        return {}


def make_differ_copy(src_img, dst_img, start_lba: int) -> dict:
    """造一个"副总账 txn_id 落后一档、但两份都有效"的副本 ⇒ copies_differ 必须为 1。

    只写宿主侧**拷贝**，绝不动被测镜像；偏移来自真编译探针，不手数。
    """
    off = _ledger_offsets()
    if not off:
        return {"ok": False, "err": "ledger-offset-probe-failed"}
    try:
        data = bytearray(src_img.read_bytes())
        # 主总账不一定正好在分区首扇区（实测在 分区起始+2 扇区）⇒ 用魔数定位，
        # 而不是假设偏移（布局一改这里也不至于静默读错地方）。
        # 同一个魔数 STFSLDG1 在盘上出现多次（精简超级块 struct_size=36、主/副总账 struct_size=104）。
        # 只认 struct_size == sizeof(stfs_disk_ledger_t) 的那份，且取**第一份**（主总账）。
        base = -1
        start = data.find(b"STFSLDG1")
        while start >= 0:
            if start + off["ledger_bytes"] <= len(data):
                sz = int.from_bytes(data[start + 8:start + 12], "little")
                if sz == off["ledger_bytes"]:
                    base = start
                    break
            start = data.find(b"STFSLDG1", start + 1)
        if base < 0:
            return {"ok": False, "err": "primary-ledger-not-found（没有 struct_size=%d 的 STFSLDG1）" % off["ledger_bytes"]}
        primary = data[base:base + off["ledger_bytes"]]
        sec_lba = int.from_bytes(primary[off["secondary_lba"]:off["secondary_lba"] + 8], "little")
        if sec_lba == 0:
            return {"ok": False, "err": "secondary_lba-unusable: 0"}
        # secondary_lba 是**分区内**相对 LBA（实测 primary 在盘内绝对 67584 时 secondary 字段=131072，
        # 而副总账实际在 133120 = start_lba + 131072）⇒ 换算成绝对偏移。
        sb = (int(start_lba) + sec_lba) * 512
        if sb + off["ledger_bytes"] > len(data):
            return {"ok": False, "err": "secondary-out-of-range: lba=%s" % sec_lba}
        sec = bytearray(data[sb:sb + off["ledger_bytes"]])
        t = int.from_bytes(sec[off["txn_id"]:off["txn_id"] + off["txn_bytes"]], "little")
        sec[off["txn_id"]:off["txn_id"] + off["txn_bytes"]] = (t + 1).to_bytes(off["txn_bytes"], "little")
        c = crc32c_bytes(bytes(sec[:off["crc32c"]]))
        sec[off["crc32c"]:off["crc32c"] + 4] = c.to_bytes(4, "little")
        data[sb:sb + off["ledger_bytes"]] = sec
        dst_img.write_bytes(bytes(data))
        return {"ok": True, "secondary_lba": sec_lba, "txn_before": t, "txn_after": t + 1,
                "crc32c": "0x%08X" % c}
    except Exception as e:
        return {"ok": False, "err": "%s: %s" % (type(e).__name__, e)}


def make_differ_sample(out_img) -> dict:
    """用共享夹具的**正规入口**造"主/副总账 txn 不一致"的负对照样本。

    为什么不用手改字节：手改只能改副本的 v1 前缀，改不动**同副本的 EXT 记录**
    （40 的 read_copy 要求 v1 与 EXT 的 txn 相符）⇒ 副本被判 invalid 而不是 differ，
    copies_differ 仍是 0。夹具的 stfs_fx_set_txn() 会**同时重写两份总账与 EXT**，
    那才是契约认可的造法（task-33/35 的结论）。
    """
    zig = _find_zig_bin()
    if zig is None:
        return {"ok": False, "err": "zig-not-found"}
    out_img = Path(out_img)
    exe = Path(os.environ.get("TEMP") or ".") / "fx_differ_tool.exe"
    srcs = [str(REPO / "verify/fixtures/fx_differ_tool.c"),
            str(REPO / "verify/fixtures/stfs_fixture.c"),
            str(REPO / "20-兼容层与安全路径/safepath.c"),
            str(REPO / "20-兼容层与安全路径/safepath_crc32c.c")]
    incs = ["-I", str(REPO / "fs-api-design"), "-I", str(REPO / "20-兼容层与安全路径"),
            "-I", str(REPO / "verify/fixtures"), "-I", str(REPO / "40-元数据引擎"),
            "-I", str(REPO / "50-日志体系与恢复"), "-I", str(REPO / "30-存储抽象层")]
    try:
        cp = subprocess.run([zig, "cc", "-std=c11", "-O1", "-o", str(exe), *srcs, *incs],
                            capture_output=True)
        if cp.returncode != 0:
            return {"ok": False, "err": "build-failed: %s" % (cp.stderr or b"")[-200:]}
        run = subprocess.run([str(exe), str(out_img), "1", "2", "4096"],
                             capture_output=True, text=True)
        if run.returncode != 0 or not out_img.exists():
            return {"ok": False, "err": "tool-failed rc=%s %s" % (run.returncode, (run.stderr or "")[-160:])}
        return {"ok": True, "how": "stfs_fx_set_txn(1,2)", "image": out_img.name,
                "bytes": out_img.stat().st_size, "start_lba": 0,
                "sectors": int(out_img.stat().st_size // 512)}
    except Exception as e:
        return {"ok": False, "err": "%s: %s" % (type(e).__name__, e)}


def _recover_copies_differ(exe, img, count_sectors: int) -> dict:
    """跑 stfs_use recover（只读）并解析 copies_differ / source。"""
    cp = use_run(exe, img, "recover", count_sectors=count_sectors)
    txt = (cp.stdout or "") + (cp.stderr or "")
    m = re.search(r"copies_differ=(\d+)", txt)
    s = re.search(r"source=([A-Z]+)", txt)
    return {"rc": cp.returncode,
            "copies_differ": int(m.group(1)) if m else None,
            "source": s.group(1) if s else "",
            "tail": txt[-400:]}


def vhd_footer_bytes(img) -> int:
    """固定 VHD 末尾有 **512 B 页脚**，它不是扇区数据（也不是"第 0 个扇区"）。

    返回 512 = 确认是**固定** VHD（末 512 B 的 cookie 为 "conectix" 且 disk type=2）；
    返回 0 = 其它一切情形（raw / qcow2 / 动态 VHD / 差分 VHD / 读不到）。
    **为什么不盲目减**：只有固定 VHD 才满足"文件大小 = 虚拟容量 + 512"；
    动态/差分 VHD 是稀疏文件，文件大小与虚拟容量无关；raw/qcow2 根本没有页脚。
    盲目减 512 会在这些格式上引入新偏差（比原来的 off-by-one 更糟）。

    ★task-25：原来 st_size // 512 - 2048 把页脚当成一个扇区
    （268435968/512-2048 = 522241，正确是 522240）⇒ "卷大小"类判据系统性偏大。
    """
    try:
        with open(img, "rb") as f:
            f.seek(-512, os.SEEK_END)
            tail = f.read(512)
    except OSError:
        return 0
    if len(tail) != 512 or tail[:8] != b"conectix":
        return 0
    try:
        dtype = struct.unpack(">I", tail[60:64])[0]   # VHD footer: disk type @+60，大端
    except struct.error:
        return 0
    return 512 if dtype == 2 else 0                  # 2=Fixed；3=Dynamic / 4=Differencing 不减


def judge_fmt_host(fh, checks):
    """A4 宿主回读：VM 退出后用 tools 直接读 blank.vhd（权威，不信访客自报）。"""
    fh = fh if isinstance(fh, dict) else {}
    checks.check(as_int(fh.get("probe_rc"), -1) == 0,
                 "A4 宿主回读：stfs_use probe 在格式化后的空盘上 rc=0（卷可核身）",
                 "rc=%s out=%s" % (fh.get("probe_rc"), str(fh.get("probe_out"))[-200:]))
    checks.check(as_int(fh.get("ls_rc"), -1) == 0,
                 "A4 宿主回读：stfs_use ls / 能列出根目录",
                 "rc=%s out=%s" % (fh.get("ls_rc"), str(fh.get("ls_out"))[-200:]))
    # ★task-32（A4 安全前提）：主/副总账必须**真的比对过**。
    #   证据来源 = stfs_use ledger 的文本行：
    #     "ledger: ... txn_id_match=1 copies_differ=0 (THIS is the two-copy comparison)"
    #   健康盘要求 copies_differ=0 ∧ txn_id_match=1；**解析不到即红**（不当 0）。
    def _parse_ledger(txt):
        m1 = re.search(r"copies_differ=(\d+)", txt or "")
        m2 = re.search(r"txn_id_match=(\d+)", txt or "")
        return (int(m1.group(1)) if m1 else None, int(m2.group(1)) if m2 else None)

    _cd, _tm = _parse_ledger(fh.get("ledger_out"))
    checks.check(_cd == 0 and _tm == 1,
                 "A4 安全：主/副总账一致且 txn 对齐（ledger 行 copies_differ=0 ∧ txn_id_match=1；解析不到即红）",
                 "copies_differ=%r txn_id_match=%r ledger_rc=%r out=%s"
                 % (_cd, _tm, fh.get("ledger_rc"), str(fh.get("ledger_out"))[-220:]))
    _nb = fh.get("differ_build") if isinstance(fh.get("differ_build"), dict) else {}
    _ncd, _ntm = _parse_ledger(fh.get("ledger_neg_out"))
    checks.check(_nb.get("ok") is True and _ncd == 1,
                 "A4 安全负对照：人为改坏副总账 txn ⇒ ledger 行必须变 copies_differ=1（否则该证据是橡皮图章）",
                 # semantics：txn_id_match 是「**本副本 v1** ↔ **本副本 EXT** 的 txn 是否相符」
                 # （40/ledger.c:1060），**不是**"主 vs 副"；主/副是否同代由 copies_differ 回答。
                 # 所以负对照的正确签名是 copies_differ=1（实测 primary_seq=1/secondary_seq=2），
                 # 而 txn_id_match 仍为 1 才是正常（各副本自身自洽）。
                 "build=%s copies_differ=%r txn_id_match=%r（后者是副本↔EXT 自洽，不参与本判据）out=%s"
                 % (str(_nb.get("ok")), _ncd, _ntm, str(fh.get("ledger_neg_out"))[-180:]))
    checks.check(_nb.get("ok") is True,
                 "A4 安全负对照：坏镜像已在宿主侧造出（只写拷贝，不动被测盘/VM）",
                 "build=%r" % (_nb,))
    # ★task-25：几何自检（fail-closed）。count_sectors 换算回的字节 + 起始偏移，
    #   不得超过"文件大小 - VHD 页脚"，否则就是 off-by-one 那类算错，直接判红。
    _cs = as_int_strict(fh.get("count_sectors"))
    _bb = as_int_strict(fh.get("blank_bytes"))
    _ft = as_int_strict(fh.get("vhd_footer_bytes"))
    _sl = as_int_strict(fh.get("part_start_lba"))
    if _sl is None:
        _sl = START_LBA          # 旧报告没有该字段时才退回常量（新报告一律用盘上 MBR 的值）
    _ps = as_int_strict(fh.get("part_sectors"))
    # ★task-37：除了"不越出文件尾"，还必须与**盘上 MBR 的分区扇区数**一致 ——
    #   这才是 off-by-one 的直接判据（旧版只看是否越界，多算 1 扇区照样放行）。
    _ok_geom = (_cs is not None and _bb is not None and _ft is not None
                and _ft >= 0 and _cs > 0 and _sl >= 0
                and (_cs + _sl) * 512 <= (_bb - _ft)
                and (_ps is None or _ps == _cs))
    checks.check(_ok_geom,
                 "A4 宿主回读：卷几何自检（count_sectors*512 + start_lba*512 ≤ 文件大小-页脚）",
                 "start=%s count_sectors=%s part_sectors=%s blank_bytes=%s footer=%s need=%s avail=%s"
                 % (_sl, _cs, _ps, _bb, _ft,
                    ((_cs or 0) + (_sl or 0)) * 512 if _cs else "-",
                    (_bb - _ft) if (_bb is not None and _ft is not None) else "-"))


def judge_provider_evidence(provider, checks):
    """原生 PDO-backed provider 的 Win11 安装、PnP 与 MountDev 证据。"""
    raw = provider if isinstance(provider, dict) else {}
    # Provider diagnostics are sampled once before mount and once after the
    # PDO has actually mounted. The latter is authoritative: setup can
    # invalidate the cached diagnostic key while the FSD is being mounted.
    post = raw.get("provider_after")
    if not isinstance(post, dict) or not post:
        post = raw.get("after_mount")
    # Keep pre-mount installation evidence while overlaying the authoritative
    # post-mount diagnostics.  An empty post snapshot must not silently erase
    # the source provenance or masquerade as a valid pre-mount sample.
    p = dict(raw)
    if isinstance(post, dict):
        p.update(post)
    checks.check(isinstance(provider, dict),
                 "B6 provider：guest 必须回传 provider 证据对象", "provider=%s" % type(provider).__name__)
    checks.check(as_int(p.get("cert_import_root_rc"), -1) == 0 and as_int(p.get("cert_import_publisher_rc"), -1) == 0,
                 "B6 provider：签名公钥已导入 LocalMachine Root 与 TrustedPublisher",
                 "root=%s publisher=%s" % (p.get("cert_import_root_rc"), p.get("cert_import_publisher_rc")))
    _add_rc = as_int(p.get("add_driver_rc"), -1)
    _add_out = str(p.get("add_driver_out") or "")
    # pnputil can return STILL_ACTIVE (259) when the package is already
    # installed while its output explicitly confirms success. Treat only that
    # documented, output-backed case as success; arbitrary nonzero is red.
    _add_ok = (_add_rc == 0 or
               (_add_rc == 259 and re.search(r"(?is)(success|successfully|already\s+installed|added\s+driver|成功添加|已成功|成功安装)", _add_out)))
    checks.check(bool(_add_ok),
                 "B6 provider：pnputil /add-driver 成功", "rc=%s out=%s" % (_add_rc, _add_out[-180:]))
    _dev_rc = as_int(p.get("add_device_rc"), -1)
    _dc_rc = as_int(p.get("devcon_rc"), -1)
    # ★#132（判据在挑字面）：Win11 把 System 类 root 设备落成 ROOT\SYSTEM\####，描述是
    #   "StFS Volume (MOUNTDEV provider)"（**带空格**）—— 旧判据找字面 "stfsvolume"（还漏了个 s，
    #   写成 "stfvolume"），于是"设备已建且已启动"照样判红，而且与 agent 自己的认法不一致
    #   （agent 按设备描述认它）。改成：实例 ID 形状 + 去空白后的设备描述，不再挑字面服务名。
    _enum_txt = str(p.get("enum_text") or "")
    _enum_ids = sorted({m.group(0).upper() for m in _INF_INST_RE.finditer(_enum_txt)})
    _enum_desc = _norm_text(_enum_txt)
    _enum_named = ("stfsvolume" in _enum_desc) or ("stfsproject" in _enum_desc)
    _enum_ok = (as_int(p.get("enum_rc"), -1) == 0 and bool(_enum_ids) and _enum_named)
    checks.check(_dev_rc == 0 or _dc_rc == 0 or _enum_ok,
                 "B6 provider：标准 PnP 工具成功创建 root\\StfsVolume（pnputil/devcon 或枚举确认）",
                 "pnputil_rc=%s devcon_rc=%s enum=%s" % (_dev_rc, _dc_rc, _enum_ok))
    checks.check(_enum_ok,
                 "B6 provider：PnP 枚举确认 provider devnode（实例 ID + 设备描述，不挑字面服务名）",
                 "rc=%s ids=%s desc_ok=%s text=%s"
                 % (p.get("enum_rc"), _enum_ids, _enum_named, _enum_txt[-200:]))
    checks.check(as_int(p.get("ProvAdd"), -1) == 1,
                 "B6 provider：驱动 AddDevice 已执行（ProvAdd=1）", "ProvAdd=%s" % p.get("ProvAdd"))
    checks.check(as_int(p.get("ProvRealIfRc"), -1) == 0 and as_int(p.get("ProvEnableRc"), -1) == 0,
                 "B6 provider：真实 PDO 接口注册并启用（ProvRealIfRc=0 ∧ ProvEnableRc=0）",
                 "real_if=%s enable=%s" % (p.get("ProvRealIfRc"), p.get("ProvEnableRc")))
    checks.check(as_int(p.get("ProvNameQ"), -1) == 1 and as_int(p.get("ProvIdQ"), -1) == 1,
                 "B6 provider：MountDev 查询设备名/唯一 ID 均被 MountMgr 命中",
                 "nameq=%s idq=%s" % (p.get("ProvNameQ"), p.get("ProvIdQ")))


# ---- 卷身份的两条路径：各自独立验证（task-19）---------------------------------
# 用户判断（当成设计约束）：**我们永远不知道真实用户环境的系统会在什么时候犯病** ——
#   devnode 会丢、服务会起不来、安装状态会被还原。所以 INF 安装路**不是**"自报失败后的
#   兜底"，它就是客户环境里的真实路径；只当兜底用 ⇒ 永远不被测试 ⇒ 在客户机悄悄失效。
#   因此这里**绝不合并成"至少一条可用"**：两条各自 fail-closed 判绿/判红，任一路烂掉都
#   单独红给你看；第三条只回答"本轮实际走的是哪条"（identity_via），并在两条都不通时
#   把两边的失败码分别写出来 —— 只留一条等于把另一条的病藏起来。
_INF_INST_RE = re.compile(r"ROOT\\(?:SYSTEM|STFSVOLUME)\\[0-9A-F]{2,}", re.I)
_INF_OEM_RE = re.compile(r"\boem\d+\.inf\b", re.I)


def _norm_text(s) -> str:
    """去掉所有空白再小写：pnputil 的设备名是 'StFS Volume'（带空格），
    而硬件 ID 是 'root\\StfsVolume' —— 只差空白，归一化后才判得准（这不是放宽）。"""
    return re.sub(r"\s+", "", str(s or "")).lower()


def _inf_path_view(p: dict) -> dict:
    """INF/标准安装路：实例 + 服务状态 + 安装痕迹 + provider 真的可用（缺一即不成立）。"""
    enum = str(p.get("enum_text") or "")
    ids = sorted({m.group(0).upper() for m in _INF_INST_RE.finditer(enum)})
    ours = ("stfsvolume" in _norm_text(enum)) or ("stfsproject" in _norm_text(enum))
    svc_rc = as_int_strict(p.get("p5_1_stfsvol_rc"))
    svc_state = str(p.get("p5_1_stfsvol_state") or "").upper()
    svc_ok = svc_rc == 0 and "RUNNING" in svc_state
    cert_ok = (as_int(p.get("cert_import_root_rc"), -1) == 0
               and as_int(p.get("cert_import_publisher_rc"), -1) == 0)
    add_rc = as_int(p.get("add_driver_rc"), -1)
    dev_rc = as_int(p.get("devcon_rc"), -1)
    trace_ok = (bool(str(p.get("inf") or "").strip()) and cert_ok
                and (add_rc == 0 or dev_rc == 0)
                and (bool(_INF_OEM_RE.search(enum)) or "installed" in str(p.get("devcon_out") or "").lower()))
    alive = (as_int(p.get("ProvAdd"), -1) == 1 and as_int(p.get("ProvRealIfRc"), -1) == 0
             and as_int(p.get("ProvNameQ"), -1) >= 1 and as_int(p.get("ProvIdQ"), -1) >= 1)
    return {"ok": bool(ids) and ours and svc_ok and trace_ok and alive,
            "n": len(ids), "ids": ids, "ours": ours, "svc_ok": svc_ok, "svc_rc": svc_rc,
            "svc_state": svc_state, "trace_ok": trace_ok, "add_rc": add_rc, "dev_rc": dev_rc,
            "alive": alive, "enum_len": len(enum)}


def _selfreport_path_view(p: dict, diag: dict) -> dict:
    """自报路：驱动把 root 设备报到系统（ProvRootRptRc/ProvRootDev）并被 PnP 绑定（ProvAdd）。"""
    def pick(name):
        v = as_int_strict(diag.get(name))
        return v if v is not None else as_int_strict(p.get(name))

    rpt, dev, add = pick("ProvRootRptRc"), pick("ProvRootDev"), pick("ProvAdd")
    return {"ok": (rpt == 0 and dev == 1 and add == 1), "rpt": rpt, "dev": dev, "add": add}


# ---- 有界命令的三态归因（rc=-1 不再既当"超时"又当"没跑"）--------------------------
# 背景：RunFileBounded 超时记 rc=-1，而"压根没执行"的占位码也是 -1 —— 同形同值，
#   报告里只剩一个 -1，无法回答"是挂了还是没做"。这正是今天反复吃的那类
#   「未观测 ≠ 失败形态明确」。判据侧口径（写死在这里）：
#     rc == -1 且 timeout=True          ⇒ timeout（跑了，但没在预算内结束）
#     rc == -1 且 timeout=False         ⇒ not-run（压根没发出去）
#     rc == -1 且 timeout 缺失/非布尔   ⇒ indeterminate（不可归因 ⇒ 判红）
#     其它非零                          ⇒ error:<code>（真实错误码，可归因）；rc==0 ⇒ ok
def bounded_rc_state(rc, to):
    """把 (rc, timeout 标记) 归一成 ok / timeout / not-run / error:<code> / indeterminate。"""
    r = as_int_strict(rc)
    if r is None:
        return "indeterminate"
    if r == 0:
        return "ok"
    if r == -1:
        if to is True:
            return "timeout"
        if to is False:
            return "not-run"
        return "indeterminate"
    return "error:%s" % r


#: 需要三态归因的有界命令（组, rc 键, timeout 键, 人话名）。只读报告已有证据，不造证据。
BOUNDED_STEPS = (
    ("provider", "add_driver_rc", "add_driver_to", "pnputil /add-driver(stage)"),
    ("provider", "scan_devices_rc", "scan_devices_to", "pnputil /scan-devices"),
    ("provider", "enable_device_rc", "enable_device_to", "pnputil /enable-device"),
)


def judge_bounded_run_states(provider, checks) -> None:
    """钉住三态可区分性：任一有界命令 rc=-1 却说不清"超时"还是"没跑" ⇒ 红（不可归因）。"""
    p = provider if isinstance(provider, dict) else {}
    bad, rows = [], []
    for _group, rc_key, to_key, human in BOUNDED_STEPS:
        if rc_key not in p:
            continue                       # 这一步本轮没记账 ⇒ 不在本判据范围（别的判据盯它）
        st = bounded_rc_state(p.get(rc_key), p.get(to_key))
        if st == "indeterminate":
            bad.append("%s(rc=%s, timeout=%s)" % (human, p.get(rc_key), p.get(to_key)))
        rows.append("%s=%s" % (human, st))
    checks.check(not bad,
                 "报告：有界命令的超时/未执行/真实错误码三态可区分（rc=-1 必须带超时标记）",
                 ("不可归因：%s —— 只有 -1 没有超时标记，分不清「超时」与「压根没跑」"
                  % "；".join(bad)) if bad
                 else ("本轮 %d 个有界步骤：%s" % (len(rows), "，".join(rows))
                       if rows else "本轮无有界命令记账"))


def judge_kernel_volume(rw, checks) -> None:
    """内核侧卷判别（DISCRIMINATE 第 1 步）：本分区在内核里有没有卷设备。

    三态，**缺省一律红**：
      present ⇒ 内核有卷 ⇒ 问题在用户态显示层（AccessPaths 为空不代表没卷）；
      absent  ⇒ 内核枚举成功（至少一个卷给出 extent）但没有落在本分区上的 ⇒ 真的没建卷；
      unknown ⇒ 全部 open-fail/ioctl-fail ⇒ **不可判**（绝不许写成"没有"）。
    """
    rw = rw if isinstance(rw, dict) else {}
    kv = rw.get("kernel_volume")
    if not isinstance(kv, dict) or not kv:
        checks.check(False,
                     "内核卷判别：kernel_volume 证据在场（缺失即红；「没采到」不许写成「没有」）",
                     "kernel_volume=%r" % (type(kv).__name__,))
        return
    st = str(kv.get("state") or "")
    _d = ("state=%s matched=%s vol=%s part=(%s,%s) ok=%s open_fail=%s ioctl_fail=%s retry=%s at=%s devseq=%s"
          % (st, kv.get("matched"), kv.get("matched_vol"), kv.get("partition_offset"),
             kv.get("partition_size"), kv.get("ok_n"), kv.get("open_fail"),
             kv.get("ioctl_fail"), kv.get("retry"), kv.get("sampled_at"), kv.get("dev_seq")))
    if st == "present":
        checks.check(True,
                     "内核卷判别：本分区在内核里有对应卷设备（extent 精确匹配）⇒ 问题在用户态显示层，不是没建卷",
                     _d)
    elif st == "absent":
        checks.check(False,
                     "内核卷判别：内核枚举成功但没有落在本分区上的卷设备（真的没建卷）",
                     _d)
    else:
        checks.check(False,
                     "内核卷判别：不可判（全部 open-fail/ioctl-fail）—— 不许当成「内核没有卷」",
                     _d + (" err=%r" % (kv.get("err"),)))
    # AccessPaths 语义：[] 与 [""] 不同（今天一直被混着说）。缺键或自相矛盾 ⇒ 红。
    _cnt = as_int_strict(kv.get("access_paths_count"))
    _len0 = as_int_strict(kv.get("access_paths_0_len"))
    _sem_ok = (_cnt is not None and _len0 is not None
               and ((_cnt == 0 and _len0 == -1) or (_cnt >= 1 and _len0 >= 0)))
    checks.check(_sem_ok,
                 "内核卷判别：AccessPaths 语义键在场且自洽（[] 与 [\"\"] 必须分得清）",
                 "access_paths=%r count=%s len0=%s（count=0 ⇒ len0=-1；count≥1 ⇒ len0≥0）"
                 % (str(kv.get("access_paths"))[:80], _cnt, _len0))
    # 采集时刻：必须能证明"这是挂载之后采的"，否则 MountPtSeen=0 可能是采集过早的假红。
    checks.check(bool(kv.get("sampled_at")) and as_int_strict(kv.get("dev_seq")) is not None,
                 "内核卷判别：采样时刻与 DevSeq 已入证据（防「采早了」假红）",
                 "at=%r devseq=%r retry=%r" % (kv.get("sampled_at"), kv.get("dev_seq"), kv.get("retry")))


def judge_volume_identity_paths(provider, report, checks) -> None:
    """两条卷身份路径各自独立判据 + 覆盖判据（task-19；只增不减、两条都 fail-closed）。"""
    raw = provider if isinstance(provider, dict) else {}
    p = dict(raw)
    post = raw.get("provider_after")
    if isinstance(post, dict):
        p.update(post)
    diag = full_diag_snapshot(report)
    inf = _inf_path_view(p)
    sr = _selfreport_path_view(p, diag)
    # ★task-20（volid2 的驱动侧路径标记）：v370 起驱动自己注明 bus 是谁建的 ——
    #   1=安装期 INF devnode，2=自报，0=未知。有它就**以它为准**（两条路各自判据必须与它一致，
    #   不合并、也不许一条绿一条红时含糊过去）；没有它（旧映像）才退回纯证据推导。
    _path = as_int_strict(diag.get("ProvAddPath"))
    if _path is None:
        _path = as_int_strict(p.get("ProvAddPath"))
    _dup = as_int_strict(diag.get("ProvAddDupPath"))
    if _dup is None:
        _dup = as_int_strict(p.get("ProvAddDupPath"))
    inf_ok = bool(inf["ok"]) and (_path in (None, 1))
    sr_ok = bool(sr["ok"]) and (_path in (None, 2))
    if _path == 1:
        via = "INF"
    elif _path == 2:
        via = "自报"
    elif inf_ok and sr_ok:
        via = "两条"
    elif inf_ok:
        via = "INF"
    elif sr_ok:
        via = "自报"
    else:
        via = "无"
    if isinstance(report, dict):
        report["identity_via"] = via      # 报告显著位置（guest_report.identity_via），供人看也供机读

    # 路径标记本身：v370 以上必须给出 1/2（0=未知 ⇒ bus 来源不可判，红）。
    _build = as_int_strict(diag.get("ProvBuildId"))
    if _build is not None and _build >= R1_MIN_PROV_BUILD:
        checks.check(_path in (1, 2),
                     "卷身份路径[标记]：bus 来源可判（ProvAddPath ∈ {1=安装期 INF devnode, 2=自报}）",
                     "ProvAddPath=%s ProvAddDupPath=%s（0/缺失 ⇒ 分不清 devnode 是谁建的）"
                     % (_shown(_path), _shown(_dup)))

    # ★task-27：先判"读数可不可信"。provider 构建号缺失/低于门槛 ⇒ 旧映像 ⇒ 下面两条
    #   路径判据的读数**不能当结论**（现场：ProvAdd=1/RealIfRc=0 全是旧镜像干的）。
    _build = as_int_strict(diag.get("ProvBuildId"))
    _trusted = _build is not None and _build >= R1_MIN_PROV_BUILD
    _trust_note = "" if _trusted else "【不可信：provider 是旧映像，读数仅作参考】"
    checks.check(_trusted,
                 "卷身份路径[可信度]：provider 构建号可读且达标（否则下面的 INF/自报读数不可信）",
                 "ProvBuildId=%s（缺失或 <%d ⇒ 旧映像；先修部署再看路径结论）%s"
                 % (_shown(_build), R1_MIN_PROV_BUILD, _trust_note))
    checks.check(inf_ok,
                 "卷身份路径[INF]：provider devnode 由标准安装产生且存活（实例 + 服务状态 + 安装痕迹）",
                 _trust_note + "实例 n=%d%s；服务(rc=%s,state=%r)=%s；安装痕迹=%s(inf 在场 ∧ 证书 rc=0/0 ∧ "
                 "add_driver=%s/devcon=%s ∧ oem-inf 或 devcon 回执)；provider 可用(ProvAdd/RealIfRc/"
                 "NameQ/IdQ)=%s；enum=%d字"
                 % (inf["n"], (" " + ",".join(inf["ids"])) if inf["ids"] else "",
                    inf["svc_rc"], inf["svc_state"].strip()[:32], "通" if inf["svc_ok"] else "不通",
                    "全" if inf["trace_ok"] else "缺", inf["add_rc"], inf["dev_rc"],
                    "是" if inf["alive"] else "否", inf["enum_len"]))
    checks.check(sr_ok,
                 "卷身份路径[自报]：驱动自报 root 设备并被 PnP 绑定（ProvRootRptRc/ProvRootDev/ProvAdd/ProvAddPath=2）",
                 _trust_note + "ProvRootRptRc=%s ProvRootDev=%s ProvAdd=%s ProvAddPath=%s（任一缺失/不为 0·1·1·(2) ⇒ 红，缺失不当 0）"
                 % (_shown(sr["rpt"]), _shown(sr["dev"]), _shown(sr["add"]), _shown(_path)))

    if inf_ok and sr_ok:
        checks.check(True,
                     "卷身份路径覆盖：本轮两条路都成立（identity_via=两条；无路径标记时无法区分谁建的 devnode）",
                     "INF: %d 实例；自报: 已绑定" % inf["n"])
    elif inf_ok or sr_ok:
        checks.check(True, "卷身份路径覆盖：本轮走 [%s]（identity_via=%s）" % (via, via),
                     "INF=%s（n=%d）；自报=%s（%s）；ProvAddDupPath=%s"
                     % ("绿" if inf_ok else "红", inf["n"],
                        "绿" if sr_ok else "红", _self_codes(sr), _shown(_dup)))
    else:
        checks.check(False, "卷身份路径覆盖：两条路都不通（identity_via=无）",
                     "INF 失败码 → 实例 n=%d%s、服务 rc=%s/state=%r、安装痕迹=%s、provider 可用=%s、ProvAddPath=%s"
                     " ｜ 自报 失败码 → %s"
                     % (inf["n"], (" " + ",".join(inf["ids"])) if inf["ids"] else "",
                        inf["svc_rc"], inf["svc_state"].strip()[:24],
                        "全" if inf["trace_ok"] else "缺", "是" if inf["alive"] else "否",
                        _shown(_path), _self_codes(sr)))


def _shown(v):
    return "缺失" if v is None else v


def _self_codes(sr) -> str:
    return "ProvRootRptRc=%s ProvRootDev=%s ProvAdd=%s" % (
        _shown(sr["rpt"]), _shown(sr["dev"]), _shown(sr["add"]))


def judge_vbox_hotplug(vb, checks):
    """VirtualBox 后端 + 热插判据（只在 report.vm_backend.backend == 'vbox' 时启用）。

    为什么这些是判据而不是日志：B6 的目标盘带 EFI/MSR/Windows 分区，一旦在 guest 启动时
    在场，Windows 可能把它当系统盘自动修复 —— 那一轮的"绿"就不能代表任何东西。所以
    "开机时不在场 → 心跳可达 → 才热插 → 回读确认已挂 → 收尾确认已摘 → 确认关机" 必须逐条成立：
      ① backend 声明为 vbox（qemu 轮的 vm_backend 只有 backend=qemu，不进本判据）；
      ② boot_attached 必须**明确为 False**（缺字段=没查=红，不许当绿）；
      ③ startvm 的 rc=0 且回读状态为 running；
      ④ 心跳必须实测成功并留下耗时（attach 之前）；
      ⑤ attach_after_heartbeat 必须 True（顺序硬判据：先挂后等心跳一律红）；
      ⑥ storageattach 的 rc=0 且 showvminfo 回读确认介质已在；
      ⑦ 收尾 detached_verified=True（回读 none）且关机状态已确认；
      ⑧ 每步 VBoxManage 调用留痕（rc/stdout），err 为空。
    """
    # qemu 轮的报告里没有 vm_backend（或 backend=qemu）⇒ 本判据整组不启用，不制造假红。
    if not isinstance(vb, dict) or str(vb.get("backend")) != "vbox":
        return
    checks.check(len(str(vb.get("descriptor") or "")) > 0 and as_int(vb.get("port"), -1) >= 0,
                 "VBox：目标盘描述符与端口已入报告（可追溯：挂的到底是哪块盘）",
                 "descriptor=%s port=%s ctl=%s" % (str(vb.get("descriptor"))[:80], vb.get("port"),
                                                    vb.get("storagectl")))
    checks.check(vb.get("boot_attached") is False,
                 "VBox：目标盘在 guest 启动时不在场（开机前 showvminfo 实测；缺字段=没查=红）",
                 "boot_attached=%s medium=%s" % (vb.get("boot_attached"), str(vb.get("boot_medium"))[:80]))
    checks.check(as_int(vb.get("start_rc"), -1) == 0 and str(vb.get("state_after_start")) == "running",
                 "VBox：startvm --type headless 成功且回读状态 running",
                 "rc=%s state=%s" % (vb.get("start_rc"), vb.get("state_after_start")))
    hs = vb.get("heartbeat_s")
    checks.check(vb.get("heartbeat_ok") is True and isinstance(hs, (int, float)) and float(hs) >= 0.0,
                 "VBox：访客心跳在热插之前已实测可达（并留耗时）",
                 "ok=%s s=%s url=%s" % (vb.get("heartbeat_ok"), hs, str(vb.get("heartbeat"))[:80]))
    checks.check(vb.get("attach_after_heartbeat") is True,
                 "VBox：热插发生在心跳之后（顺序硬判据：先挂盘再等心跳 ⇒ 红）",
                 "attach_after_heartbeat=%s attach_rc=%s" % (vb.get("attach_after_heartbeat"), vb.get("attach_rc")))
    ds = vb.get("disk_state") if isinstance(vb.get("disk_state"), dict) else {}
    if str(vb.get("target_mode") or "") == "file":
        checks.untested("VBox：物理目标盘 offline/system/boot（文件盘模式 N/A）",
                        "target_mode=file path=%s（文件盘只能验逻辑，不冒充真硬件）" % str(vb.get("target_path")));
    else:
        checks.check(bool(ds.get("IsOffline")) and not bool(ds.get("IsSystem")) and not bool(ds.get("IsBoot")),
                     "VBox：物理目标盘 attach 前实测 offline 且非 system/boot",
                     "disk_state=%s" % ds)
    checks.check(vb.get("vpd_serial") == "STFSRW" and as_int(vb.get("vpd_serial_rc"), -1) == 0,
                  "VBox：目标 RW 盘 VPD SerialNumber 与 A4 空盘分离（STFSRW）",
                  "serial=%s rc=%s" % (vb.get("vpd_serial"), vb.get("vpd_serial_rc")))
    checks.check(as_int(vb.get("attach_rc"), -1) == 0 and vb.get("attached_verified") is True,
                 "VBox：storageattach 后 showvminfo 回读确认目标盘已挂上",
                 "rc=%s verified=%s medium=%s" % (vb.get("attach_rc"), vb.get("attached_verified"),
                                                  str(vb.get("attach_medium"))[:80]))
    checks.check(as_int(vb.get("blank_port"), -1) != as_int(vb.get("port"), -1)
                 and bool(vb.get("blank_descriptor")),
                 "VBox：A4 空盘使用独立描述符与独立端口",
                 "blank=%s port=%s target=%s" % (vb.get("blank_descriptor"), vb.get("blank_port"), vb.get("port")))
    checks.check(as_int(vb.get("blank_vpd_serial_rc"), -1) == 0
                 and vb.get("blank_attached_verified") is True
                 and as_int(vb.get("blank_attach_rc"), -1) == 0,
                 "VBox：A4 空盘 VPD=STFSFMT 且挂载回读成功",
                 "serial_rc=%s attach_rc=%s verified=%s" % (vb.get("blank_vpd_serial_rc"), vb.get("blank_attach_rc"), vb.get("blank_attached_verified")))
    checks.check(vb.get("detached_verified") is True,
                 "VBox：收尾已摘盘并回读确认（medium=none；收尾失败不得判绿）",
                 "verified=%s" % (vb.get("detached_verified"),))
    checks.check(str(vb.get("state_after_quit")) in ("poweroff", "aborted", "saved"),
                 "VBox：controlvm poweroff 后回读确认已关机",
                 "state=%s" % (vb.get("state_after_quit"),))
    steps = vb.get("steps")
    checks.check(isinstance(steps, list) and len(steps) >= 1
                 and all(isinstance(s, dict) and "what" in s and "rc" in s for s in steps),
                 "VBox：每一步 VBoxManage 调用都留痕（what/rc/stdout，不许静默）",
                 "steps=%d" % (len(steps) if isinstance(steps, list) else -1))
    checks.check(len(str(vb.get("err") or "")) == 0,
                 "VBox：后端无致命错误（err 为空）", "err=%s" % str(vb.get("err"))[:120])


#: 挂载后全量 diag 快照在报告里的位置（先浅后深；同名键以更晚者为准）。
#: ★task-3（2026-11-09）：mount_identity[].diag 是 p4.5 卷身份探针当时读的**浅表快照**
#:   —— 那一刻驱动的挂载路径还没跑过，run-142 实测只有 13 个初始化/深度记账键，
#:   MountVolIrp/MountVolRc 必然不在场；而同一报告挂载后的全量快照（ro.diag 164 键、
#:   rw.diag_before 205 键）里两个键都在场。判据要回答的是「FSD 到底有没有收到
#:   IRP_MN_MOUNT_VOLUME」，所以必须读**挂载后**的全量快照，而不是探针那份浅表读数。
POST_MOUNT_DIAG_PATHS = (
    ("ro", "wait", "diag"),
    ("ro", "diag"),
    ("rw", "diag_at_mount"),
    ("rw", "diag_before"),
    ("rw", "diag_after"),
    ("rw", "diag_pre_detach"),
    ("rw", "diag_post_detach"),
)


def full_diag_snapshot(report) -> dict:
    """合并报告里所有**挂载后**的全量 diag 快照（同名键以后出现者为最新）。

    只做证据汇聚，不解释值：缺失的路径直接跳过；报告不是 dict 时返回空表
    （调用方据此仍然判红 —— 拿不到证据 ≠ 通过）。
    """
    out = {}
    if not isinstance(report, dict):
        return out
    for path in POST_MOUNT_DIAG_PATHS:
        cur = report
        for key in path:
            cur = cur.get(key) if isinstance(cur, dict) else None
        if isinstance(cur, dict):
            out.update(cur)
    return out


# ==== R1 首轮判据（task-17）=================================================
#: Vol* 计数键（单调递增；取各快照的 max）
R1_COUNTERS = ("VolChildN", "VolFdoN", "VolNameQ", "VolIdQ", "VolSuggestQ",
               "VolBusRel", "VolLnkAdd")
#: R1 取数快照（按时间顺序；Vol* 由 provider 的 D9 worker 异步落盘）
R1_DIAG_PATHS = (("ro", "wait", "diag"), ("ro", "diag"),
                 ("rw", "diag_before"), ("rw", "diag_after"), ("rw", "diag_pre_detach"))
#: provider 构建号下限。版本含义（判据只认这一个常量，改版本号请同步这里）：
#:   365 = 修复前：bus 未登记 / 缺 child 分流 ⇒ Vol* 根本不会出现；
#:   366 = 有 dispatch 修复，但缺 **PnP START 转发修复** —— StfsWinProvForward 对 child FDO
#:         无条件转发到 RealPartition，而首轮它还是空的 ⇒ IRP_MN_START_DEVICE 回
#:         STATUS_DEVICE_NOT_READY ⇒ devnode 起不来 ⇒ VolIfEnabled=0、MountMgr 三问永不到
#:         （现场伪装成"provider 没起来"，实际是转发打空）；
#:   367 = 修好 START 转发，但**缺自报**：root 设备只能靠安装期 devnode，快照一还原就没了；
#:   368 = 仅 FSD 自报（没有 provider 侧兜底，自报失败这台机器就无路可走）；
#:   369 = provider 兜底（自报失败时能退，但**bus 来源不可判**：分不清 devnode 是安装期
#:         建出来的还是自报触发的）；
#:   370 = 自报 + provider 兜底 + 路径标记（ProvAddPath/ProvAddDupPath）；
#:   371 = 当前完整版（volid2 a4ea289）：修测量层根因 —— FsdBuild 不再被 provider 用 0 覆盖，
#:         两个实体版本标识都能读到（FsdBuild=373）。测量层没修好之前，C* 的"红"不可信。
#: 365/366/367/368/369/370 一律判红 —— 它们的"绿"都建立在不同的假设上，不能混为一谈。
R1_MIN_PROV_BUILD = 371


def r1_diag_view(report) -> dict:
    """合成 R1 取数视图：计数取 max，其它键以后出现者为准（只读，不改变证据）。"""
    view = {}
    for path in R1_DIAG_PATHS:
        cur = report
        for key in path:
            cur = cur.get(key) if isinstance(cur, dict) else None
        if not isinstance(cur, dict):
            continue
        for k, v in cur.items():
            if k in R1_COUNTERS:
                a = as_int_strict(view.get(k))
                b = as_int_strict(v)
                if a is None and b is None:
                    continue
                view[k] = max(x for x in (a, b) if x is not None)
            else:
                view[k] = v
    return view


# ---- 卷诞生条件：层① 才是通过条件，层② 是平台边界（task-28）--------------------
# 决定性对照（同一轮同代码，只换分区类型）：
#   mbr-0x7f → AccessPaths=[""]                 ← 卷没出生
#   mbr-0x07 → AccessPaths=["\\?\\Volume{...}"]  ← 卷出生了
# 结论：volmgr 只为 IsRecognizedPartition 白名单里的类型建 \\Device\\HarddiskVolumeN；
#   0x7F 不在那 15 个类型里 ⇒ 层②（Get-Partition.AccessPaths / Get-Volume）**永远不列本卷**，
#   那是平台边界，不是我们的缺陷。真正的通过条件是**层①：到达通道**——
#   设备名能被 MountMgr 查到、GUID 能打开、盘符能打开、FSCTL_IS_VOLUME_MOUNTED 成功。
# 口径：旧判据（读层②的）一条不删，但把「层② 平台边界，预期红」写在标签上；
#   新增的层① 判据才是通过条件；两边都 fail-closed（缺证据即红，不当 0）。
def judge_mount_layer_axis(mi, checks) -> None:
    """层① 到达通道四条 + 一条「平台边界」判据（只增不减，全部 fail-closed）。"""
    recs = [r for r in (mi or []) if isinstance(r, dict)] if isinstance(mi, list) else []
    if not recs:
        checks.check(False,
                     "层①：挂载身份探针证据在场（缺失即红，不许当「没这个问题」）",
                     "mount_identity=%r" % (type(mi).__name__,))
        return
    l1 = {}
    for r in recs:
        if isinstance(r.get("layer1"), dict):
            l1 = r["layer1"]
            break
    checks.check(bool(l1),
                 "层①：探针回报 layer1 证据块（旧 agent 缺它 ⇒ 红，不拿别的字段凑）",
                 "有 layer1 的记录=%d/%d" % (sum(1 for r in recs if isinstance(r.get("layer1"), dict)), len(recs)))
    checks.check(l1.get("guid_open_ok") is True,
                 "层①：\\??\\Volume{GUID} 卷设备可打开（GUID 来自 MountMgr 查询，不是自拼）",
                 "guid=%r open_ok=%r last=%r" % (l1.get("guid"), l1.get("guid_open_ok"), l1.get("guid_open_last")))
    _qp = as_int_strict(l1.get("query_points_rc"))
    checks.check(_qp == 0 and bool(l1.get("query_points_guid")),
                 "层①：IOCTL_MOUNTMGR_QUERY_POINTS 按设备名查得到本卷（设备名→GUID 的权威映射）",
                 "rc=%r guid=%r note=%r" % (_qp, l1.get("query_points_guid"), str(l1.get("query_points_note") or "")[:80]))
    checks.check(l1.get("dos_open_ok") is True,
                 "层①：盘符设备 \\DosDevices\\X: 可打开",
                 "letter=%r open_ok=%r last=%r" % (l1.get("letter"), l1.get("dos_open_ok"), l1.get("dos_open_last")))
    checks.check(l1.get("fsctl_mounted_ok") is True,
                 "层①：FSCTL_IS_VOLUME_MOUNTED 成功（卷设备已被认出，不是 UNRECOGNIZED_VOLUME）",
                 "ok=%r last=%r（1005 = 卷在、没人认领）" % (l1.get("fsctl_mounted_ok"), l1.get("fsctl_mounted_last")))
    # 平台边界：**不出现在层② 才是预期**（绿的条件，不是红）。依据：IsRecognizedPartition 白名单
    # 只有 15 个分区类型（0x01/0x04/0x06/0x07/0x0B/0x0C/0x0E/0x11/0x12/0x14/0x16/0x17/0x1B/0x1C/0x1E），
    # 0x7F 不在表内 ⇒ volmgr 不会为它建 \Device\HarddiskVolumeN ⇒ AccessPaths/Get-Volume 恒空。
    _ap = l1.get("accesspaths_seen")
    checks.check(_ap is False,
                 "平台边界：本卷不出现在 AccessPaths / Get-Volume（0x7F 不在 IsRecognizedPartition 的 15 类白名单内 ⇒ 预期如此）",
                 "accesspaths_seen=%r guids=%r（True ⇒ 平台真的认领了，此判据作废、须重新定轴）"
                 % (_ap, l1.get("accesspaths")))


def judge_r1_child_volume(report: dict, checks: Checks, child_vol: bool = False) -> None:
    """R1 首轮：child PDO → 卷 FDO → MountMgr 三问（不挂载、不格式化）。

    只在 --child-vol 轮次启用；未启用不产生判据。fail-closed：缺键/类型不对一律红。
    既有判据（MountPtSeen 等）一律不动 —— 本函数只增。
    """
    if child_vol is not True:
        return
    dg = r1_diag_view(report)

    def iv(name):
        return as_int_strict(dg.get(name))

    build = iv("ProvBuildId")
    # ★task-27（最高优先）：**部署断言**。Vol*/路径读数只有在 provider 确实是新映像时才可信；
    #   旧实例重发的历史值（ProvAdd=1/RealIfRc=0…）看起来完全正常，却是假绿来源。
    # **`provider` 显式是 None 时也必须安全**（2026-11-13 修）：旧写法只在 report 不是 dict 时兜底，
    # 于是 `{"provider": null}`（无底座 / 未跑到部署段）会让下面 `_prov.get(...)` 抛
    # AttributeError ⇒ `--selftest-judge` 在门禁里整条崩掉。**判据崩掉 ≠ 判据红**：
    # 门禁只会看到一条异常，看不出"这条判据说了什么"。
    _prov = (report.get("provider") if isinstance(report, dict) else None) or {}
    _bb = str((_prov or {}).get("build_before") or "")
    _ba = str((_prov or {}).get("build_after") or "")
    _upd = str((_prov or {}).get("update_action") or "")
    checks.check(build is not None and build >= R1_MIN_PROV_BUILD,
                 "R1 部署：安装后复读的 provider 构建号达标（ProvBuildId>=%d）" % R1_MIN_PROV_BUILD,
                 "build_before=%r build_after=%r update_action=%r 映像sha=%s->%s"
                 % (_bb, _ba, _upd,
                    str((_prov or {}).get("prov_img_sha_before") or "")[:12],
                    str((_prov or {}).get("prov_img_sha_after") or "")[:12]))
    _trust = "" if (build is not None and build >= R1_MIN_PROV_BUILD) else "【不可信：provider 旧映像】"
    checks.check(build is not None and build >= R1_MIN_PROV_BUILD,
                 "R1 部署：provider 映像是本修复之后的构建（ProvBuildId>=%d）" % R1_MIN_PROV_BUILD,
                 "ProvBuildId=%s（<370/缺失 ⇒ 旧映像：365 修复前 / 366 缺 PnP START / 367 缺自报 / "
                 "368 仅 FSD 自报 / 369 provider 兜底；这些版本的 Vol* 与路径标记都不可信）"
                 % dg.get("ProvBuildId"))
    _eff = as_int_strict(_prov.get("prov_deploy_effective"))
    checks.check(build is not None and build >= R1_MIN_PROV_BUILD and _eff == 1,
                 "R1 部署：stfsvol 已显式重启且构建号生效（stop/start/effective）",
                 "disable_rc=%r enable_rc=%r state=%r->%r effective=%r reason=%r build=%r inst=%r"
                 % (_prov.get("prov_disable_rc"), _prov.get("prov_enable_rc"),
                    _prov.get("prov_dev_state_before"), _prov.get("prov_dev_state_after"),
                    _eff, _prov.get("prov_deploy_reason"), dg.get("ProvBuildId"),
                    _prov.get("prov_dev_instance")))
    checks.check(iv("ProvChildVolOn") == 1,
                 "R1 开关：本次挂载 FSD 读到 ChildVol=1（ProvChildVolOn=1）",
                 "ProvChildVolOn=%s（0/缺失 ⇒ 开关链没生效）" % dg.get("ProvChildVolOn"))

    # ★B-FSD（task-19）：RootSelfReport=1 的轮次要求自报成功；bus 必须由 AddDevice 建出来。
    root_on = iv("ProvRootOn")
    if root_on == 1:
        checks.check(iv("ProvRootRptRc") == 0,
                     "R1 自报：IoReportRootDevice 调用成功（ProvRootRptRc=0）",
                     "ProvRootRptRc=%s（非 0/缺失 ⇒ 自报失败，切 provider 自报兜底）%s"
                     % (dg.get("ProvRootRptRc"), dg.get("ProvRootFail")))
        checks.check(iv("ProvRootDev") == 1,
                     "R1 自报：root 设备已报出（ProvRootDev=1）",
                     "ProvRootDev=%s" % dg.get("ProvRootDev"))
    checks.check(iv("ProvAdd") == 1,
                 "R1 bus：provider AddDevice 建出 bus（ProvAdd=1）",
                 "ProvAdd=%s ProvAddDup=%s ProvAddName=%s ProvAddNameRc=%s"
                 % (dg.get("ProvAdd"), dg.get("ProvAddDup"), dg.get("ProvAddName"),
                    dg.get("ProvAddNameRc")))

    # ★task-20：两条路**独立判据，不合并**。ProvAddPath：1=安装期 INF devnode，2=自报，0=未知。
    path = iv("ProvAddPath")
    checks.check(path in (1, 2),
                 "R1 路径：bus 来源可判（ProvAddPath ∈ {1=INF devnode, 2=自报}）",
                 "ProvAddPath=%s ProvAddDupPath=%s ProvAdd=%s"
                 % (dg.get("ProvAddPath"), dg.get("ProvAddDupPath"), dg.get("ProvAdd")))
    if root_on in (1, 2):
        # 自报路的轮次：自报必须成功，且 bus 必须由自报设备建立
        checks.check(path == 2 and iv("ProvRootRptRc") == 0 and iv("ProvRootDev") == 1,
                     "卷身份路径[自报]：自报成功且 bus 由自报设备建立（ProvAddPath=2）",
                     "ProvRootOn=%s ProvRootRole=%s ProvRootRptRc=%s ProvRootDev=%s ProvAddPath=%s ProvAddDupPath=%s"
                     % (root_on, dg.get("ProvRootRole"), dg.get("ProvRootRptRc"),
                        dg.get("ProvRootDev"), dg.get("ProvAddPath"), dg.get("ProvAddDupPath")))
    else:
        # INF 路的轮次（RootSelfReport=0）：唯一合法的 bus 来源是安装期 devnode
        checks.check(path == 1,
                     "卷身份路径[INF]：bus 由安装期 devnode 建立（ProvAddPath=1）",
                     "ProvRootOn=%s ProvAddPath=%s ProvAddDupPath=%s"
                     % (root_on, dg.get("ProvAddPath"), dg.get("ProvAddDupPath")))

    for name, label in (
        ("VolChildN", "R1 首轮：child PDO 已建（VolChildN>=1）"),
        ("VolFdoN", "R1 首轮：卷 FDO 已建（VolFdoN>=1）"),
        ("VolNameQ", "R1 首轮：MountMgr 来问 DEVICE_NAME（VolNameQ>=1）"),
        ("VolIdQ", "R1 首轮：MountMgr 来问 UNIQUE_ID（VolIdQ>=1）"),
    ):
        v = iv(name)
        checks.check(v is not None and v >= 1, label, _trust + "%s=%s" % (name, dg.get(name)))

    for name, want, label, why in (
        ("VolFdoRc", 0, "R1 首轮：卷 FDO 创建 rc=0（VolFdoRc）", "!=0 ⇒ IoCreateDevice 失败"),
        ("VolIfRc", 0, "R1 首轮：MOUNTDEV 接口注册成功（VolIfRc=0）", "!=0 ⇒ 接口注册失败"),
        ("VolIfEnabled", 1, "R1 首轮：MOUNTDEV 接口已使能（VolIfEnabled=1）", "!=1 ⇒ 使能被拒/被停"),
    ):
        v = iv(name)
        checks.check(v == want, label, "%s=%s（%s）" % (name, dg.get(name), why))

    checks.check(iv("ProvChildMountSkip") == 1,
                 "R1 数据安全：FSD 拒绝挂载 child 卷（ProvChildMountSkip=1）",
                 "ProvChildMountSkip=%s ProvChildSkipByName=%s（0 ⇒ 首轮纪律被破，停轮）"
                 % (dg.get("ProvChildMountSkip"), dg.get("ProvChildSkipByName")))
    # 诊断读数不强判：挂在最后一条的 detail 上，不单独造一条"永远绿"的判据。
    # ★task-18：这三条只作归因（VolSuggestQ 建议查询次数 / VolBusRel 关系登记 / VolLnkAdd 链接登记），
    #   一律不单独判绿 —— "做过这件事"不等于"做对了"，造一条常绿判据就是自欺。


def judge_mount_identity(mi, checks, full_diag=None):
    """卷身份判据（架构审计主轴）：只认 Windows 给出的真实卷身份，不认"给了个盘符"。

    三个硬证据缺一不可：
      1) AccessPaths 里出现真实 Volume GUID 路径（\\\\?\\Volume{...}\\）；
      2) FSCTL_IS_VOLUME_MOUNTED（0x900F8）在盘符设备上实测过（rc + 精确 Win32 码）；
      3) 目录枚举失败时必须有精确 Win32 码（1005 = UNRECOGNIZED_VOLUME 即"卷设备在、没人认领"）。
    另加两条反向判据：
      * 认领 rc=0 但 AccessPaths 里没有任何真实挂载点 ⇒ 红（rc=0 不代表有卷）；
      * 驱动 diag 必须报 MountVolIrp / MountVolRc（是否收到 IRP_MN_MOUNT_VOLUME 及其 NTSTATUS），缺失即红。
        读的是**挂载后**的全量 diag 快照（full_diag，见 full_diag_snapshot）：探针自带的
        `diag` 是 p4.5 读的浅表快照，那时驱动还没挂载，缺键不等于驱动没报。
    """
    mi = mi if isinstance(mi, list) else []
    checks.check(len(mi) >= 1 and all(isinstance(x, dict) for x in mi),
                 "卷身份：报告里必须有至少一组卷身份实测（缺=没测，不许当绿）",
                 "n=%d" % len(mi))
    for x in mi:
        if not isinstance(x, dict):
            continue
        nm = str(x.get("shape") or "?")
        ap = x.get("accesspaths")
        checks.check(isinstance(ap, list),
                     "卷身份[%s]：AccessPaths 原值已记录（区分「没卷」与「没读到」）" % nm,
                     "ap=%s" % (ap,))
        g = str(x.get("volume_guid") or "")
        checks.check(g.startswith("\\\\?\\Volume{") and g.rstrip("\\").endswith("}"),
                     "卷身份[%s]：Windows 给出真实 Volume GUID（\\\\?\\Volume{...}\\）——这是卷身份的硬证据，手工盘符不可替代" % nm,
                     "guid=%r" % g)
        ov = x.get("open_vol") or {}
        checks.check(isinstance(ov, dict) and isinstance(ov.get("ok"), bool) and as_int(ov.get("last"), -1) >= 0,
                     "卷身份[%s]：盘符卷设备的打开结果与精确 Win32 码已实测" % nm, "open=%s" % (ov,))
        im = x.get("is_mounted_letter") or {}
        checks.check(isinstance(im, dict) and isinstance(im.get("ok"), bool) and as_int(im.get("last"), -1) >= 0,
                     "卷身份[%s]：FSCTL_IS_VOLUME_MOUNTED 已实测（rc + 精确 Win32 码）" % nm,
                     "is_mounted=%s" % (im,))
        en = x.get("enum_letter") or {}
        # ★2026-11-08（判据审计 S3）：原来只要求 "ok" 键存在且 last>=0 —— ok 可以是字符串/False，
        #   错误码也不校验具体值，于是"说不清为什么打不开"照样能过。现在要求：
        #   ok 必须是布尔；ok=False 时 last 必须正好是 1005（UNRECOGNIZED_VOLUME）；
        #   ok=True 时 last 必须为 0。说的就是文档写的那件事。
        _en_ok = isinstance(en, dict) and isinstance(en.get("ok"), bool)
        _en_last = as_int(en.get("last"), -1) if isinstance(en, dict) else -1
        _en_code_ok = bool(_en_ok) and ((en.get("ok") is False and _en_last == 1005) or
                                        (en.get("ok") is True and _en_last == 0))
        checks.check(_en_code_ok,
                     "卷身份[%s]：根目录枚举必须落精确错误码（1005=UNRECOGNIZED_VOLUME，不许只说打不开）" % nm,
                     "enum=%s" % (en,))
        # rc=0 不等于有卷
        atts = x.get("attempts") if isinstance(x.get("attempts"), list) else []
        _rc0 = [a for a in atts if isinstance(a, dict) and as_int(a.get("rc"), -1) == 0]
        _real = [a for a in (ap or []) if isinstance(a, str) and (a.endswith(":\\") or a.startswith("\\\\?\\Volume{"))]
        checks.check(not (_rc0 and not _real),
                     "卷身份[%s]：认领 rc=0 但 AccessPaths 无任何真实挂载点 ⇒ 必须红（rc=0 不代表有卷）" % nm,
                     "rc0=%d ap=%s" % (len(_rc0), ap))
        wt = str(x.get("win32vol") or "")
        checks.check(len(wt) > 0 and not wt.startswith("ERR:"),
                     "卷身份[%s]：Win32_Volume 全表已落原文（Windows 侧到底有没有这个卷）" % nm,
                     "len=%d" % len(wt))
        miss = x.get("diag_missing")
        dg = x.get("diag") if isinstance(x.get("diag"), dict) else {}
        # ★task-3（2026-11-09）：探针快照是 p4.5 读的（驱动尚未挂载，run-142 实测只有
        #   13 个浅表键），全量快照是挂载后读的（ro.diag / rw.diag_before…，两键都在场）。
        #   证据取并集、同名键以更晚的全量读数为准；门槛不变：MountVolIrp 与
        #   MountVolRc 必须都真实在场 —— 缺一即红，且不再拿浅表快照的 diag_missing 判死。
        _merged = dict(dg)
        if isinstance(full_diag, dict):
            _merged.update(full_diag)
        _keys_ok = all(k in _merged and _merged.get(k) is not None
                       for k in ("MountVolIrp", "MountVolRc"))
        checks.check(_keys_ok,
                     "卷身份[%s]：驱动必须报 IRP_MN_MOUNT_VOLUME 收否/结果（diag MountVolIrp/MountVolRc，读挂载后全量快照）" % nm,
                     "probe_missing=%s probe_keys=%d full_keys=%d merged_keys=%d irp=%s rc=%s"
                     % (miss, len(dg), len(full_diag) if isinstance(full_diag, dict) else -1,
                        len(_merged), _merged.get("MountVolIrp"), _merged.get("MountVolRc")))


def judge_claim_probes(claim, checks):
    """A/B 对照：0x7F(MBR) 与 superfloppy 两种形状能否被 MountMgr 认领。

    判据（fail-closed）：
      * 必须有两组证据（shape 标签分别为 mbr-0x7f / superfloppy）；
      * 每组必须落三张表原文 + AccessPaths 原值 + 认领 attempts；
      * 结论三段式：A 成 ⇒ mbr-ok；A 败 B 成 ⇒ superfloppy-required；两组都败 ⇒ 红（不许猜）。
    """
    claim = claim if isinstance(claim, list) else []
    _shapes = [str(c.get("shape") or "") for c in claim if isinstance(c, dict)]
    checks.check("mbr-0x7f" in _shapes and "superfloppy" in _shapes,
                 "A/B 对照：A(MBR 0x7F) 与 B(superfloppy) 两组证据都在场",
                 "shapes=%s" % (_shapes,))
    checks.check("gpt-custom-guid" in _shapes,
                 "D 组：冻结 StFS GPT GUID 的 Win11 存储栈探针证据在场",
                 "shapes=%s" % (_shapes,))
    for c in claim:
        if not isinstance(c, dict):
            continue
        _nm = str(c.get("shape") or "?")
        _tables = [str(c.get("getdisk") or ""), str(c.get("getpart") or ""), str(c.get("getvol") or "")]
        checks.check(all(len(t) > 0 for t in _tables),
                     "A/B[%s]：Mount-DiskImage 后 Get-Disk/Get-Partition/Get-Volume 三张表原文已入报告" % _nm,
                     "lens=%s" % ([len(t) for t in _tables],))
        checks.check("accesspaths" in c and isinstance(c.get("accesspaths"), list),
                     "A/B[%s]：该分区 AccessPaths 原值已入报告（区分「没卷」与「没读到」）" % _nm,
                     "accesspaths=%s" % (c.get("accesspaths"),))
        _at = c.get("attempts")
        # ★回顾第③条：attempts=[] ⇒ 这次认领**根本没尝试**（前提没建立）⇒ 归"未测到"，
        #   不许以红的形式冒充"试过且失败"。
        if not (isinstance(_at, list) and len(_at) >= 1):
            checks.untested("A/B[%s]：负对照未生效（认领尝试列表为空 ⇒ 没打到被测对象）" % _nm,
                            "attempts=%r rc=%r" % (_at, c.get("rc")))
        else:
            checks.check(all(isinstance(a, dict) and "how" in a and "rc" in a for a in _at),
                         "A/B[%s]：认领尝试逐步留痕（rc/stdout，不许假兜底）" % _nm,
                         "attempts=%s" % (_at,))
        checks.check(isinstance(c.get("released"), bool),
                     "A/B[%s]：卸载状态已记录（失败要重试并报现场）" % _nm,
                     "released=%s err=%s" % (c.get("released"), str(c.get("release_err"))[:80]))
    _a = next((c for c in claim if isinstance(c, dict) and c.get("shape") == "mbr-0x7f"), {})
    _b = next((c for c in claim if isinstance(c, dict) and c.get("shape") == "superfloppy"), {})
    _a_ok = bool(_a.get("mounted")) and bool(_a.get("letter_open")) and bool(_a.get("enum_ok"))
    _b_ok = bool(_b.get("mounted")) and bool(_b.get("letter_open")) and bool(_b.get("enum_ok"))
    verdict = "mbr-ok" if _a_ok else ("superfloppy-required" if _b_ok else "both-failed")
    checks.check(verdict != "both-failed",
                 "A/B 结论：至少一种介质形状能被 MountMgr 认领并枚举（两种都失败=红，不许猜）",
                 "A(open=%s enum=%s via=%s) B(open=%s enum=%s via=%s) ⇒ %s" % (
                     _a.get("letter_open"), _a.get("enum_ok"), _a.get("mounted_via"),
                     _b.get("letter_open"), _b.get("enum_ok"), _b.get("mounted_via"), verdict))


def judge_oob_write(oob, checks):
    """越界写负对照（两种介质形状通用；superfloppy 下是"分区外写穿"判据的等价形式）。

    要求：真的发起过一次偏移 >= 卷大小 的写，且**如实失败**、写入字节数为 0。
    这比"事后核 sha 没变"更强：不仅没变，还必须被拒。
    """
    oob = oob if isinstance(oob, dict) else {}
    _rc = as_int(oob.get("rc"), -1)
    # ★回顾第③条：**"未测到"不许混进红里冒充"测过了"**。
    #   attempted=False 意味着这条负对照根本没打到被测对象 ⇒ 单独归"未测到"。
    if oob.get("attempted") is not True:
        checks.untested("OOB 越界写：负对照未生效（attempted=False ⇒ 没打到被测对象）",
                        "attempted=%s off=%s vol_bytes=%s err=%s"
                        % (oob.get("attempted"), oob.get("off"), oob.get("vol_bytes"),
                           str(oob.get("err"))[:120]))
        return
    checks.check(as_int(oob.get("off"), -1) > 0,
                 "OOB 越界写：确实在卷末尾之外发起过一次写（不是没做）",
                 "attempted=%s off=%s vol_bytes=%s err=%s" % (oob.get("attempted"), oob.get("off"),
                                                              oob.get("vol_bytes"), str(oob.get("err"))[:120]))
    checks.check(_rc != 0 and as_int(oob.get("bytes"), -1) == 0,
                 "OOB 越界写：被驱动/设备如实拒绝（rc≠0 且写入字节=0）",
                 "rc=%s bytes=%s err=%s" % (_rc, oob.get("bytes"), str(oob.get("err"))[:120]))


def medium_shape_label(expect):
    """介质形状标签（use_e2e 的 shape 字段名待 设计定稿；这里兼容几种候选，仅用于判据文本）。"""
    for k in ("shape", "__shape", "medium_shape", "__medium_shape"):
        v = expect.get(k) if isinstance(expect, dict) else None
        if isinstance(v, str) and v.strip():
            return v.strip().lower()
    return "unknown"


def judge_accept_fmt(fmt, checks):
    """A4 系统建卷/格式化（format.com / Format-Volume）；fail-closed。"""
    fmt = fmt if isinstance(fmt, dict) else {}
    d = fmt.get("disk") if isinstance(fmt.get("disk"), dict) else {}
    checks.check(d.get("found") is True and d.get("serial") == FMT_SERIAL,
                 "A4 磁盘：按 SerialNumber==STFSFMT 定位到目标盘（串号不匹配即红、绝不 fallback）",
                 "found=%s serial=%s err=%s" % (d.get("found"), d.get("serial"), str(d.get("err"))[:100]))
    _cim = fmt.get("disks_cim") or d.get("disks_cim")
    checks.check(len(str(d.get("getdisk_raw") or "")) > 0
                 and isinstance(_cim, list) and len(_cim) >= 1,
                 "A4 磁盘：Get-Disk 原文与 Win32_DiskDrive 交叉验证均已入报告（0 盘也要有证据）",
                 "raw_len=%s cim_n=%s" % (len(str(d.get("getdisk_raw") or "")),
                                          len(d.get("disks_cim") or []) if isinstance(d.get("disks_cim"), list) else None))
    _disks = fmt.get("disks") or d.get("disks")
    checks.check(isinstance(_disks, list) and len(_disks) >= 1
                 and all(isinstance(x, dict) and "serial" in x and "is_boot" in x for x in _disks),
                 "A4 磁盘：报告中带全部磁盘实况（serial/model/bus/is_boot/is_system），供归因",
                 "n=%s" % (len(_disks) if isinstance(_disks, list) else None,))
    checks.check(d.get("is_boot") is False and d.get("is_system") is False and d.get("bus_type") != "USB",
                 "A4 磁盘：不是系统盘/引导盘，且不是 USB 系统盘",
                 "is_boot=%s is_system=%s bus=%s" % (d.get("is_boot"), d.get("is_system"), d.get("bus_type")))
    checks.check(fmt.get("dll_copied") is True and fmt.get("dll_export_ok") is True,
                 "A4 provider：uStfs.dll 已放入 System32 且导出可用",
                 "copied=%s export=%s err=%s" % (fmt.get("dll_copied"), fmt.get("dll_export_ok"),
                                                 str(fmt.get("dll_err"))[:100]))
    checks.check(as_int(fmt.get("part_rc"), -1) == 0 and as_int(fmt.get("letter"), -1) > 0,
                 "A4 分区：Initialize-Disk MBR + New-Partition 全盘 + 分配盘符成功",
                 "part_rc=%s letter=%s err=%s" % (fmt.get("part_rc"), fmt.get("letter"), str(fmt.get("part_err"))[:100]))
    # ★task-34（过程正确性）：MsgVtOk/MsgDispN/MsgSkip 是 **format.com 进程内**的全局变量，
    #   agent 读不到；DLL 已把它们追加进 trace 末尾一行。这里从 ustfs_trace_last8 解析出来，
    #   作为"真机走的是**通知对象**路径"的唯一机器可判证据（trace 里的中文阶段名只能人看）。
    #   与"A4 格式化成功"**并列**：成功但这组不对 ⇒ 只是"碰巧成功"，不是 ABI 对。
    _tr = str(fmt.get("ustfs_trace_last8") or "")
    def _pick(pat):
        m = re.search(pat, _tr)
        return int(m.group(1)) if m else None

    _vt = _pick(r"MsgVtOk=(\d+)")
    _dn = _pick(r"MsgDispN=(\d+)")
    _sk = _pick(r"MsgSkip=(\d+)")
    fmt["msg_vtok"] = _vt
    fmt["msg_disp_n"] = _dn
    fmt["msg_skip"] = _sk
    checks.check(_vt == 1 and _dn is not None and _dn >= 1,
                 "A4 过程：真机走通知对象路径（trace 末8行 MsgVtOk=1 ∧ MsgDispN≥1；解析不到即红）",
                 "MsgVtOk=%r MsgDispN=%r MsgSkip=%r trace_last8=%s"
                 % (_vt, _dn, _sk, _tr[-200:]))
    checks.check(as_int(fmt.get("format_rc"), -1) == 0,
                 "A4 格式化：系统入口返回成功（format.com 或 Format-Volume）",
                 "how=%s rc=%s out=%s" % (fmt.get("format_how"), fmt.get("format_rc"),
                                          str(fmt.get("format_out"))[-160:]))
    checks.check(str(fmt.get("volume_fs") or "") == "StFS",
                 "A4 卷：Get-Volume 报 FileSystem == StFS", "fs=%r" % (fmt.get("volume_fs"),))
    _s1 = str(fmt.get("copy_sha_src") or "").lower()
    _s2 = str(fmt.get("copy_sha_dst") or "").lower()
    checks.check(len(_s1) == 64 and _s1 == _s2,
                 "A4 可用性：格式化后用 Shell 复制并读回 sha 一致（产物真能用）",
                 "src=%s dst=%s" % (_s1[:16], _s2[:16]))
    # ★task-22（崩溃取证）：format.com 回 0xC0000005 时，真正的答案在 trace 末行与 dump 里。
    #   这一条只判"取证在场且可读"，不判驱动对错：格式化失败却没有 trace/dump ⇒ 红（不可归因）；
    #   取证在场时把**崩溃点**按 rename-c5 给的规则翻译出来（末行是唯一判据，不猜）。
    _fmt_rc = as_int(fmt.get("format_rc"), -1)
    _tail = str(fmt.get("ustfs_trace_tail") or "").strip()
    _dmp = str(fmt.get("crashdump_path") or "")
    _dmp_n = as_int(fmt.get("crashdump_count"), 0)
    _fmt_failed = _fmt_rc != 0
    _tsearch = fmt.get("ustfs_trace_searched") or []
    _dsearch = fmt.get("crashdump_searched") or []
    if _fmt_failed:
        # ① 先判"搜索范围"：%TEMP% 不一定是调用者的（agent 走 winlogon 令牌 ⇒ format.com 的
        #   %TEMP% 常是 C:\Windows\Temp）。没记录搜过哪几处时，"没找到"就不能与"找错地方"
        #   区分 ⇒ 判红，不许写成"崩溃未产生证据"。
        checks.check(isinstance(_tsearch, list) and len(_tsearch) >= 3,
                     "A4 取证：trace 搜索范围已记录（%TEMP% / C:\\Windows\\Temp / Administrator %TEMP%）",
                     "trace_searched=%s trace_missing=%r"
                     % (_tsearch, fmt.get("ustfs_trace_missing")))
        # ② 再判"证据在场"：trace 末行或 dmp 至少一个。
        checks.check(bool(_tail) or bool(_dmp),
                     "A4 取证：格式化失败时 trace 末行或崩溃转储必须在场（缺一即不可归因）",
                     "format_rc=%s trace_tail=%r trace_lines=%s trace_at=%r dumps=%s dmp_search=%s dmp=%r wer_err=%r"
                     % (_fmt_rc, _tail, fmt.get("ustfs_trace_lines"), fmt.get("ustfs_trace_path"),
                        _dmp_n, _dsearch, _dmp, str(fmt.get("wer_err") or "")[:60]))
    if _tail:
        _low = _tail.lower()
        if "before-finished-cb" in _low:
            _where = "崩在 FINISHED 回调（uStfs.c:286-294 的 USTFS_RET/包尺寸 ABI）"
        elif "mk_format-ok" in _low or "formatex-return" in _low:
            _where = "崩在 fmifs/format.com 侧（回调 ABI 或 format.com 自身）"
        elif "mk_format-enter" in _low:
            _where = "崩在共享 mkfs（tools/d0_mkfs.c）"
        else:
            _where = "末行不在已知崩溃点集合里（不可归因，别硬套）"
        checks.check(True, "A4 取证：崩溃点判定（按 trace 末行）", "tail=%r ⇒ %s" % (_tail, _where))


def vhd_wrap(raw: bytes) -> bytes:
    """把 raw 扇区镜像包成 VHD：尾部 512 B 固定页脚（与 driver_e2e.py L233-257 同款）。"""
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
    # VHD footer UUID must be non-zero.  A zero UUID is accepted only while an
    # old VirtualBox registry entry happens to exist; after closemedium the same
    # freshly generated file is rejected as "Invalid UUID or filename".  Derive
    # a stable UUID from the raw payload so repeated runs remain reproducible,
    # while setting RFC 4122 version/variant bits for VirtualBox validation.
    uid = bytearray(hashlib.sha256(raw).digest()[:16])
    uid[6] = (uid[6] & 0x0F) | 0x40
    uid[8] = (uid[8] & 0x3F) | 0x80
    f[68:84] = uid
    struct.pack_into(">I", f, 64, 0)
    struct.pack_into(">I", f, 64, (~sum(f)) & 0xFFFFFFFF)
    struct.pack_into(">B", f, 84, 0)
    return raw + bytes(f)


def make_medium(work: Path, expect_out: Path) -> tuple:
    raw = work / "medium.img"
    cp = run([sys.executable, USE_E2E, "--emit-expect", expect_out, "--keep-medium", raw], cwd=str(REPO))
    if cp.returncode != 0:
        raise RuntimeError("tools/use_e2e.py --emit-expect 失败 rc=%d" % cp.returncode)
    if not raw.is_file() or not expect_out.is_file():
        raise RuntimeError("use_e2e 没有产出 %s / %s" % (raw, expect_out))
    data = raw.read_bytes()
    vhd = work / "medium.vhd"
    blob = vhd_wrap(data)
    vhd.write_bytes(blob)
    log("  介质 raw=%d B  vhd=%d B  raw_sha=%s" % (len(data), vhd.stat().st_size, sha256_bytes(data)))
    return vhd, {"raw_bytes": len(data), "raw_sha256": sha256_bytes(data),
                 "vhd_bytes": vhd.stat().st_size, "vhd_sha256": sha256_file(vhd),
                 "norm_sha256": norm_sha(data),
                 # ★P5：访客拿到的就是**这个 vhd 文件**（raw + 512 B 页脚）。
                 #   它算归一化 sha 的字节域与 norm_sha256(raw) 长度不同 ⇒ P5 的宿主基线必须按这份字节算。
                 "vhd_norm_sha256": norm_sha(blob)}


# ★形状判定实验（A/B 对照）B 组：superfloppy 形状。尺寸与 A 组 medium.vhd **完全相同**
#   （2048+262144+32768 = 296960 扇区 = 152 MB），只有"卷在盘上怎么摆"不同：
#   A 组 = MBR 类型 0x7F + 分区 @2048；B 组 = 无分区表、整盘即卷、卷从物理 LBA0 起。
#   同一轮里并挂两份，才能把"自定义 MBR 类型能不能被 MountMgr 认领"钉死
#   （单看 A 组无法区分"没有卷设备"与"没去分配盘符"）。
SF_SECTORS = 2048 + 262144 + 32768


def make_sf_medium(work: Path) -> Path:
    """造 B 组介质（d0_mkfs --whole-disk --no-mbr ⇒ 不写 MBR/GPT，卷从 LBA0 起）+ VHD 页脚。"""
    exe = REPO / "tools" / "build" / ("d0_mkfs.exe" if os.name == "nt" else "d0_mkfs")
    cp = run([sys.executable, str(REPO / "tools" / "build_d0_mkfs.py")], cwd=str(REPO))
    if cp.returncode != 0 or not exe.is_file():
        raise RuntimeError("build_d0_mkfs.py 失败 rc=%s exe=%s\n%s" %
                           (cp.returncode, exe, (cp.stdout + cp.stderr)[-800:]))
    raw = work / "sf.img"
    with open(raw, "wb") as f:
        # 必须**物化**（与 make_medium 同一原因）：NTFS 懒文件首触远偏移要宿主补零，
        # 会超过 STFS_SAFEPATH_IO_TIMEOUT_MS=100 ms ⇒ 格式化成半成品。
        zero = b"\0" * (8 << 20)
        left = SF_SECTORS * 512
        while left > 0:
            n = min(len(zero), left)
            f.write(zero[:n])
            left -= n
    # ★必须显式 capture：本文件的 run() **不捕获**输出（默认透到控制台），
    #   第一版漏了它 ⇒ out 恒为空 ⇒ 明明 D0_MKFS_OK 却被判"形状不可信"（2026-10-26 实测）。
    cp = run([str(exe), "--whole-disk", "--no-mbr", "--image", str(raw),
              "--count-sectors", str(SF_SECTORS), "--label", "StFS-SF"],
             cwd=str(REPO), capture_output=True, text=True, encoding="utf-8", errors="replace")
    out = (cp.stdout or "") + (cp.stderr or "")
    if cp.returncode != 0 or "D0_MKFS_OK" not in out:
        raise RuntimeError("d0_mkfs --no-mbr 失败 rc=%s\n%s" % (cp.returncode, out[-1200:]))
    if "partition-table: none" not in out:
        raise RuntimeError("d0_mkfs --no-mbr 没自述「不写分区表」⇒ 形状不可信\n%s" % out[-800:])
    blob = vhd_wrap(raw.read_bytes())
    vhd = work / "sf.vhd"
    vhd.write_bytes(blob)
    log("  B 组介质 superfloppy raw=%d B  vhd=%d B  sha=%s"
        % (raw.stat().st_size, vhd.stat().st_size, sha256_file(vhd)[:16]))
    return vhd


def make_type07_medium(work: Path) -> Path:
    """★ 判定实验 C 组：把 A 组介质的**分区类型字节**改成 0x07（IFS/NTFS 家族），其余逐字节不变。
    目的只有一个：把"Windows 是否为一个分区建卷/分盘符"这一条从"FS 内容"里隔离出来 ——
    若 0x07 有卷而 0x7F 没有，则瓶颈是**分区类型**（fs-api-design 的冻结常量），
    而不是我们的驱动或文件系统。本产物**只用于判定实验**，不进入产品路径。
    """
    src = work / "medium.img"
    dst = work / "medium07.vhd"
    data = bytearray(src.read_bytes())
    if len(data) < 512:
        raise RuntimeError("medium.img 太小：%d" % len(data))
    old = data[446 + 4]
    data[446 + 4] = 0x07
    blob = vhd_wrap(bytes(data))
    dst.write_bytes(blob)
    log("  C 组介质 type 0x%02X→0x07（仅此一字节改动）raw=%d B vhd=%d B sha=%s"
        % (old, len(data), dst.stat().st_size, sha256_file(dst)[:16]))
    return dst


def make_gpt_medium(work: Path) -> Path:
    """判定实验 D 组：冻结 StFS GPT GUID，单独交给 Win11 存储栈探针。"""
    src = REPO / "tools" / "build" / "gpt-candidate.img"
    if not src.is_file():
        # ★2026-11-08（run-59 现场）：这个候选镜像是**未入库的构建产物**，谁跑一次
        #   build_* 把它清掉，整个门禁就在 medium 准备阶段直接抛错（报错还指向"缺失"，
        #   与判据无关）。改成**缺了就现建**：d0_mkfs --table gpt 会写冻结的
        #   STFS_GPT_TYPE_GUID 分区表 + StFS 卷，正是 D 组要的形状；
        #   建不出来才 fail-closed（不静默跳过，D 组判据仍然要跑）。
        src.parent.mkdir(parents=True, exist_ok=True)
        exe = REPO / "tools" / "build" / ("d0_mkfs" + (".exe" if os.name == "nt" else ""))
        if not exe.is_file():
            subprocess.run([sys.executable, str(REPO / "tools" / "build_d0_mkfs.py")],
                           cwd=str(REPO), capture_output=True, text=True, timeout=900)
        if not exe.is_file():
            raise RuntimeError("GPT candidate missing 且 d0_mkfs 不可用：%s" % exe)
        src.write_bytes(b"\x00" * 168960000)
        cp = subprocess.run([str(exe), "--whole-disk", "--table", "gpt",
                             "--image", str(src), "--label", "STFS-GPT"],
                            cwd=str(REPO), capture_output=True, text=True, timeout=900)
        blob = (cp.stdout or "") + (cp.stderr or "")
        if cp.returncode != 0 or "D0_MKFS_OK" not in blob:
            raise RuntimeError("GPT candidate 现建失败 rc=%s\n%s" % (cp.returncode, blob[-1200:]))
        if b"EFI PART" not in src.read_bytes()[512:520]:
            raise RuntimeError("GPT candidate 现建后没有 EFI PART 签名 ⇒ 形状不可信")
        log("  D 组介质 GPT 候选原缺失，已用 d0_mkfs --table gpt 现建（%d B）" % src.stat().st_size)
    dst = work / "gpt.vhd"
    dst.write_bytes(vhd_wrap(src.read_bytes()))
    log("  D 组介质 GPT custom GUID raw=%d B vhd=%d B sha=%s" %
        (src.stat().st_size, dst.stat().st_size, sha256_file(dst)[:16]))
    return dst


def stage(work: Path, items: dict, medium: Path, agent_port: int = PORT) -> dict:
    root = work / "serve"
    root.mkdir(parents=True, exist_ok=True)
    agent_dst = root / AGENT_URL_NAME
    # The stock guest agent uses 18080 in every callback URL. Rewrite only the
    # staged copy so an occupied host port can be avoided without weakening the
    # fixed guest protocol/path or changing the checked-in agent source.
    # ★2026-11-08（致命 bug）：原来这里是 `encoding="utf-8"` 读、下面 `utf-8-sig` 写 ⇒
    #   源文件自带的 BOM 被当成普通字符保留，写入时又加一个 ⇒ 客机收到的脚本以**双 BOM**
    #   开头（ef bb bf ef bb bf），PowerShell 5.1 于是把第 1 行的 `#` 当命令执行：
    #   「无法将 "#" 项识别为 cmdlet」⇒ agent 一启动就死、请求数停住、宿主白等到超时。
    #   读时用 utf-8-sig 剥掉 BOM，写时再按 utf-8-sig 补回，结果恰好一个 BOM。
    agent_text = AGENT_SRC.read_text(encoding="utf-8-sig")
    agent_text = agent_text.replace(":18080", ":%d" % int(agent_port))
    agent_dst.write_text(agent_text, encoding="utf-8-sig", newline="\r\n")
    for n, p in items.items():
        dst = root / n
        # ★ 源就是目标时**不复制**：一次性登录凭据直接写在 serve/ui-cred.txt（它必须
        #   进 job.txt 的 sha 清单，但复制自己会撞 WinError 32 —— 2026-10-26 实测：
        #   stage 在 items 循环里连挂两轮，栈指向 copy2 却看不出是哪一个条目）。
        if dst.exists() and dst.resolve() == Path(p).resolve():
            continue
        try:
            shutil.copy2(p, dst)
        except OSError as e:
            raise SystemExit("stage: 复制条目 %s（源 %s）失败：%s" % (n, p, e)) from e
    shutil.copy2(medium, root / "medium.vhd")
    shutil.copy2(BOOT_SRC, root / "boot_e2e.cmd")    # 供基座烘焙用（不进清单）
    shutil.copy2(BAKE_SRC, root / "bake.cmd")
    lines = ["put %s %s" % (n, sha256_file(root / n)) for n in ITEM_NAMES]
    (root / "job.txt").write_text("\n".join(lines) + "\n", encoding="ascii")
    log("  清单 job.txt：")
    for ln in lines:
        log("    " + ln)
    return {n: sha256_file(root / n) for n in ITEM_NAMES}


# --------------------------------------------------------------------------------------
# 宿主侧事件账（task-16）：独立于访客 report 的持久化证据
#   为什么需要它：run135 那类轮次在 wait_post 超时/异常时直接 return 1，既没有 report.json，
#   也没有任何『宿主做了什么』的记录（kick 几次、有没有 hard reset、每个 POST 的先后版本）。
#   于是『这一轮到底被 reset 过、还是干净的』无法从证据回答 ⇒ 判绿可能建立在被硬重启过的现场上。
#   本账只增不改：guest-* 原文件照旧保留，宿主事件单独落 host-events.json，每次 POST 版本都归档。
# --------------------------------------------------------------------------------------
_MAX_POST_NAME = 96
MAX_POST_BYTES = 512 * 1024 * 1024      # 单次 POST 上限（介质 152 MB，留余量）；超限直接拒收


def safe_post_name(raw):
    """校验 POST 路径最后一段；不合格返回 None（**拒收**，不 sanitize、不截断）。

    review-1：旧实现用 re.sub 把非法字符换成 _、再截断到 96 —— 两处都会**碰撞**：
      'a b' 与 'a_b' 会落到同一个文件；两个超长名截断后也可能同名。文件名就不再是证据。
    现在只接受 ^[A-Za-z0-9][A-Za-z0-9_.-]*$ 且长度 <= 96，其余一律 400 拒收。
    """
    if not isinstance(raw, str):
        return None
    # review-6：**不 trim**。旧实现 raw.strip() 会让 " a" 与 "a" 落成同一个文件 —— 名字即证据，
    #   任何『先归一化再当文件名』的做法都会制造碰撞；首尾空白直接拒。
    n = raw
    if n != n.strip():
        return None
    if not n or len(n) > _MAX_POST_NAME:
        return None
    if not re.match(r"^[A-Za-z0-9][A-Za-z0-9_.-]*$", n):
        return None
    if ".." in n:
        return None
    return n


def should_kick(elapsed, last_kick, stalled, kicks, first_at=90.0, stall_at=90.0):
    """task-16：kick 门控（纯函数，便于离线自测）。

    规则：初次 kick 保留（elapsed >= first_at）；之后只在**确实没有新请求**（stalled >= stall_at）
    且距上次 kick 至少 stall_at 秒时再踢。

    观测事实（不是定因）：run135 的宿主日志里，kick#1 在 guest 侧两次 fire 之间送出，
    15:42:24 有 `p0.5 WMI 脱壳宿主 rc=0`、15:42:31 有新的 `boot fire src=task`，随后出现两个
    实例的 p0.5 心跳。『无条件周期 kick』与『同期出现第二个实例』在时间上重合，仅此而已——
    现有日志**不能**证明第二个实例由 kick 拉起，也不能证明两者互相干扰。
    因此这条改动的定位是**降低风险面**（不再在实验中无条件追加实例），不是修复某个已证实的缺陷。
    """
    if elapsed < first_at:
        return False
    if kicks == 0:
        return True
    if stalled < stall_at:
        return False
    return (elapsed - last_kick) >= stall_at


def build_host_events(srv, args, report_dir, started_at):
    """task-16：把宿主这一轮的**全部动作**汇成一册（与访客 report 完全独立）。"""
    stats = getattr(srv, "wait_stats", {}) or {}
    with srv.lock:
        posts = list(srv.posts_meta)
        events = list(srv.events)
        hits = list(srv.hits)
    arch_dir = getattr(srv, "archive_dir", None)
    return {
        "schema": 1,
        "kind": "host-events",
        "report_dir": str(report_dir),
        "started_at": started_at,
        "ended_at": time.strftime("%Y-%m-%d %H:%M:%S"),
        "timeout_s": getattr(args, "timeout", None),
        "no_kick": bool(getattr(args, "no_kick", False)),
        "allow_reset": bool(stats.get("allow_reset", getattr(args, "allow_reset", False))),
        "timed_out": stats.get("timed_out"),
        "elapsed": stats.get("elapsed"),
        "kicks": stats.get("kicks"),
        "kick_at": stats.get("kick_at"),
        "resets": stats.get("resets"),
        "reset_at": stats.get("reset_at"),
        "posts": posts,
        "events": events,
        "event_write_errors": list(getattr(srv, "event_errors", []) or []),
        "archive": ([p.name for p in sorted(arch_dir.glob("*"))] if arch_dir and arch_dir.is_dir() else []),
        "hits": hits,
        "guest_files": sorted(p.name for p in report_dir.glob("guest-*")
                                if p.is_file() and not p.name.endswith(".part")),
        # ★task-23：QEMU 完整 argv + 调试开关（失败轮次也必须留得下"用了什么参数"）
        "qemu": dict(getattr(srv, "qemu_evidence", {}) or {}),
    }


def write_host_events(report_dir, he):
    """原子落盘 host-events.json（临时名 + os.replace）。

    review-3：直接 write_text 会在写入中途被读到半份 JSON（尤其 finally/事件即时落盘时）；
    改用『写唯一临时名 → os.replace 换名』，读者要么看到旧整份、要么看到新整份。
    """
    p = report_dir / "host-events.json"
    tmp = report_dir / ("host-events." + os.urandom(6).hex() + ".tmp")
    tmp.write_text(json.dumps(he, ensure_ascii=False, indent=1), encoding="utf-8")
    os.replace(str(tmp), str(p))
    return p


def judge_host_events(he, checks):
    """task-16：宿主事件账判据（只增）。

    判绿前提：本轮零 hard reset。opt-in 的 system_reset 也计入 resets ⇒ 有 reset 的轮次
    无论访客报告多漂亮都不能绿（硬断电可能伪造『干净』现场）。
    字段缺失一律 fail-closed 判红（不用 .get(...,0) 那种宽松默认）。
    """
    he = he if isinstance(he, dict) else {}
    resets = he.get("resets")
    kicks = he.get("kicks")
    # review-5：bool 是 int 的子类 ⇒ isinstance(True, int) 为真。必须用 type(x) is int 才真严格。
    checks.check(type(resets) is int and resets == 0,
                 "H0 宿主事件：本轮零 hard reset（host-events.json 的 resets 必须在场且为整数 0）",
                 "resets=%r(%s) kicks=%r" % (resets, type(resets).__name__, kicks))
    checks.check(type(kicks) is int and kicks >= 0,
                 "H0 宿主事件：kick 次数在场（整数；可追溯，不参与强度判定）",
                 "kicks=%r(%s)" % (kicks, type(kicks).__name__))
    checks.check(isinstance(he.get("posts"), list) and len(he.get("posts") or []) >= 1,
                 "H0 宿主事件：POST 版本有归档记录（latest + 每次版本序号）",
                 "posts=%s" % (len(he.get("posts") or []),))
    # review-6：事件账写失败不许静默 —— 只要有一次落盘失败，本轮一律判红。
    _ewe = he.get("event_write_errors")
    checks.check(isinstance(_ewe, list) and len(_ewe) == 0,
                 "H0 宿主事件：事件账零写入失败（任何一次落盘失败都必须判红）",
                 "event_write_errors=%s" % (_ewe,))


ERROR_WRITE_PROTECT = 19        # Win32 ERROR_WRITE_PROTECT（驱动返回 STATUS_MEDIA_WRITE_PROTECTED 的映射）


RO_PROBE_NAMES = ("create_generic_write", "delete_existing", "mkdir_probe")


def judge_accept_vol(vol, checks):
    """A1 卷入口判据（accept）：必须是 MountMgr 认领的真实盘符，不是别名。

    证据链：本次介质 → Get-DiskImage.Number → Get-Partition → AccessPaths 的 Volume GUID
    → Add-PartitionAccessPath 分配盘符 → Get-Partition 回读 AccessPaths 里真的出现该盘符。
    """
    vol = vol if isinstance(vol, dict) else {}
    _guid = str(vol.get("guid") or "").upper()
    _aps = vol.get("accesspaths") or []
    _ents = vol.get("entries") or []
    checks.check(vol.get("ok") is True, "A1 卷：本次介质解析出卷（Get-DiskImage→Get-Partition）",
                 "ok=%s disk=%s parts=%s err=%s" % (vol.get("ok"), vol.get("disk_number"),
                                                    vol.get("partition_count"), vol.get("err")))
    _via = str(vol.get("mounted_via") or "")
    _real_entry = _via in ("Add-PartitionAccessPath -AccessPath", "Set-Partition -NewDriveLetter", "diskpart", "existing-accesspath")
    _atts = vol.get("attempts")
    _att_ok = (isinstance(_atts, list) and len(_atts) >= 1
               and all(isinstance(a, dict) and "how" in a and "rc" in a for a in _atts)
               and any(isinstance(a, dict) and a.get("how") == _via and as_int(a.get("rc"), -1) == 0
                       for a in _atts))
    checks.check(_att_ok,
                 "A1 卷：挂载尝试逐步留痕，且成功的 mounted_via 在 attempts 里 rc=0（不留假装存在的兜底）",
                 "via=%r attempts=%s" % (_via, _atts))
    checks.check(_guid.startswith("\\\\?\\VOLUME") or (_real_entry and vol.get("mp_in_accesspaths") is True),
                 "A1 卷：卷已由真实系统入口认领（Volume GUID，或无 GUID 时经 Add-PartitionAccessPath/diskpart 挂上并在 AccessPaths 实测可见）",
                 "guid=%r via=%r in_ap=%s" % (vol.get("guid"), _via, vol.get("mp_in_accesspaths")))
    checks.check(as_int(vol.get("set_rc"), -1) == 0 and vol.get("mp") == "S:\\",
                 "A1 卷：MountMgr 分配盘符成功（目标已有或本轮 Add-PartitionAccessPath rc=0）",
                 "set_rc=%s mp=%s err=%s" % (vol.get("set_rc"), vol.get("mp"), str(vol.get("set_err"))[:120]))
    checks.check(vol.get("mp_in_accesspaths") is True,
                 "A1 卷：Get-Partition 回读的 AccessPaths 里真的出现 S:\\（系统已挂载）",
                 "accesspaths=%s" % (_aps,))
    _tables = [str(vol.get("getdisk") or ""), str(vol.get("getpart") or ""), str(vol.get("getvol") or "")]
    checks.check(all(len(t) > 0 for t in _tables),
                 "A1 卷：Get-Disk/Get-Partition/Get-Volume 三张表原文已入报告（区分「没卷」与「没读到」）",
                 "lens=%s" % ([len(t) for t in _tables],))
    checks.check(vol.get("by_letter_ok") is True and vol.get("dir_ok") is True
                 and isinstance(_ents, list) and len(_ents) >= 1,
                 "A1 卷：盘符可打开且根目录可枚举（≥1 条）",
                 "letter_ok=%s dir_ok=%s n=%s" % (vol.get("by_letter_ok"), vol.get("dir_ok"), len(_ents)))


def judge_accept_copy(copy, checks):
    """A2 Shell 复制判据（SHFileOperation）：内容/属性/时间全等。

    时间不设任意容差：源时间戳写成整秒 UTC，要求 dst.ticks == src.ticks（严格相等）。
    """
    copy = copy if isinstance(copy, dict) else {}
    _ss = str(copy.get("sha_src") or "").lower()
    _sd = str(copy.get("sha_dst") or "").lower()
    checks.check(as_int(copy.get("rc"), -1) == 0 and copy.get("aborted") is False,
                 "A2 复制：SHFileOperation 成功且未被中止（不是 Copy-Item 冒充）",
                 "api=%s rc=%s aborted=%s err=%s" % (copy.get("api"), copy.get("rc"),
                                                     copy.get("aborted"), str(copy.get("err"))[:120]))
    checks.check(copy.get("dst_exists") is True and len(_ss) == 64 and _ss == _sd,
                 "A2 复制：目标存在且内容 sha256 与源一致",
                 "dst_exists=%s sha_src=%s sha_dst=%s" % (copy.get("dst_exists"), _ss[:16], _sd[:16]))
    _st = copy.get("src_ticks")
    _dt = copy.get("dst_ticks")
    checks.check(type(_st) is int and type(_dt) is int and _st > 0 and _st == _dt,
                 "A2 复制：写入时间戳严格相等（源为整秒 UTC，不接受任意容差）",
                 "src_ticks=%s dst_ticks=%s" % (_st, _dt))
    _sa = copy.get("src_attrs")
    _da = copy.get("dst_attrs")
    # ★2026-11-08（判据审计 S5）：原来只比 _sa == _da —— 两次 Stat 都失败时两边都是默认 0，
    #   于是 0 == 0 判绿，"没读到"被当成"一致"。现在必须两次 Stat 都 rc=0 才允许比较属性。
    _sarc = as_int(copy.get("src_stat_rc"), -1)
    _darc = as_int(copy.get("dst_stat_rc"), -1)
    checks.check(_sarc == 0 and _darc == 0 and type(_sa) is int and type(_da) is int and _sa == _da,
                 "A2 复制：属性位一致（两边的 Stat 都必须真的成功）",
                 "src_stat_rc=%s dst_stat_rc=%s src_attrs=%s dst_attrs=%s" % (_sarc, _darc, _sa, _da))


def judge_accept_props(props, checks):
    """A3 属性/容量判据（Explorer 属性页等价面：GetDiskFreeSpaceExW + 文件 basic 信息）。"""
    props = props if isinstance(props, dict) else {}
    _tot = props.get("total")
    _fa = props.get("free_avail")
    checks.check(as_int(props.get("free_rc"), -1) == 0,
                 "A3 容量：GetDiskFreeSpaceExW(盘符) 成功", "free_rc=%s" % (props.get("free_rc"),))
    checks.check(type(_tot) is int and type(_fa) is int and _tot > 0 and 0 <= _fa <= _tot,
                 "A3 容量：total>0 且 0<=free<=total", "free=%s total=%s" % (_fa, _tot))
    _s1 = props.get("copy_src_size")
    _s2 = props.get("copy_dst_size")
    checks.check(type(_s1) is int and type(_s2) is int and _s1 == _s2 and _s1 == 8192,
                 "A3 属性：GetFileAttributesExW 报告的源/目标大小一致且 == 8192",
                 "src=%s dst=%s" % (_s1, _s2))


# ---- 层①/层② 分层归因（task-14；只增判据）----------------------------------------
# 背景：卷身份此前只判层②（Get-Partition.AccessPaths / Get-Volume / 盘符），
#   ⇒ 0x7F 这条永远红，却分不清「MountMgr 压根没建卷（到达通道坏）」与
#   「MountMgr 建了卷（\\?\Volume{GUID} 已在系统枚举里），只是 Storage/分区视图不可达」。
#   层① = MountMgr 的系统级卷枚举（mountvol 列表 / Win32_Volume 的 \\?\Volume{GUID} 列）；
#   层② = 该卷在 Storage 视图里被认领（AccessPaths 里出现真实 Volume GUID）。
_VOL_GUID_RE = re.compile(
    r"\\\\\?\\Volume\{([0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12})\}")
_VOL_DRIVE_RE = re.compile(r"(?:^|\s|\\)([A-Za-z]):\\?")


def parse_volume_enum(texts):
    """从 mountvol / Win32_Volume 原文里抽 {guid(小写): set('X:')}。

    两种形态都认：mountvol 是「GUID 一行 + 缩进的挂载点行」，Win32_Volume 表是同一行
    既有盘符列又有 DeviceID。抽不到任何 GUID 时返回空表 —— 调用方据此判红（fail-closed）。
    """
    out = {}
    for t in texts:
        if not isinstance(t, str) or not t.strip():
            continue
        cur = None
        for line in t.splitlines():
            m = _VOL_GUID_RE.search(line)
            if m:
                cur = m.group(1).lower()
                out.setdefault(cur, set())
                d = _VOL_DRIVE_RE.search(line)
                if d:
                    out[cur].add(d.group(1).upper() + ":")
                continue
            if cur is not None:
                d = _VOL_DRIVE_RE.search(line)
                if d:
                    out[cur].add(d.group(1).upper() + ":")
    return out


def judge_volume_layers(report, checks):
    """层①（MountMgr 枚举）与层②（Storage 认领）并列，并给出分层归因（只增不减、fail-closed）。

    ★task-14：两条判据，缺一不可——
      ① 层① 判据：系统枚举里**能看到本卷**（按 Volume GUID 或挂载点对上），原文入证据；
      ② 分层归因：三种结论 (i) 都通 ⇒ 全链可用；(ii) 层①通层②不通 ⇒ 0x7F 结构性不可认领
         （产品决策）；(iii) 层①不通 ⇒ 挂载点/到达通道仍坏。另加 (iv) 枚举取不到 ⇒ 判红
         （「不可判」绝不算通过）。
    证据源：优先 RW 窗口（若 agent 把 mountvol/win32vol 挂到 rw.accept.vol），否则退到
    p4.5 卷身份探针（同一介质、挂载后取，RO 窗口）。用了哪个源**写进证据**，不隐去。
    """
    rep = report if isinstance(report, dict) else {}
    rw = rep.get("rw") if isinstance(rep.get("rw"), dict) else {}
    vol = ((rw.get("accept") or {}).get("vol") or {}) if isinstance(rw, dict) else {}
    if not isinstance(vol, dict):
        vol = {}
    recs = [r for r in (rep.get("mount_identity") or []) if isinstance(r, dict)]

    src = ""
    rec = None
    if isinstance(vol.get("mountvol"), str) or isinstance(vol.get("win32vol"), str):
        rec, src = vol, "RW 窗口(rw.accept.vol)"
    else:
        for r in recs:
            if isinstance(r.get("mountvol"), str) or isinstance(r.get("win32vol"), str):
                rec, src = r, "RO 窗口 p4.5 卷身份探针(shape=%s)" % (r.get("shape"),)
                break
    if rec is None:
        rec, src = vol, "缺（报告里没有任何 mountvol/Win32_Volume 原文）"

    enum = parse_volume_enum([rec.get("mountvol"), rec.get("win32vol")])
    ours = ""
    for g in (list(rec.get("guids") or []) + [rec.get("volume_guid"), rec.get("guid")]
              + list(rec.get("accesspaths") or [])):
        m = _VOL_GUID_RE.search(str(g or ""))
        if m:
            ours = m.group(1).lower()
            break
    mp = str(rec.get("mp") or ((rw.get("dos_mount") or {}).get("mp") if isinstance(rw.get("dos_mount"), dict) else "") or "").strip()
    letter = mp[:2].upper() if (len(mp) >= 2 and mp[1] == ":") else ""

    # ★task-15：工程侧已把「原文被截断」变成可观测事实（mountvol_chars / mountvol_truncated）。
    #   截断时"查无此卷"**不能**当成"确实没卷"——那是把"没读全"写成结论，所以降为不可判（仍判红）。
    _mv_chars = as_int(rec.get("mountvol_chars"), -1)
    _w32_chars = as_int(rec.get("win32vol_chars"), -1)
    _trunc = (rec.get("mountvol_truncated") is True) or (rec.get("win32vol_truncated") is True)

    l2 = bool(ours)
    # 层① 是三态：通 / 不通 / 不可判 —— 「不可判」绝不当通过（fail-closed），也绝不当成
    #   「层①不通」的结论（那会把"证据没取到"错记成"到达通道坏"，归因就跑偏了）。
    if not enum:
        state1, why1 = "unknown", "系统枚举不可得（原文里没有任何 \\\\?\\Volume{GUID}）"
    elif ours and ours in enum:
        state1, why1 = "pass", "本卷 GUID 已在枚举里"
    elif letter and any(letter in v for v in enum.values()):
        state1, why1 = "pass", "挂载点 %s 已出现在枚举里" % letter
    elif not ours and not letter:
        state1, why1 = "unknown", "枚举可得，但既无 GUID 也无挂载点可对上本卷（不可判）"
    elif _trunc:
        state1, why1 = "unknown", "枚举被截断（mountvol %s 字/win32vol %s 字），本卷未出现 ⇒ 不可判" % (
            _mv_chars if _mv_chars >= 0 else "?", _w32_chars if _w32_chars >= 0 else "?")
    else:
        state1, why1 = "fail", "本卷（GUID=%s 挂载点=%s）不在系统枚举里" % (ours or "-", letter or "-")
    l1 = (state1 == "pass")

    if state1 == "unknown":
        txt = "层① 不可判（%s）⇒ 判红，不许当通过" % (
            "系统枚举取不到" if not enum
            else ("枚举被截断，查无此卷不能当没卷" if _trunc else "枚举可得但无法把本卷对上"))
    elif l1 and l2:
        txt = "层①通 + 层②通 ⇒ 卷身份全链可用"
    elif l1:
        txt = "层①通 + 层②不通 ⇒ 0x7F 结构性不可认领（产品决策）"
    else:
        txt = "层①不通 ⇒ 挂载点/到达通道仍坏"

    _s1 = {"pass": "通", "fail": "不通", "unknown": "不可判"}[state1]
    checks.check(l1,
                 "卷身份层①：MountMgr 系统枚举里能看到本卷（mountvol / Win32_Volume 原文为证，取不到即红）",
                 "源=%s 枚举卷数=%d 本卷GUID=%s 挂载点=%s 判定=%s "
                 "mountvol=%d字(截=%s) win32vol=%d字(截=%s)"
                 % (src, len(enum), ours or "-", letter or "-", why1,
                    len(rec.get("mountvol") or ""), bool(rec.get("mountvol_truncated") is True),
                    len(rec.get("win32vol") or ""), bool(rec.get("win32vol_truncated") is True)))
    checks.check(l1 and l2, "卷身份分层归因：%s" % txt,
                 "源=%s 层①=%s 层②=%s AccessPaths=%s"
                 % (src, _s1, "通" if l2 else "不通", str(rec.get("accesspaths"))[:160]))
    # ★task-28②（criteria-rebase 表C）：上面那条**混了轴**（mountvol=轴A、Win32_Volume=层②），
    #   一条判据跨两个轴必然混乱。这里拆成两条独立判据，各自 fail-closed；旧标签保留不删。
    _mv_enum = parse_volume_enum([rec.get("mountvol")])
    _mv_hit = bool(_mv_enum) and ((ours and ours in _mv_enum) or
                                  (letter and any(letter in v for v in _mv_enum.values())))
    checks.check(_mv_hit,
                 "卷身份层①a（轴A）：mountvol 枚举里命中本卷（只读 mountvol，不掺 Win32_Volume）",
                 "mountvol卷数=%d 本卷GUID=%s 盘符=%s 截断=%s"
                 % (len(_mv_enum), ours or "-", letter or "-", bool(rec.get("mountvol_truncated") is True)))
    _w32_enum = parse_volume_enum([rec.get("win32vol")])
    _w32_hit = bool(ours and ours in _w32_enum) or (letter and any(letter in v for v in _w32_enum.values()))
    checks.check(not _w32_hit,
                 "[层②] 卷身份层①b：Win32_Volume（存储栈视图）不列本卷 —— 预期如此（0x7F 不在 IsRecognizedPartition 白名单）",
                 "win32vol卷数=%d 命中=%s（命中 ⇒ 平台真的认领了，N1 边界声明作废）"
                 % (len(_w32_enum), bool(_w32_hit)))


# ---- N1/N5：层② 平台边界的声明与反向对照（task-28；criteria-rebase 表B）----------
#: IsRecognizedPartition(ntdddisk.h) 认的 15 个 MBR 分区类型 —— 0x7F 不在表内，
#: 因此 volmgr 不会为它建 \Device\HarddiskVolumeN。这是"卷不出现"的**依据**，不是借口。
RECOGNIZED_MBR_TYPES = (0x01, 0x04, 0x06, 0x07, 0x0B, 0x0C, 0x0E, 0x11, 0x12,
                        0x14, 0x16, 0x17, 0x1B, 0x1C, 0x1E)


def _shape_mbr_type(shape):
    """从 shape 字符串（如 "mbr-0x7f"）取分区类型字节；取不到返回 None（不可判）。"""
    m = re.search(r"mbr-0[xX]([0-9a-fA-F]+)", str(shape or ""))
    try:
        return int(m.group(1), 16) if m else None
    except ValueError:
        return None


def judge_boundary_declaration(mi, claim, checks) -> None:
    """N1：层② 边界声明（三条同时成立才算"预期内"）+ N5 反向对照（防止边界变免死金牌）。"""
    recs = [r for r in (mi or []) if isinstance(r, dict)] if isinstance(mi, list) else []
    rec = next((r for r in recs if isinstance(r.get("layer1"), dict)), recs[0] if recs else {})
    l1 = rec.get("layer1") if isinstance(rec.get("layer1"), dict) else {}
    typ = _shape_mbr_type(rec.get("shape"))
    aps = [str(x) for x in (rec.get("accesspaths") or [])]
    ap_empty = bool(aps) and all((x.strip() == "") for x in aps)
    no_guid = rec.get("has_guid") is not True
    getvol = str(rec.get("getvol") or "")
    # 轴A（MountMgr 卷名）与轴C（盘符可开且被认作已挂载）—— N1 的关键免责前提
    axis_a = (l1.get("guid_open_ok") is True
              and as_int_strict(l1.get("query_points_rc")) == 0
              and bool(l1.get("query_points_guid")))
    axis_c = (l1.get("dos_open_ok") is True and l1.get("fsctl_mounted_ok") is True)
    axis_known = (isinstance(l1.get("guid_open_ok"), bool) and isinstance(l1.get("dos_open_ok"), bool))
    _why = []
    # ★task-39：如果层② **真的认出了本卷**（有 GUID / AccessPaths 里挂着真挂载点），
    #   那"边界声明"就不适用了 —— 这是更好的结局，不该因为"它没按边界表现"而判红。
    _really_visible = (rec.get("has_guid") is True
                       or any(re.match(r"^\\\\\?\\Volume\{", x) for x in aps)
                       or any(re.match(r"^[A-Z]:", x) for x in aps))
    if _really_visible:
        checks.check(True,
                     "[层②边界] 本卷不期望出现在 AccessPaths/Get-Volume（平台边界声明；依据 IsRecognizedPartition 15 类白名单，0x7F 不在内）",
                     "不适用：层② 已经认出本卷（AccessPaths=%s）⇒ 无需边界声明" % (aps,))
        _why = None
    if _why is None:
        return
    if typ is None:
        _why.append("分区类型未记录（不可判）")
    elif typ != 0x7F:
        # ★task-29（决策反转）：产品默认已改为 0x07（PARTITION_IFS），0x7F 降为显式私有/测试选项。
        #   「层② 边界声明」只在**未分配类型 0x7F** 上成立；0x07 下不出卷就是真故障（见 N5）。
        _why.append("分区类型 0x%02X 不是未分配类型 0x7F ⇒ 不适用边界声明" % typ)
    elif typ in RECOGNIZED_MBR_TYPES:
        _why.append("类型 0x%02X 在官方识别表内 ⇒ 不该无卷（这是真故障，不是边界）" % typ)
    if not ap_empty:
        _why.append("AccessPaths 非空 %s" % (aps,))
    if not no_guid:
        _why.append("已有 Volume GUID（层② 真的认领了）")
    if not getvol:
        _why.append("Get-Volume 原文缺失（不可判）")
    if not axis_known:
        _why.append("轴A/轴C 证据缺失（不可判）")
    elif not (axis_a or axis_c):
        _why.append("轴A 与轴C 都没通 ⇒ **不是边界，是没做到**")
    checks.check(not _why,
                 "[层②边界] 本卷不期望出现在 AccessPaths/Get-Volume（平台边界声明；依据 IsRecognizedPartition 15 类白名单，0x7F 不在内）",
                 ("成立：type=0x%s ∉ 白名单 ∧ AccessPaths=空 ∧ 无 GUID ∧ 轴A=%s 轴C=%s"
                  % (("%02X" % typ) if typ is not None else "?", "通" if axis_a else "未通",
                     "通" if axis_c else "未通")) if not _why else ("不成立：" + "；".join(_why)))
    # N5 反向对照：**类型被识别**的介质（A/B 探针里的 mbr-0x07）必须真的出生卷；
    #   否则说明"边界"被当成了万能借口 —— 同一套判据在类型正常的介质上必须能判红/判绿。
    # N5 只在**这一轮真的采了 claim 证据**时判（纯判定器单测不该被它牵连）。
    if claim is None:
        return
    crecs = [c for c in (claim or []) if isinstance(c, dict)] if isinstance(claim, list) else []
    pos = [c for c in crecs if _shape_mbr_type(c.get("shape")) in RECOGNIZED_MBR_TYPES]
    if not pos:
        checks.check(False,
                     "[反向] 存在「类型被识别」的对照介质（mbr-0x07）—— 没阳性样本时本判据不许凭空成立",
                     "claim 里的 shape=%s" % [c.get("shape") for c in crecs])
    else:
        bad = []
        for c in pos:
            gs = [str(x) for x in (c.get("accesspaths") or [])]
            if not any(re.match(r"^\\\\\?\\Volume\{", x) for x in gs) and c.get("has_guid") is not True:
                bad.append("%s: accesspaths=%s has_guid=%s" % (c.get("shape"), gs[:2], c.get("has_guid")))
        checks.check(not bad,
                     "[反向] 类型被识别的介质上，层② 必须真的出生卷（否则「边界」是免死金牌）",
                     ("阳性样本 %d 个全部出生卷" % len(pos)) if not bad else ("未出生：" + "；".join(bad)))


def judge_recognized_shape_volume(claim, checks) -> None:
    """★task-29：`mbr-0x07`（PARTITION_IFS，产品默认）下**必须**真的出生卷。

    这是「系统正常认出我们」的直接证据：\\??\\Volume{GUID} 出现在 AccessPaths、且
    Get-Volume 里能看到该卷。类型被识别却仍无卷 ⇒ 真故障（N5 的同一条逻辑，此处是正样本判据）。
    fail-closed：没有 0x07 样本、或缺 AccessPaths/Get-Volume 原文 ⇒ 红（不许当"没这个问题"）。
    """
    recs = [c for c in (claim or []) if isinstance(c, dict)] if isinstance(claim, list) else []
    pos = [c for c in recs if _shape_mbr_type(c.get("shape")) == 0x07]
    if not pos:
        checks.check(False,
                     "轴② 正样本：存在 mbr-0x07（PARTITION_IFS）形状的探针证据",
                     "claim 里的 shape=%s（缺正样本 ⇒ 无法证明系统能认出本卷）"
                     % [c.get("shape") for c in recs])
        return
    bad = []
    for c in pos:
        aps = [str(x) for x in (c.get("accesspaths") or [])]
        has_guid = any(re.match(r"^\\\\\?\\Volume\{", x) for x in aps) or c.get("has_guid") is True
        getvol = str(c.get("getvol") or "")
        if not has_guid:
            bad.append("accesspaths 无 \\??\\Volume{GUID}（%s）" % (aps[:2],))
        if not getvol.strip():
            bad.append("Get-Volume 原文缺失（不可判）")
    checks.check(not bad,
                 "轴② 正样本：mbr-0x07 下必须出现 \\??\\Volume{GUID} 且 Get-Volume 有卷（系统正常认出我们）",
                 ("阳性样本 %d 个全部出生卷" % len(pos)) if not bad else ("失败：" + "；".join(bad)))


def judge_accept_ro(ro, checks):
    """A5 负例：RO 卷上真实 Shell 复制必须失败（写入保护），且源/介质零变化。

    目的地不存在本身不算证据 —— 必须真的发起 SHFileOperation 并拿到错误/中止。
    """
    ro = ro if isinstance(ro, dict) else {}
    cp = ro.get("copy") if isinstance(ro.get("copy"), dict) else {}
    # ★回顾第③条：卷都没解析出来（volume-not-resolved）时，这条负对照根本没建立前提
    #   ⇒ 归"未测到"，不许冒充"测过了且失败"。
    if "volume-not-resolved" in str(cp.get("err") or "") or "volume-not-resolved" in str(ro.get("err") or ""):
        checks.untested("A5 RO：负对照未生效（写保护卷未解析出来）",
                        "copy.err=%r ro.err=%r" % (str(cp.get("err"))[:120], str(ro.get("err"))[:120]))
        return
    _rc = as_int(cp.get("rc"), -1)
    _ab = cp.get("aborted")
    _sb = str(cp.get("sha_src_before") or "").lower()
    _sa2 = str(cp.get("sha_src_after") or "").lower()
    checks.check(cp.get("dst_exists") is False,
                 "A5 RO：写保护卷上没有出现目标文件", "dst_exists=%s" % (cp.get("dst_exists"),))
    checks.check(len(_sb) == 64 and _sb == _sa2,
                 "A5 RO：源文件 sha 前后一致（RO 窗口零写）", "before=%s after=%s" % (_sb[:16], _sa2[:16]))
    # SHFileOperationW may return rc=0 while fAnyOperationsAborted=TRUE when
    # the Shell worker reports the filesystem write-protect failure asynchronously.
    # Either observable is a real attempted failure; accepting the aborted flag
    # does not turn the copy into success and keeps the evidence truthful.
    # ★task-12（假绿修）：旧式 `_rc != 0 or _ab is True` 会把 **rc=-1（这次调用压根没做成）**
    #   判绿 —— 假绿比红更危险：红至少归因正确，假绿把"没做"记成"已证实被拒"。
    #   rc=-1 是 agent 的占位码（3653-3677：卷解析失败/抛错时只写占位记录），且**占位记录里
    #   api 仍是 'SHFileOperationW'** ⇒ api 字段本身证明不了"真调用过"；真证据是 rc 与双 sha。
    #   只认三类：① rc==19（ERROR_WRITE_PROTECT 真值）② aborted=True 且证据完整（Shell 异步中止）
    #   ③ 真调用且拿到非 -1 的具体错误码（确实失败了；"原因是不是写保护"由下一条判据管）。
    #   前置护栏：api 非空占位、双 sha 完整、rc≠-1 —— 任一不满足即红。
    _sha_ok = len(_sb) == 64 and _sb == _sa2
    _called = isinstance(cp.get("api"), str) and cp.get("api").strip() != ""
    checks.check(_called and _sha_ok and _rc != -1 and
                 (_rc == ERROR_WRITE_PROTECT or (_ab is True and _sha_ok) or _rc != 0),
                 "A5 RO：Shell 复制真的失败（rc≠0 且证据完整：rc==19 / aborted=True+双 sha / 真调用非 -1）",
                 "api=%s rc=%s aborted=%s sha_ok=%s err=%s" % (
                     cp.get("api"), _rc, _ab, _sha_ok, str(cp.get("err"))[:120]))
    checks.check(_rc == ERROR_WRITE_PROTECT or _ab is True,
                 "A5 RO：失败原因是写入保护（rc=19 ERROR_WRITE_PROTECT 或 Shell 报告操作被中止）",
                 "rc=%s aborted=%s" % (_rc, _ab))


def judge_accept_shellns(ns, checks):
    """A2b：Shell.Application 名字空间枚举（与 Explorer 同一 COM 面）。"""
    ns = ns if isinstance(ns, dict) else {}
    _names = ns.get("names") or []
    _cnt = ns.get("count")
    checks.check(ns.get("ok") is True and isinstance(_names, list) and "acc_dst.bin" in _names,
                 "A2b Shell：NameSpace('S:\\') 枚举成功且含 A2 复制出的 acc_dst.bin",
                 "ok=%s count=%s names=%s err=%s" % (ns.get("ok"), _cnt, _names[:6], str(ns.get("err"))[:100]))
    _ds = ns.get("detail_size")
    checks.check(type(_ds) is int and _ds == 8192,
                 "A2b Shell：GetDetailsOf 报的大小 == 8192（与真实文件一致）", "detail_size=%s" % (_ds,))
    _mod = str(ns.get("modified") or "").strip()
    checks.check(bool(_mod), "A2b Shell：GetDetailsOf 报的修改时间非空（可展示）", "modified=%r" % _mod)


def parse_local_file_url(loc):
    """把 Shell 的 LocationURL 解析成本地盘符前缀（"S:"）；返回 (前缀, 理由)。

    接受：file:///S:/... 、file:///S: 、S:/ ... 、原生盘符前缀（大小写无关）
    拒绝：UNC（file://server/share）、非 file scheme（http: 等）、其它盘符
    """
    raw = str(loc or "").strip()
    if not raw:
        return None, "empty"
    low = raw.lower()
    if low.startswith("file:"):
        rest = raw[5:]
        if rest.startswith("///"):
            rest = rest[3:]
        elif rest.startswith("//"):
            return None, "unc"
        else:
            rest = rest.lstrip("/")
        if len(rest) >= 2 and rest[1] == ":":
            return rest[:2].upper(), "file-url"
        return None, "no-drive"
    if len(raw) >= 2 and raw[1] == ":":
        return raw[:2].upper(), "native"
    return None, "not-local"


def judge_accept_ui(ui, checks):
    """A4/UI：真实 Explorer 窗口证据（API 不能冒充 UI）。

    要求：helper 报告的 explorer PID 属于**控制台会话**、窗口可见、矩形与屏幕有交集、
    LocationURL 指向 S:\；console_session 必须是真实值（WTSGetActiveConsoleSessionId）。
    """
    ui = ui if isinstance(ui, dict) else {}
    _ses = ui.get("session")
    _con = ui.get("console_session")
    _rect = ui.get("rect") or []
    _scr = ui.get("screen") or []
    _loc = str(ui.get("location") or "").upper()
    checks.check(type(_con) is int and _con >= 0,
                 "UI：拿到真实控制台会话号（WTSGetActiveConsoleSessionId）",
                 "console_session=%s err=%s" % (_con, str(ui.get("error"))[:120]))
    checks.check(ui.get("ok") is True and type(ui.get("hwnd")) is int and ui.get("hwnd", 0) > 0,
                 "UI：helper 找到真实 Explorer 窗口（HWND>0）",
                 "ok=%s hwnd=%s how=%s err=%s" % (ui.get("ok"), ui.get("hwnd"),
                                                  ui.get("how"), str(ui.get("error"))[:120]))
    # ★task-12（假绿修）：`type is int and _ses == _con` 会让 **-1 == -1** 通过 ——
    #   两侧都是"未观测"哨兵（dev-fast 跳过 UI 登录时 helper 与 WTSGetActiveConsoleSessionId
    #   各自报 -1），它们一致的是"都没测到"，不是"同一个会话"。下限必须先钉住：两侧都 ≥0 且相等。
    #   注意：dev-fast 下本判据**必然**未观测 ⇒ 修完后它应当红（正确行为，不许为让它绿而放宽）。
    checks.check(type(_ses) is int and type(_con) is int and _ses >= 0 and _con >= 0 and _ses == _con,
                 "UI：窗口进程属于控制台会话（helper 报告 session == console_session，两侧都必须 ≥0）",
                 "session=%s console=%s pid=%s" % (_ses, _con, ui.get("explorer_pid")))
    checks.check(ui.get("visible") is True, "UI：窗口 IsWindowVisible 为真", "visible=%s" % (ui.get("visible"),))
    _ok_rect = (isinstance(_rect, list) and len(_rect) == 4
                and all(isinstance(v, int) for v in _rect)
                and _rect[2] > _rect[0] and _rect[3] > _rect[1]
                and isinstance(_scr, list) and len(_scr) == 2 and _scr[0] > 0 and _scr[1] > 0
                and _rect[0] < _scr[0] and _rect[1] < _scr[1] and _rect[2] > 0 and _rect[3] > 0)
    checks.check(_ok_rect, "UI：窗口矩形非零且与屏幕有交集",
                 "rect=%s screen=%s" % (_rect, _scr))
    # task-27：LocationURL 可能是 file:///S:/...（真实 Shell URL）或 S:\；按 URL 解析，
    #   不能 startswith("S:")（会误拒 file:///S:/），也不能放过 UNC（file://host/share）。
    _drive_target, _url_reason = parse_local_file_url(ui.get("location"))
    checks.check(_drive_target == "S:", "UI：窗口 LocationURL 指向本卷 S:（按 file URL 解析，不接受 UNC/伪前缀）",
                 "location=%r reason=%s" % (ui.get("location"), _url_reason))
    # task-27：UI 必须是"登录用户 + 同会话 + Default 输入桌面 + explorer.exe"，SYSTEM 窗口不算。
    checks.check(bool(ui.get("user")) and ui.get("same_user") is True,
                 "UI：窗口由登录用户与其同用户 helper 共同确认（不接受 SYSTEM/随机用户冒充）",
                 "user=%r helper_user=%r same=%s" % (ui.get("user"), ui.get("helper_user"), ui.get("same_user")))
    checks.check(str(ui.get("input_desktop") or "").lower() == "default",
                 "UI：窗口在输入桌面 Default（不是别的桌面）", "desktop=%r" % (ui.get("input_desktop"),))
    checks.check(str(ui.get("exe") or "").lower().endswith("explorer"),
                 "UI：窗口进程是 explorer.exe", "exe=%r" % (ui.get("exe"),))


def judge_ro_probes(probes, checks):
    """RO 三探针的**集合级**判据（★audit-2）。

    只 `len(probes) >= 3` 会被「三条同名的 create」冒充成三探针齐全；这里要求：
      * probes 必须是 list（dict/None/其它一律红）；
      * 每个元素必须是 dict（非 dict 红）；
      * 名字集合**精确等于** RO_PROBE_NAMES，且每个名字**恰好一次**（重复/未知/缺失都红）。
    集合通过后再逐条走 judge_ro_probe 的四条件。
    """
    _is_list = isinstance(probes, list)
    _items = probes if _is_list else []
    _names = []
    _nondict = 0
    for _p in _items:
        if isinstance(_p, dict):
            _nm = _p.get("name")
            _names.append(_nm if isinstance(_nm, str) else None)
        else:
            _nondict += 1
    _seen = {}
    for _nm in _names:
        if isinstance(_nm, str):
            _seen[_nm] = _seen.get(_nm, 0) + 1
    _missing = [n for n in RO_PROBE_NAMES if _seen.get(n, 0) == 0]
    _dup = sorted([n for n, c in _seen.items() if c > 1])
    _unknown = sorted([n for n in _seen if n not in RO_PROBE_NAMES])
    checks.check(_is_list and _nondict == 0 and not _missing and not _dup and not _unknown
                 and len(_names) == len(RO_PROBE_NAMES),
                 "C1 RO：三探针名字集合精确 = create_generic_write/delete_existing/mkdir_probe（各恰好一次）",
                 "is_list=%s n=%s non_dict=%s missing=%s dup=%s unknown=%s" % (
                     _is_list, len(_items), _nondict, _missing, _dup, _unknown))
    for _p in _items:
        judge_ro_probe(_p, checks)


def judge_ro_probe(pb, checks):
    """单个 RO 写意图探针的 fail-closed 判据（★audit-1）。

    为什么不能只看 HRESULT：如果 PowerShell 在 P/Invoke 之前/之后就抛异常，catch 里记的是
    `err`，而 hr 可能是缺省/伪造值 —— 那样「被拒写」只是脚本自己报错，**根本没进驱动**。
    四条必须同时成立：
      ① ok 必须是 False（探针没有成功）；
      ② err 必须为空（没有异常）；
      ③ Win32 真值 last == 19（ERROR_WRITE_PROTECT）；
      ④ hr == 0x80070013（由 19 映射）。
    缺字段一律判红（as_int 的缺省值故意取不可能相等的哨兵）。
    """
    pb = pb if isinstance(pb, dict) else {}
    _name = pb.get("name") or "?"
    _err = str(pb.get("err") or "").strip()
    _last = as_int(pb.get("last"), -99)
    _hr = as_int(pb.get("hr"), 0)
    checks.check(pb.get("ok") is False,
                 "C1 RO：探针 %s 未被误判成功（ok 必须为 False）" % _name,
                 "ok=%s" % (pb.get("ok"),))
    checks.check(not _err,
                 "C1 RO：探针 %s 没有异常（err 必须为空 —— 否则「拒写」可能只是脚本抛错）" % _name,
                 "err=%s" % (_err[:160],))
    checks.check(_last == ERROR_WRITE_PROTECT,
                 "C1 RO：探针 %s 的 Win32 真值 == 19（ERROR_WRITE_PROTECT）" % _name,
                 "last=%s" % (pb.get("last"),))
    checks.check(_hr == HR_WRITE_PROTECTED,
                 "C1 RO：探针 %s 的 HRESULT == 0x80070013" % _name,
                 "hr=%s" % (pb.get("hr"),))


def judge_teardown(stop_info, vq, final_events_ok, keep_vm, checks):
    """收口判据（★host-3）：返回 0 之前必须先证明收口本身是干净的。

    三颗牙 —— 任何一条不成立，本轮一律不得判绿（整理/退出阶段的失败不能被"前面的判据都绿"掩盖）：
      ① HTTP 服务 drain 完成（在飞请求清零）；
      ② VM 确认退出（kill 之后也必须 wait 确认；--keep-vm 显式保留时按通过处理并注明）；
      ③ 最终事件账写入成功（close_events 的返回值，不是"没抛异常"）。
    """
    stop_info = stop_info if isinstance(stop_info, dict) else {}
    vq = vq if isinstance(vq, dict) else {}
    # ★b4：只看 drained 是 fail-open —— shutdown/server_close 抛异常时 drained 仍可能为 True。
    #   同一条判据再要求 stop.errors 是空列表（不是缺失、不是 None）。
    #   注意：**不要**对 vq.errors 施加同样限制 —— 访客自己关机时 HMP quit 常被拒（errors 非空），
    #   但进程确实已退出（exited=True）就是正常，那条判据只看 exited。
    _serrs = stop_info.get("errors")
    checks.check(stop_info.get("drained") is True and isinstance(_serrs, list) and len(_serrs) == 0,
                 "H0 收口：HTTP 服务已 drain（在飞请求清零 ∧ stop.errors 为空）",
                 "drained=%s active=%s errs=%s" % (stop_info.get("drained"),
                                                   stop_info.get("active_at_exit"),
                                                   _serrs))
    if keep_vm:
        checks.check(True, "H0 收口：VM 保留（--keep-vm，本轮不判定退出）")
    else:
        checks.check(vq.get("exited") is True,
                     "H0 收口：VM 已确认退出（kill 后也 wait 过）",
                     "how=%s exited=%s rc=%s errs=%s" % (vq.get("how"), vq.get("exited"),
                                                          vq.get("wait_rc"), vq.get("errors")))
    checks.check(final_events_ok is True,
                 "H0 收口：最终事件账写入成功（close_events 返回 True）",
                 "final_events_ok=%s" % (final_events_ok,))


def finalize_post(report_dir, archive_dir, name, tmp_path, seq):
    """task-16：把本次 POST 的 .part 归档为 archive/<seq>-<name>，并把 guest-<name> 指到它。

    review-1/6 三条硬约束：
      ① **latest 永不原地写**：本函数从不 open(dst, 'w')，只用『新链接临时名 + os.replace』换名，
         所以归档 inode 的内容不可能被后来的上传改掉；
      ② **不出现读空窗**：旧实现 unlink→link 之间 dst 不存在，读侧会读到『文件消失』；
         os.replace 是原子换名，读者要么旧整份、要么新整份；
      ③ 硬链接只让 **latest 与『最新那一份归档』**共享同一份数据；每次重试上传都会新增一个独立
         归档 inode（152 MB 介质按次占盘 —— 已与 维护者 确认：证据完整优先，不做只留最新版）。
    返回 (arch_path, bytes)。
    """
    archive_dir.mkdir(parents=True, exist_ok=True)
    arch = archive_dir / ("%04d-%s" % (seq, name))
    os.replace(str(tmp_path), str(arch))          # 归档已持有独立 inode，任何人后续写 dst 都伤不到它
    dst = report_dir / ("guest-" + name)
    link_tmp = report_dir / ("link." + os.urandom(8).hex() + ".tmp")
    try:
        os.link(str(arch), str(link_tmp))
    except OSError:
        shutil.copy2(str(arch), str(link_tmp))
    os.replace(str(link_tmp), str(dst))          # 原子换名：dst 从不出现『不存在』的瞬间
    return arch, dst.stat().st_size


class StageServer:
    """静态服务 + 上报落盘：GET 取件；POST /report/<name> 边收边落盘（介质上传可能上百 MB）。"""

    def __init__(self, root: Path, report_dir: Path) -> None:
        self.root = root.resolve()
        self.report_dir = report_dir
        self.hits = []
        self.health_hits = 0   # vbox 心跳探针计数（不进 hits，避免污染宿主事件账）
        self.posts = {}          # name -> 落盘字节数（报告正文从文件读，避免大件进内存）
        # ★task-16：POST 版本归档 + 事件账（latest 保持原语义，归档只增不改）
        self.posts_meta = []     # [{seq,name,bytes,archive,at}] 每次 POST 一条，永不覆盖
        self.events = []         # [{at,kind,...}] 宿主时间线（kick/reset/post/reject）
        self.archive_dir = report_dir / "archive"
        self._seq = 0
        # review-3：wait_post 边跑边更新这里（wait_stats 与它同一对象）⇒ 异常/finally 也能看到已发生的动作
        self.live = {"kicks": 0, "resets": 0, "kick_at": [], "reset_at": [],
                     "timed_out": None, "elapsed": 0.0, "allow_reset": False}
        self.lock = threading.Lock()
        # review-6：事件账要**独立的写锁**（覆盖『取快照 + 写文件』整个序列）。
        #   用 self.lock 做不到：它只包内存结构，跨调用串行会递归死锁；而快照在内、写在外，
        #   会让较旧的快照后写、覆盖掉更新的账。
        self._ewlock = threading.RLock()
        self.event_errors = []      # 落盘失败（不静默：进 host-events，judge 见非空即红）
        self.events_closed = False  # 收口后禁止再写 live 账（防迟到快照覆盖最终报告）
        self._stopped = False
        self._started = False       # 未 start() 就 stop() 时不能调 shutdown()（会永久阻塞）
        self.stop_info = {"drained": False, "active_at_exit": None, "errors": []}
        self.final_write_ok = False
        self._active = 0            # 在飞请求计数（drain 用；不依赖 CPython 私有 _threads）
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
                # ★VBox：vbox_hotplug.wait_url 需要一个"宿主活着"的探针；只回 ok，不进 hits
                #   （hits 是宿主事件账的输入，混进健康探针会污染 H1 的取件计数）。
                if rel in ("drv-e2e/health", "health", "_health"):
                    with outer.lock:
                        outer.health_hits += 1
                    self._send(200, b'{"ok":true}', "application/json")
                    return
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
                size = rp.stat().st_size
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(size))
                self.end_headers()
                with open(rp, "rb") as f:          # 流式：152 MB 级介质不整份进内存
                    while True:
                        chunk = f.read(1 << 20)
                        if not chunk:
                            break
                        self.wfile.write(chunk)
                with outer.lock:
                    outer.hits.append("GET /%s (%d B)" % (rel, size))

            def _enter(self):
                with outer.lock:
                    outer._active += 1

            def _leave(self):
                with outer.lock:
                    outer._active -= 1

            def _post_impl(self):
                raw_path = self.path.split("?", 1)[0]
                raw = raw_path.rsplit("/", 1)[-1]
                name = safe_post_name(raw)

                def reject(code, reason, extra=None):
                    # review-6：拒收必须**断连**。请求体可能一个字都没读，HTTP/1.1 复用连接会让
                    #   下一个请求从残留 body 开始解析（服务端多线程下尤其危险）。
                    self.close_connection = True
                    with outer.lock:
                        ev = {"at": time.time(), "kind": "post-rejected", "reason": reason,
                              "raw": (raw_path or "")[:120]}
                        if extra:
                            ev.update(extra)
                        outer.events.append(ev)
                    outer.persist_events("reject:" + reason)
                    self._send(code, reason.encode("ascii", "replace"), "text/plain")

                if name is None or ".." in raw_path or "%2e" in raw_path.lower():
                    reject(400, "bad name")
                    return
                # Content-Length 必须**恰好一个** header、纯 ASCII 十进制、非负；并拒绝 TE。
                #   旧实现用 headers.get() 只取第一个 ⇒ 重复头可被走私（前后端口径不一致）。
                if self.headers.get_all("Transfer-Encoding"):
                    reject(411, "te not allowed")
                    return
                vals = self.headers.get_all("Content-Length") or []
                if len(vals) != 1:
                    reject(411, "bad length count", {"count": len(vals)})
                    return
                cl = (vals[0] or "")
                if not re.match(r"^[0-9]{1,18}$", cl):
                    reject(400, "bad length", {"declared": cl[:40]})
                    return
                n = int(cl)
                if n <= 0 or n > MAX_POST_BYTES:
                    reject(400, "bad length range", {"declared": n})
                    return
                tmp = outer.report_dir / ("guest-" + name + "." + os.urandom(8).hex() + ".part")
                left = n
                try:
                    with open(tmp, "wb") as f:
                        while left > 0:
                            chunk = self.rfile.read(min(left, 1 << 20))
                            if not chunk:
                                break
                            f.write(chunk)
                            left -= len(chunk)
                except OSError:
                    try:
                        tmp.unlink()
                    except OSError:
                        pass
                    reject(500, "write failed")
                    return
                if left != 0:
                    got_partial = tmp.stat().st_size if tmp.exists() else -1
                    try:
                        tmp.unlink()
                    except OSError:
                        pass
                    reject(400, "truncated", {"declared": n, "got": got_partial})
                    return
                got = tmp.stat().st_size
                stage_txt = ""
                if "hb-stage" in name:
                    try:
                        stage_txt = tmp.read_text(encoding="utf-8", errors="replace").strip()[:200]
                    except OSError:
                        stage_txt = ""
                with outer.lock:
                    outer._seq += 1
                    seq = outer._seq
                    arch, got = finalize_post(outer.report_dir, outer.archive_dir, name, tmp, seq)
                    outer.posts[name] = got
                    outer.posts_meta.append({"seq": seq, "name": name, "bytes": got,
                                             "archive": arch.name,
                                             "at": time.strftime("%Y-%m-%d %H:%M:%S")})
                    outer.hits.append("POST /%s (%d B 收到 %d B) %s" % (name, n, got, stage_txt))
                if stage_txt:
                    log("  [guest-stage] %s" % stage_txt)
                    outer.events.append({"at": time.time(), "kind": "post", "name": name,
                                         "seq": seq, "bytes": got})
                outer.persist_events("post:" + name)
                self._send(200, b"ok", "text/plain")

            def do_POST(self):                # noqa: N802
                self._enter()
                try:
                    self._post_impl()
                except Exception as _e:
                    with outer.lock:
                        outer.events.append({"at": time.time(), "kind": "post-error",
                                             "err": "%s: %s" % (type(_e).__name__, _e)})
                    outer.persist_events("post-error")
                    raise
                finally:
                    self._leave()
        self.httpd = http.server.ThreadingHTTPServer(("0.0.0.0", PORT), H)
        self.httpd.daemon_threads = True
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def persist_events(self, why: str = "") -> None:
        """事件即时、原子、**串行**落盘（review-3 + review-6）。

        review-6 的关键点：
          ① 用独立的 self._ewlock 包住『取快照 → 写文件』**整个序列**。若像旧实现那样在
             self.lock 内取快照、锁外写，两个并发 HTTP 线程可以让较旧的快照后写、把新账覆盖掉；
          ② 写失败**不静默**：记进 self.event_errors，最终 host-events 里非空 ⇒ judge 判红；
          ③ 收口（close_events）之后不再写，避免迟到的 live 账覆盖最终报告。
        """
        with self._ewlock:
            if self.events_closed:
                return
            with self.lock:
                doc = {"schema": 1, "kind": "host-events-live",
                       "updated_at": time.strftime("%Y-%m-%d %H:%M:%S"), "why": why}
                for k in ("timed_out", "elapsed", "kicks", "kick_at", "resets", "reset_at",
                          "allow_reset"):
                    doc[k] = self.live.get(k)
                doc["events"] = list(self.events)
                doc["posts"] = list(self.posts_meta)
                doc["event_write_errors"] = list(self.event_errors)
                doc["archive"] = ([p.name for p in sorted(self.archive_dir.glob("*"))]
                                  if self.archive_dir.is_dir() else [])
            try:
                write_host_events(self.report_dir, doc)
            except Exception as _e:      # 不能只接 OSError：序列化失败同样要留痕
                with self.lock:
                    self.event_errors.append("%s: %s" % (type(_e).__name__, _e))
                log("  …[红] 事件账写入失败（已记录，judge 将判红）：%s" % _e)

    def close_events(self, final_doc=None) -> bool:
        """收口：置 closed（之后 persist_events 直接返回），可选写最终账；返回是否写成功。

        必须在 srv.stop()（drain 完在飞请求）之后调用，才能保证『最后一次写』是最终报告本体。
        ★host-3：写失败不再吞掉 —— 返回 False 且记进 event_errors，由 judge_teardown 判红。
        """
        with self._ewlock:
            self.events_closed = True
            if final_doc is None:
                return True
            try:
                write_host_events(self.report_dir, final_doc)
                self.final_write_ok = True
                return True
            except Exception as _e:
                self.final_write_ok = False
                with self.lock:
                    self.event_errors.append("final-write: %s: %s" % (type(_e).__name__, _e))
                log("  …[红] 最终事件账写入失败：%s" % _e)
                return False

    def start(self) -> None:
        self._started = True
        self.thread.start()

    def stop(self, drain_timeout: float = 10.0) -> dict:
        """停服务并 **drain** 在飞请求（review-6）；返回结构化结论（★host-3）。

        daemon_threads=True 时 server_close() 不会 join 在跑的 handler；若不显式等，
        『server 已停』之后仍可能有最后一次 live 落盘把最终账覆盖掉。
        drain 超时/异常不再只写日志 —— 进返回值，由 judge_teardown 判红。
        """
        if self._stopped:
            return self.stop_info
        self._stopped = True
        info = {"drained": False, "active_at_exit": None, "errors": []}
        try:
            # 未 start() 过就 stop()：shutdown() 等的是从没跑过的 serve_forever ⇒ 永久挂死。
            if self._started:
                self.httpd.shutdown()
        except Exception as _e:
            info["errors"].append("shutdown: %s" % _e)
            log("  …HTTP shutdown 异常：%s" % _e)
        _t0 = time.time()
        while self._active > 0 and (time.time() - _t0) < drain_timeout:
            time.sleep(0.05)
        info["active_at_exit"] = int(self._active)
        info["drained"] = (self._active == 0)
        if not info["drained"]:
            info["errors"].append("drain-timeout: %d in flight" % self._active)
            log("  …[红] drain 超时：仍有 %d 个请求在飞（judge 将判红）" % self._active)
        try:
            self.httpd.server_close()
        except Exception as _e:
            info["errors"].append("server_close: %s" % _e)
            log("  …HTTP server_close 异常：%s" % _e)
        self.stop_info = info
        return info

    def body(self, name: str) -> bytes:
        p = self.report_dir / ("guest-" + name)
        return p.read_bytes() if p.is_file() else b""

    def wait_post(self, name: str, timeout: float, kick=None, reset_port=None,
                  allow_reset: bool = False, proc=None) -> bool:
        """等访客上报；同时把**宿主做过什么**记进 self.wait_stats（task-16）。

        ★task-16 三条纪律（相对旧行为）：
          ① kick：初次保留，之后**只在确实没有新请求时**再踢。旧实现是无条件每 90 s 一踢；
             已知风险是它会在同一时间窗内追加实例（run135 观测到 kick#1 与第二个实例的 p0.5
             心跳时间相邻），但现有日志不足以证明两者存在因果或造成过停摆 —— 这是降低风险面，
             不是修复已证实缺陷；
          ② reset：**默认不做**。hard reset 等于拔电，会伪造『干净现场』；只有显式 opt-in
             （--allow-reset）才允许，且次数/时刻/结果全部入账；
          ③ 无论成功/超时，统计都留在 self.wait_stats 上，由 main 写进 host-events.json。
        """
        t0 = time.time()
        last = -99.0
        last_kick = 0.0
        kicks = 0
        kick_at, reset_at = [], []
        last_n = 0
        last_progress = time.time()
        last_probe = 0.0
        resets = 0
        # review-3：wait_stats 与 self.live 是**同一个对象**，每个动作后立刻更新；
        #   这样即便随后抛异常/被 finally 兜住，host-events.json 里也不会丢掉已发生的 kick/reset。
        self.live = {"kicks": 0, "resets": 0, "kick_at": [], "reset_at": [],
                     "timed_out": None, "elapsed": 0.0, "allow_reset": bool(allow_reset),
                     # ★task-23：**为什么**结束（posted / vm-exit / vm-paused / timeout）。
                     #   以前 vm-exit 与 vm-paused 都落成 timed_out=True，main 又一律写
                     #   reason="timeout" ⇒ "QEMU 崩了""VM 停住了""真的等满了" 三种现场
                     #   在证据上长得一模一样（误归因）。
                     "stop_reason": None, "stop_detail": {}}
        self.wait_stats = self.live
        def _sync(elapsed_now, timed_out):
            self.live.update({"kicks": kicks, "resets": resets, "kick_at": list(kick_at),
                              "reset_at": list(reset_at), "timed_out": timed_out,
                              "elapsed": round(elapsed_now, 1)})

        def _stop(reason, detail=None, timed_out=False):
            """收口：记原因 + 明细；**只有真的等满上限**才允许 timed_out=True。"""
            _sync(time.time() - t0, timed_out)
            self.live.update({"stop_reason": reason, "stop_detail": dict(detail or {})})
        while time.time() - t0 < timeout:
            # ★A4-fix：VM 进程若已退出（例如 QEMU 启动参数错误、崩溃、被外部杀掉），
            #   继续等只会白等满 timeout。这里**立刻**如实结束并把退出码入账。
            if proc is not None and proc.poll() is not None:
                _rc = proc.returncode
                with self.lock:
                    self.events.append({"at": time.time(), "kind": "vm-exit", "rc": _rc,
                                        "elapsed": round(time.time() - t0, 1)})
                _stop("vm-exit", {"rc": _rc})          # ★task-23：退出 ≠ 超时
                self.persist_events("vm-exit")
                log("  …[红] VM 进程已退出（rc=%s）⇒ 停止等待（不再空等 timeout）" % _rc)
                return False
            with self.lock:
                if name in self.posts:
                    _stop("posted")
                    return True
                hits, n = list(self.hits), len(self.hits)
            if n != last_n:
                last_n = n
                last_progress = time.time()
            elif allow_reset and reset_port and resets < 3 and (time.time() - last_progress) > 180:
                resets += 1
                last_progress = time.time()
                reset_at.append(round(time.time() - t0, 1))
                log("  …连续 180 秒无任何访客请求 ⇒ opt-in 允许硬重启：HMP system_reset（第 %d 次）" % resets)
                _rok, _rerr = False, ""
                try:
                    with socket.create_connection(("127.0.0.1", reset_port), timeout=5) as _s:
                        _s.sendall(b"system_reset\n")
                        time.sleep(2)
                        _s.sendall(b"cont\n")
                    _rok = True
                except OSError as _e:
                    _rerr = str(_e)
                    log("     HMP 连接失败：%s" % _e)
                # review-3：reset 的**结果**（成功/失败原因）也进事件账，且立刻落盘
                with self.lock:
                    self.events.append({"at": time.time(), "kind": "reset", "n": resets,
                                        "ok": _rok, "err": _rerr,
                                        "elapsed": round(time.time() - t0, 1)})
                _sync(time.time() - t0, None)
                self.persist_events("reset")
            el = time.time() - t0
            # ★B6-crash-1：并行探一次 VM 运行状态。guest 蓝屏后（-no-reboot -no-shutdown）QEMU 会
            #   停在 paused；只看"没有上报"永远分不清"慢"与"死"。paused/shutdown ⇒ 立刻判红返回。
            #   ★task-23：探针周期可注入（self.probe_period）——离线回归要在亚秒内走到这条分支。
            if reset_port and (el - last_probe) > getattr(self, "probe_period", 60.0):
                last_probe = el
                _st = _hmp_query(reset_port, "info status")
                if ("paused" in _st) or ("shutdown" in _st):
                    with self.lock:
                        self.events.append({"at": time.time(), "kind": "vm-state",
                                            "state": _st.strip()[:200],
                                            "elapsed": round(el, 1)})
                    _stop("vm-paused", {"state": _st.strip()[:200]})   # ★task-23：停住 ≠ 超时
                    self.persist_events("vm-state")
                    log("  …[红] VM 已停住（info status ⇒ %s）⇒ 不再空等" % _st.strip().splitlines()[-1][:120])
                    return False
            if el - last > 60:
                last = el
                log("  …等待访客上报（%d 分 %d 秒；已见 %d 次请求，最近：%s）"
                    % (el // 60, el % 60, n, hits[-1] if hits else "无"))
            # 观测事实（run129）：guest 的 fire 段可能早死，一旦停止注入就再没人把 agent 拉起来，
            #   所以引导键注入本身必须保留。这里改的只是**频率策略**：初次 kick 保留，之后只在
            #   确实没有新请求时才追加（见 should_kick 说明 —— 现无证据表明无条件周期 kick 造成过
            #   具体故障，本次改动定位为缩小风险面）。
            _stalled = time.time() - last_progress
            if kick and should_kick(el, last_kick, _stalled, kicks):
                last_kick = el
                kicks += 1
                kick_at.append(round(el, 1))
                _kok, _kerr = False, ""
                try:
                    _kok = bool(kick())
                    if not _kok:
                        _kerr = "kick returned False"
                except Exception as _e:
                    _kerr = str(_e)
                # review-3：kick 的**结果**进事件账，且立刻原子落盘（异常退出也不会丢）
                with self.lock:
                    self.events.append({"at": time.time(), "kind": "kick", "n": kicks,
                                        "stalled": round(_stalled, 1), "ok": _kok,
                                        "err": _kerr, "elapsed": round(el, 1)})
                _sync(time.time() - t0, None)
                self.persist_events("kick")
                log("  …第 %d 次兜底注入引导键（monitor，停滞 %.0f 秒）%s"
                    % (kicks, _stalled, "已送" if _kok else ("失败：" + _kerr)))
            time.sleep(2)
        _stop("timeout", {}, timed_out=True)       # 到这里才是真的等满上限
        return False


def _hmp_query(port: int, cmd: str, timeout: float = 5.0) -> str:
    """向 HMP 发一条无副作用查询，读回**本次命令**的输出（失败返回 "ERR:..."，绝不抛）。

    为什么要分两段（run135 现场）：HMP 在 TCP 刚连上时就**先**推 banner
    （`QEMU x.y monitor - type 'help' for more information`）与首个提示符 `(qemu) `，
    这一段里已经含 "(qemu)"。旧实现是"发完命令就等第一个 (qemu)"，等到的其实是**连接时**
    就已经到达的 banner ⇒ `info status` 读回的是问候语（甚至只剩空串），
    "paused"/"shutdown" 永远不出现 ⇒ 该判红的现场变成继续空等，且日志口径是错的。
    正确顺序：① 先消费到初始提示符；② 记下边界再发命令；③ 只认边界**之后**的新提示符。
    读不到（超时 / EOF / 空回复）⇒ 一律 "ERR:..."，**绝不**把 banner 或半截输出当结果。
    """
    def _pump(sock, buf: bytes, start: int) -> "tuple[bytes, bool]":
        """从 `start` 偏移之后找提示符；超时 / EOF ⇒ (buf, False)。"""
        while True:
            if buf.find(b"(qemu)", start) >= 0:
                return buf, True
            try:
                ch = sock.recv(4096)
            except socket.timeout:
                return buf, False
            if not ch:
                return buf, False
            buf += ch

    try:
        with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
            s.settimeout(timeout)
            # ① 先吃掉连接时的 banner + 首个提示符。吃不到（对端不是 HMP / 已 EOF / 连上就不说话）
            #     ⇒ ERR：不往下发命令，也不把空串当"查询结果"。
            buf, ok = _pump(s, b"", 0)
            if not ok:
                return "ERR:hmp banner prompt not seen (timeout/EOF)"
            mark = len(buf)                       # ② 命令边界：mark 之前的字节全是 banner
            s.sendall((cmd + "\n").encode("ascii", "replace"))
            # ③ 只认 mark 之后出现的新提示符 —— 旧实现在这里会命中 banner 里的那个
            buf, ok = _pump(s, buf, mark)
            if not ok:
                return "ERR:hmp reply prompt not seen (timeout/EOF)"
            text = buf[mark:buf.find(b"(qemu)", mark)].decode("utf-8", "replace").strip()
            if not text:
                # 空回复（只有提示符没有内容）不是结果：调用方会 splitlines()[-1]，空串会 IndexError
                return "ERR:hmp empty reply"
            return text
    except OSError as _e:
        return "ERR:%s" % _e


# ---- 调试开关（★task-23）：**严格解析** + 收成一册证据 ----
# 为什么不能直接用 os.environ.get() 的真值：环境变量是**字符串**，
#   "0"/"false" 在 Python 里同样是真值 ⇒ `STFS_E2E_ALLOW_REBOOT=0` 会被当成"允许重启"，
#   与操作者的明确意图正好相反 —— 而它恰恰是最危险的那个开关（见 qemu_argv 的 -no-reboot）。
#   所以：只有显式真值（1/true/yes/on）才算开；0/false/no/off/空 一律算关；
#   无法识别的取值也**不当真**（猜错的两个方向代价不对称），并在 stderr 留一条提示。
_DEBUG_TRUTHY = frozenset(("1", "true", "yes", "on"))
_DEBUG_FALSY = frozenset(("", "0", "false", "no", "off", "none"))


def env_flag(name: str) -> bool:
    """严格解析一个布尔型调试开关；未知取值按"关"处理并提示（fail-closed，绝不猜"开"）。"""
    raw = os.environ.get(name) or ""
    v = raw.strip().lower()
    if v in _DEBUG_TRUTHY:
        return True
    if v in _DEBUG_FALSY:
        return False
    sys.stderr.write("⚠ %s=%r 不是可识别的开关取值（按“关”处理；真值=1/true/yes/on）\n" % (name, raw))
    return False


def _ACCEL_ARGS() -> list:
    """加速后端选择（B6-134）。STFS_E2E_ACCEL: 未设置/auto = whpx 优先回落 tcg；tcg = 强制软件模拟；whpx = 强制 WHPX。"""
    want = (os.environ.get("STFS_E2E_ACCEL") or "auto").strip().lower()
    if want == "tcg":
        return ["-accel", "tcg"]
    if want == "whpx":
        return ["-accel", "whpx"]
    return ["-accel", "whpx", "-accel", "tcg"]


def qemu_argv(info: dict, work: Path, mon_port: int) -> "list[str]":
    """组装 QEMU 的**完整命令行**（纯函数：不复制文件、不起进程 ⇒ 可离线回归）。

    ★task-23：启动参数是一等证据。以前 argv 只打进日志，report / host-events 里没有；
    一旦某轮失败，"到底用了哪些 -drive / -accel / 调试开关" 就只剩人肉翻日志。
    现在 start_vm 用它启动，main 把**同一份** argv 落进证据（两边不可能漂移）。
    """
    vars_copy = work / "vars.fd"
    serial = work / "serial.log"
    return [str(info["qemu"]),
            # ★B6-92：**换硬件加速 WHPX**（Hyper-V 平台）。此前一直是 `-accel tcg`（纯软件模拟），
            #   一轮 boot + 取件 + 装载要 15~20 分钟，是整条链最大的时间瓶颈。
            #   本机 HypervisorPresent=True、QEMU 二进制同时支持 tcg 与 whpx（已手动验证 whpx 可启动）。
            #   `-accel whpx -accel tcg` 是 QEMU 的「按序尝试」语法 ⇒ whpx 不可用时自动回落到 tcg，不会把流程跑死。
            *_ACCEL_ARGS(), "-machine", "q35", "-nodefaults", "-vga", "std",
            # ★B6-crash-1：**不自动重启、关机不退出**。真机现场是"RW 挂载成功后整机停摆"，
            #   过去 QEMU 会随 guest reset 重启，屏幕/崩溃码随即丢失，只剩"访客不再上报"。
            #   -no-reboot：guest 请求 reset（蓝屏/三击故障）时停在原地；
            #   -no-shutdown：guest 关机也不退出 QEMU。两者合起来让 screendump 能抓到蓝屏码。
            # ★B6-crash-probe（调试专用）：STFS_E2E_ALLOW_REBOOT=1 时不加 -no-reboot/-no-shutdown，
            #   用来区分「真的重启/复位」与「ACPI 关机」：复位会重新引导（QEMU 继续跑），关机则 QEMU 退出。
            # ★task-23：**严格解析** —— "0" / "false" 明确表示不启用；旧实现的字符串真值会把 "0"
            #   当成"允许重启"（与操作者意图相反，且恰好会废掉"VM 停住⇒红"这条判据）。
            *([] if env_flag("STFS_E2E_ALLOW_REBOOT") else ["-no-reboot", "-no-shutdown"]),
            "-m", "8192", "-smp", "4",
            "-nic", "user,model=e1000e",
            "-device", "qemu-xhci", "-device", "usb-kbd",   # 兜底注入按键要有输入设备
            "-drive", "if=pflash,format=raw,readonly=on,file=%s" % info["ovmf_code"],
            "-drive", "if=pflash,format=raw,file=%s" % vars_copy,
            "-drive", "file=%s,format=qcow2,media=disk,snapshot=on" % info["guest_image"],
            # ★B6-85：把已生成好的 medium.vhd 作为**第二块只读虚拟盘**挂给访客。
            #   目的：绕开 slirp 网络下载 152 MB 的固有开销（实测 15~20 分钟/轮）。
            #   访客侧从 \\.\PhysicalDriveN 直接读（virtio 在 TCG 下可达数十 MB/s），并用 sha256 校验后才采用。
            #   readonly=on ⇒ 访客绝不可能写坏宿主这份基准介质；判据（sha 逐字节）不受影响。
            "-drive", "file=%s,format=raw,media=disk,readonly=on,if=virtio" % (work / "medium.vhd"),
            # ★A4：第三块盘 = 256 MiB 全零 raw，serial=STFSFMT；guest 侧按 serial 定位并走系统格式化入口。
            #   ★修正：`serial=` 是**设备**选项，不是 -drive(block format) 选项；raw 直接带 serial 会让
            #   QEMU 在启动前就报 "Block format 'raw' does not support the option 'serial'" 并立刻退出。
            #   必须 if=none + 显式 virtio-blk-pci 设备。
            "-drive", "file=%s,format=raw,media=disk,if=none,id=stfsblank" % (work / BLANK_NAME),
            "-device", "virtio-blk-pci,drive=stfsblank,serial=%s" % FMT_SERIAL,
            "-display", "none",
            # ★B6-crash-kd（调试专用，默认行为不变）：设 STFS_E2E_KD_PIPE=<名> 时把串口改成命名管道，
            #   供 kd.exe 用 com:pipe 连上抓内核停机的真实调用栈。未设该环境变量时仍是 -serial file:serial.log。
            *(["-serial", "pipe:%s" % os.environ["STFS_E2E_KD_PIPE"]]
              if os.environ.get("STFS_E2E_KD_PIPE") else ["-serial", "file:%s" % serial]),
            "-monitor", "tcp:127.0.0.1:%d,server,nowait" % mon_port,
            # ★B6-crash-trace（调试专用，默认关闭）：STFS_E2E_QEMU_TRACE=int,cpu_reset 时把
            #   QEMU 的异常/复位流水落盘到 qemu-trace.log，用来抓"三击故障前的最后异常链"
            #   （kd 只能看到 reset/shutdown，看不到 #PF/#DF 的 RIP）。
            *(["-d", os.environ["STFS_E2E_QEMU_TRACE"],
               "-D", str(work / "qemu-trace.log")] if os.environ.get("STFS_E2E_QEMU_TRACE") else [])]


def start_vm(info: dict, work: Path, mon_port: int) -> subprocess.Popen:
    """起 VM：argv 由 qemu_argv() 产出（同一份进证据）；启动即退立刻抛，当轮判红。"""
    # ★用户指定（机房"临时写"的办法）：基座盘用 -snapshot —— 写入落 QEMU 临时 overlay，
    #   退出即丢弃，基座盘零改动；vars 仍然**每次复制**(shutil.copy2 下一行)，两者不能混。
    #   这里记跑前哈希，跑完再算一次：**证明临时写真的生效**，变了立刻当轮判红。
    try:
        info["base_sha_before"] = sha256_file(Path(info["guest_image"]))
    except Exception as _e:
        info["base_sha_before"] = ""
        log("  …基座盘哈希（跑前）失败：%s" % _e)
    # vars 必须每次复制（与基座盘 -snapshot 是两件事，不能混）；缺字段时**不静默吞**：
    # 记一条可见证据，让报告里能看出"本轮没做这一步"，而不是无声无息地少了一行。
    if info.get("ovmf_vars"):
        shutil.copy2(info["ovmf_vars"], work / "vars.fd")
        info["ovmf_vars_copied"] = True
    else:
        info["ovmf_vars_copied"] = False
        info["ovmf_vars_missing"] = "ovmf_vars 未提供（非 qemu 后端或 OVMF 未发现）"
        log("  …跳过 vars 复制：%s" % info["ovmf_vars_missing"])
    qcmd = qemu_argv(info, work, mon_port)
    info["qemu_argv"] = list(qcmd)          # ★task-23：完整 argv 进 report/host-events
    log("  $ " + " ".join(qcmd))
    # ★A4-fix：QEMU 的启动错误（例如非法 -drive 选项）只出现在 stderr；DEVNULL 会让现场只剩
    #   "访客没上报"，看不出根因。落盘 + 启动后立刻探活，参数错误当轮就红。
    qlog = open(work / "qemu.log", "wb")
    p = subprocess.Popen(qcmd, stdout=qlog, stderr=subprocess.STDOUT)
    info["_qlog"] = qlog
    time.sleep(1.0)
    if p.poll() is not None:
        qlog.flush()
        raise RuntimeError("QEMU 启动即退出 rc=%s（详见 %s）" % (p.returncode, work / "qemu.log"))
    return p


def debug_switches() -> dict:
    """把**本轮生效**的调试开关收成一册（纯证据，自身不做判绿/判红）。

    ★task-23：这些开关会改变"这一轮到底证明了什么"（允许 guest 重启 / 改串口通道 /
    开 QEMU trace / 指定加速后端）。以前它们只活在操作者的 shell 里 ⇒ 绿了也说不清
    "是不是严格绿"。现在连 allow_reboot 的**严格解析结果**一起落进 report / host-events。
    """
    accel = (os.environ.get("STFS_E2E_ACCEL") or "").strip().lower()
    return {
        "allow_reboot": env_flag("STFS_E2E_ALLOW_REBOOT"),
        "accel_env": accel or None,
        "accel_argv": _ACCEL_ARGS(),
        "kd_pipe": bool((os.environ.get("STFS_E2E_KD_PIPE") or "").strip()),
        "qemu_trace": (os.environ.get("STFS_E2E_QEMU_TRACE") or "").strip() or None,
    }


def vm_quit(mon_port: int, proc) -> dict:
    """关 VM：HMP quit → wait；超时才 kill，**kill 后必须再 wait 确认真的退出**。

    review-6：旧实现是
        try: proc.wait(timeout=20)
        except Exception: proc.kill()
    两个毛病：① kill 之后不再 wait ⇒ 进程可能还活着（仍在写 qcow2/占端口），下一轮立刻起
    VM 就撞车；② except Exception 把一切异常都吞掉，日志里看不出到底退没退。
    现在返回结构化结论（how/exited/wait_rc/errors），由 main 写进 host-events.json；
    异常不再静默 —— 全部进 errors 并打日志。
    """
    out = {"how": "none", "exited": False, "wait_rc": None, "errors": []}
    if proc is None:
        out["errors"].append("proc is None")
        return out
    try:
        with socket.create_connection(("127.0.0.1", mon_port), timeout=5) as s:
            s.sendall(b"quit\n")
        out["how"] = "hmp-quit"
    except OSError as _e:
        out["errors"].append("hmp-quit: %s" % _e)
        log("  …HMP quit 失败：%s" % _e)
    try:
        out["wait_rc"] = proc.wait(timeout=20)
        out["exited"] = True
        out["how"] = "quit"
        return out
    except subprocess.TimeoutExpired:
        log("  …VM 20 s 内未退出 ⇒ kill")
    except Exception as _e:
        out["errors"].append("wait: %s" % _e)
        log("  …VM wait 异常：%s" % _e)
    try:
        proc.kill()
        out["how"] = "kill"
    except Exception as _e:
        out["errors"].append("kill: %s" % _e)
        log("  …VM kill 异常：%s" % _e)
    try:
        out["wait_rc"] = proc.wait(timeout=20)
        out["exited"] = True
    except Exception as _e:
        out["errors"].append("wait-after-kill: %s" % _e)
        log("  …[红] kill 后 20 s 仍未确认退出：%s" % _e)
    return out

KEYMAP = {":": "shift-semicolon", "\\": "backslash", "@": "shift-2", "-": "minus",
          ".": "dot", "/": "slash", " ": "spc", "_": "shift-minus", ">": "shift-dot",
          "&": "shift-7", '"': "shift-apostrophe", "=": "equal"}


def _vbox_import():
    """延迟导入同目录的 verify/vbox_hotplug.py（只在 vbox 后端用；qemu 路径零影响）。

    为什么延迟：--selftest-judge 与 host_selftest 都会 import 本模块；若在模块顶层
    import vbox_hotplug 并在缺 VBoxManage 的机器上抛异常，连离线判据自测都跑不了。
    """
    here = str(Path(__file__).resolve().parent)
    if here not in sys.path:
        sys.path.insert(0, here)
    import vbox_hotplug as vbh
    if not Path(vbh.VB).is_file():
        raise RuntimeError("VBoxManage 不存在：%s（可用 VBOXMANAGE 环境变量指定）" % vbh.VB)
    return vbh


VBOX_SET1 = {
    **{chr(ord("a") + i): code for i, code in enumerate((0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,0x31,0x18,0x19,0x10,0x13,0x1F,0x14,0x16,0x2F,0x11,0x2D,0x15,0x2C))},
    **{str(i): code for i, code in enumerate((0x0B,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0A))},
}

def vbox_scancodes(text: str) -> list[str]:
    out = []
    for ch in text:
        low = ch.lower()
        code = VBOX_SET1.get(low)
        if code is None:
            raise ValueError("unsupported login character")
        if ch.isupper():
            out.extend(("2a", f"{code:02x}", f"{code | 0x80:02x}", "aa"))
        else:
            out.extend((f"{code:02x}", f"{code | 0x80:02x}"))
    return out


class VBoxVm:
    """VirtualBox 后端（默认关闭，--vm-backend vbox 显式启用）。

    为什么需要它：B6 的目标盘自带 EFI/MSR/Windows 分区，绝不能在 guest 启动时就在场
    （Windows 会把它当系统盘去自动修复）。所以顺序是硬约束，并且每一步都要能被判据复核：
      showvminfo 证明开机时该端口无介质 → startvm --type headless → 等访客心跳可达 →
      storageattach（走 vbox_hotplug.elevated_attach 的提权路径）→ showvminfo 回读确认已挂 →
      收尾 medium none 回读确认已摘 → controlvm poweroff → showvminfo 回读 poweroff。
    """

    _SCAN = {
        "a":0x1E,"b":0x30,"c":0x2E,"d":0x20,"e":0x12,"f":0x21,"g":0x22,"h":0x23,"i":0x17,
        "j":0x24,"k":0x25,"l":0x26,"m":0x32,"n":0x31,"o":0x18,"p":0x19,"q":0x10,"r":0x13,
        "s":0x1F,"t":0x14,"u":0x16,"v":0x2F,"w":0x11,"x":0x2D,"y":0x15,"z":0x2C,
        "0":0x0B,"1":0x02,"2":0x03,"3":0x04,"4":0x05,"5":0x06,"6":0x07,"7":0x08,"8":0x09,"9":0x0A,
        " ":0x39,".":0x34,"/":0x35,":":0x27,"-":0x0C,"=":0x0D,"\\":0x2B,"&":0x08,
    }
    _SHIFTED = set(":&_+|\"")

    def _type_scancodes(self, text):
        """逐字符 scancode 注入: VBox keyboardputstring 一次快打容易丢键."""
        import time as _t
        for ch in text:
            sc = self._SCAN.get(ch.lower())
            if sc is None:
                continue
            seq = []
            if ch.isupper() or ch in self._SHIFTED:
                seq.append("2a")
            seq.append("%02x" % sc)
            seq.append("%02x" % (sc | 0x80))
            if ch.isupper() or ch in self._SHIFTED:
                seq.append("aa")
            self._run("keyboardputscancode(type)", "controlvm", self.vm, "keyboardputscancode", *seq)
            _t.sleep(0.035)   # 2026-11-09: 12ms/char 现场丢键; 35ms 实测可靠(手动验证过 B6)

    def __init__(self, args) -> None:
        self.args = args          # 供 start() 读 --vbox-restore-snapshot 等运行期开关
        self.vbh = _vbox_import()
        self.vm = str(args.vbox_vm)
        self.ctl = str(args.vbox_storagectl)
        self.port = int(args.vbox_port)
        self.descriptor = Path(args.vbox_descriptor) if args.vbox_descriptor else None
        # A4 的系统格式化目标是本轮新造的空盘；它必须与目标读写盘分离挂载。
        self.blank_port = int(getattr(args, "vbox_blank_port", self.port + 1))
        self.blank_descriptor = (Path(args.vbox_blank_descriptor)
                                 if getattr(args, "vbox_blank_descriptor", "") else None)
        self.heartbeat = str(args.vbox_heartbeat)
        self.timeout = float(args.vbox_timeout)
        self.elevated = bool(args.vbox_elevate)
        self.disk_number = int(getattr(args, "vbox_disk_number", 0))
        # ★目标介质模式：物理直通（FLAT \\.\\PhysicalDriveN / fullDevice）vs 文件 VMDK。
        #   文件模式跳过物理盘预检，并如实上报 target_mode（判据里标 N/A，不冒充真硬件）。
        self.target_mode = "physical"
        try:
            if self.descriptor is not None and self.descriptor.is_file():
                _head = self.descriptor.read_bytes()[:4096]
                if b"PhysicalDrive" not in _head and b"fullDevice" not in _head:
                    self.target_mode = "file"
        except OSError:
            pass
        if getattr(args, "vbox_target_file", False):
            self.target_mode = "file"
        self.evidence = {
            "backend": "vbox", "vm": self.vm, "storagectl": self.ctl, "port": self.port,
            "descriptor": str(self.descriptor or ""), "heartbeat": self.heartbeat,
            "target_mode": self.target_mode, "target_path": str(self.descriptor or ""),
            "elevated": self.elevated,
            "boot_attached": None, "start_rc": None, "state_after_start": "",
            "heartbeat_ok": None, "heartbeat_s": None,
            "attach_rc": None, "attach_after_heartbeat": None, "attached_verified": None,
            "detached_verified": None, "state_after_quit": "",
            "steps": [], "err": "",
        }

    # ---- 低层：每条 VBoxManage 调用都留痕（rc + 截断输出），失败不静默 ----
    def _run(self, what: str, *argv: str) -> dict:
        p = self.vbh.run(*argv, check=False)
        out = ((p.stdout or "") + (p.stderr or "")).strip()
        rec = {"what": what, "argv": list(argv), "rc": int(p.returncode), "out": out[-600:]}
        self.evidence["steps"].append(rec)
        return rec

    def type_login(self, user: str, pwd: str, mode: str) -> dict:
        """Inject login keys through VBoxManage without exposing credentials."""
        out = {"typed": False, "mode": mode, "steps": [], "errors": []}
        try:
            # Ctrl+Alt+Delete, then clear stale password state.
            cad = ["1d", "38", "e0", "53", "e0", "d3", "b8", "9d"]
            self._run("keyboardputscancode(cad)", "controlvm", self.vm, "keyboardputscancode", *cad)
            time.sleep(3.0)
            if mode == "other-user":
                seq = vbox_scancodes(user) + ["0f"] + vbox_scancodes(pwd) + ["1c"]
                out["steps"] = ["cad", "user", "tab", "pass", "ret"]
            else:
                for tag, keys in (("clear-ret", ["1c", "9c"]), ("clear-esc", ["01", "81"]),
                                  ("ctrl-a", ["1d", "1e", "9e", "9d"])):
                    self._run("keyboardputscancode(" + tag + ")", "controlvm", self.vm,
                              "keyboardputscancode", *keys)
                    time.sleep(0.5)
                seq = vbox_scancodes(pwd) + ["1c", "9c"]
                out["steps"] = ["cad", "clear-ret", "clear-esc", "ctrl-a", "pass", "ret"]
            self._run("keyboardputscancode(login)", "controlvm", self.vm,
                      "keyboardputscancode", *seq)
            out["typed"] = True
        except Exception as exc:
            out["errors"].append(str(exc))
        return out

    def launch_agent(self, host_port: int, ready_delay: float = 115.0) -> dict:
        """ready_delay: 首条 Win+R 之前的等待；dev-fast 由 self.skip_ui 控制客机侧 UI 段。"""
        if getattr(self, "skip_ui", None) is None:
            self.skip_ui = False
        """在已登录的 Win11 桌面通过 Win+R 启动当前轮 agent；避免依赖基座硬编码端口。"""
        out = {"typed": False, "errors": [], "port": int(host_port)}
        try:
            # Do not open Task Manager here: on this Win11 base it can retain a
            # filtered search window and swallow all subsequent VBox keyboard input.
            # The installed desktop is already past OOBE/Sysprep; a direct Run dialog
            # is both more reliable and independently visible in the VBox evidence.
            # ★2026-11-07 现场修（B6 失败根因，证据 b6-guest-now.png / b6-probe1.png）：
            #   45 s 起步偏紧、且 Win+R 之后只等 1.0 s ⇒ Run 对话框还没就绪就开始打字，
            #   开头的 `powershell.exe -NoProfile -` 被吞，客机只收到 `-ExecutionPolicy ...`，
            #   Windows 弹「找不到文件 'ExecutionPolicy'」⇒ 从未取件 ⇒ did not fetch agent。
            #   探针实证：先按两次 ESC 关掉抢焦点的弹窗（OneDrive 备份提示），
            #   Win+R 后等 2.5 s，`cmd` 完整送达并开出管理员 cmd 窗口。
            # ★2026-11-07：60 s 不够（实测开机到桌面常要 ~120 s）⇒ 首条 Win+R 落在桌面出现之前，
            #   而重试又在对话框未就绪时按 ESC 把它关掉。改为：首发等 115 s，重试只等 5 s（桌面已就绪）。
            # ★2026-11-08：dev-fast 两次都卡在"打印了 dev-fast 横幅之后、还没打印 typed"这一段，
            #   而正式模式同一段是好的 ⇒ 必须让这段的每一步都留痕，否则只能猜。
            log("  VBox agent：等桌面就绪 %ss" % int(ready_delay))
            time.sleep(ready_delay)
            log("  VBox agent：发 ESC 清弹窗")
            for _esc in range(2):
                self._run("keyboardputscancode(esc)", "controlvm", self.vm,
                          "keyboardputscancode", "01", "81")
                time.sleep(0.8)
            log("  VBox agent：发 Win+R")
            # Extended Win+R is required by this Win11 PS/2 keyboard.
            self._run("keyboardputscancode(win-r)", "controlvm", self.vm,
                      "keyboardputscancode", "e0", "5b", "13", "93", "e0", "db")
            time.sleep(2.5)
            # Download and execute in one Run-dialog command.  A second Win+R
            # is unreliable on this Win11 base: the first PowerShell process can
            # leave focus in the shell window even after the download completes.
            # ★2026-11-08：同机并行多台 VM 时每台必须用自己的宿主端口。agent 里所有回传 URL
            #   都走 $script:HOST_URL，端口由这里的 STFS_AGENT_PORT 环境变量带进去（子进程继承）。
            # 2026-11-08（run-66 现场）：原来分两步 —— 先 iwr 落盘到 C:\\stfs，再 -File 执行。
            #   现场反复出现「取件成功（GET 有）但零心跳」：落地文件可能被上一轮残留的 agent 进程锁住，
            #   iwr 写失败、第二段跑起来的是旧文件，锁冲突后静默退出，整轮白等。
            #   改成不落盘：同一条命令里 DownloadString + iex，一次进程完成取件与执行。
            # ★2026-11-08（启动失败率约一半）：原注入串 224 字符，键盘注入经常丢键/截断，
            #   表现是 typed=True、download_seen=True 但零心跳（客机桌面完全正常）。
            #   现改成 ~70 字符：只拉一个 .cmd，由它在客机里再拉 agent 并执行。
            #   落盘文件名带 %RANDOM%，避免被上一轮残留 agent 进程锁住（run-66 的旧坑）。
            dl = ("cmd /c curl -s -o c:\\k.cmd http://10.0.2.2:%d/drv-e2e/k.cmd&&c:\\k.cmd"
                  % (int(host_port),))
            log("  VBox agent：键入启动命令（%d 字符）" % len(dl))
            # 2026-11-09: VBox 的 keyboardputstring 是一次性快打，现场丢键率很高
            # (typed=True 但窗口没起). 改为**逐字符 scancode 注入**, 每个键独立事件, 可靠得多.
            self._type_scancodes(dl)
            log("  VBox agent：键入完成")
            time.sleep(2.0)
            self._run("keyboardputscancode(agent-download-exec-enter)", "controlvm", self.vm,
                      "keyboardputscancode", "1c", "9c")
            out["typed"] = True
        except Exception as exc:
            out["errors"].append(str(exc))
        return out

    def screenshot(self, dst: Path) -> dict:
        rec = self._run("screenshotpng", "controlvm", self.vm, "screenshotpng", str(dst))
        ok = rec.get("rc") == 0 and dst.is_file() and dst.stat().st_size > 0
        return {"ok": ok, "bytes": dst.stat().st_size if dst.is_file() else 0,
                "err": "" if ok else rec.get("out", "")}

    def _vminfo(self) -> dict:
        p = self.vbh.run("showvminfo", self.vm, "--machinereadable", check=False)
        kv = {}
        for line in (p.stdout or "").splitlines():
            if "=" not in line:
                continue
            k, v = line.split("=", 1)
            kv[k.strip().strip('"')] = v.strip().strip('"')
        return kv

    def _attachment_port(self, port: int) -> dict:
        key = "%s-%d-0" % (self.ctl, int(port))
        kv = self._vminfo()
        medium = str(kv.get(key) or "none")
        return {"key": key, "medium": medium, "attached": medium not in ("", "none")}

    def _attachment(self) -> dict:
        return self._attachment_port(self.port)

    # ---- 生命周期 ----
    def start(self) -> dict:
        try:
            # ★2026-11-08：可选"先把客机恢复到某个快照"再开机。
            #   为什么要它：这台 VM 没有快照，系统盘跨轮累积状态（上一轮 p4 造的 provider
            #   devnode 会在下一轮开机时把 stfs.sys 装进内核 ⇒ 新映像复制不进去，白烧一整轮）。
            #   快照恢复把"干净起点"变成秒级操作，也让每轮起点可复现。
            #   纪律：只恢复快照、不删快照；恢复失败如实报 start 失败（不静默跳过）。
            snap = str(getattr(self.args, "vbox_restore_snapshot", "") or "")
            if getattr(self.args, "vbox_no_restore", False):
                snap = ""
            # 2026-11-09: restore ONLY on the first start of this process. start() runs again
            # after the in-run guest reboot; restoring then wiped the phase marker and the
            # RwMount opt-in, so the run looped back to p4 forever.
            if getattr(self, "_snap_restored", False):
                snap = ""
            else:
                self._snap_restored = bool(snap)
            if snap:
                self.evidence["snapshot_restore_to"] = snap
                rs = self._run("snapshot-restore", "snapshot", self.vm, "restore", snap)
                self.evidence["snapshot_restore_rc"] = rs["rc"]
                self.evidence["snapshot_restore_out"] = str(rs.get("out", ""))[-300:]
                if rs["rc"] != 0:
                    self.evidence["start_rc"] = 1
                    self.evidence["err"] = "snapshot-restore failed: %s" % str(rs.get("out", ""))[-200:]
                    return self.evidence
            # 2026-11-08（run-67 现场）：上一轮的失败路径可能把 VM 留在 running，下一轮就会
            #   refuse-start: VM not powered off。纪律不变（绝不在开机态挂盘），但先把**我们自己的**
            #   VM 关掉再继续，并把前后状态留痕。
            _st = str(self._vminfo().get("VMState") or "")
            self.evidence["state_before_start"] = _st
            if _st == "running":
                pr = self._run("poweroff(leftover)", "controlvm", self.vm, "poweroff")
                self.evidence["leftover_poweroff_rc"] = pr["rc"]
                _end = time.time() + 60.0
                while time.time() < _end:
                    if str(self._vminfo().get("VMState") or "") != "running":
                        break
                    time.sleep(2.0)
                self.evidence["state_after_leftover_poweroff"] = str(self._vminfo().get("VMState") or "")
            boot = self._attachment()
            blank = self._attachment_port(self.blank_port)
            self.evidence["boot_attached"] = bool(boot["attached"])
            self.evidence["boot_medium"] = boot["medium"]
            self.evidence["blank_boot_attached"] = bool(blank["attached"])
            self.evidence["blank_boot_medium"] = blank["medium"]
            if boot["attached"]:
                self.evidence["err"] = "refuse-start: target disk already attached at boot (%s)" % boot["medium"]
                self.evidence["start_rc"] = 1
                return self.evidence
            if blank["attached"]:
                self.evidence["err"] = "refuse-start: blank disk already attached at boot (%s)" % blank["medium"]
                self.evidence["start_rc"] = 1
                return self.evidence
            pre_state = str(self._vminfo().get("VMState") or "")
            self.evidence["state_before_start"] = pre_state
            if pre_state not in ("poweroff", "aborted", "saved", ""):
                self.evidence["err"] = "refuse-start: VM not powered off (%s)" % pre_state
                self.evidence["start_rc"] = 1
                return self.evidence
            self.evidence["start_rc"] = self._run("startvm", "startvm", self.vm, "--type", "headless")["rc"]
            end = time.time() + 180.0
            state = ""
            while time.time() < end:
                state = str(self._vminfo().get("VMState") or "")
                if state in ("running", "gurumeditation"):
                    break
                time.sleep(2)
            self.evidence["state_after_start"] = state
        except Exception as e:  # 起不来也要留证据，绝不静默
            self.evidence["err"] = "start: %s" % e
        return self.evidence

    def wait_heartbeat(self) -> dict:
        try:
            t0 = time.time()
            ok = bool(self.vbh.wait_url(self.heartbeat, self.timeout))
            self.evidence["heartbeat_ok"] = ok
            self.evidence["heartbeat_s"] = round(time.time() - t0, 1)
            if not ok:
                self.evidence["err"] = "heartbeat-timeout: disk remains detached"
        except Exception as e:
            self.evidence["heartbeat_ok"] = False
            self.evidence["heartbeat_s"] = None
            self.evidence["err"] = "heartbeat: %s" % e
        return self.evidence

    def _attach_blank(self) -> bool:
        """挂载 A4 用的独立空盘（每轮新建的**工作区文件 VHD**）。

        ★task-20（A4 解耦）：这段原来是目标盘 attach 之后的一节，而目标盘安全闸
        （IsOffline ∧ ¬IsSystem ∧ ¬IsBoot）不满足时整段 return ⇒ 空盘根本没挂上 ⇒
        客机按 serial==STFSFMT 找不到盘 ⇒ A4 八条全红。而 A4 空盘跟那三个条件毫无关系
        （它是 make_blank() 在工作区造的文件），纯粹连坐。现在独立成函数，在目标盘闸
        **之前**调用；目标盘那道闸一个字不动。
        红线①（写死在这里）：**只认 blank_descriptor，绝不回退到 self.descriptor** ——
        回退一次就等于把"把在线物理盘暴露给客机"的风险塞回来；路径必须存在且是文件、
        且不含 PhysicalDrive。
        """
        if self.blank_descriptor is None:
            self.evidence["blank_ok"] = False
            return False
        bp = Path(str(self.blank_descriptor))
        low = str(bp).lower()
        self.evidence["blank_descriptor"] = str(bp)
        self.evidence["blank_port"] = self.blank_port
        if "physicaldrive" in low or "\\\\.\\" in low:
            self.evidence["blank_ok"] = False
            self.evidence["blank_refused"] = "physical-path"
            self.evidence["err"] = "blank-refuse-physical-path: %s" % bp
            return False
        # 红线①的运行期形式：blank 与目标盘**不许是同一个东西**。上面已经堵死物理路径，
        # 这里再堵一次"哪天有人把 blank_descriptor 回退成 self.descriptor"——
        # 那等于把在线物理盘当 A4 空盘交给客机(格式化入口会把它写坏)。
        if self.descriptor is not None:
            try:
                if bp.resolve() == Path(str(self.descriptor)).resolve():
                    self.evidence["blank_ok"] = False
                    self.evidence["blank_refused"] = "same-as-target"
                    self.evidence["err"] = "blank-refuse-same-as-target: %s" % bp
                    return False
            except Exception:
                pass
        if not bp.is_file():
            self.evidence["blank_ok"] = False
            self.evidence["blank_refused"] = "missing-file"
            self.evidence["err"] = "blank-missing-file: %s" % bp
            return False
        self.evidence["blank_is_file"] = True
        bkey = "VBoxInternal/Devices/ahci/0/Config/Port%d/SerialNumber" % self.blank_port
        bs = self._run("set-blank-vpd-serial", "setextradata", self.vm, bkey, FMT_SERIAL)
        self.evidence["blank_vpd_serial_rc"] = bs["rc"]
        if bs["rc"] != 0:
            self.evidence["blank_ok"] = False
            self.evidence["err"] = "set-blank-vpd-serial failed: %s" % bs.get("out", "")[-200:]
            return False
        # 每轮都会在同一路径重建固定 VHD；VirtualBox 可能保留旧 UUID 注册项，导致
        # storageattach 报 VBOX_E_OBJECT_NOT_FOUND。先 closemedium 清理旧注册（未注册时
        # 的非零 rc 只留证，不阻断新介质挂载）。
        self.evidence["blank_closemedium_rc"] = self._run(
            "closemedium(blank)", "closemedium", "disk", str(bp))["rc"]
        # blank.vhd 是工作区文件，不需要 UAC；直接调用避免 RunAs 弹窗阻断第二块盘。
        self.evidence["blank_attach_rc"] = self._run(
            "storageattach(blank)", "storageattach", self.vm, "--storagectl", self.ctl,
            "--port", str(self.blank_port), "--device", "0", "--type", "hdd",
            "--medium", str(bp))["rc"]
        batt = self._attachment_port(self.blank_port)
        self.evidence["blank_attached_verified"] = bool(batt["attached"])
        self.evidence["blank_attach_medium"] = batt["medium"]
        ok = bool(self.evidence.get("blank_attach_rc") == 0 and batt["attached"])
        self.evidence["blank_ok"] = ok
        return ok

    def hotplug(self) -> dict:
        if not self.evidence.get("heartbeat_ok"):
            self.evidence["attach_after_heartbeat"] = False
            return self.evidence
        if self.descriptor is None:
            self.evidence["err"] = self.evidence.get("err") or "missing --vbox-descriptor"
            self.evidence["attach_after_heartbeat"] = False
            return self.evidence
        # ★task-20（A4 解耦）：A4 空盘在**这里**挂 —— 早于目标物理盘的一切动作
        #   （序列号、安全闸、attach）。目标盘不安全时下面会 return，但 A4 已经拿到
        #   自己那块工作区文件 VHD，不再连坐。blank 失败只记 blank_ok，不进
        #   attach_after_heartbeat（那条判据的语义是"只看目标盘"）。
        try:
            self.evidence["blank_ok"] = bool(self._attach_blank())
        except Exception as ex:
            self.evidence["blank_ok"] = False
            self.evidence["err"] = "attach-blank: %s" % ex
        try:
            # VirtualBox exposes the disk VPD serial through AHCI port extradata.
            # The guest A4 path intentionally selects SerialNumber==STFSFMT; set it
            # before attach and retain the command in the authoritative evidence.
            serial_key = "VBoxInternal/Devices/ahci/0/Config/Port%d/SerialNumber" % self.port
            # 目标 RW 盘必须与 A4 空盘使用不同序列号；A4 仅按 STFSFMT 定位 blank.vhd。
            target_serial = "STFSRW"
            sr = self._run("set-vpd-serial", "setextradata", self.vm, serial_key, target_serial)
            self.evidence["vpd_serial"] = target_serial
            self.evidence["vpd_serial_rc"] = sr["rc"]
            if sr["rc"] != 0:
                self.evidence["attach_rc"] = sr["rc"]
                self.evidence["attach_after_heartbeat"] = False
                self.evidence["err"] = "set-vpd-serial failed: %s" % sr.get("out", "")[-200:]
                return self.evidence
            # Re-check the physical source immediately before attach. The helper CLI
            # performs the same guard, but this backend calls its primitive directly.
            if self.target_mode == "file":
                self.evidence["disk_state"] = {"mode": "file", "n/a": True,
                                               "path": str(self.descriptor or "")}
                ds = self.evidence["disk_state"]
            else:
                ds = self.vbh.disk_state(self.disk_number)
                self.evidence["disk_state"] = ds
            if self.target_mode != "file" and not (bool(ds.get("IsOffline")) and not bool(ds.get("IsSystem")) and not bool(ds.get("IsBoot"))):
                self.evidence["attach_after_heartbeat"] = False
                self.evidence["err"] = "refuse-unsafe-disk-state: %s" % ds
                return self.evidence
            if self.elevated:
                try:
                    self.vbh.elevated_attach(self.vm, self.ctl, self.port, self.descriptor)
                    self.evidence["attach_rc"] = 0
                    self.evidence["steps"].append({"what": "storageattach(elevated)", "rc": 0,
                                                   "argv": ["storageattach", self.vm, self.ctl, str(self.port)], "out": ""})
                except Exception as ex:
                    self.evidence["steps"].append({"what": "storageattach(elevated)", "rc": 1, "out": str(ex)})
                    self.evidence["attach_rc"] = self._run(
                        "storageattach(fallback-direct)", "storageattach", self.vm, "--storagectl", self.ctl,
                        "--port", str(self.port), "--device", "0", "--type", "hdd",
                        "--medium", str(self.descriptor))["rc"]
            else:
                self.evidence["attach_rc"] = self._run(
                    "storageattach", "storageattach", self.vm, "--storagectl", self.ctl,
                    "--port", str(self.port), "--device", "0", "--type", "hdd",
                    "--medium", str(self.descriptor))["rc"]
            att = self._attachment()
            self.evidence["attached_verified"] = bool(att["attached"])
            self.evidence["attach_medium"] = att["medium"]
            target_ok = bool(self.evidence["attach_rc"] == 0 and att["attached"]
                             and self.evidence.get("heartbeat_ok"))
            # ★task-20：A4 空盘已经在目标盘之前挂好（见 _attach_blank）。
            #   这条判据的语义恢复为"**只看目标盘**"：blank 失败不得把它拖红，否则
            #   904 那条硬判据（先挂后等心跳）会被第二块盘的状态污染。
            self.evidence["attach_after_heartbeat"] = bool(target_ok)
        except Exception as e:
            self.evidence["attach_rc"] = 1
            self.evidence["attach_after_heartbeat"] = False
            self.evidence["err"] = "hotplug: %s" % e
        return self.evidence

    def detach(self) -> dict:
        out = {"verified": False, "err": ""}
        try:
            if self.elevated:
                try:
                    self.vbh.elevated_attach(self.vm, self.ctl, self.port, self.descriptor or Path("."), detach=True)
                except Exception as ex:
                    out["err"] = str(ex)
                    self._run("storageattach(none,fallback-direct)", "storageattach", self.vm, "--storagectl", self.ctl,
                              "--port", str(self.port), "--device", "0", "--type", "hdd", "--medium", "none")
            else:
                self._run("storageattach(none)", "storageattach", self.vm, "--storagectl", self.ctl,
                          "--port", str(self.port), "--device", "0", "--type", "hdd", "--medium", "none")
            att = self._attachment()
            blank_detached = True
            if self.blank_descriptor is not None:
                self._run("storageattach(blank,none)", "storageattach", self.vm, "--storagectl", self.ctl, "--port", str(self.blank_port), "--device", "0", "--type", "hdd", "--medium", "none")
                batt = self._attachment_port(self.blank_port)
                blank_detached = not batt["attached"]
                out["blank_detached_verified"] = blank_detached
            out["verified"] = (not att["attached"]) and att["medium"] in ("", "none") and blank_detached
            out["medium"] = att["medium"]
        except Exception as e:
            out["err"] = str(e)
        self.evidence["detached_verified"] = bool(out["verified"])
        return out

    def quit(self) -> dict:
        out = {"ok": False, "state": ""}
        try:
            self._run("poweroff", "controlvm", self.vm, "poweroff")
            end = time.time() + 90.0
            while time.time() < end:
                state = str(self._vminfo().get("VMState") or "")
                out["state"] = state
                if state in ("poweroff", "aborted", "saved"):
                    break
                time.sleep(2)
            out["ok"] = out["state"] in ("poweroff", "aborted", "saved")
        except Exception as e:
            out["err"] = str(e)
        self.evidence["state_after_quit"] = out["state"]
        return out

    def teardown(self) -> dict:
        """收尾：先摘盘再关机（与开机顺序相反），返回 judge_teardown 认识的形状。"""
        out = {"how": "vbox", "exited": False, "wait_rc": None, "errors": []}
        try:
            d = self.detach()
            out["detached_verified"] = d.get("verified")
            if not d.get("verified"):
                out["errors"].append("detach-not-verified: %s" % (d.get("err") or d.get("medium")))
                # Retry both hot-plug ports before poweroff; a failed detach must
                # never persist the disposable blank VHD in the VM configuration.
                for _ in range(2):
                    time.sleep(1.0)
                    d2 = self.detach()
                    out["detached_verified"] = d2.get("verified")
                    if d2.get("verified"):
                        break
                    out["errors"].append("detach-retry-not-verified: %s" % (d2.get("err") or d2.get("medium")))
        except Exception as e:
            out["errors"].append("detach: %s" % e)
        try:
            q = self.quit()
            out["state"] = q.get("state")
            out["exited"] = bool(q.get("ok"))
            out["wait_rc"] = 0 if out["exited"] else 1
            if not out["exited"]:
                out["errors"].append("poweroff-not-confirmed: %s" % q.get("state"))
        except Exception as e:
            out["errors"].append("quit: %s" % e)
        return out


def mon_send(mon_port: int, keys, gap: float = 0.13, wait: float = 3.0) -> bool:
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


def kick_guest(mon_port: int, cmd: str = "c:/stfs/boot_e2e.cmd") -> bool:
    r"""兜底引导：唤醒屏幕 → Shift×5 开 SYSTEM 控制台 → 敲入引导脚本 + 回车（与 RO 版同款）。"""
    mon_send(mon_port, ["spc"], 0.2, 1.5)
    mon_send(mon_port, ["shift"] * 5, 0.25, 6.0)
    keys = [KEYMAP.get(ch, ch) for ch in cmd]
    half = max(1, len(keys) // 2)
    ok = mon_send(mon_port, keys[:half], 0.16, 1.0)
    ok = mon_send(mon_port, keys[half:], 0.16, 1.5) and ok
    return mon_send(mon_port, ["ret", "ret"], 0.4, 2.5) and ok


def norm_sha(data: bytes) -> str:
    """把磁盘签名位（偏移 440..443）归零后算 sha256。

    供件基线在 440 处是原签名，访客交回的介质里那 4 字节被换成了写版签名 ——
    不归一化就无法把"驱动写进去的字节"与"我们自己打的签名补丁"分开。
    """
    b = bytearray(data)
    if len(b) >= SIG_OFFSET + 4:
        b[SIG_OFFSET:SIG_OFFSET + 4] = bytes([0, 0, 0, 0])
    return sha256_bytes(bytes(b))


def vhd_to_raw(data: bytes) -> tuple:
    """剥掉 VHD 固定页脚（末 512 B，magic 'conectix'）还原 raw 扇区镜像。"""
    if len(data) >= 512 and data[-512:-504] == b"conectix":
        return data[:-512], "footer"
    return data, "whole"


def ensure_use() -> Path:
    exe = REPO / "tools" / "build" / ("stfs_use" + (".exe" if os.name == "nt" else ""))
    if not exe.is_file():
        cp = run([sys.executable, BUILD_USE])
        if cp.returncode != 0 or not exe.is_file():
            raise RuntimeError("build_stfs_use.py 没能产出 %s" % exe)
    return exe


def use_run(exe: Path, img: Path, *args, tmo: int = 600, count_sectors: int = PART_SECTORS,
            start_lba: int = START_LBA) -> subprocess.CompletedProcess:
    # ★task-37：start_lba 必须可传 —— A4 空盘是**客机**建的，分区在 LBA 128，不是 RW 介质的 2048。
    #   写死 START_LBA 会让宿主回读到空位置，表现为 LEDGER_SECONDARY_CORRUPT（看着像盘坏）。
    cmd = [exe, "--image", str(img), "--start-lba", str(int(start_lba)),
           "--count-sectors", str(int(count_sectors)), *args]
    log("  $ " + " ".join(str(c) for c in cmd))
    try:
        return subprocess.run([str(c) for c in cmd], check=False, capture_output=True,
                              text=True, timeout=tmo)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess([str(c) for c in cmd], 124, "", "timeout")


def has_name(txt: str, name: str) -> bool:
    return bool(re.search(r"(?<![0-9A-Za-z_.-])" + re.escape(name) + r"(?![0-9A-Za-z_.-])", txt or ""))


def kv_int(txt: str, key: str):
    m = re.search(r"(?m)^\s*" + re.escape(key) + r"\s*[=:]\s*(-?\d+)", txt or "")
    if not m:
        m = re.search(re.escape(key) + r"\s*[=:]\s*(-?\d+)", txt or "")
    return int(m.group(1)) if m else None


def expect_sha(expect: dict, path: str) -> tuple:
    """expect.json 的 content 以 /c/g 记；访客以 wa_tmp 之类的名字记 ⇒ 归一对齐。"""
    c = expect.get("content") or {}
    v = c.get(path)
    if v is None:
        for k in c:
            if k.replace("/", "") == path.replace("/", ""):
                v = c[k]
                break
    if v is None:
        return None, None
    if isinstance(v, dict):
        return v.get("len"), (v.get("sha256") or "").lower()
    return None, str(v).lower()


# --------------------------------------------------------------------------------------
# 判据：访客侧观测（绿/红由宿主定）
# --------------------------------------------------------------------------------------
# ---- 声明边界（declared boundaries）：**判据不动**，只给"我方决策导致、永远不会绿"的红加标记 ----
# 纪律：声明不是橡皮图章 —— 每条必须写清"为什么理论上不可能绿"。写不出来的，就不是边界，是欠账。
# 单一来源：.tools/conformance/declared-boundaries.json（维护者 审过后写进 DECLARED-BOUNDARIES.md）
# 单一来源：仓内 .tools/conformance/...（随仓库走）；同时兼容工作区级 .tools（今天文档所在处）。
DECLARED_BOUNDARIES_CANDIDATES = (
    REPO / ".tools" / "conformance" / "declared-boundaries.json",
    REPO.parent / ".tools" / "conformance" / "declared-boundaries.json",
)
DECLARED_BOUNDARIES_PATH = DECLARED_BOUNDARIES_CANDIDATES[0]


def load_declared_boundaries() -> list:
    """读声明清单；文件缺失/损坏 ⇒ 空清单（**绝不因此放松任何判据**）。"""
    data = None
    for _p in DECLARED_BOUNDARIES_CANDIDATES:
        try:
            data = json.loads(_p.read_text(encoding="utf-8"))
            break
        except Exception:
            continue
    if data is None:
        return []
    if not isinstance(data, list):
        return []
    return [b for b in data
            if isinstance(b, dict) and str(b.get("id") or "").strip()
            and str(b.get("match") or "").strip()]


def apply_declared_boundaries(checks, decl=None) -> dict:
    """给命中的红 / 未测到 判据 detail 末尾追加声明标记；返回两类已声明条数。

    只改 detail（追加带编号/原因/出处的标记），**不改 ok、不删判据、不改通过条件**。

    两类**不可混用**（设计定调）：
      kind="red"        —— 只能声明"**理论上不可能**绿"（如 B-01：0x7F 不在识别表内）；
      kind="unverified" —— 极窄，只能声明"**本环境无法测量**"（需真机硬件/物理盘），
                          不接受"没来得及/跳过"。理由为空 ⇒ 该声明**无效**（视为未声明）。
    """
    decl = load_declared_boundaries() if decl is None else decl
    out = {"red": 0, "unverified": 0}
    if not decl:
        return out
    for item in getattr(checks, "items", []):
        ok = item.get("ok")
        if ok is True:
            continue
        label = str(item.get("label") or "")
        kind = "unverified" if ok is None else "red"
        for b in decl:
            if str(b.get("kind") or "red") != kind:
                continue
            if str(b.get("match")) not in label:
                continue
            if not str(b.get("why") or "").strip():
                # 理由为空 ⇒ 声明无效（不许拿"空白声明"当橡皮图章），继续找下一条
                continue
            mark = ("\n[declared-boundary] %s | %s | 声明出处: .tools/conformance/DECLARED-BOUNDARIES.md#%s"
                    % (b.get("id"), b.get("why", ""), b.get("id")))
            det = str(item.get("detail") or "")
            if "[declared-boundary]" not in det:
                item["detail"] = det + mark
            out[kind] += 1
            break
    return out


def public_gate(red_undeclared: int, unverified_undeclared: int) -> bool:
    """公开门槛（设计定调）：两类 undeclared 都必须为 0。

    red_undeclared  —— 未声明的红（欠账）
    unverified_undeclared —— 未声明的"未测到"（几乎总能修：把负对照真的打到被测对象上）
    """
    return red_undeclared == 0 and unverified_undeclared == 0


def judge_provider_gate(report, checks) -> None:
    """★S1（volid2 的根因假设）：provider（stfsvol）必须是**按需**组件。

    背景：pristine-devnode 快照里 provider 是 present 且开机自启；两次 S1 冻结都发生在
    **装新驱动之前** ⇒ 窗口正好是旧 provider 在活动（claim/mount 阶段卡死客机）。
    provider 只有 format.com 需要，常驻自启既无必要又在存储栈上制造风险 ⇒ 改成 demand
    本身是正确配置，不是绕过。

    判据（fail-closed，三件套缺一即红）：
      - provider_mode=demand 时：provider_disabled==1、provider_disable_rc==0、
        provider_state_after 里不得出现 Running（服务/设备都得停住）；
      - provider_mode=keep 时：provider_disabled==0（不该动别人的组件）。
    """
    rep = report if isinstance(report, dict) else {}
    mode = str(rep.get("provider_mode") or "")
    txt = str(rep.get("flags_txt") or "")
    m = re.search(r"provider=(\w+)", txt)
    in_txt = m.group(1) if m else ""
    prov = rep.get("provider") if isinstance(rep.get("provider"), dict) else {}
    disabled = as_int_strict(prov.get("provider_disabled"))
    rc = as_int_strict(prov.get("provider_disable_rc"))
    after = str(prov.get("provider_state_after") or "")
    checks.check(mode in ("demand", "keep") and in_txt == mode,
                 "S1 provider：flags.txt 的 provider 与宿主记录一致（缺行/不一致即红）",
                 "provider_mode=%r flags.txt 中=%r flags=%s" % (mode, in_txt, txt.replace("\n", " ")[:160]))
    if mode == "demand":
        checks.check(disabled == 1 and rc == 0 and after and "Running" not in after,
                     "S1 provider：已改为按需（disabled=1 ∧ rc=0 ∧ 状态非 Running）",
                     "disabled=%r rc=%r after=%r detail=%s"
                     % (disabled, rc, after, str(prov.get("provider_detail"))[-200:]))
    elif mode == "keep":
        checks.check(disabled == 0,
                     "S1 provider：keep 模式下未改动 provider（disabled=0）",
                     "disabled=%r after=%r" % (disabled, after))
    else:
        checks.check(False, "S1 provider：provider_mode 必须可判（缺失即红）", "provider_mode=%r" % (rep.get("provider_mode"),))


def judge_sysacc(sa, checks) -> None:
    """CONFORMANCE §5「系统自带工具验收」—— 对外唯一口径。

    每条只信**原文**：命令缺失/输出为空 ⇒ 红（既不许把"没采到"当"通过"，也不当"没通过"）。
    A4（资源管理器，需 GUI 自动化）与 A6/A7（chkdsk，等导出接好）暂不在此。
    """
    sa = sa if isinstance(sa, dict) else {}
    letter = str(sa.get("letter") or "")

    def _raw(k):
        return str(sa.get(k) or "")

    a1 = _raw("a1_raw")
    fs = str(sa.get("a1_fs") or "")
    try:
        size = int(sa.get("a1_size"))
    except Exception:
        size = -1
    checks.check(bool(a1.strip()) and fs.upper() == "STFS" and size > 0,
                 "系统口径 SA1：Get-Volume 报该卷一行且 FileSystem=StFS、Size>0（SA=CONFORMANCE §5 编号，区别于本文件 A1=盘符）",
                 "letter=%r FileSystem=%r Size=%s raw=%s" % (letter, fs, size, a1[-200:]))
    a2 = _raw("a2_raw")
    acc = _raw("a2_access")
    checks.check(bool(a2.strip()) and (re.search(r"\\\\\?\?\\\\Volume\{[0-9A-Fa-f-]+\}", acc) is not None
                                      or re.search(r"[A-Z]:", acc) is not None),
                 "系统口径 SA2：Get-Partition 的 AccessPaths 含 Volume GUID 或盘符",
                 "AccessPaths=%r raw=%s" % (acc[:120], a2[-160:]))
    a3 = _raw("a3_raw")
    checks.check(bool(a3.strip()) and sa.get("a3_hit") is True,
                 "系统口径 SA3：mountvol 列出该卷名",
                 "hit=%r raw_tail=%s" % (sa.get("a3_hit"), a3[-200:]))
    a5 = _raw("a5_raw")
    a5_bad = re.search(r"(错误|Error|无效|invalid|失败|failed)", a5) is not None
    checks.check(bool(a5.strip()) and re.search(r"文件系统名|File System Name", a5) is not None
                 and re.search(r"STFS", a5, re.I) is not None and not a5_bad,
                 "系统口径 SA5：fsutil fsinfo volumeinfo 报 FileSystem=StFS 且无错误",
                 "raw=%s" % a5[-260:])
    a8d = _raw("a8_disk_raw")
    a8p = _raw("a8_part_raw")
    checks.check(bool(a8d.strip()) and bool(a8p.strip()) and sa.get("a8_ok") is True,
                 "系统口径 SA8：Get-Disk / Get-Partition 均返回且容量>0（与设备一致）",
                 "disk_raw=%s part_raw=%s" % (a8d[-120:], a8p[-120:]))


def judge_reported_dev(report, checks) -> None:
    """★task-38：**开关"传下去了"本身要有一条判据**。

    背景：agent 早就支持 reported_dev=1（读 flags 文本），但宿主写 flags.txt 的那一行漏了
    这个键 ⇒ agent 永远读到 0、S1 等于没开，而报告里看不出任何异常。
    教训：**"agent 支持某开关" ≠ "宿主真的把它传下去"** —— 每一层都要有证据。
    判据（fail-closed）：
      1) 报告里有 flags.txt 原文，且其中 reported_dev 的值 == 宿主声称的 reported_dev_flag；
      2) 宿主侧 flag=1 时，客机侧回读的 reported_dev_set 必须也是 1（写入 rc==0）；
         宿主侧 flag=0 时，客机侧必须是 0。两侧对不上 ⇒ 红。
    """
    rep = report if isinstance(report, dict) else {}
    flag = as_int_strict(rep.get("reported_dev_flag"))
    txt = str(rep.get("flags_txt") or "")
    m = re.search(r"reported_dev=(\d+)", txt)
    in_txt = int(m.group(1)) if m else None
    checks.check(flag is not None and in_txt is not None and in_txt == flag,
                 "S1 开关：flags.txt 里确实带 reported_dev，且与宿主记录一致（缺行/不一致即红）",
                 "reported_dev_flag=%r flags.txt 中=%r flags=%s"
                 % (flag, in_txt, txt.replace("\n", " ")[:160]))
    prov = rep.get("provider") if isinstance(rep.get("provider"), dict) else {}
    got = as_int_strict(prov.get("reported_dev_set"))
    rc = as_int_strict(prov.get("reported_dev_rc"))
    if flag == 1:
        # ★S1 负对照：reported_dev=1 ⇒ IoReportDetectedDevice 必须真的被调用（ReportDetRc 存在）；
        #   此前只看“参数写进去了”，S1Enter=1 却 ReportDetRc 缺失被漏过。
        _rw = rep.get("rw") if isinstance(rep.get("rw"), dict) else {}
        _diag = {}
        for _k, _v in _rw.items():
            if _k.startswith("diag") and isinstance(_v, dict):
                _diag.update(_v)
        checks.check("ReportDetRc" in _diag,
                     "S1 负对照：reported_dev=1 ⇒ IoReportDetectedDevice 必须被调用（ReportDetRc 存在）",
                     "S1Enter=%r S1Param0=%r S1NoRegPath=%r S1RegLen=%r S1ParamRaw=%r diag_keys=%d"
                     % (_diag.get("S1Enter"), _diag.get("S1Param0"), _diag.get("S1NoRegPath"),
                        _diag.get("S1RegLen"), _diag.get("S1ParamRaw"), len(_diag)))
        checks.check(got == 1 and rc == 0,
                     "S1 开关：宿主传 1 ⇒ 客机回读 ReportedDev=1（写入 rc=0）",
                     "reported_dev_flag=1 客机 reported_dev_set=%r rc=%r" % (got, rc))
    elif flag == 0:
        checks.check(got == 0,
                     "S1 开关：宿主传 0 ⇒ 客机回读 ReportedDev=0（默认关）",
                     "reported_dev_flag=0 客机 reported_dev_set=%r rc=%r" % (got, rc))
    else:
        checks.check(False,
                     "S1 开关：宿主侧 reported_dev_flag 必须可判（缺失即红）",
                     "reported_dev_flag=%r" % (rep.get("reported_dev_flag"),))


def judge_write(report: dict, expect: dict, job_shas: dict, base: dict, checks: Checks,
                child_vol: bool = False, host_ev: dict | None = None) -> None:
    # ★回顾第⑤条（证据在、判据读不到）：judge_reported_dev / judge_provider_gate 读的是
    #   **宿主侧顶层字段**（reported_dev_flag / provider_mode / flags_txt），而 report 参数
    #   是**客机回传的 guest_report** —— 顶层字段压根不在里面 ⇒ 判据恒读 None。
    #   这里把宿主侧证据合并进一个视图再判（客人侧同名字段不覆盖宿主侧）。
    _hv = host_ev if isinstance(host_ev, dict) else {}
    # ★构建判据：INF DriverVer 必须由 BUILD_ID 派生（否则 PnP 认为“已是最新”⇒ 装旧映像）。
    _ib = as_int_strict(_hv.get("inf_driverver_build"))
    _bbid = as_int_strict(_hv.get("base_build_id"))
    if _bbid is not None:
        _prov_now = report.get("provider") if isinstance(report.get("provider"), dict) else {}
        _pb = None
        _diag_now = full_diag_snapshot(report)
        if isinstance(_diag_now, dict):
            _pb = as_int_strict(_diag_now.get("ProvBuildId"))
        checks.check(_pb == _bbid,
                     "基座一致性：客机实际 provider 构建号 == 基座快照名里的构建号",
                     "base_build_id=%r ProvBuildId=%r snapshot=%r（不等 ⇒ 基座与被测映像不一致）"
                     % (_bbid, _pb, _hv.get("base_snapshot")))
    checks.check(_ib is not None and _ib >= R1_MIN_PROV_BUILD,
                 "构建：INF DriverVer 与 BUILD_ID 同源（Provider 包可被判为新版本）",
                 "inf_driverver=%r inf_build=%r（缺失/旧值 ⇒ 部署会静默复用 DriverStore 旧包）"
                 % (_hv.get("inf_driverver"), _hv.get("inf_driverver_build")))
    _rv = dict(report) if isinstance(report, dict) else {}
    # ★**宿主字段一律以宿主为准（fail-closed）**：只要调用方给了 host_ev（哪怕空 dict），
    #   就强制覆盖这三个键 —— 否则客机报告若回显了同名键，就会冒充"宿主传了 1"。
    #   缺字段 ⇒ 保持 None ⇒ 判据走"必须可判（缺失即红）"分支。
    HOST_ONLY_FIELDS = ("reported_dev_flag", "provider_mode", "flags_txt")
    if host_ev is not None:
        for _k in HOST_ONLY_FIELDS:
            _rv[_k] = _hv.get(_k)
    else:
        for _k, _v in _hv.items():
            if _rv.get(_k) is None:
                _rv[_k] = _v
    # 两类开关证据：宿主 flags.txt（_rv）↔ 客机回读（_rv["provider"] 里的同名字段）
    judge_reported_dev(_rv, checks)
    judge_provider_gate(_rv, checks)
    # ★CONFORMANCE §5：系统自带工具验收（A1/A2/A3/A5/A8）
    _acc0 = (report.get("rw") or {}).get("accept") if isinstance(report.get("rw"), dict) else {}
    if isinstance(_acc0, dict):
        judge_sysacc(_acc0.get("sysacc"), checks)
    # ---- C0 取件 ----
    fetch = report.get("fetch") or {}
    for name in ITEM_NAMES:
        e = fetch.get(name) or {}
        want = job_shas.get(name, "")
        checks.check(e.get("ok") is True and (e.get("sha256") or "").lower() == want,
                     "取件 %s：访客侧 sha256 与清单一致且校验通过" % name,
                     "ok=%s got=%s" % (e.get("ok"), str(e.get("sha256"))[:16]))

    # ---- C1 RO 负对照（opt-in 闸门） ----
    ro = report.get("ro") or {}
    load = ro.get("load") or {}
    ro_diag = ro.get("diag") or {}
    checks.check(as_int(load.get("create_rc"), -1) == 0 and as_int(load.get("start_rc"), -1) == 0,
                 "C1 RO：服务装载成功（create_rc=0 ∧ start_rc=0）",
                 "create_rc=%s start_rc=%s query=%s" % (load.get("create_rc"), load.get("start_rc"),
                                                        str(load.get("query"))[:60]))
    checks.check(ro.get("mounted") is True and as_int(ro_diag.get("Mounted")) == 1,
                 "C1 RO：如实挂载（Mounted=1）", "diag=%s" % json.dumps(ro_diag, ensure_ascii=False)[:200])
    # ★2026-11-08（判据审计 S4）：原来用宽松 as_int，畸形值（如字符串）会被折成 0 而"≠1"成立 ⇒ 判绿。
    #   改用 as_int_strict：读不到/非数字一律 None，判据随之判红（缺失就是没读到，不许当 0）。
    _rw_ro = as_int_strict(ro_diag.get("RwMounted"))
    checks.check(_rw_ro is not None and _rw_ro != 1,
                 "C1 RO：未 opt-in 时**没有**进 RW（RwMounted≠1，且该字段必须真被读到）",
                 "RwMounted=%s" % ro_diag.get("RwMounted"))
    # ★B6-102（只增加严）：opt-in 的生效点下沉到"卷挂载"之后，RO 窗口必须**亲眼看到**驱动在挂载期
    #   读到 0 —— 否则"没进 RW"可能只是驱动压根没读注册表。RW 侧对应一条 RwOptinSeen=1。
    checks.check(as_int(ro_diag.get("RwOptinSeen"), -1) == 0,
                 "C1 RO：RO 挂载时驱动读到的 opt-in 真值为 0（RwOptinSeen=0，不是「读不到」）",
                 "RwOptinSeen=%s" % ro_diag.get("RwOptinSeen"))
    # ★audit-2：先做**集合级**校验（精确名字集合、各一次、必须 list 且元素是 dict），再逐条判四条件。
    judge_ro_probes(ro.get("probes"), checks)
    sha_patch = (ro.get("sha_patch") or "").lower()
    sha_ops = (ro.get("sha_after_ops") or "").lower()
    checks.check(bool(sha_patch) and sha_patch == sha_ops,
                 "C1 RO：写尝试之后介质字节零变化（取件基准=探针后）",
                 "patch=%s ops=%s" % (sha_patch[:16], sha_ops[:16]))
    # ★P5（只增）：上面那条是**访客自比自**（自己打签名后的 sha 与自己探针后的 sha）；
    #   这里把同一事实锚回**宿主权威**：访客算出「440..443 归零后」的介质 sha 必须等于宿主供件 vhd 的归一化 sha。
    #   探针/装载造成的任何越界写入（哪怕 1 字节）都会让它变红；磁盘签名位本就每次换新，归零后不参与比较 ⇒ 不误伤。
    norm_ops = (ro.get("norm_sha_after_ops") or "").lower()
    norm_base = (expect.get("__base_vhd_norm_sha") or "").lower()
    checks.check(bool(norm_ops) and bool(norm_base) and norm_ops == norm_base,
                 "C1 RO：探针后介质归一化 sha == 宿主供件基线（签名位 440..443 归零后逐字节相同）",
                 "got=%s base=%s" % (norm_ops[:16], norm_base[:16]))
    # ★accept-A5：RO 卷上**真实 Shell 复制**必须失败（写入保护），且源/介质零变化。
    judge_accept_ro(ro.get('accept') if isinstance(ro, dict) else {}, checks)
    # ★task-6（维护者 采纳建议 3）：run52 的决定性证据是 vds~Stopped，但它此前只在心跳里。
    #   现在 vds 状态是判据：首次 attach 前必须 Running，且该次 attach 必须走 mount-diskimage
    #   —— 否则认定「vds 退化」并判红：vds 停着时后退分支不走 Mount-DiskImage，
    #   rc 仍可能为 0，等于让 vds 回归伪装成绿。
    caps = report.get("caps") or {}
    _svc = str(caps.get("svc") or "")
    # ★task-11-B（**只增加严**）：caps.svc 从子串匹配改成**严格 token 解析**。
    #   旧写法 "VDS~RUNNING" in _svc.upper() 会让 prefixVDS~RUNNINGsuffix / vds~Running(BOGUS)
    #   / 被心跳日志污染拼接的串通过（task-8 审计 B1）。现在按逗号切 token、按 ~ 切
    #   name/status，要求 vds 这个**完整 token** 的状态就是 running；缺失 / 字段为空 /
    #   状态不在白名单 / vds 同名重复 各自单独判红，并打印实际解析结果。
    _svc_vds, _svc_struct, _svc_uniq, _svc_detail = judge_svc_caps(_svc)
    checks.check(_svc_vds,
                 "C1 RO：首次 attach 前 vds 在跑（caps.svc 严格 token 解析出 vds~Running）",
                 "%s vds_before=%s start_rc=%s" % (_svc_detail, caps.get("vds_before"),
                                                  caps.get("vds_start_rc")))
    checks.check(_svc_struct,
                 "C1 RO：caps.svc 结构完整（逗号切分、name~status 均非空、状态在白名单、无重名）",
                 _svc_detail)
    checks.check(_svc_uniq,
                 "C1 RO：caps.svc 里 vds 恰好出现一次（同名多次可能掩盖一次 Stopped）",
                 _svc_detail)
    checks.check(str(caps.get("vds_after") or "") == "Running",
                 "C1 RO：vds 拉起后状态真为 Running（不是 Start-Service 报成功就算）",
                 "vds_after=%s start_rc=%s err=%s" % (caps.get("vds_after"), caps.get("vds_start_rc"), caps.get("vds_start_err")))
    _att0 = ((ro.get("attempts") or []) or [{}])[0] or {}
    # ★task-11-C（只增加严）：把「首次 attach 的机制」与「vds 是否退化」拆成**两条独立判据**。
    #   旧写法一条判据同时承担两件事（既要知道怎么挂上的，又要证明 vds 没退化），
    #   于是 agent 的 diskpart/task fallback 一旦成功，就和它互相否决（task-8 审计 C1）。
    #   拆开之后：机制判据接受三种真机制（回答「怎么挂上的」）；vds 判据仍只认
    #   mount-diskimage（回答「vds 退化那条后退分支有没有发生」），命中即红并注明 vds 退化。
    #   旧版 1 条 ⇒ 新版 2 条，判据总数增加、红点更细。
    _first_how = (_att0.get("how") or "")
    _first_mech_ok, _first_vds_ok = judge_first_attach(_first_how)
    checks.check(_first_mech_ok,
                 "C1 RO：首次 attach 走了已知机制（how ∈ mount-diskimage/diskpart/task）",
                 "first_how=%s n=%d" % (_first_how, len(ro.get("attempts") or [])))
    checks.check(_first_vds_ok,
                 "C1 RO：首次 attach 走 mount-diskimage（vds 未退化；diskpart/task ⇒ vds 退化）",
                 "first_how=%s vds_before=%s vds_after=%s n=%d" % (
                     _first_how, caps.get("vds_before"), caps.get("vds_after"),
                     len(ro.get("attempts") or [])))
    at = ro.get("attach") or {}
    checks.check(as_int(at.get("rc"), -1) == 0, "C1 RO：介质挂载动作成功（attach rc=0）",
                 "how=%s out=%s" % (at.get("how"), str(at.get("out"))[-160:]))
    # ★B6-76（只增）：rc=0 不等于"真挂了"。how 必须落在已知机制上；assume-attached 只能算"跳过"，
    #   必须由 verified（独立真值查询）背书，否则「rc=0」可以被"什么都不做"满足。
    _how = (at.get("how") or "")
    checks.check(_how in ("mount-diskimage", "diskpart", "task", "already"),
                 "C1 RO：挂载走了已知机制（how ∈ mount-diskimage/diskpart/task/already）", "how=%s" % _how)
    # ★task-6：不再给 already 开特批。实测 AttachVhd 的 already 分支也会算 verified=True，
    #   而记录层旧版本**根本没把 verified 带出来** ⇒ 这条在 mount-diskimage 路径上永远红（不是“真红”而是“永不可达”）。
    #   现在 agent 如实带出 verified，该判据才真正有意义；特批也就不必要了。
    checks.check(at.get("verified") is True,
                 "C1 RO：挂载后独立真值自证（verified=True，字段必须为 true）", "verified=%s how=%s" % (at.get("verified"), _how))
    checks.check(at.get("timed_out") is False, "C1 RO：介质挂载动作没有超时（字段必须在场且为 false）",
                 "timed_out=%s" % at.get("timed_out"))
    # ★task-6（维护者 采纳建议 2）：detach 此前只落证据、从不判绿。
    #   vds 已确定性拉起后，摘盘不再是「看运气」：rc / how 白名单 /
    #   独立真值（摘完 Attached=False）/ 无超时，四条都必须成立。
    _det = ro.get("detach") or {}
    _dh = (_det.get("how") or "")
    checks.check(as_int(_det.get("rc"), -1) == 0, "C1 RO：摘除成功（detach rc=0）",
                 "how=%s out=%s" % (_dh, str(_det.get("out"))[-120:]))
    checks.check(_dh in ("dismount-diskimage", "skip"),
                 "C1 RO：摘除走了已知机制（how ∈ dismount-diskimage/skip；退化为 diskpart/task/locked 判红）",
                 "how=%s" % _dh)
    checks.check(_det.get("verified") is True, "C1 RO：摘除后独立真值（Attached=False）",
                 "verified=%s" % _det.get("verified"))
    checks.check(_det.get("timed_out") is False, "C1 RO：摘除动作没有超时（字段必须在场且为 false）",
                 "timed_out=%s" % _det.get("timed_out"))

    # ---- C1 RO 负对照①（P6）：坏 MZ 的驱动变体必须装载失败 ----
    #   ★为什么它可以跟正常流程共用同一次启动：坏镜像永远不会真的装载成功 ⇒ 不存在
    #     「装载后不可卸载」的冲突（DriverUnload=NULL ⇒ 切模式必须重启）。neg②/③ 那类「能装载、
    #     但必须拦住它」的变体才必须单独占一轮启动。
    #   ★牙齿（对齐 RO p6 neg1，并补它没有的两条）：只断言 start_rc≠0 会被「服务根本没建出来 /
    #     路径写错」糊弄过去 ⇒ 同时要求 create_rc=0 与 STATE 在场且不含 RUNNING。
    #     下面还有一条正对照：好驱动装载后的 STATE 必须真能看到 RUNNING ⇒ 证明「不含 RUNNING」
    #     这个判据本身没瞎。类型校验一律 fail-closed（缺字段 ≠ 通过）。
    n1 = ro.get("neg1") or {}
    _n1_present = n1.get("present")
    _n1_create = n1.get("create_rc")
    _n1_start = n1.get("start_rc")
    _n1_state = str(n1.get("state") or "")
    checks.check(_n1_present is True,
                 "C1 RO 负对照①：坏 MZ 变体已送达并可用（present=True）",
                 "present=%s err=%s" % (_n1_present, n1.get("err")))
    checks.check(isinstance(_n1_create, int) and _n1_create == 0,
                 "C1 RO 负对照①：变体的服务确实建出来了（create_rc=0，排除「服务不存在」式假绿）",
                 "create_rc=%s create_out=%s" % (_n1_create, str(n1.get("create_out"))[:120]))
    checks.check(isinstance(_n1_start, int) and _n1_start != 0,
                 "C1 RO 负对照①：坏 MZ 变体装载失败（start_rc≠0，字段必须在场）",
                 "start_rc=%s out=%s" % (_n1_start, str(n1.get("start_out"))[-160:]))
    checks.check(bool(_n1_state) and "RUNNING" not in _n1_state.upper(),
                 "C1 RO 负对照①：坏 MZ 变体没有在跑（STATE 在场且不含 RUNNING）",
                 "state=%s" % _n1_state)
    _lstate = str(load.get("state") or "")
    checks.check("RUNNING" in _lstate.upper(),
                 "C1 RO 正对照：好驱动装载后 STATE 真能看到 RUNNING（证明负①那条判据没瞎）",
                 "state=%s" % _lstate)

    # ---- C2 RW 挂载闸门真值 ----
    agent = report.get("agent") or {}
    checks.check(isinstance(agent, dict), "报告带 agent 启动锚点对象（缺失即红）", "agent=%s" % type(agent).__name__)
    checks.check(bool(agent.get("id")) and bool(agent.get("stamp")),
                 "报告带本轮 agent id/stamp（禁止拿旧报告冒充）",
                 "id=%s stamp=%s" % (str(agent.get("id"))[:16], agent.get("stamp")))
    checks.check(bool(agent.get("boot")) and agent.get("boot") != "(读不到)",
                 "报告带可解析的 Win32_OperatingSystem LastBootUpTime（启动锚点）",
                 "boot=%s" % agent.get("boot"))
    rw = report.get("rw") or {}
    rload = rw.get("load") or {}
    rd = rw.get("diag_after") or {}
    checks.check(as_int(rload.get("start_rc"), -1) == 0, "C2 RW：服务启动成功（start_rc=0）",
                 "query=%s" % str(rload.get("query"))[:60])
    # ★B6-102（只增）：RO→RW 不再靠重启（run83-88 的关机流程卡死），改为同一次启动内
    #   「改注册表 → 摘盘 → 重新挂」。三条新判据把"切换方式"钉成可判事实，并把 1056 的语义写死：
    #   ① 切换方式字段必须在场（布尔），② 服务此刻必须真在跑（sc query STATE），
    #   ③ 若申报同启动切换，则 RW 必须是**沿用** RO 阶段已装载的实例：已运行码 1056 ∧ RO 阶段装载成功。
    #   ③ 让"同启动"不能被伪造成"又装载了一次"：真的重装过一次的路径 raw 码不可能是 1056。
    _sb = rw.get("same_boot")
    checks.check(isinstance(_sb, bool),
                 "C2 RW：切换方式在场（same_boot 为布尔，缺字段即红）", "same_boot=%s" % _sb)
    checks.check(rload.get("state_running") is True,
                 "C2 RW：服务真实在跑（sc query 的 STATE 含 RUNNING，不信 start_rc 一面之词）",
                 "state=%s" % str(rload.get("state"))[:120])
    if _sb is True:
        checks.check(rload.get("already_running") is True and as_int(rload.get("start_raw_rc"), -1) == 1056,
                     "C2 RW：同启动切换 ⇒ 如实记到「服务已在运行」（already_running=True ∧ start_raw_rc=1056）",
                     "already=%s raw=%s" % (rload.get("already_running"), rload.get("start_raw_rc")))
        checks.check(as_int((ro.get("load") or {}).get("start_rc"), -1) == 0,
                     "C2 RW：同启动切换 ⇒ 沿用实例确实由 RO 阶段装载成功（ro.load.start_rc=0）",
                     "ro_start_rc=%s" % (ro.get("load") or {}).get("start_rc"))
    else:
        checks.check(as_int(rload.get("start_raw_rc"), -1) == 0,
                     "C2 RW：非同启动 ⇒ 本阶段必须自己装载成功（start_raw_rc=0，不许沿用旧实例）",
                     "raw=%s" % rload.get("start_raw_rc"))
    checks.check(rw.get("mounted") is True and as_int(rd.get("Mounted")) == 1,
                 "C2 RW：如实挂载（Mounted=1）")
    checks.check(as_int(rd.get("RwMounted")) == 1 and as_int(rd.get("JrnBound")) == 1,
                 "C2 RW：**写路径闸门真值 = 日志桥在线**（RwMounted=1 ∧ JrnBound=1）",
                 "RwMounted=%s JrnBound=%s" % (rd.get("RwMounted"), rd.get("JrnBound")))
    checks.check(as_int(rd.get("StepOk")) == 8, "C2 RW：挂载路径 8 步全绿（StepOk=8）",
                 "StepOk=%s StepTry=%s" % (rd.get("StepOk"), rd.get("StepTry")))
    # ★B6-102（只增加严）：opt-in 真值必须在**挂载期**被读到 1 —— 这是"改注册表就能切 RW"的直接证据，
    #   也把 RO 侧那条 RwOptinSeen=0 配成正反对照（同一函数、同一次启动、只是注册表变了）。
    checks.check(as_int(rd.get("RwOptinSeen")) == 1,
                 "C2 RW：RW 挂载时驱动重读到 opt-in=1（RwOptinSeen=1）",
                 "RwOptinSeen=%s" % rd.get("RwOptinSeen"))
    at2 = rw.get("attach") or {}
    checks.check(as_int(at2.get("rc"), -1) == 0, "C2 RW：介质挂载动作成功（attach rc=0）",
                 "how=%s out=%s" % (at2.get("how"), str(at2.get("out"))[-160:]))
    checks.check(at2.get("timed_out") is False, "C2 RW：介质挂载动作没有超时（字段必须在场且为 false）",
                 "timed_out=%s" % at2.get("timed_out"))
    # ★accept-A1/A2/A3：真实 MountMgr 卷入口 + Shell 复制 + 属性/容量（全部 fail-closed）。
    _acc = rw.get("accept") or {}
    judge_accept_vol(_acc.get("vol"), checks)
    # ★task-31：内核侧卷判别（DISCRIMINATE 第 1 步）——先分清内核有没有卷，再谈用户态
    judge_kernel_volume(rw, checks)
    # ★task-14：层①（MountMgr 系统枚举）与层②（Storage 认领）并列 + 分层归因。
    #   只增判据：不改变上面任何一条的判定，只把"断在哪一层"钉成事实。
    judge_volume_layers(report, checks)
    judge_accept_copy(_acc.get("copy"), checks)
    judge_accept_props(_acc.get("props"), checks)
    judge_accept_shellns(_acc.get("shell_ns"), checks)
    judge_accept_ui(_acc.get("ui"), checks)
    judge_accept_fmt(_acc.get("fmt"), checks)
    judge_oob_write(rw.get("oob"), checks)
    # A/B 对照（0x7F 能否被认领）：证据在 report.claim
    judge_claim_probes(report.get("claim"), checks)
    # 原生 provider：PnP devnode + PDO-backed MountDev 查询必须先有硬证据
    judge_provider_evidence(report.get("provider"), checks)
    # ★task-19：两条卷身份路径各自独立验证（INF 不是兜底，是客户环境的真实路径）
    judge_volume_identity_paths(report.get("provider"), report, checks)
    # ★task-21 追加：有界命令三态可归因（rc=-1 不再既当"超时"又当"没跑"）
    judge_bounded_run_states(report.get("provider"), checks)
    # 卷身份（架构审计主轴）：真实 Volume GUID / FSCTL_IS_VOLUME_MOUNTED / 精确错误码
    judge_mount_identity(report.get("mount_identity"), checks, full_diag_snapshot(report))
    # ★task-28：卷诞生条件改轴 —— 层①（到达通道）是通过条件，层② 是平台边界。
    judge_mount_layer_axis(report.get("mount_identity"), checks)
    # ★task-28：N1 边界声明（带轴A/C 前置）+ N5 反向对照
    judge_boundary_declaration(report.get("mount_identity"), report.get("claim"), checks)
    # ★task-29：0x07（产品默认）下必须真的出生卷
    judge_recognized_shape_volume(report.get("claim"), checks)
    # ★task-17/18：R1 首轮判据（仅 --child-vol 轮次启用；未启用时零判据，旧计数逐字不变）
    judge_r1_child_volume(report, checks, child_vol=child_vol)
    # VBox 后端热插（只在 report.vm_backend.backend=='vbox' 时生效；qemu 轮自动跳过）
    judge_vbox_hotplug(report.get("vm_backend"), checks)
    # ★A4 宿主权威回读：stfs_use 直接读 blank.vhd（卷标 + 根目录）

    # ★task-6（维护者 采纳建议 1）：RW 的 attach 此前只判 rc/timed_out，没有 how 白名单、没有 verified
    #   （RO 侧有）。⇒ how=none / how=already 都能凭 rc=0 通过；而 RW 开工时「已附加」只可能
    #   是上一轮 detach 没真摘（0x13A 双附加现场） ⇒ RW 明确不许 already。
    _how2 = (at2.get("how") or "")
    checks.check(_how2 in ("mount-diskimage", "task", "diskpart"),
                 "C2 RW：挂载走了已知机制（how ∈ mount-diskimage/task/diskpart；**RW 不许 already**）",
                 "how=%s" % _how2)
    checks.check(at2.get("verified") is True,
                 "C2 RW：挂载后独立真值自证（verified=True）",
                 "verified=%s how=%s" % (at2.get("verified"), _how2))
    # ★task-6：RW 的 detach 同样补四条（最后这次摘盘决定介质能不能交回、H1/H2 能不能成立）。
    _d2 = rw.get("detach") or {}
    _dh2 = (_d2.get("how") or "")
    checks.check(as_int(_d2.get("rc"), -1) == 0, "C2 RW：摘除成功（detach rc=0）",
                 "how=%s out=%s" % (_dh2, str(_d2.get("out"))[-120:]))
    checks.check(_dh2 in ("dismount-diskimage", "skip"),
                 "C2 RW：摘除走了已知机制（how ∈ dismount-diskimage/skip；退化为 diskpart/task/locked 判红）",
                 "how=%s" % _dh2)
    checks.check(_d2.get("verified") is True, "C2 RW：摘除后独立真值（Attached=False）",
                 "verified=%s" % _d2.get("verified"))
    checks.check(_d2.get("timed_out") is False, "C2 RW：摘除动作没有超时（字段必须在场且为 false）",
                 "timed_out=%s" % _d2.get("timed_out"))

    gate_ok = (as_int(rd.get("RwMounted")) == 1 and as_int(rd.get("JrnBound")) == 1)
    ops = rw.get("ops") or {}
    pre = "C2 闸门未成立 ⇒ " if not gate_ok else ""

    # ---- C3 写（创建 + 两笔 + flush + 诊断增量） ----
    # ★B6-105（只增加严）：先证明"RW 卷根真的可寻址"。run95 的 lockdiag 直接给出答案：
    #   驱动现场 DevSeq=3，agent 却按 2 去开 ⇒ 0xC000003A(OBJECT_PATH_NOT_FOUND)，IoWrites=0，
    #   一个字节都没写。这条判据把"设备号选对"与"写动作"分成两件事，红点更清楚。
    checks.check(rw.get("root_ok") is True,
                 "C3 写：RW 卷根可寻址（root_ok=True；False ⇒ 设备号选错，后面的写全在打空气）",
                 "root_ok=%s dev_idx=%s dev_seq_now=%s" % (rw.get("root_ok"), rw.get("dev_idx"),
                                                           rw.get("dev_seq_now")))
    cr = ops.get("create") or {}
    checks.check(cr.get("ok") is True,
                 pre + "C3 写：建文件成功（CreateFileW CREATE_NEW）", "ok=%s last=%s" % (cr.get("ok"), cr.get("last")))
    ws = ops.get("writes") or []
    want_puts = [A_SPLIT, A_LEN - A_SPLIT]
    checks.check(len(ws) == 2, "C3 写：两笔写都有观测（%d 条）" % len(ws))
    for i, w in enumerate(ws):
        want = want_puts[i] if i < len(want_puts) else -1
        checks.check(w.get("ok") is True and as_int(w.get("put"), -1) == want,
                     pre + "C3 写：第 %d 笔写全量（put==%d）" % (i + 1, want),
                     "ok=%s put=%s want=%s last=%s" % (w.get("ok"), w.get("put"), want, w.get("last")))
    fl = ops.get("flush") or {}
    checks.check(fl.get("ok") is True, pre + "C3 写：FlushFileBuffers 成功", "last=%s" % fl.get("last"))
    db = rw.get("diag_before")
    da = rd
    db_valid = isinstance(db, dict) and bool(db)
    checks.check(db_valid, "C3-C8：diag_before 为非空对象（缺失/读失败不得按 0 计算）",
                 "diag_before=%s" % type(db).__name__)
    if not db_valid:
        db = {}
    # ★2026-11-07 交接修（问题1 + 问题5）——诊断判据全面 fail-closed：
    #   ① diag_after 也必须是本轮真实非空读数（Diag 任何失败都返回空表 ⇒ 必须判红，不许当 0）；
    #   ② diag_after 不许等于 diag_before（那是 agent 旧实现的占位副本，会让 Mounted=1 等判据假绿）；
    #   ③ 每个计数器两侧都必须在场且为整数；缺失一律判红 —— 不再用 as_int(...,0) 把缺失伪装成 0。
    da_valid = isinstance(da, dict) and bool(da)
    checks.check(da_valid, "C3-C8：diag_after 为非空对象（缺失/读失败不得按 0 计算）",
                 "diag_after=%s" % type(da).__name__)
    if not da_valid:
        da = {}
    checks.check(not (db_valid and da_valid and db == da),
                 "C3-C8：diag_after 不是 diag_before 的占位副本（生命周期必须留下新读数）",
                 "before_keys=%d after_keys=%d" % (len(db), len(da)))

    def _diag_counter(name):
        """诊断计数器增量：两侧都必须真实在场且为整数，否则返回 None（调用方据此判红）。"""
        lo = as_int_strict(db.get(name))
        hi = as_int_strict(da.get(name))
        if lo is None or hi is None:
            return None, lo, hi
        return hi - lo, lo, hi

    n_write = as_int_strict(ops.get("write_ops"))
    checks.check(n_write is not None and n_write >= 0,
                 pre + "C3 写：访客自报写次数 write_ops 必须在场且为整数（缺失不得按 0 处理）",
                 "write_ops=%s" % ops.get("write_ops"))
    if n_write is None:
        n_write = 0
    d_wr, b_wr, a_wr = _diag_counter("UmWrOk")
    d_cr, b_cr, a_cr = _diag_counter("UmCreOk")
    checks.check(d_wr is not None and d_wr >= max(1, n_write),
                 pre + "C3 写：内核侧写回执增量 ≥ 访客自报写次数（UmWrOk 增量 %s ≥ %d，阈值 max(1,n_write)）"
                 % ("缺失" if d_wr is None else d_wr, max(1, n_write)),
                 "before=%s after=%s" % (b_wr, a_wr))
    checks.check(d_cr is not None and d_cr >= 1,
                 pre + "C3 写：内核侧建文件回执增量 ≥1（UmCreOk 增量 %s）"
                 % ("缺失" if d_cr is None else d_cr),
                 "before=%s after=%s" % (b_cr, a_cr))
    checks.check(as_int_strict(da.get("UmWrSt")) == 0,
                 pre + "C3 写：最后一次写以成功收尾（UmWrSt=0，缺字段即红）",
                 "UmWrSt=%s" % da.get("UmWrSt"))

    # ---- C4 读回 ----
    rb = ops.get("readback") or {}
    want_sha_a = sha256_bytes(pat_a())
    checks.check(rb.get("ok") is True and as_int(rb.get("len"), -1) == A_LEN,
                 pre + "C4 读回：独立只读句柄读回 6144 B", "ok=%s len=%s err=%s" % (rb.get("ok"), rb.get("len"), str(rb.get("err"))[:80]))
    checks.check((rb.get("sha256") or "").lower() == want_sha_a,
                 pre + "C4 读回：内容 sha256 == 宿主按同生成式算出的期望",
                 "got=%s want=%s" % (str(rb.get("sha256"))[:16], want_sha_a[:16]))

    # ---- C5 改名 ----
    rn = ops.get("rename") or {}
    checks.check(rn.get("ok") is True, pre + "C5 改名：FileRenameInfo 成功",
                 "ok=%s last=%s" % (rn.get("ok"), rn.get("last")))
    checks.check(as_int(ops.get("old_open_last"), -1) == 2,
                 pre + "C5 改名：旧名再打开 ERROR_FILE_NOT_FOUND（last=2）", "last=%s" % ops.get("old_open_last"))
    no = ops.get("new_open") or {}
    checks.check(no.get("ok") is True and (no.get("sha256") or "").lower() == want_sha_a,
                 pre + "C5 改名：新名可读且内容 sha 不变", "ok=%s sha=%s" % (no.get("ok"), str(no.get("sha256"))[:16]))
    checks.check(has_name(ops.get("ls_after") or "", FILE_A1) and not has_name(ops.get("ls_after") or "", FILE_A0),
                 pre + "C5 改名：目录枚举里旧名消失、新名出现")

    # ---- C6 属性 ----
    a = ops.get("attrs") or {}
    want_ft = iso_to_ft(TARGET_WT_ISO)
    got_ft = as_int(a.get("got_wt_ft"), -1)
    delta_s = abs(got_ft - want_ft) / 10000000.0 if got_ft >= 0 else 1e9
    checks.check(a.get("set_ok") is True, pre + "C6 属性：FileBasicInfo 设置成功",
                 "set_ok=%s last=%s" % (a.get("set_ok"), a.get("set_last")))
    checks.check(delta_s <= 2.0, pre + "C6 属性：读回 LastWriteTime 与设置值差 ≤2 s",
                 "got=%s want=%s Δ=%.3fs" % (got_ft, want_ft, delta_s))
    checks.check(a.get("has_readonly") is True, pre + "C6 属性：读回含 FILE_ATTRIBUTE_READONLY",
                 "attr=%s" % a.get("got_attr"))
    checks.check(a.get("clear_ok") is True and a.get("readonly_after_clear") is False,
                 pre + "C6 属性：清 READONLY 后读回该位为 0",
                 "clear_ok=%s after=%s" % (a.get("clear_ok"), a.get("readonly_after_clear")))
    si = as_int_strict(ops.get("si_ops"))
    checks.check(si is not None and si >= 0,
                 pre + "C6 属性：访客自报 SET_INFORMATION 次数 si_ops 必须在场且为整数（缺失不得按 0 处理）",
                 "si_ops=%s" % ops.get("si_ops"))
    if si is None:
        si = 0
    d_si, b_si, a_si = _diag_counter("UmSiOk")
    checks.check(d_si is not None and d_si >= max(1, si),
                 pre + "C6 属性：内核侧 SET_INFORMATION 回执增量 ≥ 访客自报次数（%s ≥ %d）"
                 % ("缺失" if d_si is None else d_si, si),
                 "UmSiOk before=%s after=%s" % (b_si, a_si))

    # ---- C7 截断（增补） ----
    tr = ops.get("trunc") or {}
    checks.check(tr.get("ok") is True, pre + "C7 截断：FileEndOfFileInfo 成功",
                 "ok=%s last=%s" % (tr.get("ok"), tr.get("last")))
    checks.check(as_int(tr.get("len"), -1) == 4096 and (tr.get("sha256") or "").lower() == sha256_bytes(pat_a(4096)),
                 pre + "C7 截断：读回 4096 B 且 sha == 期望前 4096 B",
                 "len=%s sha=%s" % (tr.get("len"), str(tr.get("sha256"))[:16]))

    # ---- C8 删除 ----
    dl = ops.get("delete") or {}
    checks.check(dl.get("ok") is True, pre + "C8 删除：FileDispositionInfo 成功",
                 "ok=%s last=%s" % (dl.get("ok"), dl.get("last")))
    checks.check(as_int(ops.get("reopen_after_delete_last"), -1) in (2, 3),
                 pre + "C8 删除：删后重开失败（last∈{2,3}）", "last=%s" % ops.get("reopen_after_delete_last"))
    _lsdel = ops.get("ls_after_del") or ops.get("ls_after") or ""
    checks.check(bool(_lsdel.strip()) and not has_name(_lsdel, FILE_A1),
                 pre + "C8 删除：目录枚举里已无该名（枚举内容必须非空，空串不算证据）")
    d_cu, b_cu, a_cu = _diag_counter("UmCuOk")
    checks.check(d_cu is not None and d_cu >= 1,
                 pre + "C8 删除：内核侧 CLEANUP 落碑回执增量 ≥1（UmCuOk 增量 %s）"
                 % ("缺失" if d_cu is None else d_cu),
                 "before=%s after=%s" % (b_cu, a_cu))

    # ---- 见证文件（落盘见证，宿主侧核对） ----
    wt = ops.get("witness") or {}
    checks.check(wt.get("ok") is True and (wt.get("sha256") or "").lower() == sha256_bytes(pat_w()),
                 pre + "见证文件：写出 8192 B 且访客侧回读 sha 正确",
                 "ok=%s len=%s sha=%s" % (wt.get("ok"), wt.get("len"), str(wt.get("sha256"))[:16]))


def judge_host(vh: dict, checks: Checks) -> None:
    for k, label in (("upload_ok", "H1 宿主：收到访客交回的介质"), ("unwrap_ok", "H1 宿主：VHD 页脚剥离成功")):
        detail = "bytes=%s how=%s" % (vh.get("upload_bytes"), vh.get("unwrap_how"))
        checks.check(vh.get(k) is True, label, detail)
    checks.check(vh.get("changed") is True,
                 "H1 宿主：归一化后介质 sha 与供件基线**不同**（写入真落盘，不是内存假绿）",
                 "base=%s got=%s" % (str(vh.get("base_norm_sha"))[:16], str(vh.get("got_norm_sha"))[:16]))
    for key, label in (("probe_rc", "H1 宿主：stfs_use probe rc=0（卷可核身）"),
                       ("ledger_rc", "H1 宿主：stfs_use ledger rc=0（写后总账仍自洽）")):
        checks.check(as_int(vh.get(key), -1) == 0, label, "rc=%s out=%s" % (vh.get(key), str(vh.get(key + "_out"))[-160:]))
    txt = vh.get("ls_root") or ""
    checks.check(has_name(txt, FILE_W) and not has_name(txt, FILE_A0) and not has_name(txt, FILE_A1),
                 "H1 宿主：根目录有见证文件、无主流程两名字")
    checks.check(as_int(vh.get("witness_stat_size"), -1) == W_LEN,
                 "H1 宿主：stfs_use stat 见证文件尺寸 == 8192", "size=%s" % vh.get("witness_stat_size"))
    checks.check((vh.get("witness_get_sha") or "").lower() == sha256_bytes(pat_w()),
                 "H1 宿主：stfs_use get 见证文件 sha == 期望（盘上逐字节对）",
                 "got=%s" % str(vh.get("witness_get_sha"))[:16])
    wlen, wsha = vh.get("old_len"), (vh.get("old_sha") or "").lower()
    checks.check(bool(wsha) and (vh.get("expect_old_sha") or "").lower() == wsha,
                 "H2 宿主：旧数据 /c/g 逐字节不变（RW 写没踩别人）",
                 "got=%s expect=%s" % (wsha[:16], str(vh.get("expect_old_sha"))[:16]))
    checks.check(vh.get("evidence_unchanged") is True,
                 "H3 宿主：只读核对前后证据镜像 sha 相同（判据自身零写）",
                 "before=%s after=%s" % (str(vh.get("evidence_sha_before"))[:16], str(vh.get("evidence_sha_after"))[:16]))


# --------------------------------------------------------------------------------------
# 宿主侧：把访客交回的介质重新挂载核对（判据 H1/H2/H3）
# --------------------------------------------------------------------------------------
def verify_host_medium(vhd_path: Path, work: Path, expect: dict, checks: Checks, do_judge: bool = True) -> dict:
    out = {"path": str(vhd_path)}
    if not vhd_path.is_file():
        out["upload_ok"] = False
        if do_judge:
            judge_host(out, checks)
        return out
    data = vhd_path.read_bytes()
    out["upload_ok"] = len(data) > 0
    out["upload_bytes"] = len(data)
    raw, how = vhd_to_raw(data)
    out["unwrap_ok"] = bool(raw) and len(raw) % 512 == 0
    out["unwrap_how"] = how
    ev = work / "evidence_raw.img"
    ev.write_bytes(raw)
    out["evidence_sha_before"] = sha256_file(ev)
    try:
        exe = ensure_use()
    except Exception as exc:
        out["error"] = "stfs_use 不可用：%s" % exc
        if do_judge:
            judge_host(out, checks)
        return out

    for key, args in (("probe", ("probe",)), ("ledger", ("ledger",))):
        cp = use_run(exe, ev, *args)
        out[key + "_rc"] = cp.returncode
        out[key + "_out"] = (cp.stdout or "") + (cp.stderr or "")
    cp = use_run(exe, ev, "ls", "/")
    out["ls_root"] = (cp.stdout or "") + (cp.stderr or "")
    out["ls_rc"] = cp.returncode
    cp = use_run(exe, ev, "stat", "/" + FILE_W)
    st = (cp.stdout or "") + (cp.stderr or "")
    out["stat_rc"] = cp.returncode
    out["witness_stat_size"] = kv_int(st, "size")
    out["witness_stat_out"] = st
    got_f = work / "host_witness.bin"
    if got_f.exists():
        got_f.unlink()
    use_run(exe, ev, "get", "/" + FILE_W, "--out", str(got_f))
    out["witness_get_sha"] = sha256_file(got_f) if got_f.is_file() else None
    # 旧数据：优先用 expect.json 里 /c/g 的真值；拿不到就现场读一遍当基准
    old_f = work / "host_old.bin"
    use_run(exe, ev, "get", "/c/g", "--out", str(old_f))
    out["old_sha"] = sha256_file(old_f) if old_f.is_file() else None
    out["old_len"] = old_f.stat().st_size if old_f.is_file() else None
    el, esha = expect_sha(expect, "/c/g")
    out["expect_old_sha"] = esha
    out["expect_old_len"] = el
    out["evidence_sha_after"] = sha256_file(ev)
    out["evidence_unchanged"] = out["evidence_sha_before"] == out["evidence_sha_after"]
    out["base_norm_sha"] = expect.get("__base_norm_sha")
    out["got_norm_sha"] = norm_sha(raw)
    out["changed"] = bool(out["base_norm_sha"]) and out["got_norm_sha"] != out["base_norm_sha"]
    if do_judge:
        judge_host(out, checks)
    return out


def extract_medium(upload_path: Path, work: Path) -> tuple:
    """访客交回的是 tar.gz（首选）或原样 VHD（退路）⇒ 统一还原成 medium.vhd。"""
    dst = work / "guest_medium.vhd"
    data = upload_path.read_bytes()
    try:
        with tarfile.open(fileobj=__import__("io").BytesIO(data), mode="r:gz") as tf:
            for m in tf.getmembers():
                if m.isfile() and m.name.lower().endswith(".vhd"):
                    f = tf.extractfile(m)
                    if f is not None:
                        dst.write_bytes(f.read())
                        return dst, "tgz"
    except Exception:
        pass
    dst.write_bytes(data)
    return dst, "raw"


# --------------------------------------------------------------------------------------
def selftest_judge() -> int:
    """task-11 的**离线自测**：零磁盘、零 VM，只把合成样本喂给判据的唯一实现点。

    覆盖（task 要求的最小集 + 两侧负对照）：
      B) caps.svc：空串 / 污染串（前后缀 / 状态带后缀 / 日志拼接）/ 正确串 /
         缺 vds / 状态不在白名单 / 字段为空 / vds 同名重复 / 无 ~ 的垃圾 token；
         并**专门钉住**旧子串判据会绿、新判据点名判红的那类污染串（判据有牙）。
      C) 首次 how：mount-diskimage（两条都绿）/ diskpart、task（机制绿 + vds 退化红）/
         already、空、未知值（两条都红）。

    返回 0 = 全绿；1 = 有不符合期望的样本（即判据口径被改坏了）。
    """
    fails = []

    def expect(cond, label, detail=""):
        ok = bool(cond)
        log(("  [绿] " if ok else "  [红] ") + label + (("  ——  " + detail) if detail else ""))
        if not ok:
            fails.append(label)
        return ok

    log("=" * 78)
    log("★task-11 判据离线自测（B：caps.svc 严格 token；C：首次 how 的两条独立判决）")
    log("=" * 78)

    # ---- B：caps.svc ----
    # (svc, 期望整体绿?, 说明)
    svc_cases = [
        ("", False, "空串"),
        ("   ", False, "全空白"),
        ("vhdmp~Running,VirtualDisk~Running", False, "缺 vds token"),
        ("vhdmp~Running,vds~Stopped", False, "vds 不是 Running"),
        ("vhdmp~Running,vds~Paused", False, "白名单内但非 Running"),
        ("VDS~RUNNING", True, "单 token 正确（大小写不敏感）"),
        ("vhdmp~Running,vds~Running,VirtualDisk~Running", True, "正常三 token"),
        ("vhdmp~Running, vds~ Running ", True, "带空格（strip 后仍正确）"),
        ("prefixVDS~RUNNINGsuffix", False, "污染串：前后缀（旧子串判据会绿）"),
        ("vhdmp~Running,vds~Running(BOGUS),VirtualDisk~Running", False,
         "污染串：状态带后缀（旧子串判据会绿）"),
        ("[hb] vhdmp~Running,vds~Running", False, "污染串：日志前缀粘在 token 上"),
        ("vhdmp~Running,vds~", False, "状态为空"),
        ("vhdmp~Running,~Running", False, "名字为空"),
        ("vhdmp~Running,vds~Running,vds~Stopped", False, "vds 同名重复（第二次是 Stopped）"),
        ("vhdmp~Running,vds~Running,garbage-token", False, "有无 ~ 的垃圾 token"),
        ("vhdmp~Running,vds~Unknown", False, "状态不在白名单"),
    ]
    for svc, want, why in svc_cases:
        vds_ok, struct_ok, uniq, detail = judge_svc_caps(svc)
        got = bool(vds_ok and struct_ok and uniq)
        expect(got == want, "B caps.svc：%s ⇒ %s" % (why, "绿" if want else "红"), detail)

    # B 的牙：这几条**旧判据（子串匹配）会绿**，新判据必须红——否则等于没改。
    for svc in ("prefixVDS~RUNNINGsuffix",
                "vhdmp~Running,vds~Running(BOGUS),VirtualDisk~Running",
                "[hb] vhdmp~Running,vds~Running"):
        old_would_pass = "VDS~RUNNING" in svc.upper()
        vds_ok, struct_ok, uniq, _detail = judge_svc_caps(svc)
        expect(old_would_pass and not (vds_ok and struct_ok and uniq),
               "B 有牙：旧子串判据会绿、新判据必须红 —— %r" % svc,
               "旧判据=%s 新判据=%s" % (old_would_pass, bool(vds_ok and struct_ok and uniq)))

    # ---- C：首次 attach 的两条独立判决 ----
    # (how, 机制判据期望, vds 未退化判据期望, 说明)
    how_cases = [
        ("mount-diskimage", True, True, "主机制"),
        ("diskpart", True, False, "fallback：机制绿 + vds 退化红"),
        ("task", True, False, "fallback：机制绿 + vds 退化红"),
        ("already", False, False, "already = 上一轮没真摘，两条都红"),
        ("", False, False, "缺失"),
        ("dismount-diskimage", False, False, "摘除机制出现在挂载位（脏数据）"),
        ("MNT", False, False, "未知值（大小写敏感）"),
    ]
    for how, want_mech, want_vds, why in how_cases:
        mech, vds_ok = judge_first_attach(how)
        expect((mech, vds_ok) == (want_mech, want_vds),
               "C 首次 how：%s ⇒ 机制=%s/vds未退化=%s" % (
                   why, "绿" if want_mech else "红", "绿" if want_vds else "红"),
               "how=%r" % how)

    # C 的牙：fallback 必须**恰好**让 vds 那条红、机制那条绿 —— 这正是「不再互相否决」。
    mech, vds_ok = judge_first_attach("diskpart")
    expect(mech is True and vds_ok is False,
           "C 有牙：diskpart fallback ⇒ 机制判据绿 + vds 退化判据红（两条独立，不互相否决）",
           "机制=%s vds未退化=%s" % (mech, vds_ok))

    # ---- 接线自证：主流程 judge_write() 真的用了这两条判据（不是只在自测里漂亮）----
    #   构造**最小 report**，只断言目标标签的红绿；其余判据允许红（缺字段的 fail-closed，
    #   与本项无关）。这样"判据口径"和"判据接线"两件事都被合成样本钉住。
    def _judge_labels(svc, how):
        rep = {
            "caps": {"svc": svc, "vds_before": "Running", "vds_start_rc": 0,
                     "vds_after": "Running"},
            "ro": {"attempts": [{"how": how}],
                   "attach": {"rc": 0, "how": how, "verified": True, "timed_out": False},
                   "detach": {"rc": 0, "how": "dismount-diskimage", "verified": True,
                              "timed_out": False},
                   "diag": {}, "probes": [], "load": {}, "neg1": {}},
            "rw": {},
        }
        c = Checks()
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            judge_write(rep, {}, {}, {}, c)
        return [{"ok": i["ok"], "label": i["label"]} for i in c.items]

    def _pick(items, needle):
        hit = [i for i in items if needle in i["label"]]
        return hit[0]["ok"] if len(hit) == 1 else None

    _good = _judge_labels("vhdmp~Running,vds~Running", "mount-diskimage")
    for needle in ("caps.svc 严格 token", "caps.svc 结构完整", "caps.svc 里 vds 恰好",
                   "首次 attach 走了已知机制", "首次 attach 走 mount-diskimage"):
        expect(_pick(_good, needle) is True,
               "接线：正常样本里目标判据为绿 —— %s" % needle)

    _pol = _judge_labels("prefixVDS~RUNNINGsuffix", "mount-diskimage")
    for needle in ("caps.svc 严格 token", "caps.svc 结构完整", "caps.svc 里 vds 恰好"):
        expect(_pick(_pol, needle) is False,
               "接线：污染 svc 样本里 caps 判据为红 —— %s" % needle)
    expect(_pick(_pol, "首次 attach 走了已知机制") is True,
           "接线：svc 污染**不该**连坐 attach 机制判据（一条判据只答一个问题）")

    _fb = _judge_labels("vhdmp~Running,vds~Running", "diskpart")
    expect(_pick(_fb, "caps.svc 严格 token") is True,
           "接线：fallback 样本里 caps 判据仍绿（vds 取证本身没问题）")
    expect(_pick(_fb, "首次 attach 走了已知机制") is True,
           "接线：fallback 样本里机制判据绿（diskpart 是允许的机制）")
    expect(_pick(_fb, "首次 attach 走 mount-diskimage") is False,
           "接线：fallback 样本里 vds 退化判据红（这正是钉住的那一条）")

    # ---- R1 首轮判据（task-18）：合成样本 + 未启用零判据 + 取数 max 语义 ----
    #   口径唯一实现在 judge_r1_child_volume()；这里只喂样本，不改判据。
    #: **部署段也是 R1 的判据**（task-27）：合成"全绿轮"必须同时带上 provider 块，
    #: 否则新加的部署断言在这份样本上恒红 —— 那是**样本过期**，不是判据过严
    #: （2026-11-13 修：旧样本没有 provider 块，于是 样本1/1b/1c 三条一起红）。
    def _prov_block():
        return {"build_before": str(R1_MIN_PROV_BUILD - 1), "build_after": str(R1_MIN_PROV_BUILD),
                "update_action": "stop/start", "prov_img_sha_before": "0" * 12,
                "prov_img_sha_after": "f" * 12, "prov_deploy_effective": 1,
                "prov_disable_rc": 0, "prov_enable_rc": 0,
                "prov_dev_state_before": "Stopped", "prov_dev_state_after": "Started",
                "prov_deploy_reason": "explicit restart", "prov_dev_instance": "ROOT\\STFSVOL"}

    def _r1_report(**kw):
        diag = {"ProvBuildId": R1_MIN_PROV_BUILD, "ProvChildVolOn": 1,
                "ProvRootOn": 1, "ProvRootRole": 1, "ProvRootRptRc": 0, "ProvRootDev": 1,
                "ProvAdd": 1, "ProvAddPath": 2, "ProvAddDupPath": 1,
                "VolChildN": 1, "VolFdoN": 1, "VolFdoRc": 0, "VolIfRc": 0,
                "VolIfEnabled": 1, "VolNameQ": 1, "VolIdQ": 1,
                "VolSuggestQ": 1, "VolBusRel": 1, "VolLnkAdd": 1,
                "ProvChildMountSkip": 1, "ProvChildSkipByName": 1}
        diag.update(kw)
        return {"provider": _prov_block(), "ro": {"diag": dict(diag)},
                "rw": {"diag_before": dict(diag)}}

    def _r1_run(rep, enabled=True):
        c = Checks()
        with contextlib.redirect_stdout(io.StringIO()):
            judge_r1_child_volume(rep, c, child_vol=enabled)
        return c

    # 自报轮（ProvRootOn=1）：部署×2+开关+自报rc+自报dev+bus+路径可判+路径[自报]+4计数+3rc+安全 = 17 条
    _r1 = _r1_run(_r1_report())
    expect(_r1.red == 0 and len(_r1.items) == 17,
           "R1 样本1：全绿且判据恰好 17 条（自报轮；含部署断言）",
           "red=%d items=%d" % (_r1.red, len(_r1.items)))
    expect(all(i["label"].startswith("R1 ") or i["label"].startswith("卷身份路径[")
               for i in _r1.items),
           "R1 标签：15 条全部可按前缀整组筛出（R1 … 或 卷身份路径[…]；两条路径判据用后者）")
    # INF 轮（ProvRootOn=0）：少"自报 rc/dev"两条、多一条"路径[INF]"，共 15 条
    _r1_inf = _r1_run(_r1_report(ProvRootOn=0, ProvAddPath=1))
    expect(_r1_inf.red == 0 and len(_r1_inf.items) == 15,
           "R1 样本1c：INF 轮（ProvRootOn=0, ProvAddPath=1）全绿且恰好 15 条",
           "red=%d items=%d" % (_r1_inf.red, len(_r1_inf.items)))
    # 取数语义：计数取 max —— RO 快照可能是半截（VolChildN=0），rw.diag_before 才是完整读数。
    _r1_half = {"provider": _prov_block(),
                "ro": {"diag": {"ProvBuildId": R1_MIN_PROV_BUILD, "VolChildN": 0}},
                "rw": {"diag_before": dict(_r1_report()["rw"]["diag_before"])}}
    _r1_half["rw"]["diag_before"]["ProvBuildId"] = R1_MIN_PROV_BUILD
    _r1_half["ro"]["diag"]["VolChildN"] = 0
    expect(_r1_run(_r1_half).red == 0,
           "R1 样本1b：RO 快照只到一半（VolChildN=0）时按 max 合并仍判绿")
    _r1_miss = _r1_report()
    _r1_miss["ro"]["diag"].pop("VolNameQ")
    _r1_miss["rw"]["diag_before"].pop("VolNameQ")
    _m = _r1_run(_r1_miss)
    expect(any((not i["ok"]) and "VolNameQ" in i["label"] for i in _m.items),
           "R1 样本2：缺 VolNameQ ⇒ 该条判红（缺失≠0，不当成 0 放过）", "red=%d" % _m.red)
    _b = _r1_run(_r1_report(ProvBuildId=365))
    expect(any((not i["ok"]) and i["label"].startswith("R1 部署") for i in _b.items),
           "R1 样本3：修复前 provider（ProvBuildId=365）⇒ 部署闸判红（bus 未登记/无 child 分流）")
    # ★task-18 小改（volid2 补第 4 处缺口）：366 有 dispatch 修复但缺 PnP START 转发修复，
    #   child FDO 的 START 被无条件转发到空的 RealPartition ⇒ STATUS_DEVICE_NOT_READY
    #   ⇒ devnode 起不来 ⇒ VolIfEnabled=0、三问永不到。现场伪装成"provider 没起来"，
    #   所以这一版**必须判红**，不能算"差不多能用"。
    _b366 = _r1_run(_r1_report(ProvBuildId=366))
    expect(any((not i["ok"]) and i["label"].startswith("R1 部署") for i in _b366.items),
           "R1 样本3b：366（缺 PnP START 转发）⇒ 部署闸必须判红")
    for _v in (367, 368, 369):
        expect(any((not i["ok"]) and i["label"].startswith("R1 部署")
                   for i in _r1_run(_r1_report(ProvBuildId=_v)).items),
               "R1 样本3d：旧版 %d ⇒ 部署闸判红（367 缺自报 / 368 仅自报 / 369 无路径标记）" % _v)
    _bnone = _r1_report()
    _bnone["ro"]["diag"].pop("ProvBuildId")
    _bnone["rw"]["diag_before"].pop("ProvBuildId")
    expect(any((not i["ok"]) and i["label"].startswith("R1 部署") for i in _r1_run(_bnone).items),
           "R1 样本3c：缺 ProvBuildId ⇒ 部署闸判红（缺失≠0，不当成旧版放过）")
    # ★task-20：两条路**不合并** —— 自报轮里 bus 却由 INF devnode 建立 ⇒ 判红；
    #   路径标记为 0（不可判）⇒ 单独判红；自报失败 / bus 没建出来 各自判红。
    expect(any((not i["ok"]) and i["label"].startswith("卷身份路径[自报]")
               for i in _r1_run(_r1_report(ProvAddPath=1)).items),
           "R1 样本7：自报轮但 ProvAddPath=1（bus 来自 INF devnode）⇒ 路径[自报]判红")
    expect(any((not i["ok"]) and i["label"].startswith("R1 路径")
               for i in _r1_run(_r1_report(ProvAddPath=0)).items),
           "R1 样本8：ProvAddPath=0（bus 来源不可判）⇒ 路径可判性判红")
    expect(any((not i["ok"]) and "ProvRootRptRc" in i["label"]
               for i in _r1_run(_r1_report(ProvRootRptRc=0xC0000001)).items),
           "R1 样本9：自报失败（ProvRootRptRc=0xC0000001）⇒ 判红")
    expect(any((not i["ok"]) and i["label"].startswith("R1 bus")
               for i in _r1_run(_r1_report(ProvAdd=0)).items),
           "R1 样本10：bus 没建出来（ProvAdd=0）⇒ 判红")
    _s = _r1_run(_r1_report(ProvChildMountSkip=0))
    expect(any((not i["ok"]) and "R1 数据安全" in i["label"] for i in _s.items),
           "R1 样本4：数据安全闸 skip=0 ⇒ 判红（首轮纪律被破，停轮）")
    _off = _r1_run(_r1_report(), enabled=False)
    expect(len(_off.items) == 0,
           "R1 样本5：未启用 --child-vol ⇒ **零判据**（旧轮次红绿计数一字不变）",
           "items=%d" % len(_off.items))
    _ifr = _r1_run(_r1_report(VolIfRc=0xC0000010))
    expect(any((not i["ok"]) and "VolIfRc" in i["label"] for i in _ifr.items),
           "R1 样本6：接口注册失败（VolIfRc=0xC0000010）⇒ 判红")

    # ---- 有界命令三态（task-21）：rc=-1 必须能区分"超时"与"压根没跑" ----
    expect(bounded_rc_state(0, False) == "ok", "三态：rc=0 ⇒ ok")
    expect(bounded_rc_state(-1, True) == "timeout", "三态：rc=-1 + timeout=True ⇒ 超时")
    expect(bounded_rc_state(-1, False) == "not-run", "三态：rc=-1 + timeout=False ⇒ 未执行")
    expect(bounded_rc_state(5, False) == "error:5", "三态：rc=5 ⇒ 真实错误码 error:5")
    expect(bounded_rc_state(-1, None) == "indeterminate",
           "三态：rc=-1 且缺超时标记 ⇒ 不可归因（不猜）")
    expect(bounded_rc_state(None, True) == "indeterminate", "三态：rc 缺失 ⇒ 不可归因")

    def _bounded(provider):
        c = Checks()
        with contextlib.redirect_stdout(io.StringIO()):
            judge_bounded_run_states(provider, c)
        return c

    _amb = _bounded({"add_driver_rc": -1})
    expect(any((not i["ok"]) and "不可归因" in (i["detail"] or "") for i in _amb.items),
           "有界判据：rc=-1 无超时标记 ⇒ 判红且 detail 写明不可归因")
    expect(all(i["ok"] for i in _bounded({"add_driver_rc": -1, "add_driver_to": True}).items),
           "有界判据：rc=-1 + 超时标记 ⇒ 绿（超时是可归因的观测）")
    expect(all(i["ok"] for i in _bounded({"add_driver_rc": 5, "add_driver_to": False}).items),
           "有界判据：真实非零错误码 ⇒ 绿（码本身就是归因）")

    # ---- 卷几何（task-25）：固定 VHD 页脚不是扇区 ----
    import tempfile as _tf
    _td = _tmpdir.mk_tmpdir(prefix="stfs-geom-")
    _fixed = Path(_td) / "fixed.vhd"
    with open(_fixed, "wb") as _f:
        _f.write(b"\0" * (256 * 1024 * 1024))
        _foot = bytearray(512)
        _foot[:8] = b"conectix"
        _foot[60:64] = (2).to_bytes(4, "big")          # 2 = Fixed
        _f.write(bytes(_foot))
    _raw = Path(_td) / "raw.img"
    with open(_raw, "wb") as _f:
        _f.write(b"\0" * 4096)
    expect(vhd_footer_bytes(_fixed) == 512,
           "几何：固定 VHD 识别出 512 B 页脚（不是扇区）")
    expect(vhd_footer_bytes(_raw) == 0,
           "几何：raw 镜像不误减页脚（不许盲目减）")
    _size = _fixed.stat().st_size
    _old = _size // 512 - START_LBA
    _new = (_size - vhd_footer_bytes(_fixed)) // 512 - START_LBA
    expect(_old - _new == 1 and _new == 522240,
           "几何：修正后的 count_sectors 比旧值少 1（522241 → 522240）",
           "old=%d new=%d" % (_old, _new))
    expect((_new + START_LBA) * 512 <= _size - 512,
           "几何：自检通过（不会越出文件尾）")

    # ---- 全文件正则编译校验（设计要求固化）：这类错只能靠机器扫 ----
    # 为什么必须有：2026-11-09 S1 轮 rc=3 的根因是**少了一层转义**的
    #   re.match(r"^\\?\Volume{", x)：\\ 是字面反斜杠、? 成了量词、\V 非法 ⇒ 编译期抛错，
    #   而人眼在四个反斜杠里看不出来。这里把本文件所有交给 re.* 的字符串字面量逐个
    #   re.compile，一个都跑不了（同族教训：看着像字符串，实际被当模式）。
    def _regex_literals_ok(path=None, src=None):
        import ast as _ast
        if src is None:
            src = Path(path).read_text(encoding="utf-8")
        tree = _ast.parse(src)
        pats = []
        for node in _ast.walk(tree):
            if not isinstance(node, _ast.Call):
                continue
            fn = node.func
            if not (isinstance(fn, _ast.Attribute) and isinstance(fn.value, _ast.Name)
                    and fn.value.id == "re"):
                continue
            if fn.attr not in ("compile", "match", "search", "fullmatch", "findall", "sub", "split"):
                continue
            if not node.args:
                continue
            a0 = node.args[0]
            if isinstance(a0, _ast.Constant) and isinstance(a0.value, str):
                pats.append((node.lineno, a0.value))
        bad = []
        for lineno, pat in pats:
            try:
                re.compile(pat)
            except re.error as e:
                bad.append("L%d %r -> %s" % (lineno, pat, e))
        return len(pats), bad

    _np, _badpat = _regex_literals_ok(__file__)
    expect(_np > 0 and not _badpat,
           "正则编译校验：本文件所有 re.* 字面量模式都能编译（扫到 %d 个，含转义检查）" % _np,
           "bad=%s" % ("; ".join(_badpat[:3]) if _badpat else "0"))
    # 有牙：喂一个**少一层转义**的样本（S1 rc=3 的原样：源码 r"^\?\Volume{" ⇒ 运行期 \V 非法）
    _b_src = ("import re\nx = re.match(r\"^" + chr(92) + "?" + chr(92)
              + "Volume{\", y)\n")
    _n2, _b2 = _regex_literals_ok(src=_b_src)
    expect(bool(_b2), "正则编译校验有牙：少一层转义的 Volume 模式必须被判红",
           "bad=%s" % (_b2[:1],))

    # ---- 非目标盘护栏（④）：三条 fail-closed + 两种空分开判 ----
    def _od(ev):
        c = Checks()
        with contextlib.redirect_stdout(io.StringIO()):
            judge_other_disks(ev, c)
        return c

    def _row(_id, sha, size=10, coverage="full"):
        r = {"id": _id, "size": size, "sha256": sha, "coverage": coverage}
        if coverage == "full":
            r["bytes_read"] = size
            r["chunks"] = [{"i": 0, "sha256": sha}]
        else:
            r["ranges"] = [{"off": 0, "sha256": sha}]
        return r

    expect(_od({"enum_ok": True, "total_disks": 2, "target_disks": 1,
                "before": [_row("/a", "aa")], "after": [_row("/a", "aa")]}).red == 0,
           "非目标盘：跑前跑后一致 ⇒ 绿")
    _c = _od({"enum_ok": True, "total_disks": 2, "target_disks": 1,
              "before": [_row("/a", "aa")], "after": [_row("/a", "bb")]})
    expect(_c.red >= 1 and any("chunk_index" in str(i.get("detail")) or "@" in str(i.get("detail"))
                               for i in _c.items), "非目标盘：变了 ⇒ 红且 detail 指认哪一段")
    expect(_od({"enum_ok": True, "total_disks": 2, "target_disks": 1,
                "before": [], "after": []}).red >= 1,
           "非目标盘：有别的盘却枚举出 0 个非目标盘 ⇒ 红（排除逻辑坏了）")
    expect(_od({"enum_ok": True, "total_disks": 1, "target_disks": 1,
                "before": [], "after": []}).red == 0,
           "非目标盘：本轮只有目标盘 ⇒ 绿（合法的空，detail 写明理由）")
    expect(_od({"enum_ok": False, "total_disks": 0}).red >= 1,
           "非目标盘：枚举失败/0 个盘 ⇒ 红（不可判，不许当绿）")
    expect(_od({"enum_ok": True, "total_disks": 2, "target_disks": 1,
                "before": [{"id": "/a", "size": 10, "sha256": "aa", "coverage": "full",
                            "bytes_read": 5, "chunks": [{"i": 0, "sha256": "aa"}]}],
                "after": [{"id": "/a", "size": 10, "sha256": "aa", "coverage": "full",
                           "bytes_read": 5, "chunks": [{"i": 0, "sha256": "aa"}]}]}).red >= 1,
           "非目标盘：覆盖自证不足（bytes_read < size）⇒ 红")

    # ---- 公开门槛（设计定调）：red_undeclared==0 ∧ unverified_undeclared==0 ----
    def _gate(items, decl):
        c = Checks()
        c.items = items
        d = apply_declared_boundaries(c, decl=decl)
        ru, uu = c.red - d["red"], c.unverified - d["unverified"]
        return public_gate(ru, uu), d

    _reds = [{"ok": False, "label": "某条红", "detail": ""}]
    _unt = [{"ok": None, "label": "某条未测到", "detail": "", "untested": True}]
    _decl_red = [{"id": "B-01", "kind": "red", "match": "某条红", "why": "理论上不可能绿"}]
    _decl_unv = [{"id": "B-05", "kind": "unverified", "match": "某条未测到",
                  "why": "本环境无物理盘，测不了"}]
    expect(_gate([], [])[0] is True and public_gate(0, 0) is True, "门槛：两类 undeclared 都为 0 ⇒ 通过")
    expect(_gate(_unt, [])[0] is False,
           "门槛：一条未测到且未声明 ⇒ 门槛红（unverified 不能有赖账空间）")
    expect(_gate(_unt, _decl_unv)[0] is True,
           "门槛：未测到已声明且写清「本环境无法测量」⇒ 门槛通过")
    expect(_gate(_unt, [{"id": "B-06", "kind": "unverified", "match": "某条未测到", "why": " "}])[0] is False,
           "门槛：未测到声明但理由为空 ⇒ 声明无效、门槛仍红（不许空白声明当橡皮图章）")
    expect(_gate(_reds, _decl_unv)[0] is False,
           "门槛：红用 unverified 的声明顶替（类别不匹配）⇒ 门槛红（两类不许混用）")
    expect(_gate(_reds, _decl_red)[0] is True, "门槛：红按 red 类声明 ⇒ 计入 red_declared")

    # ---- 开关证据读取对象（回顾第⑤条）：宿主顶层字段必须能被判据读到 ----
    def _rd(rep, host_ev=None):
        c = Checks()
        with contextlib.redirect_stdout(io.StringIO()):
            judge_write(rep, {}, {}, {}, c, host_ev=host_ev)
        hit = [i for i in c.items if "S1 开关：宿主传 1" in i["label"]]
        return hit[0]["ok"] if len(hit) == 1 else None

    _guest = {"provider": {"reported_dev_set": 1, "reported_dev_rc": 0}}
    _host = {"reported_dev_flag": 1, "flags_txt": "reported_dev=1\nprovider=keep\n",
             "provider_mode": "keep"}
    expect(_rd(_guest, _host) is True,
           "S1 开关：宿主顶层 reported_dev_flag=1 + 客机回读 1 ⇒ 判绿（证据在、判据必须读得到）")
    # 客机报告若回显了同名键，也不得冒充"宿主传了 1"（宿主缺字段 ⇒ 不出绿）
    _spoof = {"reported_dev_flag": 1, "flags_txt": "reported_dev=1\\n",
              "provider": {"reported_dev_set": 1, "reported_dev_rc": 0}}
    expect(_rd(_spoof, {}) is None,
           "S1 开关：客机回显同名字段不能冒充宿主（宿主缺字段 ⇒ 不出绿）")
    expect(_rd(_guest) is None,
           "S1 开关：只有客机回读、宿主顶层字段缺失 ⇒ 不会出现绿的「宿主传 1」（不许只凭一侧下结论）")

    # ---- A4 过程证据（task-34）：MsgVtOk/MsgDispN 从 trace 末8行解析 ----
    def _msg(trace):
        c = Checks()
        with contextlib.redirect_stdout(io.StringIO()):
            judge_accept_fmt({"ustfs_trace_last8": trace}, c)
        hit = [i for i in c.items if "通知对象路径" in i["label"]]
        return hit[0]["ok"] if len(hit) == 1 else None

    expect(_msg("stage: before-finished-cb MsgVtOk=1 MsgDispN=1 MsgSkip=0") is True,
           "A4 过程：MsgVtOk=1 ∧ MsgDispN=1 ⇒ 判绿")
    expect(_msg("stage: mk_format-ok") is False,
           "A4 过程：trace 里没有这三个键 ⇒ 判红（解析不到不许当成功）")
    expect(_msg("MsgVtOk=0 MsgDispN=0 MsgSkip=1") is False,
           "A4 过程：MsgVtOk=0 ⇒ 判红（没走通知对象路径）")

    log("-" * 78)
    if fails:
        log("离线自测：**%d 项不符合期望**（判据口径被改坏了）" % len(fails))
        for f in fails:
            log("  - " + f)
        return 1
    log("离线自测：全部符合期望（B 样本 %d 条 + C 样本 %d 条 + R1 样本 15 条）" % (len(svc_cases), len(how_cases)))
    return 0


def _deploy_only_run(extra):
    cmd = [sys.executable, str(Path(__file__).resolve())]
    # ★2026-11-10：过滤必须**连值一起删**。旧写法只按字符串相等删掉
    #   '--vbox-restore-snapshot'，它后面的值 'pristine-devnode' 会作为孤立位置参数留下，
    #   argparse 立刻报 unrecognized arguments ⇒ rc=2。
    #   症状极像环境问题（预检/端口/锁），连猜三轮，直到打印子进程输出才定位。
    _DROP_FLAGS = {'--rebuild-base', '--deploy-only', '--vbox-no-restore'}
    _DROP_VALUE = ('--deploy-phase', '--vbox-restore-snapshot')
    _argv = []
    _it = iter(sys.argv[1:])
    for _a in _it:
        if _a in _DROP_FLAGS:
            continue
        _hit = [p for p in _DROP_VALUE if _a == p or _a.startswith(p + '=')]
        if _hit:
            if '=' not in _a:
                next(_it, None)
            continue
        _argv.append(_a)
    cmd += _argv
    cmd += ['--vm-backend', 'vbox', '--deploy-only'] + list(extra)
    r = subprocess.run(cmd, capture_output=True, text=True)
    out = (r.stdout or "") + (r.stderr or "")
    log("  deploy-only rc=%d" % r.returncode)
    # ★2026-11-10：子进程失败时**必须留下原因**。此前只记 rc，
    #   于是每次 rc=2 都只能靠猜（预检？端口？描述符？），连猜三轮才定位到
    #   “残留 VBoxHeadless 持锁 ⇒ startvm 失败”。判据说“错了”，却不说“为什么错”，
    #   和“加了诊断却没有数据”是同一类问题。
    if r.returncode != 0:
        # 过滤 git/下载类进度噪声：它们会把真正的错误挤出窗口（实测 git worktree 的
        # "Updating files: 87% (318/365)" 占满末 16 行，错误行被挤掉 ⇒ 又一次"没有原因"）。
        _NOISE = ("Updating files:", "Receiving objects:", "Resolving deltas:",
                  "Cloning into", "remote:", "Counting objects:", "Compressing objects:")
        _tail = [ln for ln in out.splitlines()
                 if ln.strip() and not ln.strip().startswith(_NOISE)][-16:]
        log("  deploy-only FAILED rc=%d，输出末 16 行：" % r.returncode)
        for ln in _tail:
            log("    | " + ln[:200])
    for ln in out.splitlines():
        if ln.startswith("DEPLOY_ONLY_RESULT "):
            try:
                return r.returncode, json.loads(ln[len("DEPLOY_ONLY_RESULT "):])
            except Exception:
                pass
    return r.returncode, None


def rebuild_base(args):
    vm = str(getattr(args, "vbox_vm", "StfsB6"))
    base_snap = str(getattr(args, "vbox_restore_snapshot", "") or "pristine-devnode")
    import tempfile
    tmp = _tmpdir.mk_tmpdir(prefix="stfs-bid-")
    env = os.environ.copy(); env["STFS_DRV_OUTDIR"] = str(tmp)
    _ref = str(getattr(args, "driver_ref", "") or "")
    _drvb = DRVBUILD
    _wtb = None
    if _ref:
        # ★二分时目标构建号必须来自**被构建的那个 ref**，不能拿当前树的号（否则断言比错对象）。
        _wtb = tmp / "refwt"
        _w = subprocess.run(["git", "-C", str(REPO), "worktree", "add", "--detach", str(_wtb), _ref],
                            capture_output=True, text=True)
        if _w.returncode != 0:
            print("rebuild-base: git worktree add %s failed: %s" % (_ref, (_w.stderr or "")[-200:]))
            return 2
        _drvb = _wtb / "windows-driver" / "drvbuild.py"
    rc = subprocess.run([sys.executable, str(_drvb), "--check"], env=env,
                        capture_output=True, text=True).returncode
    bid = None
    try:
        bid = int((tmp / "build_id.txt").read_text(encoding="ascii").strip())
    except Exception:
        bid = None
    if _wtb is not None:
        subprocess.run(["git", "-C", str(REPO), "worktree", "remove", "--force", str(_wtb)],
                       capture_output=True, text=True)
    if rc != 0 or bid is None:
        print("rebuild-base: no build id (rc=%d) driver_ref=%r" % (rc, _ref))
        return 2
    name = "pristine-b%d" % bid
    log("[rebuild-base] base=%s build=%d snapshot=%s" % (base_snap, bid, name))
    rc1, _ = _deploy_only_run(["--deploy-phase", "write", "--vbox-restore-snapshot", base_snap,
                                "--deploy-skip-cycle"])
    if rc1 != 0:
        print("rebuild-base: pass1 failed rc=%d" % rc1)
        return 1
    # ★pass2 唯一判据点：必须 --vbox-no-restore（不恢复快照）+ 跳过启停（设备扛不住启停）。
    rc2, d2 = _deploy_only_run(["--deploy-phase", "verify", "--vbox-no-restore", "--deploy-skip-cycle"])
    if rc2 != 0 or not isinstance(d2, dict):
        print("rebuild-base: pass2 failed rc=%d" % rc2)
        return 1
    if str(d2.get("dev_state") or "") not in ("OK", ""):
        print("rebuild-base: devnode state=%r problem=%r => abort, no snapshot" % (d2.get("dev_state"), d2.get("prov_dev_problem")))
        return 1
    mark_ok = as_int_strict(d2.get("base_mark_ok"))
    build_after = str(d2.get("build_after") or "")
    if mark_ok != 1:
        print("rebuild-base: base not writable mark_ok=%r value=%r" % (d2.get("base_mark_ok"), d2.get("base_mark_value")))
        return 1
    if build_after != str(bid):
        # ★设备不能启停 ⇒ 改为“直接覆盖系统驱动文件 + 重启”，这是配置快照场景下更确定的换版路径。
        print("rebuild-base: build_after=%r != %d; try direct drivers\\stfs.sys overwrite + reboot"
              % (build_after, bid))
        rcC, dc = _deploy_only_run(["--deploy-phase", "copy", "--vbox-no-restore", "--deploy-skip-cycle"])
        print("rebuild-base: copy pass rc=%d copy_ok=%r detail=%r"
              % (rcC, (dc or {}).get("base_copy_ok"), (dc or {}).get("base_copy_detail")))
        if rcC != 0 or as_int_strict((dc or {}).get("base_copy_ok")) != 1:
            print("rebuild-base: direct copy failed => abort, no snapshot")
            return 1
        rc2b, d2b = _deploy_only_run(["--deploy-phase", "verify", "--vbox-no-restore",
                                      "--deploy-skip-cycle"])
        if rc2b != 0 or not isinstance(d2b, dict):
            print("rebuild-base: verify after copy failed rc=%d" % rc2b)
            return 1
        d2 = d2b
        build_after = str(d2.get("build_after") or "")
        if build_after != str(bid):
            print("rebuild-base: still old image after direct copy build_after=%r expected=%d sha=%r"
                  % (build_after, bid, d2.get("sha")))
            return 1
    vb = _vbox_import()
    vb.run("snapshot", vm, "delete", name, check=False)
    r = vb.run("snapshot", vm, "take", name, check=False)
    if int(r.returncode) != 0:
        print("rebuild-base: snapshot take failed rc=%s" % r.returncode)
        return 1
    rc3, d3 = _deploy_only_run(["--deploy-phase", "verify", "--vbox-restore-snapshot", name,
                               "--deploy-skip-cycle"])
    ok3 = (rc3 == 0 and isinstance(d3, dict)
           and as_int_strict(d3.get("base_mark_ok")) == 1
           and str(d3.get("build_after") or "") == str(bid))
    if not ok3:
        print("rebuild-base: snapshot verify failed -> delete %s" % name)
        vb.run("snapshot", vm, "delete", name, check=False)
        return 1
    print("REBUILD_BASE_OK " + json.dumps({"base_snapshot": name, "base_build_id": bid,
                                          "base_mark_ok": 1, "build_after": build_after,
                                          "sha": d2.get("sha")}, ensure_ascii=False))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="★B6 Windows 驱动写路径（RW）端到端（宿主侧编排 + 判定）")
    ap.add_argument("--guest-image", default=str(DEFAULT_IMAGE))
    ap.add_argument("--report-dir", default=str(REPO.parent / "vm" / "drv-write-e2e" / "last"))
    ap.add_argument("--work-dir", default="")
    ap.add_argument("--artifacts-dir", default="", help="--skip-build 时复用的产物目录")
    ap.add_argument("--sign-name", default=SIGN_DEFAULT)
    ap.add_argument("--skip-build", action="store_true")
    ap.add_argument("--check", action="store_true", help="只查前置条件")
    ap.add_argument("--timeout", type=float, default=BOOT_WAIT, help="等访客上报的上限（秒）")
    ap.add_argument("--monitor-port", type=int, default=45931, help="避开 RO 版默认 45921")
    ap.add_argument("--no-kick", action="store_true")
    ap.add_argument("--allow-reset", action="store_true",
                    help="opt-in：连续 180 s 无请求时用 HMP system_reset 硬重启（默认不允许）；"
                         "一旦发生，本轮不得判绿（判据 H0 宿主事件）")
    ap.add_argument("--keep-vm", action="store_true")
    # ★2026-11-08：**开发迭代模式**（不是门禁结论）。跳过两段与驱动无关的长等待：
    #   ① 客机 p7.8 等交互登录用户（180 s，本环境恒失败）；② 宿主等 ui-capture-ready（至多 600 s）。
    #   判据一条不减：跳过的那些项照旧判红，报告里写明 mode=dev-fast，判定行也带警告。
    #   门禁验收仍然只能看**完整跑**。
    ap.add_argument("--dev-fast", action="store_true")
    # ★2026-11-08 实验开关：让驱动把"分区类型应答"由 0x7F 改报为 0x07（默认关）。
    ap.add_argument("--parttype-honor", action="store_true")
    # ★R1（2026-11-08）：原生卷设备（bus 枚举 child PDO + 卷 FDO）。默认关；开启后
    #   驱动在客机侧建卷设备，由 MountMgr 的标准 arrival 生成 \??\Volume{GUID}。
    ap.add_argument("--child-vol", action="store_true")
    ap.add_argument("--reported-dev", action="store_true")
    ap.add_argument("--provider-demand", action="store_true")
    ap.add_argument("--raw-oob-selftest", action="store_true")
    ap.add_argument("--guard-selftest", action="store_true")
    # ★Q7 复测（2026-11-08）：MgrProbe=1 走 MountMgr 三条非 PnP 通道
    #   （arrival / NEXT_DRIVE_LETTER + CREATE_POINT）。CREATE_POINT 的结构体已按
    #   MOUNTMGR_CREATE_POINT_INPUT 修对，这条开关用来验证 ProvCreatePtRc 是否还回 0xC000000D。
    ap.add_argument("--mgr-probe", action="store_true")
    # 开机前先把客机恢复到该快照（干净起点；缺快照即 start 失败，不静默跳过）。
    ap.add_argument("--vbox-restore-snapshot", default="")
    # task-27：登录表单形态（base 登录页默认已选中 Administrator、只有 password 字段）
    ap.add_argument("--login-mode", choices=["password-only", "other-user"], default="password-only",
                    help="password-only=已选用户仅密码框（默认）；other-user=双字段，需显式选择")
    ap.add_argument("--vm-backend", choices=["qemu", "vbox"], default="qemu",
                    help="VM 后端（默认 qemu，行为不变）；vbox=VirtualBox headless + 心跳后热插目标盘")
    ap.add_argument("--vbox-vm", default="StfsB6", help="vbox 后端：VM 名")
    ap.add_argument("--vbox-storagectl", default="SATA", help="vbox 后端：存储控制器名")
    ap.add_argument("--vbox-port", type=int, default=1, help="vbox 后端：热插端口（device=0 固定）")
    ap.add_argument("--vbox-disk-number", type=int, default=0, help="vbox 后端：目标物理盘号；必须 offline 且非 system/boot")
    ap.add_argument("--vbox-descriptor", default="", help="vbox 后端：目标盘描述符（vhd/vdi），心跳后才挂")
    ap.add_argument("--vbox-blank-descriptor", default="", help="vbox 后端：A4 独立空盘描述符；挂到 blank-port")
    ap.add_argument("--vbox-blank-port", type=int, default=2, help="vbox 后端：A4 空盘端口（默认 2）")
    ap.add_argument("--vbox-heartbeat", default="http://127.0.0.1:18080/drv-e2e/health",
                    help="vbox 后端：访客/宿主心跳 URL（默认即本脚本 HTTP 服务的健康端点）")
    ap.add_argument("--vbox-timeout", type=float, default=600.0, help="vbox 后端：等心跳的上限（秒）")
    ap.add_argument("--deploy-probe-only", action="store_true",
                    help="只读探针：不部署，只读 dev_state/problem/build（需配 --deploy-only）")
    ap.add_argument("--driver-ref", default="",
                    help="用临时 git worktree 从指定提交构建驱动（二分定位用）")
    ap.add_argument("--driver-define", action="append", default=None,
                    help="额外驱动编译宏（透传 drvbuild --define，二分定位用）")
    ap.add_argument("--deploy-skip-cycle", action="store_true",
                    help="deploy-only A/B：跳过 PnP disable/enable（仍记录 dev_state/problem）")
    ap.add_argument("--deploy-only", action="store_true",
                    help="只部署驱动并上报 build（重建基座用；不进入 RO/RW）")
    ap.add_argument("--deploy-phase", choices=["write", "verify"], default="write",
                    help="deploy-only 的基座可写标记阶段")
    ap.add_argument("--vbox-target-file", action="store_true",
                    help="目标盘是文件 VMDK（跳过物理盘预检；target_mode=file，硬件判据标 N/A）")
    ap.add_argument("--vbox-no-restore", action="store_true",
                    help="不恢复快照（重建基座第二/三次启动用；基座盘保持可写）")
    ap.add_argument("--rebuild-base", action="store_true",
                    help="重建基座：部署→poweroff→重启验标记/build→take pristine-b<id>→恢复复验")
    ap.add_argument("--vbox-no-elevate", dest="vbox_elevate", action="store_false",
                    help="vbox 后端：不提权（storageattach 直接跑；仅调试用）")
    ap.add_argument("--host-port", type=int, default=18080,
                    help="宿主 HTTP 端口；默认 18080，agent 暂存副本会同步改写回调端口")
    ap.add_argument("--skip-host-verify", action="store_true", help="只判访客侧（调试用）")
    # ★回顾第④条：last/archive 单层 5 万文件/1GB ⇒ 只保留最近 N 轮（0=不清理）
    ap.add_argument("--keep-archives", type=int, default=30)
    ap.add_argument("--verify-medium", default="", help="调试：只跑宿主核对，不起 VM")
    ap.add_argument("--expect-json", default="", help="--verify-medium 用的 expect.json")
    ap.add_argument("--selftest-judge", action="store_true",
                    help="**离线**自测判据口径（零磁盘、零 VM；task-11 的 B/C 收敛项回归）")
    args = ap.parse_args()
    # ★2026-11-10：--rebuild-base 此前只注册、**从未被调用**（又一个“开关存在但没接线”）：
    #   它被 argparse 接受后直接掉进普通 B6 流程 ⇒ “重建基座”实际跑了一整轮 B6，
    #   而宿主在等 /report/deploy-base、客机根本没收到 deploy_only 标志（可查 flags.txt 无该行）。
    if getattr(args, "rebuild_base", False):
        return rebuild_base(args)
    global PORT
    PORT = int(args.host_port)
    if args.vbox_heartbeat == "http://127.0.0.1:18080/drv-e2e/health":
        args.vbox_heartbeat = "http://127.0.0.1:%d/drv-e2e/health" % PORT

    if args.selftest_judge:
        # 必须在任何建目录/起 VM/碰盘之前返回：这条自测的卖点就是"零前置"。
        return selftest_judge()

    report_dir = Path(args.report_dir)
    work = Path(args.work_dir) if args.work_dir else report_dir / "work"
    report_dir.mkdir(parents=True, exist_ok=True)
    # ★2026-11-07 交接修（陈旧证据冒充本轮绿）：report_dir（默认是 last/）**跨轮复用**，
    #   上一轮留下的 guest-* 会被当成本轮证据。现场铁证：run-04 的 H1/H2/H3 全绿，
    #   而它消费的 guest-rw-medium 是 2026-10-30 的旧文件（8682249 B）——旧的写成功冒充新的。
    #   每轮开始把已有 guest-* 全部收进 archive/pre-run-<时间戳>/（保留证据，不删），
    #   此后任何 guest-* 出现的必然是本轮的。
    # ★L4：证据管理抽到 verify/e2e_evidence.py，两条 e2e 线（本文件 + driver_e2e.py）
    #   共用同一份实现 —— 一条有线、一条没线就是后门。
    from e2e_evidence import archive_previous as _archive_prev, prune_archives as _prune_arch
    _stale_dir = Path(_archive_prev(report_dir, log=log)["dir"])
    _keep = 30
    try:
        _keep = int(getattr(args, "keep_archives", 30))
    except Exception:
        pass
    _prune_arch(report_dir, keep=_keep, log=log)
    work.mkdir(parents=True, exist_ok=True)

    if args.verify_medium:
        checks = Checks()
        ep = Path(args.expect_json) if args.expect_json else report_dir / "expect.json"
        expect = json.loads(ep.read_text(encoding="utf-8")) if ep.is_file() else {}
        vh = verify_host_medium(Path(args.verify_medium), work, expect, checks)
        log("宿主核对：绿 %d / 红 %d" % (checks.green, checks.red))
        (report_dir / "host_verify.json").write_text(
            json.dumps({"checks": checks.items, "host": vh}, ensure_ascii=False, indent=1), encoding="utf-8")
        return 0 if checks.red == 0 else 1

    log("=" * 78)
    log("★B6 驱动写路径（RW）端到端 —— verify/driver_write_e2e.py")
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

    if getattr(args, "vm_backend", "qemu") == "vbox":
        try:
            acquire_vbox_lock(report_dir, args.vbox_vm)
        except Exception as _lock_err:
            log("  [前置] %s" % _lock_err)
            return 3

    try:
        if args.skip_build:
            adir = Path(args.artifacts_dir) if args.artifacts_dir else work / "drv"
            items = {n: adir / n for n in ARTIFACT_NAMES}
            for n, p in list(items.items()):
                if not p.is_file():
                    # ★P6：派生件（坏 MZ）不属于编译产物，旧的产物目录里可能没有 ⇒ 就地由 stfs.sys 派生。
                    if n == "stfs-badmagic.sys" and (adir / "stfs.sys").is_file():
                        items[n] = derive_badmagic(adir / "stfs.sys", p)
                    else:
                        raise RuntimeError("--skip-build 缺 %s" % p)
            log("复用产物 %s" % adir)
        else:
            log("[1/5] 编译签名驱动产物（stfs.sys + 派生的 stfs-badmagic.sys 负对照①）")
            items = build_artifacts(work, args.sign_name, getattr(args, "driver_define", None),
                                getattr(args, "driver_ref", ""))
            info["driver_ref"] = str(getattr(args, "driver_ref", "") or "")
            info["driver_ref_build_id"] = LAST_BUILD.get("build_id")
        log("[2/5] 造介质（tools/use_e2e.py 产出 expect.json + raw 镜像，再包 VHD 页脚）")
        expect_path = work / "expect.json"
        medium, base = make_medium(work, expect_path)
        # ★A/B 形状判定：B 组（superfloppy）与 A 组同轮并挂
        items["sf.vhd"] = make_sf_medium(work)
        items["medium07.vhd"] = make_type07_medium(work)
        items["gpt.vhd"] = make_gpt_medium(work)
        # ★A4：格式化 provider + 第三块空盘（系统入口格式化的目标）
        items["uStfs.dll"] = build_ustfs()
        blank = make_blank(work)
        # VBox A4 必须把本轮生成的空盘作为独立第二块盘挂入访客。
        if getattr(args, "vm_backend", "qemu") == "vbox":
            args.vbox_blank_descriptor = str(blank)
        # task-27：一次性登录凭据随 job 暂存（job.txt 只登 sha；口令不入日志/report）
        ui_cred = make_ui_cred(work)
        items["ui-cred.txt"] = Path(ui_cred["path"])
        expect = json.loads(expect_path.read_text(encoding="utf-8"))
        expect["__base_norm_sha"] = base["norm_sha256"]
        expect["__base_vhd_norm_sha"] = base["vhd_norm_sha256"]
        log("  expect.json：宿主侧自校验 %s 项通过 / %s 项失败"
            % (expect.get("checks_passed", -1), expect.get("checks_failed", -1)))
        log("[3/5] 摆舞台 + 写内容寻址清单（agent 必须以基座写死的 %s 送出）" % AGENT_URL_NAME)
        job_shas = stage(work, items, medium, agent_port=PORT)
        log("[4/5] 起 HTTP 服务 0.0.0.0:%d（访客从 10.0.2.2 取件）" % PORT)
        # ★2026-11-08：dev-fast 的运行期开关走**文件**而不是注入命令里的环境变量。
        #   注入串越长越容易被键盘注入丢掉/截断（dev-fast 两次卡在这一段就是证据），
        #   而 agent 本来就会从同一个 serve 目录取 job.txt，多取一个 flags.txt 代价为零。
        _serve = work / "serve"
        _serve.mkdir(parents=True, exist_ok=True)
        # ★2026-11-08：短注入串的落地脚本 —— 客机执行它再拉 agent（见 dl 处注释）。
        (_serve / "k.cmd").write_text(
            "@echo off\r\n"
            "set STFS_AGENT_PORT=%d\r\n"
            # ★必须**内存执行**：agent 会用 $PSScriptRoot/相对路径，-File 从 %TEMP% 跑会走偏。
            "powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"iex ((New-Object Net.WebClient).DownloadString('http://10.0.2.2:%d/drv-e2e/drv_e2e_agent.ps1'))\"\r\n"
            % (PORT, PORT),
            encoding="ascii")
        # ★task-38：**每一个开关都必须有宿主→客机的传递证据**。
        #   "agent 支持 reported_dev" 与 "宿主真的把它传下去了" 是两件事：上一版 flags.txt
        #   压根没写这一行，agent 永远读到 0，S1 等于没开，而报告里看不出任何异常。
        # ★A4 期望容量必须由**宿主**给（blank 盘），不能用 RW 的 medium.vhd 长度顶替：
        #   否则 size-mismatch ⇒ 格式化被拒 ⇒ 宿主回读空白盘（实测 root cause）。
        _a4_bytes = int(blank.stat().st_size) - int(vhd_footer_bytes(blank))
        _flags = ("skip_ui=%d\nagent_port=%d\nparttype_honor=%d\nchildvol=%d\nmgrprobe=%d\n"
                  "reported_dev=%d\nprovider=%s\nraw_oob_selftest=%d\nguard_selftest=%d\na4_bytes=%d\n"
                  % (1 if getattr(args, "dev_fast", False) else 0, PORT,
                     1 if getattr(args, "parttype_honor", False) else 0,
                     1 if getattr(args, "child_vol", False) else 0,
                     1 if getattr(args, "mgr_probe", False) else 0,
                     1 if getattr(args, "reported_dev", False) else 0,
                     ("demand" if getattr(args, "provider_demand", False) else "keep"),
                     1 if getattr(args, "raw_oob_selftest", False) else 0,
                     1 if getattr(args, "guard_selftest", False) else 0, _a4_bytes))
        if getattr(args, "deploy_skip_cycle", False):
            _flags += "deploy_skip_cycle=1\n"
        if getattr(args, "deploy_probe_only", False):
            _flags += "probe_only=1\n"
        info["deploy_skip_cycle"] = 1 if getattr(args, "deploy_skip_cycle", False) else 0
        if getattr(args, "deploy_only", False):
            _bid_d = ""
            _bid_d = str(LAST_BUILD.get("build_id") or "")
            if not _bid_d:
                try:
                    _bid_d = (work / "drv" / "build_id.txt").read_text(encoding="ascii").strip()
                except OSError:
                    pass
            _flags += ("deploy_only=1\nbase_mark_phase=%s\nbase_mark_id=%s\n"
                       % (getattr(args, "deploy_phase", "write"), _bid_d))
        (_serve / "flags.txt").write_text(_flags, encoding="utf-8")
        try:
            _inf_now = Path(items[INF_NAME]).read_text(encoding="utf-8", errors="replace")
            _dvm = re.search(r"(?mi)^DriverVer\s*=.*$", _inf_now)
            info["inf_driverver"] = _dvm.group(0).strip() if _dvm else ""
            _bm = re.search(r"1\.(\d+)\.0\.0", info["inf_driverver"] or "")
            info["inf_driverver_build"] = int(_bm.group(1)) if _bm else None
        except Exception:
            info["inf_driverver"] = ""
            info["inf_driverver_build"] = None
        info["reported_dev_flag"] = 1 if getattr(args, "reported_dev", False) else 0
        info["control"] = "guard_selftest" if getattr(args, "guard_selftest", False) else "real"
        info["provider_mode"] = "demand" if getattr(args, "provider_demand", False) else "keep"
        # ★基座一致性：快照名 pristine-b<id> ⇒ 该轮必须在与镜像一致的构建上跑。
        _snap = str(getattr(args, "vbox_restore_snapshot", "") or "")
        _bm = re.search(r"pristine-b(\d+)", _snap)
        info["base_build_id"] = int(_bm.group(1)) if _bm else None
        info["base_snapshot"] = _snap
        info["a4_bytes"] = _a4_bytes
        # ★回顾 2026-11-09 第①条：**数字脱离上下文传播**是今天假绿最根本的来源。
        #   dev-fast（跳过 UI）那轮在报告里与完整轮长得一样，横幅只在日志尾。
        #   所以把 mode 与"本轮实际生效的 skip 列表"写进报告顶层。
        _skips = []
        for _nm, _key in (("skip_ui", "dev_fast"), ("skip_vm_host_verify", "skip_host_verify"),
                          ("skip_11", "skip_11")):
            if getattr(args, _key, False):
                _skips.append(_nm)
        info["mode"] = "dev-fast" if getattr(args, "dev_fast", False) else "full"
        info["mode_skips"] = _skips
        log("   本轮 mode=%s skips=%s" % (info["mode"], _skips or "[]"))
        info["flags_txt"] = _flags
        log("   flags.txt: " + _flags.replace("\n", " "))
        srv = StageServer(work / "serve", report_dir)
        srv.start()
        log("[5/5] 起 VM（基座快照 snapshot=on + 独立 OVMF vars 副本 ⇒ 基座盘绝不被写）")
        proc = None
        vbox = None            # vbox 后端实例（qemu 路径保持 None）
        info["debug"] = debug_switches()        # ★task-23：本轮生效的调试开关（严格解析后）
        try:
            if getattr(args, "vm_backend", "qemu") == "vbox":
                vbox = VBoxVm(args)
                # ★2026-11-08：dev-fast 由 VBox 后端自己记住，注入命令里据此带 STFS_SKIP_UI
                vbox.skip_ui = bool(getattr(args, "dev_fast", False))
                info["mode"] = "dev-fast" if vbox.skip_ui else "gate"
                if vbox.skip_ui:
                    log("  ★dev-fast：跳过客机 UI 段与宿主 ui-capture-ready 等待（UI 判据照旧判红；不是门禁结论）")
                vbox.start()
                if vbox.evidence.get("start_rc") != 0 or vbox.evidence.get("state_after_start") != "running":
                    raise RuntimeError("VirtualBox start failed: %s" % vbox.evidence)
                # 基座计划任务可能被 Sysprep/OOBE 阻断；先由桌面会话显式拉起本轮 agent。
                launch = vbox.launch_agent(PORT)
                log("  VBox agent launch：typed=%s errors=%s" % (launch.get("typed"), launch.get("errors")))
                # 健康端点只证明宿主服务，必须等访客实际取件后才允许热插。
                # ★2026-11-08：把"一次重试"改成"多次递增重试"。现场多次出现首条 Win+R 落在
                #   桌面就绪之前（或焦点被 OneDrive 弹窗抢走）⇒ 客机从未取件、整轮白等。
                #   重试本身很便宜（不发盘、不改 VM 状态），宁可多试几次。
                guest_deadline = time.time() + min(float(args.vbox_timeout), 300.0)
                _retry_at = [75.0, 150.0, 225.0]
                relaunch_at = time.time() + _retry_at[0]
                # ★2026-11-08（run-48 现场，29 分钟白等的根因）：原来只要**下载到了 agent** 就 break。
                #   但下载成功只证明第一条 powershell（iwr）跑起来了，不证明第二条
                #   （powershell -File C:\stfs\drv_e2e_agent.ps1）真的起来了 —— run-48 就是
                #   1 次 GET 之后 29 分钟零心跳，而重试逻辑因为这条 GET 直接退出了。
                #   ⇒ 门槛改成"**看到心跳**"（/hb- 或 /wd-），并按"下载后 30 s 仍无心跳"额外重发。
                #   重发是安全的：agent 用文件锁（Enter-AgentLock）保证同一时刻只有一个实例干活。
                download_seen_at = None
                retries = 0
                hb_seen = False
                p51_since = None
                while time.time() < guest_deadline:
                    with srv.lock:
                        hits = [str(h) for h in srv.hits]
                    # ★p5.1 上限：服务心跳阶段可长达 10 分钟，但必须与“挂死”可区分。
                    _stages = [h.split("stage=", 1)[1] for h in hits if "hb-stage" in h and "stage=" in h]
                    _last = _stages[-1] if _stages else ""
                    if _last.startswith("p5.1"):
                        if p51_since is None:
                            p51_since = time.time()
                        elif time.time() - p51_since > 12 * 60:
                            raise RuntimeError(
                                "guest 停在 p5.1（服务心跳）超过 12 分钟：最后 stage=%s" % _last[:120])
                    # ★UAC 兜底：agent 未提权会立刻发 /hb-not-elevated ⇒ 30 秒内明确失败，不再等 6 分钟。
                    if any("/hb-not-elevated" in h for h in hits):
                        raise RuntimeError(
                            "guest agent reported NOT_ELEVATED：注入的 PowerShell 未提权，"
                            "Register-ScheduledTask 会弹 UAC —— 修基座镜像/提权路径后重跑")
                    hb_seen = any(((("/hb-" in h) or ("/wd-" in h))
                                   and "/hb-not-elevated" not in h) for h in hits)
                    if hb_seen:
                        break
                    if download_seen_at is None and any("drv_e2e_agent.ps1" in h for h in hits):
                        download_seen_at = time.time()
                        log("  VBox agent：客机已取件（下载成功），等第一个心跳")
                    stuck = (download_seen_at is not None
                             and (time.time() - download_seen_at) > 30.0
                             and retries < 5)
                    # Winlogon/Task Manager 注入偶发丢键；不改变 VM/盘状态，只重发启动序列。
                    if time.time() >= relaunch_at or stuck:
                        launch2 = vbox.launch_agent(PORT, ready_delay=5.0)
                        retries += 1
                        log("  VBox agent retry#%d：typed=%s errors=%s（download_seen=%s）"
                            % (retries, launch2.get("typed"), launch2.get("errors"),
                               download_seen_at is not None))
                        download_seen_at = time.time()
                        _retry_at = _retry_at[1:]
                        relaunch_at = (time.time() + _retry_at[0]) if _retry_at else float("inf")
                    time.sleep(1.0)
                vbox.evidence["agent_launch"] = {
                    "download_seen": download_seen_at is not None,
                    "heartbeat_seen": bool(hb_seen),
                    "retries": retries,
                }
                if not hb_seen:
                    raise RuntimeError(
                        "VirtualBox guest agent never posted a heartbeat "
                        "(download_seen=%s retries=%d)" % (download_seen_at is not None, retries))
                vbox.wait_heartbeat()
                if not vbox.evidence.get("heartbeat_ok"):
                    raise RuntimeError("VirtualBox guest heartbeat unavailable: %s" % vbox.evidence)
                if (getattr(args, "deploy_only", False) or getattr(args, "deploy_probe_only", False)):
                    # ★重建基座：等 agent 的 /report/deploy-base，然后**宿主侧** poweroff；不热插、不进 RO/RW。
                    _dd = None
                    _t0 = time.time()
                    _seen = 0
                    while time.time() - _t0 < 480.0:
                        with srv.lock:
                            _meta = list(srv.posts_meta)
                        _m = [x for x in _meta if x.get("name") == "deploy-base"]
                        if len(_m) > _seen:
                            _seen = len(_m)
                            try:
                                _arch = Path(srv.archive_dir) / str(_m[-1].get("archive"))
                                # ★2026-11-10：payload 由客机 PowerShell 写（PS 5.1 的 -Encoding utf8 带 BOM），
                                #   用 "utf-8" 读会得到 '﻿{' ⇒ json.loads 报
                                #   "Unexpected UTF-8 BOM (decode using utf-8-sig)" ⇒ 解析永远失败。
                                #   修了“失败也 break”之后，这里变成**无限重试**：宿主一直等，
                                #   客机那边被反复 kick 重启（多个 guest PID + 反复 p0.5）。
                                #   用 utf-8-sig 读，BOM 自动剥掉。
                                _raw = _arch.read_text(encoding="utf-8-sig", errors="replace")
                                _dd = json.loads(_raw)
                                log("  deploy-only payload：%s" % _raw[:400])
                                break     # ★只在真正解析成功后退出；旧代码解析失败也 break ⇒ 宿主把 mark_ok 读成 None
                            except Exception as _pe:
                                log("  deploy-only payload 读取/解析失败（重试）：%r" % _pe)
                                _dd = None
                        time.sleep(1.0)
                    info["deploy_base"] = _dd
                    _pf = vbox._run("poweroff", "controlvm", vbox.vm, "poweroff")
                    log("  deploy-only：host poweroff rc=%s" % _pf.get("rc"))
                    for _ in range(60):
                        _si = vbox._run("state", "showvminfo", vbox.vm, "--machinereadable")
                        _so = str(_si.get("out", "")).lower()
                        if "poweroff" in _so or "aborted" in _so or "saved" in _so:
                            break
                        time.sleep(1.0)
                    try:
                        srv.stop()
                    except Exception:
                        pass
                    print("DEPLOY_ONLY_RESULT " + json.dumps({
                        "build_after": (_dd or {}).get("build_after"),
                        "sha": (_dd or {}).get("sha"),
                        "base_mark_ok": (_dd or {}).get("base_mark_ok"),
                        "base_mark_value": (_dd or {}).get("base_mark_value"),
                        "phase": getattr(args, "deploy_phase", "write"),
                    }, ensure_ascii=False))
                    return (0 if _dd is not None else 1)
                vbox.hotplug()
                proc = None
                _ve = vbox.evidence
                log("  VBox 后端：boot_attached=%s state=%s heartbeat=%ss attach_verified=%s err=%s"
                    % (_ve.get("boot_attached"), _ve.get("state_after_start"), _ve.get("heartbeat_s"),
                       _ve.get("attached_verified"), str(_ve.get("err"))[:80]))
            # ★护栏④：起 VM **之前**拍“非目标盘”快照（VM 轮 = 本轮挂给客机的介质；
            #   目标盘 blank 用于 A4 格式化，不在此列 —— 它由 A4 那批判据负责）。
            try:
                _od_paths = [str(v) for k, v in sorted(items.items())
                             if isinstance(v, Path) and Path(v).is_file()]
                _od_targets = [str(items.get(BLANK_NAME))] if items.get(BLANK_NAME) else []
                info["other_disks_sha"] = capture_other_disks(_od_paths, _od_targets)
                log("  非目标盘快照（跑前）：%d 个候选，%d 个非目标盘"
                    % (info["other_disks_sha"].get("total_disks"),
                       len(info["other_disks_sha"].get("before") or [])))
            except Exception as _e:
                info["other_disks_sha"] = {"enum_ok": False, "err": str(_e)}
                log("  …非目标盘快照（跑前）失败：%s" % _e)
            # ★回归修复（volid2 报 KeyError: ovmf_vars）：这里曾把 start_vm 写成上面那个
            #   try 的 else 分支 ⇒ **vbox 后端也会走 qemu 的 start_vm**（vbox 没有 ovmf_vars
            #   ⇒ 起 VM 前就崩、rc=3）。现在显式按后端分派：只有 qemu 才 start_vm。
            if getattr(args, "vm_backend", "qemu") != "vbox":
                proc = start_vm(info, work, args.monitor_port)
            ui_login_state = {"cred_sha256": ui_cred["sha256"], "login_ready_s": -1,
                              "typed": False, "type_errors": [], "screen_ok": False,
                              "screen_bytes": 0, "screen_err": "", "capture_ready_s": -1, "login_mode": "", "leak_free": False,
                              "leak_hits": []}

            def _ui_login_worker():
                """后台：等 ui-login-ready → 后端逐键登录 → 截屏（全程不打印口令）。"""
                try:
                    rs = find_login_ready(report_dir, 600.0)
                    ui_login_state["login_ready_s"] = rs
                    if rs < 0:
                        return
                    if getattr(args, "vm_backend", "qemu") == "vbox":
                        r = vbox.type_login(ui_cred["user"], ui_cred["pass"],
                                            getattr(args, "login_mode", "password-only"))
                        ui_login_state["login_typing_supported"] = True
                        ui_login_state["typed"] = r["typed"]
                        ui_login_state["login_mode"] = r["mode"]
                        ui_login_state["type_errors"] = r["errors"]
                        log("  UI 闭环：VBox 按键已发完 typed=%s mode=%s（不代表登录成功）" % (r["typed"], r["mode"]))
                        # Continue to the common guest capture-ready handshake.
                        if not r["typed"]:
                            return
                    log("  UI 闭环：ui-login-ready 等待=%s s" % rs)
                    if rs < 0:
                        return
                    if getattr(args, "vm_backend", "qemu") != "vbox":
                        r = hmp_type_login(args.monitor_port, ui_cred["user"], ui_cred["pass"],
                                           getattr(args, "login_mode", "password-only"))
                        ui_login_state["typed"] = r["typed"]
                        ui_login_state["login_mode"] = r["mode"]
                        ui_login_state["type_errors"] = r["errors"]
                        log("  UI 闭环：HMP 按键已发完 typed=%s mode=%s（不代表登录成功）" % (r["typed"], r["mode"]))
                    # ★必须等 guest 侧 ui-capture-ready（同用户 helper 已导航+真实 UI 操作 + Default 桌面 + 未锁屏）
                    cap = find_login_ready(report_dir, 300.0, flag="ui-capture-ready")
                    ui_login_state["capture_ready_s"] = cap
                    if cap < 0:
                        ui_login_state["screen_err"] = "ui-capture-ready 未出现（屏不计绿）"
                        log("  UI 闭环：未等到 ui-capture-ready ⇒ 不截屏/不判绿")
                        return
                    log("  UI 闭环：ui-capture-ready 等待=%s s ⇒ 截屏" % cap)
                    sd = (vbox.screenshot(work / "ui-screen.png")
                          if getattr(args, "vm_backend", "qemu") == "vbox"
                          else hmp_screendump(args.monitor_port, work / "ui-screen.ppm"))
                    ui_login_state["screen_ok"] = sd["ok"]
                    ui_login_state["screen_bytes"] = sd["bytes"]
                    ui_login_state["screen_err"] = sd["err"]
                    log("  UI 闭环：screendump ok=%s bytes=%s" % (sd["ok"], sd["bytes"]))
                except Exception as _e:
                    ui_login_state["type_errors"].append("worker: %s" % _e)

            _ui_thread = None
            if getattr(vbox, "skip_ui", False):
                # dev-fast：客机已跳过 UI 段，宿主也不再等 ui-capture-ready（否则白等 600 s）
                # 跳过 <-> 判据不变：UI 那 10 条照旧判红，报告 mode 写明。
                log("  dev-fast：跳过宿主 UI 登录/截屏等待（UI 判据照旧判红，不是门禁结论）")
            else:
                _ui_thread = threading.Thread(target=_ui_login_worker, daemon=True)
            if _ui_thread is not None:
                _ui_thread.start()
        except Exception as _e:
            # ★host-4：start_vm 失败时 srv 已 start 且尚未进入内层 try ⇒ 必须显式停掉，否则端口泄漏
            log('  …[红] 起 VM 失败，先停 HTTP 服务再上报：%s' % _e)
            try:
                srv.stop()
            except Exception as _e2:
                log('  …[红] 停服务也失败：%s' % _e2)
            raise
        # ★task-23：把"启动参数 + 调试开关"挂到 srv 上 ⇒ build_host_events / report 两头共用一份，
        #   失败轮次（wait_post 判红）也会随 host-events.json 落盘。
        srv.qemu_evidence = ({"backend": "vbox", "strict": True}
                             if getattr(args, "vm_backend", "qemu") == "vbox" else
                             {"argv": list(info.get("qemu_argv") or []),
                              "debug": dict(info.get("debug") or {}),
                              "strict": not bool((info.get("debug") or {}).get("allow_reboot"))})
        checks = Checks()
        he = {}
        _torn_down = False
        _vm_done = False
        _events_closed = False
        _he_start = time.strftime("%Y-%m-%d %H:%M:%S")
        try:
            ok = srv.wait_post(REPORT_NAME, args.timeout,
                               kick=(None if (args.no_kick or getattr(args, "vm_backend", "qemu") == "vbox")
                                     else (lambda: kick_guest(args.monitor_port))),
                                reset_port=args.monitor_port,
                                allow_reset=args.allow_reset, proc=proc)
            with srv.lock:
                hits = list(srv.hits)
            (report_dir / "hits.txt").write_text("\n".join(hits) + "\n", encoding="utf-8")
            # ★task-16：无论成功/超时都先把宿主事件账落盘（超时轮次以前**什么都不留**）
            he = build_host_events(srv, args, report_dir, _he_start)
            if not ok:
                # ★task-23：**如实归因** —— 以前三种现场（QEMU 退出 / VM 停住 / 真的等满）
                #   全被写成 reason="timeout"，导致"崩了"被当"慢"，排障时白等一轮。
                _ws = getattr(srv, "wait_stats", {}) or {}
                _why = str(_ws.get("stop_reason") or "unknown")
                _det = dict(_ws.get("stop_detail") or {})
                he["verdict"] = {"ok": False, "reason": _why, "detail": _det,
                                 "green": 0, "red": 0}
                if _why == "vm-exit":
                    log("  [红] QEMU 已退出（rc=%s）⇒ 不是超时；没收到访客上报 /report/%s"
                        % (_det.get("rc"), REPORT_NAME))
                elif _why == "vm-paused":
                    log("  [红] VM 已停住（info status ⇒ %s）⇒ 不是超时；没收到访客上报 /report/%s"
                        % (str(_det.get("state"))[-120:], REPORT_NAME))
                elif _why == "timeout":
                    log("  [红] 超时：%.0f 秒内没收到访客上报 /report/%s" % (args.timeout, REPORT_NAME))
                else:
                    log("  [红] 未收到访客上报（结束原因=%s，明细=%s）" % (_why, _det))
                log("       已见请求 %d 次（kick %s / reset %s）；两阶段耗时不短，注意 --timeout"
                    % (len(hits), he.get("kicks"), he.get("resets")))
                log("       宿主事件账：%s" % (report_dir / "host-events.json"))
                return 1
            report = json.loads(srv.body(REPORT_NAME).decode("utf-8-sig", errors="replace"))
            log("")
            log("---- 访客侧原始观测（判据）----")
            judge_write(report, expect, job_shas, base, checks,
                        child_vol=bool(getattr(args, "child_vol", False)),
                        host_ev={"reported_dev_flag": info.get("reported_dev_flag"),
                                 "provider_mode": info.get("provider_mode"),
                                 "flags_txt": info.get("flags_txt")})

            hostv = {}
            if not args.skip_host_verify:
                log("")
                log("---- 宿主侧：重新挂载访客交回的介质核对落盘（判据 H1/H2/H3）----")
                up = report_dir / ("guest-" + MEDIUM_POST)
                if not up.is_file():
                    log("  …介质上传还没到，最多再等 300 秒")
                    for _ in range(30):
                        if up.is_file():
                            break
                        time.sleep(10)
                if up.is_file():
                    vhd, how = extract_medium(up, work)
                    log("  交回介质 %s（%d B，%s）" % (up, up.stat().st_size, how))
                    hostv = verify_host_medium(vhd, work, expect, checks)
                    hostv["upload_how"] = how
                else:
                    hostv = {"upload_ok": False}
                    judge_host(hostv, checks)

            # ★host-4：**收口之后再取最终快照** —— stop/drain 期间的 late POST 也必须进最终账。
            stop_info = srv.stop()
            _torn_down = True
            try:
                _ui_thread.join(timeout=240.0)
            except Exception:
                pass
            if args.keep_vm:
                vq = {}
            elif vbox is not None:
                vq = vbox.teardown()
            else:
                vq = vm_quit(args.monitor_port, proc)
            _vm_done = True
            # ★A4：VM 退出后，宿主用 tools 独立读回被格式化的空盘（权威核对，不信访客自报）
            fmt_host = {}
            try:
                _exe = ensure_use()
                # A4 盘是独立 256 MiB VHD；按实际文件尾计算完整分区几何，不能复用
                # RW 场景的 128 MiB PART_SECTORS，否则会截断 secondary ledger。
                # ★task-25（真 bug，off-by-one）：**固定 VHD 尾部有 512 B 页脚，不是扇区**。
                #   旧算法 st_size // 512 把页脚算成一个扇区 ⇒ 卷多 1 扇区
                #   （268435968/512-2048 = 522241；实际 = (268435968-512)/512-2048 = 522240），
                #   "卷大小"类判据从此带系统性偏差。
                #   但**不许盲目减**：先判格式（vhd_footer_bytes 只在固定 VHD 上返回 512），
                #   raw/qcow2/动态 VHD 没有页脚或大小与容量无关，减了会引入新偏差。
                _blank_bytes = blank.stat().st_size
                _footer = vhd_footer_bytes(blank)
                # ★task-37：几何**取自盘上 MBR**（客机把 A4 分区放在 LBA 128，不是 2048）。
                _mbr = read_mbr_partition(blank)
                if _mbr.get("ok"):
                    _start_lba = int(_mbr["start_lba"])
                    blank_sectors = int(_mbr["sectors"])
                else:
                    _start_lba = START_LBA
                    blank_sectors = max(PART_SECTORS, (_blank_bytes - _footer) // 512 - _start_lba)
                fmt_host["part_start_lba"] = _start_lba
                fmt_host["part_sectors"] = blank_sectors
                fmt_host["part_type"] = _mbr.get("type")
                fmt_host["geom_source"] = "mbr" if _mbr.get("ok") else "filesize-fallback"
                fmt_host["count_sectors"] = blank_sectors
                fmt_host["blank_bytes"] = _blank_bytes
                fmt_host["vhd_footer_bytes"] = _footer
                # 自检：扇区数换算回的字节 + 起始偏移**不得超过**文件大小减页脚 ——
                # 超了就是几何算错，立刻暴露，不必等 probe 失败。
                _need = (blank_sectors + START_LBA) * 512
                fmt_host["geom_bytes_needed"] = _need
                fmt_host["geom_ok"] = bool(_need <= (_blank_bytes - _footer))
                try:
                    with open(blank, "rb") as _bf:
                        _head = _bf.read(1 << 20)
                    fmt_host["blank_nonzero"] = bool(any(_head))
                except OSError:
                    fmt_host["blank_nonzero"] = None
                _pb = use_run(_exe, blank, "probe", count_sectors=blank_sectors,
                              start_lba=_start_lba)
                fmt_host["probe_rc"] = _pb.returncode
                fmt_host["probe_out"] = ((_pb.stdout or "") + (_pb.stderr or ""))[-400:]
                _ls = use_run(_exe, blank, "ls", "/", count_sectors=blank_sectors,
                              start_lba=_start_lba)
                # ★task-32：证据在 **stfs_use ledger 的文本行**里（不是结构化字段）：
                #     ledger: primary_ok=1 secondary_ok=1 ... txn_id_match=1 copies_differ=0
                #   解析不到 ⇒ 判红（不许把"没解析到"当 0）。
                _lg = use_run(_exe, blank, "ledger", count_sectors=blank_sectors,
                              start_lba=_start_lba)
                fmt_host["ledger_rc"] = _lg.returncode
                fmt_host["ledger_out"] = ((_lg.stdout or "") + (_lg.stderr or ""))[-1500:]
                # 负对照：宿主侧把副总账 txn 改坏（两份仍都有效）的**拷贝**，不动被测盘；
                #   它的 ledger 行必须变 copies_differ=1 —— 否则这条证据就是橡皮图章。
                # 负对照样本：**夹具正规入口**（同时重写两份 + EXT），不是手改字节
                _neg = blank.parent / "fx_differ.img"
                _dc = make_differ_sample(_neg)
                fmt_host["differ_build"] = _dc
                if _dc.get("ok"):
                    _lgn = use_run(_exe, _neg, "ledger", count_sectors=int(_dc["sectors"]),
                                   start_lba=0)
                    fmt_host["ledger_neg_rc"] = _lgn.returncode
                    fmt_host["ledger_neg_out"] = ((_lgn.stdout or "") + (_lgn.stderr or ""))[-1500:]
                fmt_host["ls_rc"] = _ls.returncode
                fmt_host["ls_out"] = ((_ls.stdout or "") + (_ls.stderr or ""))[-400:]
                fmt_host["blank_sha256"] = sha256_file(blank)
                fmt_host["blank_bytes"] = blank.stat().st_size
            except Exception as _e:
                fmt_host["err"] = str(_e)
            log("  A4 宿主回读：probe_rc=%s ls_rc=%s" % (fmt_host.get("probe_rc"), fmt_host.get("ls_rc")))
            judge_fmt_host(fmt_host, checks)
            # ★task-27：凭据闭环判据（含口令泄漏检查；口令本身不作为 detail 输出）
            _pw = ui_cred.get("pass") or ""
            _hits = []
            _read_errs = []
            for _f in (report_dir / "report.json", report_dir / "host-events.json"):
                try:
                    if _pw and _pw in _f.read_text(encoding="utf-8", errors="replace"):
                        _hits.append(_f.name)
                except OSError as _le:
                    # ★2026-11-08（判据审计 S2）：原来 except OSError: pass —— 文件打不开被当成
                    #   "没命中"，于是 leak_free = (not hits) 在**完全没检查**的情况下仍为真。
                    #   读不出内容就不能声称无泄漏：把错误记下来并让判据判红。
                    _read_errs.append("%s: %s" % (_f.name, _le))
            ui_login_state["leak_free"] = (not _hits) and bool(_pw) and (not _read_errs)
            ui_login_state["leak_hits"] = _hits
            ui_login_state["leak_read_errors"] = _read_errs
            judge_ui_cred(ui_login_state, checks)
            he = build_host_events(srv, args, report_dir, _he_start)
            he["stop"] = stop_info
            he["vm_quit"] = vq
            close_ok = srv.close_events(he)
            _events_closed = True
            he["event_write_errors"] = list(srv.event_errors)
            # ★护栏④：跑后快照（VM 已退出/摘盘后拍；句柄未释放会读到中间态 ⇒ 假红）
            try:
                _od0 = info.get("other_disks_sha") or {}
                if _od0.get("enum_ok") is True and _od0.get("checklist"):
                    _od1 = capture_other_disks(_od0["checklist"],
                                               [str(items.get(BLANK_NAME))] if items.get(BLANK_NAME) else [])
                    _od0["after"] = _od1.get("before") or []
                    _od0["after_checklist"] = _od1.get("checklist")
                    info["other_disks_sha"] = _od0
            except Exception as _e:
                log("  …非目标盘快照（跑后）失败：%s" % _e)
            judge_other_disks(info.get("other_disks_sha"), checks)
            # ★基座盘"临时写"自证：-snapshot 生效 ⇒ 跑完哈希必须与跑前一致。
            #   缺字段/读不到也判红（fail-closed：不许把"没测"当"没变"）。
            _bs_before = str(info.get("base_sha_before") or "")
            try:
                _bs_after = sha256_file(Path(info["guest_image"]))
            except Exception as _e:
                _bs_after = ""
                log("  …基座盘哈希（跑后）失败：%s" % _e)
            info["base_sha_after"] = _bs_after
            info["base_unchanged"] = bool(_bs_before) and _bs_before == _bs_after
            if _bs_before and _bs_after and _bs_before != _bs_after:
                log("  !! 致命：基座盘被改写了（-snapshot 未生效）—— 立即中止本轮判定")
            checks.check(info["base_unchanged"],
                         "基座盘临时写：-snapshot 生效且跑前/跑后 sha256 一致（基座零改动）",
                         "before=%s after=%s changed=%s"
                         % (_bs_before[:16] or "-", _bs_after[:16] or "-",
                            _bs_before and _bs_after and _bs_before != _bs_after))
            # ★B6-76（只增）：判绿前先证明"该跑的组都跑过"——否则"没跑过"就是绿。
            checks.check(not args.skip_host_verify,
                         "H0 判定覆盖：宿主侧核对必须执行（--skip-host-verify 不得判绿）")
            # ★task-16：宿主事件账入判据 —— 被 hard reset 过的轮次一律不得判绿。
            judge_host_events(he, checks)
            # ★host-3：收口三颗牙（drain / VM 确认退出 / 最终账写入成功）。
            judge_teardown(stop_info, vq, close_ok, args.keep_vm, checks)
            # ★task-23：**证据完整性**两条 + **严格性**一条（只增不减；不改任何原有判据）。
            #   为什么必须判红而不是只落证据：调试开关会改变"这一轮证明了什么"——
            #   ALLOW_REBOOT 一旦生效，guest 蓝屏/复位会自己重启，"VM 停住⇒红" 这条判据就废了，
            #   此时其余全绿也不能当严格绿；而 argv 缺失会让失败轮次无从复盘（等同于没证据）。
            _qev = dict(getattr(srv, "qemu_evidence", {}) or {})
            _argv = list(_qev.get("argv") or [])
            _dbg = dict(_qev.get("debug") or {})
            if getattr(args, "vm_backend", "qemu") == "vbox":
                checks.check(_qev.get("backend") == "vbox" and _qev.get("strict") is True,
                             "H1 宿主证据：VirtualBox backend/strict 标记已入账", "qemu=%s" % _qev)
                checks.check(vbox is not None and vbox.evidence.get("steps"),
                             "H1 宿主证据：VirtualBox 生命周期步骤已入账",
                             "steps=%d" % len(vbox.evidence.get("steps", [])))
            else:
                checks.check(len(_argv) >= 20 and "-machine" in _argv and "-monitor" in _argv
                             and sum(1 for _a in _argv if _a == "-drive") >= 3,
                             "H1 宿主证据：QEMU 完整 argv 已入账（≥20 项、含 -machine/-monitor/≥3 个 -drive）",
                             "n=%d" % len(_argv))
                checks.check(_dbg.get("allow_reboot") is False,
                             "H1 宿主调试开关：STFS_E2E_ALLOW_REBOOT 未启用（启用 ⇒ 本轮不是严格绿；=0/false 视为关闭）",
                             "allow_reboot=%r" % (_dbg.get("allow_reboot"),))
                checks.check(isinstance(_dbg.get("accel_argv"), list) and "-accel" in (_dbg.get("accel_argv") or []),
                             "H1 宿主调试开关：生效的 -accel 参数已入账（缺证据=红）",
                             "accel_env=%r" % (_dbg.get("accel_env"),))
            _need = ("取件 ", "C1 RO：", "C2 RW：", "C3 写：", "C4 读回：", "C5 改名：",
                     "C6 属性：", "C7 截断：", "C8 删除：", "见证文件：",
                     "H1 宿主：", "H2 宿主：", "H3 宿主：")
            for _p in _need:
                checks.check(any(i["label"].replace("C2 闸门未成立 ⇒ ", "").startswith(_p) for i in checks.items),
                             "H0 判定覆盖：%s 这一组确实执行过" % _p)
            # ★host-4：判定戳写不进 host-events 时，**必须是一条红判据**（不能只 ok=False 而 red 仍 0）。
            #   注意计数口径：紧接着的 checks.check(_stamp_ok, ...) 会再 +1 条；这里**预支**那条绿，
            #   成功时 host-events 的 verdict 与 report.json 逐字段一致（green 不再少 1）。
            # ★回顾第①条：dev-fast（跳过 UI）轮里，UI 类判据加 [skipped-by-mode] 标记，
            #   **不改 ok**（仍然是红/绿原状），只是让"数字脱离上下文"不再可能。
            _mode = str(info.get("mode", "full"))
            if _mode != "full":
                for _it in checks.items:
                    _lb = str(_it.get("label") or "")
                    if _lb.startswith("UI") or " UI " in _lb or "ui-" in _lb:
                        _dt = str(_it.get("detail") or "")
                        if "[skipped-by-mode]" not in _dt:
                            _it["detail"] = _dt + ("\n[skipped-by-mode] mode=%s 本轮跳过 UI 组，"
                                                   "该结论不代表完整轮" % _mode)
            # ★声明边界：只给"我方决策导致、永远不会绿"的红 / "本环境测不了"的未测到加标记，
            #   判据一字不改。red 与 unverified 的声明**分开统计**（两类不许混用）。
            _decl = apply_declared_boundaries(checks)
            _red_d, _unv_d = _decl["red"], _decl["unverified"]
            _red_u = checks.red - _red_d
            _unv_u = checks.unverified - _unv_d
            ok = (checks.red == 0)
            he["verdict"] = {"ok": ok, "green": checks.green + 1, "red": checks.red,
                             "red_total": checks.red,
                             "red_declared": _red_d,
                             "red_undeclared": _red_u,
                             "unverified_total": checks.unverified,
                             "unverified_declared": _unv_d,
                             "unverified_undeclared": _unv_u,
                             "public_gate": public_gate(_red_u, _unv_u),
                             "mode": info.get("mode", "full"),
                             "reason": "judged"}
            log("  门槛：red_undeclared=%d unverified_undeclared=%d public_gate=%s mode=%s"
                % (_red_u, _unv_u, public_gate(_red_u, _unv_u), info.get("mode", "full")))
            _stamp_ok = True
            try:
                write_host_events(report_dir, he)
            except Exception as _e:
                _stamp_ok = False
                log("  …[红] 判定戳写入 host-events 失败：%s" % _e)
            checks.check(_stamp_ok,
                         "H0 收口：判定戳写入 host-events 成功（与 report.json 同一份判定）",
                         "stamp_ok=%s" % _stamp_ok)
            ok = (checks.red == 0)
            verdict = {"ok": ok, "green": checks.green, "red": checks.red,
                       # ★公开门槛：red_undeclared == 0 ∧ unverified_undeclared == 0
                       #   （声明边界不算欠账，但判据仍是红的；未测到的声明必须是"本环境测不了"）
                       "red_total": checks.red, "red_declared": _red_d,
                       "red_undeclared": _red_u,
                       "unverified_total": checks.unverified,
                       "unverified_declared": _unv_d,
                       "unverified_undeclared": _unv_u,
                       "public_gate": public_gate(_red_u, _unv_u),
                       "checks": checks.items, "when": time.strftime("%Y-%m-%d %H:%M:%S"),
                       # ★基座盘临时写证据（-snapshot）：跑前/跑后 sha256 + 是否改动
                       "qemu_base": {"sha_before": info.get("base_sha_before"),
                                     "sha_after": info.get("base_sha_after"),
                                     "unchanged": info.get("base_unchanged")},
                       "guest_image": str(info["guest_image"]), "sign_name": args.sign_name,
                       "qemu": _qev,
                       "vm_backend": (vbox.evidence if vbox is not None else {"backend": "qemu"}),
                       "medium_base": base, "host_verify": hostv, "job": job_shas,
                       # ★task-38：宿主→客机的开关传递证据（与 guest 回读的 reported_dev_set 配对）
                       # ★第①条：模式与跳过的组必须随判定一起传播
                       "mode": info.get("mode", "full"),
                       "mode_skips": info.get("mode_skips", []),
                       "reported_dev_flag": info.get("reported_dev_flag"),
                       "provider_mode": info.get("provider_mode"),
                       "flags_txt": info.get("flags_txt"),
                       "guest_report": report,
                       "host_events": he,
                       "teardown": {"stop": stop_info, "vm_quit": vq,
                                    "final_events_ok": close_ok,
                                    "final_stamp_ok": _stamp_ok},
                       "blank": {"path": str(blank), "bytes": blank.stat().st_size,
                                 "sha256": sha256_file(blank)},
                       "fmt_host": fmt_host,
                       "expect_summary": {"checks_passed": expect.get("checks_passed"),
                                          "checks_failed": expect.get("checks_failed"),
                                          "geometry": expect.get("geometry"),
                                          "medium": expect.get("medium")}}
            (report_dir / "report.json").write_text(json.dumps(verdict, ensure_ascii=False, indent=1),
                                                    encoding="utf-8")
            if not _stamp_ok:
                # 失败：按**加过红判据之后**的真实计数重算，并尽力把红版写进去。
                he["verdict"] = {"ok": ok, "green": checks.green, "red": checks.red,
                                 "reason": "judged-stamp-failed"}
                try:
                    write_host_events(report_dir, he)
                except Exception as _e:
                    log("  …[红] 同步 host-events verdict 失败：%s" % _e)
            shutil.copy2(expect_path, report_dir / "expect.json")
            log("")
            log("=" * 78)
            if str(info.get("mode") or "gate") == "dev-fast":
                # ★dev-fast 的绿/红**不是门禁结论**：它跳过的是 UI 段那两段长等待，
                #   判据一条没减（跳过的照旧判红），但验收必须看完整跑。这里明确喊出来，
                #   避免有人拿 dev-fast 的输出去交差。
                log("★注意：本轮是 dev-fast（开发迭代）模式，**不是门禁结论**；验收请跑完整模式。")
            log("判定：%s   绿 %d / 红 %d%s" % ("全绿 ✔" if ok else "有红 ✘",
                                               checks.green, checks.red,
                                               "" if _stamp_ok else "（判定戳写入失败）"))
            log("报告：%s" % (report_dir / "report.json"))
            log("=" * 78)
            return 0 if ok else 1
        finally:
            # ★host-3：异常/超时出口的兜底收口（正常路径已在 try 内完成，不重复执行）。
            _vq = {}
            if not _torn_down:
                try:
                    srv.stop()
                except Exception as _e:
                    log("  …兜底 srv.stop 异常：%s" % _e)
            if not _vm_done and not args.keep_vm:
                # ★b4：vm_quit 自己抛异常也不能让下面的 close_events 被跳过（否则最终账丢失）。
                try:
                    _vq = (vbox.teardown() if vbox is not None
                           else vm_quit(args.monitor_port, proc))
                except Exception as _e:
                    log("  …[红] 兜底 vm_quit 抛异常（继续落最终账）：%s" % _e)
                    _vq = {"how": "exception", "exited": False, "wait_rc": None,
                           "errors": [str(_e)]}
            if not _events_closed:
                try:
                    _he2 = build_host_events(srv, args, report_dir, _he_start)
                    if _vq:
                        _he2["vm_quit"] = _vq
                    _he2["stop"] = srv.stop_info
                    _he2["verdict"] = he.get("verdict") or {"ok": False, "reason": "aborted",
                                                            "green": checks.green,
                                                            "red": checks.red}
                    srv.close_events(_he2)
                except Exception as _e:
                    log("  …[红] 最终事件账落盘失败：%s" % _e)
    except Exception as exc:
        # 编排异常必须留下**栈**：只打一句消息时，"哪个文件被占用/哪一步炸了"无从判断
        # （2026-10-26 实测：stage 复制报 WinError 32，只有消息就完全定位不到目标文件）。
        import traceback
        log("编排异常：%s" % exc)
        log(traceback.format_exc().rstrip())
        return 3


if __name__ == "__main__":
    sys.exit(main())
