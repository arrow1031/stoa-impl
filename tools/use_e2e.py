#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
use_e2e.py — `tools/stfs_use`（设备承载模式）的端到端实测
============================================================================
归属：`tools/`（共享工程工具，归底层/统筹）。

它验什么：
   在**等价介质**上把"真盘上真实使用 StFS"的完整动作跑一遍。等价介质 =
   一个**带 MBR 分区表的盘镜像**（由 `d0_mkfs --whole-disk` 产出），StFS 卷躺在
   分区里（`start_lba=2048`）——与真盘 `Disk 0`（`<SN>`，`start_lba=2048`）
   **同形**。于是工具链与真盘完全一致：只换 `--image <img>` ↔ `--disk 0 --expect-serial ...`。

断言（全部有牙；不通过即退出码非 0）：
   ① `probe` / `ledger` **零写**：前后镜像 SHA-256 逐字节相同；
   ② `ledger` 读得出主总账（`primary_ok=1`）且卷标/簇大小与格式化请求一致；
   ③ `mkdir` → `putpat 2000` → `ls` → `stat`：目录项与属性如实回读（size=2000；
      B8 头 32→40 B 后内联上界 = 1992 B ⇒ 2000 B 已属**独立簇块链**）；
   ④ **读回**：`get --seed` 逐字节 MATCH + CRC32C MATCH；公开面 `file_read`
      必须 `rc=0 (OK)`，且与"按盘上块头走链"**两路互证**（数据链已落地）；
   ⑤ `rm` 后目录空、再 `get` 必 NOT_FOUND、`ledger` 仍 OK；
   ⑥ **布局分界与硬上限**：分界**两侧都钉** —— 1992 B 内联（`stat alloc=2048`）/ 1993 B
      起独立簇块链（`stat alloc=块数×簇载荷`）；2001 B / 4096 B / 100000 B 必须走链
      写成功并逐字节读回；单目录条目数上限实测出来；
   ⑦ **写入中途杀进程 → 重启读回**：反复在任意时刻强杀，重启后必须
      (a) 只读挂载成功、(b) 总账自洽、(c) **可见的文件不许撕裂**：
      `putpat` = 建对象与写数据**两次独立提交** ⇒ 合法结局只有三种
      「不可见」「可见且 size=0（两次提交之间被杀）」「可见且 size=2000 且逐字节+CRC 完好」；
      其它任何 size = 撕裂 ⇒ 失败。被强杀 / 非 0 退出允许不可见，
      进程**成功退出**（rc=0）则文件必须可见；
   ⑧ **介质级多 MiB**：在分区之外写 8 MiB 非零模式 → 读回逐字节 + CRC32C 比对，
      且卷仍可挂载（证明它没碰卷内区域）。
      **superfloppy 形状下的等价换算**（--no-mbr）：卷覆盖整盘 ⇒ 盘内不存在"卷外"
      区域，该判据改为「越界裸写必须被如实拒绝 + 介质 SHA-256 一个字节不变」——比
      "卷外那段没被写"更强（原来只查没变，现在还查必须拒）。

介质前提（**必须**）：
    等价介质由 `make_medium()` **宿主逐块写零物化**，不能只 `truncate`：
    NTFS 上截断出来的文件 valid-data-length = 0，第一次写远偏移要宿主补零，
    会超过包 20 的硬超时 `STFS_SAFEPATH_IO_TIMEOUT_MS = 100 ms`
    （`safepath_platform_user.c`：`GetOverlappedResultEx(...,100)` + `CancelIoEx`），
    令 `d0_mkfs` 报 `rc=-3 (STFS_ERR_TIMEOUT)` 并留下半格式化卷（下游表现为
    `-101 LEDGER_SECONDARY_CORRUPT` 或首次 `file_write -6 CORRUPT`）。
    真盘扇区本就已分配，不受此影响。

用法：
    python tools/use_e2e.py            # 全流程（MBR 形状，默认；行为逐字不变）
    python tools/use_e2e.py --no-mbr   # 全流程（superfloppy 形状：无分区表、整盘即卷）
    python tools/use_e2e.py --kill-n 6 # 杀进程轮数（默认 6）
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
BUILD = HERE / "build"
WORK = BUILD / "use"

# 等价介质几何（默认形状与真盘同形：MBR + 分区 @ LBA 2048）
#
# ★两种**介质形状**（形状只影响"卷在盘上的摆法"，不影响本脚本验的 StFS 语义）：
#   SHAPE_MBR        = 真盘 B0 形状：LBA[0,2048) 空、MBR 类型 0x7F、分区 @2048、分区后留尾巴。
#   SHAPE_SUPERFLOPPY= 无分区表整盘即卷（--no-mbr）：卷从物理 LBA0 起，卷覆盖整盘。
#   为什么需要第二种：Windows 存储栈只为**它认得的卷**建 volume 并分盘符，自定义 MBR
#   类型 0x7F 实测拿不到 Volume GUID / AccessPaths（round-3：guid='' accesspaths=['']），
#   于是 mount/rename/Shell 全线不可达。无分区表的整盘卷与 U 盘同形，Windows 必然认领。
#   两种形状下**判据等价换算**（不是放宽）：
#     · 「卷外区域不被写穿」：MBR 形状查尾巴 sha 不变；superfloppy 形状无"卷外" ⇒ 改查
#       「越界裸写必须被拒 + 介质 sha 不变」（原判据只查没变，现在还查必须拒，更强）。
_MBR_START_LBA = 2048
_MBR_PART_SECTORS = 262144     # 128 MiB 分区（≥ STFS_LAYOUT_MIN_PARTITION_SECTORS）
_MBR_TAIL_SECTORS = 32768      # 分区之后的尾巴（供 media-bulk 用；不属本卷）

NO_MBR = False
START_LBA = _MBR_START_LBA
PART_SECTORS = _MBR_PART_SECTORS
TAIL_SECTORS = _MBR_TAIL_SECTORS
DISK_SECTORS = START_LBA + PART_SECTORS + TAIL_SECTORS
CLUSTER = 4096
LABEL = "StFS-USE-DISK"
BULK_MIB = 8
BULK_LBA = START_LBA + PART_SECTORS


def apply_shape(no_mbr: bool, part_mib: int = 0) -> None:
    """切换介质形状（只重算几何常量；两种形状**同一份文件尺寸**，产物可比）。

    ★2026-12-03：新增 `part_mib`（默认 0 = 沿用 128 MiB）。
      为什么需要：判据③d 要测 256 MiB / 1 GB 档，但卷只有 128 MiB 装不下。
      改这里而不是新写一个造卷脚本：形状/不变量（分区表、尾巴、几何自洽）只该有**一处**定义。
      默认 0 ⇒ 逐字旧行为，所有既有调用不受影响。
    """
    global NO_MBR, START_LBA, PART_SECTORS, TAIL_SECTORS, DISK_SECTORS, BULK_LBA, _MBR_PART_SECTORS
    if part_mib and int(part_mib) > 0:
        _MBR_PART_SECTORS = int(part_mib) * 2048      # 1 MiB = 2048 个 512 B 扇区
    NO_MBR = bool(no_mbr)
    if NO_MBR:
        disk = _MBR_START_LBA + _MBR_PART_SECTORS + _MBR_TAIL_SECTORS
        START_LBA = 0
        PART_SECTORS = disk      # 卷覆盖整盘：驱动按 volume extents 取分区扇区数，
                                 # 卷小于整盘会与格式化时的几何**不一致** ⇒ 必须等长
        TAIL_SECTORS = 0
        DISK_SECTORS = disk
        BULK_LBA = disk          # == 盘末尾之外（越界负对照的落点）
    else:
        START_LBA = _MBR_START_LBA
        PART_SECTORS = _MBR_PART_SECTORS
        TAIL_SECTORS = _MBR_TAIL_SECTORS
        DISK_SECTORS = START_LBA + PART_SECTORS + TAIL_SECTORS
        BULK_LBA = START_LBA + PART_SECTORS

PASS, FAIL = 0, 0
LOG: list[str] = []

# Windows 控制台默认可能是 GBK；本脚本输出含中文与 ⇒/∧ 等字符 ⇒ 显式转 UTF-8。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[attr-defined]
    except Exception:
        pass


def check(cond: bool, label: str, detail: str = "") -> bool:
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"  OK    {label}")
    else:
        FAIL += 1
        print(f"  FAIL  {label}" + (f"  —— {detail}" if detail else ""))
    return bool(cond)


# ★2026-12-01（Lead 第 3 件）：**进展心跳先行** —— §10 卡住时连"卡在哪个小节"都不知道。
#   所有子命令都走 run()，所以在这里统一打点：
#     开始  → 打印  `→ <命令摘要>`
#     卡住  → 每 PROGRESS_EVERY 秒打印一行 `⏳ 仍在跑 N s：<命令>`
#     结束  → 打印 `← 耗时`（<2 s 的短命令不刷屏）
#   于是 §10 的最后一行就是"卡在第几个动作"，不用等宿主整轮 timeout。
PROGRESS_EVERY = float(os.environ.get("STFS_E2E_PROGRESS_EVERY") or 30.0)


def _cmd_brief(cmd: list[str]) -> str:
    tail = list(cmd[1:])
    s = " ".join(tail[:6])
    if len(tail) > 6:
        s += " …"
    return s


def run(cmd: list[str], timeout: int = 300) -> subprocess.CompletedProcess:
    brief = _cmd_brief(cmd)
    t0 = time.time()
    print("    → %s" % brief, flush=True)
    done = threading.Event()

    def _watch() -> None:
        while not done.wait(PROGRESS_EVERY):
            print("    ⏳ 仍在跑 %.0f s：%s" % (time.time() - t0, brief), flush=True)

    threading.Thread(target=_watch, daemon=True).start()
    try:
        return subprocess.run(cmd, capture_output=True, text=True,
                              encoding="utf-8", errors="replace", timeout=timeout)
    finally:
        done.set()
        el = time.time() - t0
        if el >= 2.0:
            print("    ← %.1f s" % el, flush=True)


def sha256(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def kv(text: str) -> dict:
    out: dict[str, str] = {}
    for m in re.finditer(r"([A-Za-z_][A-Za-z0-9_]*(?:\([^)]*\))?)=(\"[^\"]*\"|\S+)", text):
        out[m.group(1)] = m.group(2).strip('"')
    return out


def line_has(stdout: str, anchor: str, needle: str) -> bool:
    """**逐行 + 行锚点**判断：在"strip 后以 `anchor` 开头"的那一行里找 `needle`。

    为什么必须有这个函数（闸门机制缺陷，2026-09-30 由 T10 审计 + T18 修正）：
      · `needle in stdout` 是**跨行子串**判断，本仓实测两种经典假绿 ——
        ① `"MATCH" in stdout` 会被 **`MISMATCH`** 满足（子串自满足）；
        ② `"rc=0 (OK)" in stdout` 会被**别的一行**满足
           （`get` 的输出里下一行 `subject_read(盘上): rc=0 (OK)` 就满足它，
            于是"公开面 file_read"那条判据根本没在判 file_read）。
      · 用法约定：`MATCH` 一律写成 `": MATCH"`（`MISMATCH` 不含该子串），
        并把 `anchor` 指向**结论行的固定前缀**（工具自己打印的行首标签）。
    """
    for ln in stdout.splitlines():
        s = ln.strip()
        if s.startswith(anchor) and needle in s:
            return True
    return False


def parse_ls(stdout: str) -> list[dict]:
    """把 `ls` 的条目行解析成机器可读清单（★B6：供驱动访客机端逐项对读）。

    行形如：`  [DIR]  d                            size=0 subject={kind=2 a=3775669363 b=0}`
    只认带 `[DIR]`/`[FILE]` 的行。**不判顺序**：驱动侧枚举给同一集合即可（集合相等
    是判据，顺序是实现自由）；名字/kind/size/subject 四项逐条对读。
    """
    out: list[dict] = []
    for line in (stdout or "").splitlines():
        m = re.match(r"\s*\[(DIR|FILE)\]\s+(\S+)\s+size=(\d+)\s+"
                     r"subject=\{kind=(\d+)\s+a=(\d+)\s+b=(\d+)\}", line)
        if m:
            out.append({"name": m.group(2), "kind": m.group(1), "size": int(m.group(3)),
                        "subject": {"kind": int(m.group(4)), "a": int(m.group(5)),
                                    "b": int(m.group(6))}})
    return out


def selftest_checks() -> int:
    """零磁盘自检：证明**锚点判据有牙** —— 两种假绿在旧判据下会绿、在新判据下必须红。

    这是"机制维护"的考核面：判据本身也要有负对照，否则修完不知道修没修好。
    """
    # ① 伪造"公开面 file_read 是坏的（rc≠0），但**下一行** subject_read 是 rc=0 (OK)"
    fake_read = ("  file_read(公开面)    : rc=13 (NOT_SUPPORTED)  bytes_read=0 / size=2000\n"
                 "  subject_read(盘上)   : rc=0 (OK)  payload_bytes=2000  gen=9\n")
    # ② 伪造"逐字节/CRC 都是 MISMATCH"（含子串 MATCH）
    fake_match = ("  盘上逐字节比对       : MISMATCH @17（期望 0x22，实际 0x23）\n"
                  "  file_read 逐字节比对 : MISMATCH @17（期望 0x22，实际 0x23）\n"
                  "  盘上 CRC32C          : MISMATCH\n"
                  "  file_read CRC32C     : MISMATCH\n")
    good = ("  file_read(公开面)    : rc=0 (OK)  bytes_read=2000 / size=2000\n"
            "  subject_read(盘上)   : rc=0 (OK)  payload_bytes=2000  gen=9\n"
            "  盘上逐字节比对       : MATCH（2000 B 全部相同）\n"
            "  file_read 逐字节比对 : MATCH（2000 B 全部相同）\n"
            "  盘上 CRC32C          : MATCH（0xABCD1234）\n"
            "  file_read CRC32C     : MATCH（0xABCD1234）\n")

    ok = True
    print("=== 锚点判据自检（零磁盘）===")
    ok &= check(("rc=0 (OK)" in fake_read)                      # 旧判据会绿（假绿）
                and not line_has(fake_read, "file_read(公开面)", "rc=0 (OK)"),
                "假绿①：旧判据绿(「rc=0 (OK)」被子行满足) / 新锚点判据**必须红**")
    ok &= check(("MATCH" in fake_match)                         # 旧判据会绿（假绿）
                and not line_has(fake_match, "盘上逐字节比对", ": MATCH")
                and not line_has(fake_match, "盘上 CRC32C", ": MATCH"),
                "假绿②：旧判据绿(「MATCH」被 MISMATCH 满足) / 新锚点判据**必须红**")
    ok &= check(line_has(good, "file_read(公开面)", "rc=0 (OK)")
                and line_has(good, "盘上逐字节比对", ": MATCH")
                and line_has(good, "file_read 逐字节比对", ": MATCH")
                and line_has(good, "盘上 CRC32C", ": MATCH"),
                "正例：真 MATCH / 真 rc=0 (OK) 必须被认成通过（不许把判据修成恒红）")
    print(f"==== 锚点判据自检：通过 {PASS} 项，失败 {FAIL} 项 ====")
    return 0 if (ok and FAIL == 0) else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kill-n", type=int, default=6)
    # 闸门机制自检（T18）：
    #   --selftest-checks      零磁盘，证明锚点判据**有牙**（两种假绿现在必须红）
    #   --selftest-inject-fail 人为注入一处真失败（校验种子错配 ⇒ 逐字节/CRC 必 MISMATCH），
    #                          用来证明"真失败 ⇒ 闸门必须红"，也是假绿的**反例**：
    #                          注入后输出里仍含子串 `MATCH`（在 `MISMATCH` 里）⇒ 旧弱判据会绿 ✗。
    ap.add_argument("--selftest-checks", action="store_true",
                    help="零磁盘自检锚点判据（红/绿负对照）")
    ap.add_argument("--selftest-inject-fail", action="store_true",
                    help="**仅用于自检**：注入一处真失败，闸门必须红（退出码非 0）")
    # ★B6（驱动访客机端到端）的两个**只增**开关：两者都不给时本 run 行为逐字不变。
    #   动机：`verify/driver_e2e.py` 必须以**本场景自身**为唯一期望源 —— 手抄一份期望
    #   等于第二份真相，必然随场景演化而漂移（本仓吃过这个亏：新增能力没人覆盖）。
    ap.add_argument("--emit-expect", metavar="JSON",
                    help="★B6：导出本场景读侧期望 JSON（内容为场景自身读操作的结果）")
    ap.add_argument("--keep-medium", metavar="PATH",
                    help="★B6：把本场景介质（原始镜像，未包 VHD）复制到 PATH")
    # ★B6：介质形状。不给 = MBR（与既有每一步逐字相同）；给了 = superfloppy（无分区表
    #   整盘卷，给真实 Windows 用：自定义 MBR 类型 0x7F 不会被 MountMgr 认领成卷）。
    ap.add_argument("--part-mib", type=int, default=0,
                    help="卷分区大小（MiB）；默认 0 = 沿用 128 MiB（判据③d 大档测试用）")
    ap.add_argument("--no-mbr", action="store_true",
                    help="★B6：介质形状 = superfloppy（无分区表、整盘即卷、LBA0 起）")
    a = ap.parse_args()
    apply_shape(a.no_mbr, getattr(a, "part_mib", 0))

    if a.selftest_checks:
        return selftest_checks()

    # 注入式自检：把读回校验用的种子错配（写入用 7 ⇒ 校验用 8）
    # ⇒ `盘上逐字节比对`/`CRC32C` 必为 MISMATCH，**但 `MATCH` 子串仍在**（MISMATCH 里），
    #    这正是"子串判据会假绿"的活样本。
    verify_seed = "7"
    if a.selftest_inject_fail:
        verify_seed = "8"
        print("！！！ --selftest-inject-fail：已注入失败（读回校验种子 7→8）"
              " ⇒ 逐字节/CRC 必 MISMATCH，本run**必须红** ！！！")

    print("=== 0. 构建工具 ===")
    for script, exe in ((HERE / "build_stfs_use.py", "stfs_use"),
                        (HERE / "build_d0_mkfs.py", "d0_mkfs")):
        r = run([sys.executable, str(script)])
        if r.returncode != 0:
            print((r.stdout + r.stderr)[-2000:])
            return 2
        check((BUILD / (exe + (".exe" if os.name == "nt" else ""))).exists(),
              f"{exe} 已构建")
    USE = BUILD / ("stfs_use" + (".exe" if os.name == "nt" else ""))
    D0 = BUILD / ("d0_mkfs" + (".exe" if os.name == "nt" else ""))
    if not USE.exists() or not D0.exists():
        return 2

    WORK.mkdir(parents=True, exist_ok=True)
    img = WORK / "d0disk.img"

    def use(*args: str, timeout: int = 300) -> subprocess.CompletedProcess:
        return use_on(img, *args, timeout=timeout)

    def use_on(image: Path, *args: str, timeout: int = 300) -> subprocess.CompletedProcess:
        return run([str(USE), "--image", str(image), "--start-lba", str(START_LBA),
                    "--count-sectors", str(PART_SECTORS), *args], timeout=timeout)

    def make_medium(path: Path, label: str = LABEL,
                    cluster: int = CLUSTER) -> subprocess.CompletedProcess:
        # **必须物化**（宿主逐块写零），不能只 `truncate`：
        #   NTFS 上 `truncate`/`fsutil file createnew` 造出来的文件 valid-data-length = 0，
        #   第一次写远偏移要宿主补零；这一步超过包 20 的硬超时
        #   `STFS_SAFEPATH_IO_TIMEOUT_MS = 100 ms`（`safepath_platform_user.c` 用
        #   `GetOverlappedResultEx(..., 100)` + `CancelIoEx`）⇒ `d0_mkfs --whole-disk`
        #   报 `rc=-3 (STFS_ERR_TIMEOUT)`（"清备份 GPT 末扇区失败" + 格式化失败），
        #   留下**半格式化卷**；后续观测到的 `-101 LEDGER_SECONDARY_CORRUPT`
        #   （`safepath.c` 读到全 0 总账扇区）与首次 `file_write -6 CORRUPT` 都是它的下游。
        #   实测（2026-09-29）：懒镜像 4/4 触发；物化镜像 2/2 一次格式化成功。
        #   真盘扇区本就已分配，不会触发该宿主侧首触延迟。
        with open(path, "wb") as f:
            zero = b"\0" * (8 << 20)
            left = DISK_SECTORS * 512
            while left > 0:
                n = min(len(zero), left)
                f.write(zero[:n])
                left -= n
        argv = [str(D0), "--whole-disk", "--image", str(path),
                "--count-sectors", str(PART_SECTORS),
                "--cluster", str(cluster), "--label", label]
        if NO_MBR:
            argv.insert(2, "--no-mbr")       # 无分区表：不写 MBR/GPT，卷从 LBA0 起
        else:
            argv[4:4] = ["--start-lba", str(START_LBA)]   # 紧跟 --image 的值之后
        return run(argv)

    shape_name = "superfloppy（无分区表整盘卷）" if NO_MBR else "MBR + StFS 分区 @ LBA 2048"
    print(f"\n=== 1. 等价介质：{shape_name}"
          f"（d0_mkfs --whole-disk{' --no-mbr' if NO_MBR else ''}）===")
    d0 = make_medium(img)
    print("    " + (d0.stdout or "").replace("\n", "\n    ").rstrip())
    check(d0.returncode == 0 and "D0_MKFS_OK" in d0.stdout, "d0_mkfs --whole-disk 成功",
          (d0.stdout + d0.stderr)[-400:])
    check(img.stat().st_size == DISK_SECTORS * 512, "镜像尺寸正确",
          str(img.stat().st_size))
    with open(img, "rb") as f:
        sec0 = f.read(512)
        f.seek(1024)
        sb = f.read(16)
    if NO_MBR:
        # superfloppy：LBA0 是 v3 卷头 STFSHEAD（R-05 后无 BPB/OEM/55AA）—— 且**看不到任何分区表项**
        # （"无分区表"这件事也要有牙：不是靠 d0_mkfs 自述，而是逐字节看盘上）。
        check(sec0[:8] == b"STFSHEAD", "superfloppy：LBA0 是 v3 卷头 STFSHEAD",
              repr(sec0[:8]))
        check(sec0[510:512] != b"\x55\xAA",
              "superfloppy：v3 卷头末两字节不为 55AA（不拖进引导语义）", sec0[510:512].hex())
        check(sec0[446:510] == b"\0" * 64,
              "superfloppy：LBA0 内**没有**任何分区表项（确无 MBR）", sec0[446:510].hex()[:64])
        check(sb[:8] == b"STFSHEAD",
              "superfloppy：偏移 1024 副本卷头魔数 STFSHEAD", repr(sb[:8]))
        check("partition-table: **none**" in d0.stdout or "partition-table: none" in d0.stdout,
              "d0_mkfs 自述：不写分区表")
    else:
        check(sec0[510:512] == b"\x55\xAA", "MBR 首扇区签名 0x55AA")
        ent = sec0[446:462]
        check(ent[4] == 0x7F, "分区类型字节 0x7F（StFS）", f"0x{ent[4]:02X}")
        check(int.from_bytes(ent[8:12], "little") == START_LBA,
              "分区起始 LBA == 2048", str(int.from_bytes(ent[8:12], "little")))

    print("\n=== 2. probe / ledger：**零写** + 主总账 ===")
    before = sha256(img)
    p = use("probe")
    print("    " + (p.stdout or "").replace("\n", "\n    ").rstrip())
    check(p.returncode == 0, "probe 退出码 0", (p.stdout + p.stderr)[-300:])
    check("mount(read-only): " in p.stdout or "mount(read-only)" in p.stdout,
          "probe 只读挂载")
    pv = kv(p.stdout)
    check(pv.get("label") == LABEL, "probe 读回卷标一致", str(pv.get("label")))
    check(pv.get("cluster") == str(CLUSTER), "probe 读回簇大小一致", str(pv.get("cluster")))
    l = use("ledger")
    print("    " + (l.stdout or "").replace("\n", "\n    ").rstrip())
    lv = kv(l.stdout)
    check(l.returncode == 0, "ledger 退出码 0", (l.stdout + l.stderr)[-300:])
    check(lv.get("primary_ok") == "1", "主总账可用 primary_ok=1", str(lv.get("primary_ok")))
    check("ledger_result: OK" in l.stdout, "ledger_result: OK")
    after = sha256(img)
    check(before == after, "**零写**：probe+ledger 前后镜像 SHA-256 相同",
          f"{before[:16]} → {after[:16]}")
    check(sha256(img) == after, "（复算）零写")

    print("\n=== 3. mkdir → putpat 2000 → ls → stat ===")
    r = use("mkdir", "/d")
    check(r.returncode == 0 and "rc=0 (OK)" in r.stdout, "mkdir /d 成功", r.stdout[-200:])
    r = use("putpat", "/d/f", "2000", "--seed", "7")
    print("    " + (r.stdout or "").strip().splitlines()[-1])
    put = kv(r.stdout)
    check(r.returncode == 0, "putpat /d/f 2000 成功", r.stdout[-300:])
    check(put.get("written") == "2000", "写入 2000 B", str(put.get("written")))
    crc_written = put.get("crc32c")
    r = use("ls", "/d")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip())
    check("[FILE]" in r.stdout and "size=2000" in r.stdout, "ls /d 显示 size=2000 文件")
    check("ls: 1 entries" in r.stdout, "ls /d 恰好 1 条")
    r = use("stat", "/d/f")
    print("    " + (r.stdout or "").strip().splitlines()[-1])
    st = kv(r.stdout)
    check(st.get("size") == "2000", "stat size=2000", str(st.get("size")))
    # create：建**空文件**（size=0）——数据路径之外的独立动作
    use("mkdir", "/c")
    r = use("create", "/c/g")
    print("    " + (r.stdout or "").strip().splitlines()[-1])
    check(r.returncode == 0 and "rc=0 (OK)" in r.stdout, "create /c/g 成功", r.stdout[-200:])
    r = use("stat", "/c/g")
    print("    " + (r.stdout or "").strip().splitlines()[-1])
    cv = kv(r.stdout)
    check(cv.get("size") == "0", "create 的文件 size=0", str(cv.get("size")))
    r = use("ls", "/c")
    check("[FILE]" in r.stdout and "size=0" in r.stdout, "ls /c 显示空文件")

    print("\n=== 4. 读回（逐字节 + CRC32C）===")
    rb = WORK / "f.readback"
    r = use("get", "/d/f", "--seed", verify_seed, "--out", str(rb))
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip())
    gv = kv(r.stdout)
    check(r.returncode == 0 and "get_result: OK" in r.stdout, "get 退出码 0 且 get_result: OK",
          r.stdout[-300:])
    # —— T18 假绿修正：这三条此前是**跨行子串**判断（机制缺陷，见 line_has() 的说明）——
    #     :241 旧 `"逐字节比对" in stdout and "MATCH" in stdout` ⇒ 被 MISMATCH 满足 ✗
    #     :242 旧 `"CRC32C" in stdout and "MATCH" in stdout`     ⇒ 同上 ✗
    #     现在：**锚定到工具自己打印的结论行**，且 MATCH 一律写作 `": MATCH"`（MISMATCH 不含它）。
    check(line_has(r.stdout, "盘上逐字节比对", ": MATCH")
          and line_has(r.stdout, "file_read 逐字节比对", ": MATCH"),
          "逐字节 MATCH（盘上 + file_read **两条路径各自那一行**，逐行带锚点）",
          r.stdout[-300:])
    check(line_has(r.stdout, "盘上 CRC32C", ": MATCH")
          and line_has(r.stdout, "file_read CRC32C", ": MATCH"),
          "CRC32C MATCH（盘上 + file_read **两条路径各自那一行**，逐行带锚点）",
          r.stdout[-300:])
    m = re.search(r"盘上 CRC32C\s*:\s*MATCH（(0x[0-9A-Fa-f]+)）", r.stdout)
    disk_crc = m.group(1) if m else None
    check(disk_crc is not None and crc_written is not None
          and disk_crc.upper() == crc_written.upper(),
          "盘上数据 CRC32C == 写入时 CRC32C", f"{disk_crc} vs {crc_written}")
    check(rb.exists() and rb.stat().st_size == 2000, "读回内容已落盘（2000 B）",
          str(rb.stat().st_size if rb.exists() else "missing"))
    # 公开面读回的**如实**结论：数据链已落地 ⇒ 必须 rc=0，且与"按盘上块头走链"两路互证。
    # —— T18 假绿修正：旧判据 `"file_read(公开面)" in stdout and "rc=0 (OK)" in stdout` 中，
    #    `"rc=0 (OK)"` 会被**下一行** `subject_read(盘上): rc=0 (OK)` 满足 ⇒ 等于没判 file_read ✗。
    #    现在锚定到 `file_read(公开面)` 那一行本身。
    check(line_has(r.stdout, "file_read(公开面)", "rc=0 (OK)"),
          "公开面 file_read rc=0 (OK)（**锚定在该行**，不再被 subject_read 行冒充）",
          r.stdout[-200:])
    check(re.search(r"两条路径互相一致\s*:\s*MATCH", r.stdout) is not None,
          "公开面 file_read 与盘上块头路径**互相一致**（两路互证）")

    print("\n=== 5. 布局分界（内联上界 1992 B = 2048 − 40 头 − 16 块头）与硬上限 ===")
    use("mkdir", "/lim")                      # 专用目录：**不污染** /d
    # B8 统一放宽（2026-10-07）把文件头 32 → 40 B ⇒ 内联（layout A）上界由 2000 降到 **1992 B**。
    # 分界的**两侧都钉**：只钉一侧会在分界搬移时假绿 —— 旧覆盖只写 2000 B，而 2000 B 现在
    # 已进链（layout B）⇒ 内联路径其实**没人验**了。判据用 `stat` 的 `alloc`：
    #   内联 ⇒ alloc = 整块载荷 2048（无独立簇）；链 ⇒ alloc = 块数 × 簇载荷（4 KiB 簇 ⇒ 4096 起）。
    # 为什么不用 `extents`：它两侧都报 runs=1 / blocks=1（实测），**分辨不出**布局。
    r = use("putpat", "/lim/i1992", "1992", "--seed", "1")
    check(r.returncode == 0, "1992 B 可写（载荷内布局上界 = 2048 − 40 − 16）", r.stdout[-200:])
    r = use("putpat", "/lim/c1993", "1993", "--seed", "1")
    check(r.returncode == 0, "1993 B 可写（跨过 1992 B ⇒ 独立簇块链）", r.stdout[-200:])
    # 2001 B 起进**独立簇块链**（file.c 的 layout B）。数据链落地前这里只能"如实拒绝"；
    # 现在必须**写成功且逐字节读回**——否则就是把没验证的写成已通过。
    for n in (2001, 4096, 100000):
        p = f"/lim/b{n}"
        rr = use("putpat", p, str(n), "--seed", "1")
        ok = check(rr.returncode == 0 and f"written={n}" in rr.stdout,
                   f"{n} B 走独立簇块链可写（>1992 B 不再被拒）", rr.stdout[-200:])
        if ok:
            gg = use("get", p, "--seed", "1")
            check("get_result: OK" in gg.stdout and "逐字节比对" in gg.stdout
                  and "MATCH" in gg.stdout and "MISMATCH" not in gg.stdout,
                  f"{n} B 逐字节读回 MATCH（跨块路径有牙）", gg.stdout[-200:])
    # 分界**两侧**的 `stat alloc` 落锤（**先实测再写**：1992⇒2048；1993⇒4096；
    #   4096⇒2 块×4096=8192；100000⇒ceil(100000/4072)=25 块×4096=102400）。
    #   这四条同时钉住"内联 / 链"与"链长 = 块数 × 簇载荷"两个语义。
    for _p, _sz, _wa, _why in (("/lim/i1992", "1992", "2048", "内联：整块载荷，无独立簇"),
                               ("/lim/c1993", "1993", "4096", "链：1 块 × 4 KiB 簇"),
                               ("/lim/b4096", "4096", "8192", "链：2 块 × 4 KiB 簇"),
                               ("/lim/b100000", "100000", "102400", "链：25 块 × 4 KiB 簇")):
        _sv = kv(use("stat", _p).stdout)
        check(_sv.get("size") == _sz and _sv.get("alloc") == _wa,
              f"{_sz} B：stat size/alloc 如实（alloc={_wa} ⇒ {_why}）",
              f"实测 size={_sv.get('size')} alloc={_sv.get('alloc')}")
    # 单目录条目上限：**注意**——W2 批次（2026-09-29）已把目录**链化**，
    # 旧语义"每目录 4 个属性槽"不再成立 ⇒ 判据随产品**有意变更**而更新：
    # 探测 200 条；断言 cap > 4（即旧上限确已抬掉）；200 内未触顶亦算通过（上限更远）。
    cap = None
    cap_probe = 200
    use("mkdir", "/cap")
    for i in range(cap_probe):
        rr = use("putpat", f"/cap/c{i:03d}", "16", "--seed", "3")
        if rr.returncode != 0:
            cap = i
            break
    print(f"    （实测：单目录前 {cap if cap is not None else cap_probe} 条"
          f"（0-based）{'开始失败 ⇒ 上限=' + str(cap) if cap is not None else '全部成功 ⇒ 上限 > ' + str(cap_probe)}）")
    if cap is None:
        check(True, f"单目录条目上限 > {cap_probe}（链化后旧上限 4 已抬掉）")
    else:
        check(cap > 4, "单目录条目上限已远大于旧值 4（链化生效）", f"实测 {cap}")

    print("\n=== 5b. extents：只读段表度量（v2 段表路径 + 追加 + 内联 + 64 KiB 簇）===")
    # 为什么把 `extents` 纳入本闸门（教训：**新增能力必须同时新增覆盖**）：
    #   T6 改了 v2 的"块序来源"（映射为权威），但没有任何闸门覆盖 `extents` ⇒ 出现过
    #   "use_e2e 52/0 + run_all 12/12 全绿，而 `extents` 对**健康文件**报 -6 CORRUPT"的假绿。
    #   真因：`extents`（结构度量）去查了**宿主分配状态表**，而它只读挂载、位图未 seed
    #   ⇒ 在用簇被报成 FREE ⇒ 误判损坏。下面四条把该面钉住：
    #     ① v2 链（4 KiB）新建 ⇒ rc=0、1 段、块数正确；
    #     ② 内联布局（≤1992 B）⇒ rc=0、1 段 / 1 块（无独立簇）；
    #     ③ 纯追加后 ⇒ 段数 1→2、块数增长（旧链尾与新增块之间隔着新映射块）；
    #     ④ 64 KiB 簇的同一度量面（覆盖"簇几何不同"这一维）。
    def ext_of(r: subprocess.CompletedProcess):
        """抓机器可读行 `extents_result: OK|FAILED size=N runs=N blocks=N`。"""
        m = re.search(r"extents_result:\s*(OK|FAILED)\s+size=(\d+)\s+runs=(\d+)\s+blocks=(\d+)",
                      r.stdout)
        return None if m is None else (m.group(1) == "OK", int(m.group(2)), int(m.group(3)),
                                       int(m.group(4)))

    cap4 = 4088 - 16          # 4 KiB 簇：块容量 = 簇载荷(4088) − 块头(16)
    want4 = (100000 + cap4 - 1) // cap4
    r = use("extents", "/lim/b100000")
    print("    " + (r.stdout or "").strip().splitlines()[-1])
    e = ext_of(r)
    check(e is not None and e[0] and e[1] == 100000 and e[2] == 1 and e[3] == want4,
          f"extents：新建 v2 链 rc=0 且 1 段 / 块数={want4}",
          f"实测 {e} 期望 (True,100000,1,{want4})")
    r = use("extents", "/lim/i1992")
    print("    " + (r.stdout or "").strip().splitlines()[-1])
    e = ext_of(r)
    check(e is not None and e[0] and e[1] == 1992 and e[2] == 1 and e[3] == 1,
          "extents：内联布局（≤1992 B）rc=0 且 size=1992 / runs=1 / blocks=1", f"实测 {e}")
    app = WORK / "append-src.bin"
    app.write_bytes(bytes((i * 7 + 3) & 0xFF for i in range(30000)))
    r = use("putfile", "/lim/b100000", str(app), "--offset", "100000", "--len", "30000")
    check(r.returncode == 0 and "putfile_result: OK" in r.stdout,
          "extents：对 v2 链做 30 KB 纯追加成功", r.stdout[-200:])
    want4b = (130000 + cap4 - 1) // cap4
    r = use("extents", "/lim/b100000")
    print("    " + (r.stdout or "").strip().splitlines()[-1])
    e = ext_of(r)
    check(e is not None and e[0] and e[1] == 130000 and e[2] == 2 and e[3] == want4b,
          f"extents：追加后 rc=0 且段数 1→2 / 块数={want4b}",
          f"实测 {e} 期望 (True,130000,2,{want4b})")
    img64 = WORK / "d0disk64.img"
    d064 = make_medium(img64, "StFS-USE-64K", 65536)

    def use64(*args: str, timeout: int = 300) -> subprocess.CompletedProcess:
        return use_on(img64, "--cluster", "65536", *args, timeout=timeout)

    ok64 = check(d064.returncode == 0 and "D0_MKFS_OK" in d064.stdout,
                 "extents/64K：d0_mkfs 成功", (d064.stdout + d064.stderr)[-200:])
    if ok64:
        r = use64("mkdir", "/k")
        check("rc=0 (OK)" in r.stdout, "extents/64K：mkdir 成功", r.stdout[-200:])
        r = use64("putpat", "/k/big", "300000", "--seed", "9")
        check(r.returncode == 0, "extents/64K：写 300000 B 成功", r.stdout[-200:])
        cap64 = 65528 - 16
        want64 = (300000 + cap64 - 1) // cap64
        r = use64("extents", "/k/big")
        print("    " + (r.stdout or "").strip().splitlines()[-1])
        e = ext_of(r)
        check(e is not None and e[0] and e[1] == 300000 and e[2] == 1 and e[3] == want64,
              f"extents/64K：rc=0 且 1 段 / 块数={want64}",
              f"实测 {e} 期望 (True,300000,1,{want64})")

    print("\n=== 6. rm → 再校验 ===")
    r = use("rm", "/d/f")
    check(r.returncode == 0 and "rc=0 (OK)" in r.stdout, "rm /d/f 成功", r.stdout[-200:])
    r = use("ls", "/d")
    check("ls: 0 entries" in r.stdout, "rm 后目录空", r.stdout[-200:])
    r = use("get", "/d/f", "--seed", "7")
    check(r.returncode != 0 and "NOT_FOUND" in r.stdout, "rm 后 get 必 NOT_FOUND",
          r.stdout[-200:])
    r = use("ledger")
    check(r.returncode == 0 and "ledger_result: OK" in r.stdout,
          "删除后总账仍自洽（ledger_result: OK）", r.stdout[-400:])
    lv = kv(r.stdout)
    check(lv.get("primary_ok") == "1", "删除后主总账仍可用", str(lv.get("primary_ok")))

    print("\n=== 6b. 第三个硬上限：卷的对象总数（主体表容量）===")
    capimg = WORK / "cap.img"
    make_medium(capimg, label="StFS-CAP")
    depth = 0
    p = ""
    for i in range(60):
        p = f"/n{i}" if p == "" else f"{p}/n{i}"
        rr = use_on(capimg, "mkdir", p)
        if "rc=0 (OK)" in rr.stdout:
            depth += 1
        else:
            fail_line = [ln for ln in rr.stdout.splitlines() if "mkdir" in ln]
            print("    " + (fail_line[-1][:160] if fail_line else rr.stdout[-160:]))
            break
    print(f"    （实测：连续嵌套目录能建 {depth} 个"
          f"{'，第 ' + str(depth + 1) + ' 个开始失败' if depth < 60 else '（60 轮内未触顶）'}）")
    # W2 批次（2026-09-29）已把主体表容量从 32 抬到 4096 量级 ⇒
    # 旧断言 "上限 == 30" 不再成立，判据随**有意的产品变更**更新：
    check(depth >= 60, "旧上限 30 已抬掉（60 个嵌套对象仍可建）", f"实测 {depth}")
    last_ok = "/".join(f"n{i}" for i in range(depth))
    rr = use_on(capimg, "putpat", f"/{last_ok}/f", "64", "--seed", "9")
    if depth < 60:
        # 真触顶 ⇒ 仍按"下一个必 NO_SPACE"检查（有牙）
        check(rr.returncode != 0 and "NO_SPACE" in rr.stdout,
              "触顶后下一个对象必失败且错误码为 NO_SPACE", rr.stdout[-200:])
    else:
        # 未触顶 ⇒ 应能继续创建（这才是"上限已抬掉"的正向证据）
        check("rc=0 (OK)" in rr.stdout or "written=64" in rr.stdout,
              "未触顶 ⇒ 第 %d 个对象仍可创建（旧上限 31 已抬掉）" % (depth + 1),
              rr.stdout[-200:])

    print(f"\n=== 7. 写入中途杀进程 → 重启读回（{a.kill_n} 轮，**每轮全新介质**）===")
    # 为什么每轮要全新介质：主体表容量虽已抬到 4096 量级（W2 批次 2026-09-29），
    # 但该套件**只**创建 60 个嵌套对象，量级足够小 ⇒ 仍以全新介质排除"表满"干扰：
    # 复用同一介质会把"主体表满"误读成"被杀在提交前"（第一版就踩了这个坑）。
    survived_ok = 0
    killed = 0
    details: list[str] = []
    for i in range(a.kill_n):
        kimg = WORK / f"kill{i}.img"
        make_medium(kimg, label=f"StFS-KILL{i}")
        use_on(kimg, "mkdir", "/k")
        nm = "/k/f"
        proc = subprocess.Popen(
            [str(USE), "--image", str(kimg), "--start-lba", str(START_LBA),
             "--count-sectors", str(PART_SECTORS), "putpat", nm, "2000", "--seed", str(100 + i)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # 在 1~9 ms 之间挑一个时刻强杀（尽量落在"挂载/建对象/提交"之间）
        delay = 0.001 * (1 + (i * 2) % 9)
        time.sleep(delay)
        was_running = proc.poll() is None
        if was_running:
            proc.kill()
            killed += 1
        proc.wait(timeout=30)
        # 重启：只读挂载 + 总账 + 该文件若可见必须逐字节完好
        lg = use_on(kimg, "ledger")
        if lg.returncode != 0 or "ledger_result: OK" not in lg.stdout:
            details.append(f"轮 {i}: **重启后总账不自洽**")
            continue
        gp = use_on(kimg, "get", nm, "--seed", str(100 + i))
        stp = use_on(kimg, "stat", nm)
        msize = re.search(r"size=(\d+)", stp.stdout)
        # "可见"的判据必须跟着工具**现行**输出走（`size(元数据)` 早已不存在，会把
        # "提交成功、文件在"误判成"不可见"）；size 走 `stat`，不依赖 `get` 的措辞。
        size = None
        if msize is not None and "未找到" not in stp.stdout:
            size = int(msize.group(1))
        # 真不变量（`putpat` = `file_open(CREATE)` 与 `file_write` **两次独立提交**）：
        #   不可见 / size==0（被杀在两次提交之间 = 空文件，合法中间态）
        #   / size==2000 且逐字节+CRC32C 完好（提交完成）
        #   —— 其它任何 size = 撕裂 ⇒ 真失败。
        # 注意 `MISMATCH` 里含子串 `MATCH`，所以必须同时排除 `MISMATCH`。
        byte_ok = ("逐字节比对" in gp.stdout and "MISMATCH" not in gp.stdout
                   and "MATCH" in gp.stdout)
        crc_ok = ("CRC32C" in gp.stdout and "MISMATCH" not in gp.stdout
                  and "MATCH" in gp.stdout)
        rc = proc.returncode
        tag = ("被杀(进程仍在运行→强杀)" if was_running
               else f"进程自行退出 rc={rc}")
        if size is None:
            # 不可见只允许出现在"被强杀"或"进程自行以**非 0**退出（提交前中止）"；
            # 进程**成功退出**（rc=0）却建不出文件 = 真失败（提交成功但对象不在 = 丢数据）。
            if was_running:
                survived_ok += 1
                details.append(f"轮 {i}: {tag} → 不可见（提交前被杀，合法）")
            elif rc != 0:
                survived_ok += 1
                details.append(f"轮 {i}: {tag} → 不可见（非 0 退出 = 提交前中止，合法）")
            else:
                details.append(f"轮 {i}: **rc=0 成功退出但文件不可见（真失败）**")
        elif size == 0:
            survived_ok += 1
            details.append(f"轮 {i}: {tag} → 可见 size=0（建对象已提交、写数据未提交，合法中间态）")
        elif size == 2000:
            if byte_ok and crc_ok:
                survived_ok += 1
                details.append(f"轮 {i}: {tag} → 可见 size=2000 且逐字节+CRC 完好")
            else:
                details.append(f"轮 {i}: **可见 size=2000 但内容不符（不变量被破坏）**")
        else:
            details.append(f"轮 {i}: **可见 size={size}（撕裂，既非 0 也非完整 2000）**")
    for d in details:
        print("    " + d)
    print(f"    （{a.kill_n} 轮中 {killed} 轮在进程仍在运行时被强杀）")
    check(survived_ok == a.kill_n,
          f"**每轮**重启后：总账自洽 ∧ 可见即不撕裂"
          f"（size∈{{0,2000}}，=2000 时逐字节+CRC 完好）（{survived_ok}/{a.kill_n}）",
          "; ".join(details[-3:]))

    if NO_MBR:
        # superfloppy 形状：卷覆盖整盘 ⇒ "卷外"在盘内**不存在**（结构上就没了）。
        # 等价换算成**更强的**判据：越界裸写必须被工具如实拒绝，且介质一个字节都不变。
        #   （旧判据只查"卷外那段没有被写"，现在查"想写卷外也写不进去"。）
        print(f"\n=== 8. 越界裸写负对照（superfloppy：卷=整盘 {DISK_SECTORS} 扇区，"
              f"从 LBA {BULK_LBA} 起即盘外）===")
        before_bulk = sha256(img)
        r = use("media-bulk", str(BULK_MIB), "--at-lba", str(BULK_LBA), timeout=900)
        print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip())
        check(r.returncode != 0, "越界裸写必须非 0 退出（不得静默写进盘外/扩容）",
              (r.stdout + r.stderr)[-300:])
        check("越界" in (r.stdout + r.stderr),
              "越界拒绝有如实原因行（含「越界」）", (r.stdout + r.stderr)[-200:])
        check(sha256(img) == before_bulk, "被拒之后介质 SHA-256 未变（一个字节都没写）")
        r = use("ledger")
        check(r.returncode == 0 and "ledger_result: OK" in r.stdout,
              "越界写被拒之后卷仍可挂载且总账自洽", r.stdout[-300:])
    else:
        print(f"\n=== 8. 介质级多 MiB（{BULK_MIB} MiB，卷外 LBA {BULK_LBA}）===")
        before_bulk = sha256(img)
        r = use("media-bulk", str(BULK_MIB), "--at-lba", str(BULK_LBA), timeout=900)
        print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip())
        check(r.returncode == 0 and "media_bulk_result: OK" in r.stdout,
              f"media-bulk {BULK_MIB} MiB 写回逐字节 + CRC32C 全部 MATCH",
              (r.stdout + r.stderr)[-400:])
        check(f"readback: " in r.stdout, "输出了读回结论行")
        check(sha256(img) != before_bulk, "介质确实被写入（SHA-256 变化）")
        # 卷内区域（分区）必须**没被 media-bulk 碰过**
        r = use("ledger")
        check(r.returncode == 0 and "ledger_result: OK" in r.stdout,
              "media-bulk 之后卷仍可挂载且总账自洽（裸写没碰卷内）", r.stdout[-300:])

    print("\n=== 9. T15：journal 触发面（checkpoint / reclaim / recover 零写；compact 对目录如实拒绝）===")
    # 9.1 checkpoint：首建根日志区 → 检查点自上而下推进 → 树自洽
    r = use("checkpoint")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip()[-700:])
    check(r.returncode == 0 and "checkpoint_result: OK" in r.stdout,
          "checkpoint：rc=0 且 checkpoint_result: OK", (r.stdout + r.stderr)[-300:])
    ck = kv(r.stdout)
    check(ck.get("finished") == "1", "checkpoint：finished=1（检查点走完）", str(ck.get("finished")))
    check("tree: consistent=1" in r.stdout, "checkpoint：树自洽 consistent=1")

    # 9.2 reclaim：簇状态清点 + 水印前后对比 + 回收门（先证树自洽）
    r = use("reclaim")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip()[-700:])
    check(r.returncode == 0 and "reclaim_result: OK" in r.stdout,
          "reclaim：rc=0 且 reclaim_result: OK", (r.stdout + r.stderr)[-300:])
    check("reclaim: scanned=" in r.stdout and "orphans=" in r.stdout,
          "reclaim：给出 scanned/used/free/orphans 清点")
    check("tree_consistent(回收门)" in r.stdout, "reclaim：回收门先做树自洽（不猜）")

    # 9.3 recover：**只读**（零写）+ 恢复探测 + 树自洽 + 重放计时
    before_rec = sha256(img)
    r = use("recover")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip()[-700:])
    check(r.returncode == 0 and "recover_result: OK" in r.stdout,
          "recover：rc=0 且 recover_result: OK", (r.stdout + r.stderr)[-300:])
    check("recovery: valid=1" in r.stdout, "recover：总账恢复探测 valid=1")
    check("replay: entries_seen=" in r.stdout, "recover：给出重放计时结论")
    # ★牙（负对照）：recover 承诺**零写** ⇒ 镜像 SHA-256 必须不变
    check(sha256(img) == before_rec, "recover 是**零写**（镜像 SHA-256 不变）")

    # 9.4 ★负对照：compact 对**目录**必须如实拒绝（rc≠0 且说明原因），不许静默通过/崩溃
    r = use("compact", "/d")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip()[-400:])
    check(r.returncode != 0 and "尚无公开面" in r.stdout,
          "compact 对目录**如实拒绝**（rc≠0 且说明原因；不静默通过、不崩溃）",
          (r.stdout + r.stderr)[-300:])

    print("\n=== 10. §4.3-1 零覆盖面补测：put / getfile / truncate / rm --recursive / --range-only / --io-timeout-ms ===")
    # 宿主侧样本：5000 B 确定性图案（与盘上无关，纯宿主文件）
    srcf = WORK / "s10-src.bin"
    s10 = bytes(((i * 37 + 11) & 0xFF) for i in range(5000))
    srcf.write_bytes(s10)
    use("mkdir", "/s10")

    # 10.1 put（非流式整写）+ getfile（流式读回）
    r = use("put", "/s10/big", str(srcf))
    print("    " + (r.stdout or "").strip().splitlines()[-1][:160])
    check(r.returncode == 0 and "written=5000" in r.stdout, "put：5000 B 整写成功（written=5000）", r.stdout[-200:])
    outf = WORK / "s10-full.bin"
    if outf.exists(): outf.unlink()
    r = use("getfile", "/s10/big", str(outf))
    check(r.returncode == 0 and "getfile_result: OK" in r.stdout, "getfile：全量读回 OK", r.stdout[-200:])
    check(outf.exists() and outf.read_bytes() == s10, "getfile：全量**逐字节** MATCH（5000 B）")

    # 10.1b getfile --offset/--len（切片必须与宿主侧同切片逐字节一致）
    outf2 = WORK / "s10-slice.bin"
    if outf2.exists(): outf2.unlink()
    r = use("getfile", "/s10/big", str(outf2), "--offset", "1000", "--len", "500")
    check(r.returncode == 0, "getfile --offset 1000 --len 500：rc=0", r.stdout[-200:])
    check(outf2.exists() and outf2.read_bytes() == s10[1000:1500],
          "getfile 切片：与宿主侧同切片**逐字节** MATCH（500 B）")

    # 10.2 truncate：缩（5000→1000）
    r = use("truncate", "/s10/big", "1000")
    print("    " + (r.stdout or "").strip().splitlines()[-1][:160])
    check(r.returncode == 0 and "-> 1000" in r.stdout, "truncate 缩：5000 → 1000 rc=0", r.stdout[-200:])
    r = use("stat", "/s10/big")
    check("size=1000" in r.stdout, "truncate 缩后 stat size=1000", r.stdout[-200:])
    # 10.2b truncate：扩（1000→3000，**补 0**）
    r = use("truncate", "/s10/big", "3000")
    check(r.returncode == 0, "truncate 扩：1000 → 3000 rc=0", r.stdout[-200:])
    outf3 = WORK / "s10-ext.bin"
    if outf3.exists(): outf3.unlink()
    use("getfile", "/s10/big", str(outf3))
    b3 = outf3.read_bytes() if outf3.exists() else b""
    check(len(b3) == 3000 and b3[:1000] == s10[:1000],
          "truncate 扩后：前 1000 B 保持原内容、总长 3000")
    check(b3[1000:3000] == b"\x00" * 2000, "truncate 扩的部分**补 0**（2000 B 全零）")
    # 10.2c ★负对照：截断到超出卷容量 ⇒ 必须如实失败（不许静默截断/越界）
    r = use("truncate", "/s10/big", "999999999")
    print("    " + (r.stdout or "").strip().splitlines()[-1][:160])
    check(r.returncode != 0 and "NO_SPACE" in r.stdout,
          "truncate 超容量：必须 rc≠0 且 NO_SPACE（负对照：不静默截断）", r.stdout[-200:])

    # 10.3 rm --recursive：删目录树；并核**删除后子树确实不可达**
    use("mkdir", "/s10/tree")
    use("mkdir", "/s10/tree/deep")
    r = use("putpat", "/s10/tree/deep/f", "128", "--seed", "17")
    check(r.returncode == 0, "rm 前置：目录树里放一个 128 B 文件", r.stdout[-160:])
    r = use("ls", "/s10/tree/deep")
    check("ls: 1 entries" in r.stdout, "rm 前置：深层目录里确实有 1 个条目")
    r = use("rm", "/s10/tree", "--recursive")
    print("    " + (r.stdout or "").strip().splitlines()[-1][:160])
    check(r.returncode == 0, "rm --recursive：删目录树 rc=0", r.stdout[-200:])
    # ★ 2026-12-15：递归删除走整树删除面（40 的 tree_delete + 渗透），不是只墓碑父条目。
    #   判据看的是**工具真的调了谁**：rm_tree 行 + pending=0（整树蒸发完）+ 至少回收了
    #   目录与文件两个节点。改回 stfs_meta_dir_remove(recursive=1) ⇒ 没有 rm_tree 行 ⇒ 红。
    _tn = re.search(r"rm_tree .*marked=(\d+) .*pending=(\d+) .*nodes_reclaimed=(\d+)", r.stdout or "")
    check(_tn is not None and _tn.group(1) == "1" and _tn.group(2) == "0"
          and int(_tn.group(3)) >= 2,
          "rm --recursive：走整树删除面（tree_delete marked=1 + 渗透到 pending=0 + 真回收节点）",
          r.stdout[-300:])
    r = use("stat", "/s10/tree/deep/f")
    check(r.returncode != 0 and "NOT_FOUND" in r.stdout,
          "rm --recursive 后：深层文件**不可达**（NOT_FOUND）", r.stdout[-200:])
    r = use("ls", "/s10")
    check("ls: 1 entries" in r.stdout,
          "rm --recursive 后：父目录只剩先前那个文件（目录树条目已消失）", r.stdout[-200:])
    r = use("stat", "/s10/tree")
    check(r.returncode != 0 and "NOT_FOUND" in r.stdout,
          "rm --recursive 后：被删目录本身也**不可达**（NOT_FOUND）", r.stdout[-200:])
    # ★负对照：rm 不存在的路径必须失败（不许静默成功）
    r = use("rm", "/s10/never-existed")
    check(r.returncode != 0 and "NOT_FOUND" in r.stdout,
          "rm 不存在的路径：必须 rc≠0 且 NOT_FOUND（负对照：不静默成功）", r.stdout[-200:])

    # 10.4 --io-timeout-ms：覆盖 safe-path IO 超时（打印覆盖行；镜像路径照常工作）
    r = use("--io-timeout-ms", "2000", "probe")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip()[-400:])
    check(r.returncode == 0, "--io-timeout-ms 2000：probe 仍 rc=0", r.stdout[-200:])
    check("io: timeout_ms=2000" in r.stdout and "覆盖默认" in r.stdout,
          "--io-timeout-ms：打印生效值（覆盖默认 100 ms）")
    r = use("--io-timeout-ms", "1", "probe")
    check(r.returncode == 0 and "io: timeout_ms=1" in r.stdout,
          "--io-timeout-ms 1：极小超时在镜像（本地文件）上仍可完成 ⇒ 选项确实接线")

    # 10.5 --range-only：范围式护栏开关（镜像路径上被接受且**不改变**卷语义）
    r0 = use("probe")
    r1 = use("--range-only", "probe")
    check(r1.returncode == 0, "--range-only：镜像路径上被接受（rc=0）", r1.stdout[-200:])
    check(("volume: abi=" in r0.stdout) and ("volume: abi=" in r1.stdout)
          and (r0.stdout.split("volume:")[-1] == r1.stdout.split("volume:")[-1]),
          "--range-only：镜像路径的卷语义与不带该开关**逐字一致**（深水区属真盘护栏 selftest_physdisk）")

    # 10.6 compact 对**文件**：整链重布局（段数只减不增 + 内容不变）。
    #      注：此处是 `compact` 的**文件路径**——子流交付时该路径**从未被跑过**
    #      （手工只跑过目录路径，在"是目录 ⇒ 如实拒绝"处即返回）⇒ 本条补覆盖。
    r = use("putpat", "/s10/cf", "2000", "--seed", "23")
    check(r.returncode == 0, "compact 前置：/s10 放一个 2000 B 文件", r.stdout[-160:])
    r = use("compact", "/s10/cf")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip()[-400:])
    check(r.returncode == 0 and "compact_result: OK" in r.stdout,
          "compact **文件**：rc=0 且 compact_result: OK（整链重布局）", r.stdout[-220:])
    check("runs " in r.stdout and "blocks " in r.stdout,
          "compact 文件：打印 runs/blocks 前后对比（可观测）")
    # ★负对照：compact 不存在的路径必须失败（不许静默成功）
    r = use("compact", "/s10/never-existed")
    check(r.returncode != 0,
          "compact 不存在的路径：必须 rc≠0（负对照：不静默成功）", r.stdout[-200:])

    # 10.7 包 70-F：有状态**空闲空间分配器**的触发面（alloc check / alloc info / alloc states）
    #      为什么要补这一节：包 70 从"纯判定层"升级为**空闲空间的唯一权威**之后，工具侧的宿主
    #      五件套（`alloc_clusters`/`free_clusters`/`query_states`/`space_used`/`now_ns`）全部改接它 ——
    #      这些触发面必须**被闸门跑到**，否则"接线"只剩编译期事实。`alloc check` 自带
    #      **保留窗口三态自检**（reserve / release / hold / unhold），少任何一条语义都会红。
    r = use("alloc", "info")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip()[-500:])
    check(r.returncode == 0 and "alloc_info_result: OK" in r.stdout and "sealed=1" in r.stdout,
          "alloc info：分配器账可读且 sealed=1（空闲空间唯一权威在场）", r.stdout[-260:])
    # ★牙：坏道判据的**降级可见性**与**授权通道计数**必须在面上（不静默降级、不静默回收）
    check("degraded_no_bad=" in r.stdout and "host_side free_via_hold=" in r.stdout,
          "alloc info：降级可见性 + 授权通道计数**都在面上**（不静默）")

    r = use("alloc", "check", "--len", "4")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip()[-700:])
    check(r.returncode == 0 and "alloc_check_result: OK" in r.stdout,
          "alloc check：保留窗口三态自检 rc=0 且 OK", r.stdout[-260:])
    for sub in ("reserve_marked_used=1", "release_cleared=1", "hold_reported_used=1",
                "disjoint=1", "release_on_hold_rejected=1", "unhold_ok=1",
                "reused_after_unhold=1"):
        check(sub in r.stdout, f"alloc check：{sub}（少这一条 ⇒ 保留语义破）")

    r = use("alloc", "states", "--offset", "0", "--len", "4")
    check(r.returncode == 0 and "alloc_states_result: OK" in r.stdout,
          "alloc states：三态清点 rc=0（簇状态通道已接线）", r.stdout[-260:])
    # ★负对照：越界窗口必须如实拒绝（不许静默截断成"全空闲"）
    r = use("alloc", "states", "--offset", "9999999", "--len", "4")
    check(r.returncode != 0 and "越界" in r.stdout,
          "alloc states 越界窗口：必须 rc≠0 且说明越界（负对照：不静默成功）", r.stdout[-220:])
    # ★负对照：`alloc` 只认已登记的动词（拼错必须报错，不静默当 info）
    r = use("alloc", "no-such-verb")
    check(r.returncode != 0, "alloc 未登记动词：必须 rc≠0（负对照：不静默兜底）", r.stdout[-220:])

    # 10.8 包 70-G 的 `defrag` **工具侧落线**：真实整链重布局 → 70-G 实测判据
    #      （探针真查 40 公开面主体表行 `obj_cluster`）→ 终态观测；负对照必须红。
    r = use("putpat", "/s10/dg", "3000", "--seed", "31")
    check(r.returncode == 0, "defrag 前置：放一个 3000 B 文件（独立簇块链）", r.stdout[-160:])
    r = use("defrag", "/s10/dg")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip()[-700:])
    check(r.returncode == 0 and "defrag_result: OK" in r.stdout,
          "defrag：rc=0 且 defrag_result: OK（真实重布局 + 70-G 实测判据）", r.stdout[-260:])
    check(line_has(r.stdout, "defrag_wired:", "probe_calls=1")
          and line_has(r.stdout, "defrag_wired:", "measured=1"),
          "defrag：70-G **实测**判据真的调了探针（probe_calls=1 measured=1）")
    check(line_has(r.stdout, "defrag_wired:", "matches=1")
          and line_has(r.stdout, "defrag_wired:", "self_reported=0"),
          "defrag：实测值 == 目标新簇（matches=1）且**不是自述**（self_reported=0）")
    check(line_has(r.stdout, "defrag_wired:", "seq=(1,2)")
          and line_has(r.stdout, "defrag_wired:", "released=1"),
          "defrag：两动作序号 1→2（先更新偏移、后释放旧块）且旧块已释放")
    check("content: crc32c=" in r.stdout and "整理前后一致" in r.stdout,
          "defrag：内容 CRC32C 整理前后一致（搬了但没搬坏）")
    check(line_has(r.stdout, "defrag_observe:", "free=1")
          and line_has(r.stdout, "defrag_observe:", "used=1"),
          "defrag：终态可观测（旧块已释放 + 新块在用）")
    check(line_has(r.stdout, "defrag_consistent:", "ok=1"),
          "defrag：70-G 的 state_consistent 判据在工具侧**真的被调用**且判 ok=1")
    # ★负对照①：拔掉探针 ⇒ 未接线，不许静默成功（不承认这次整理完成）
    r = use("defrag", "/s10/dg", "--no-probe")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip()[-400:])
    check(r.returncode != 0 and line_has(r.stdout, "defrag_wired:", "rc=15")
          and line_has(r.stdout, "defrag_wired:", "probe_calls=0")
          and line_has(r.stdout, "defrag_result:", "FAILED"),
          "defrag --no-probe：NOT_WIRED(rc=15) + 探针 0 次 + 不承认完成（负对照）",
          r.stdout[-260:])
    # ★负对照②：defrag 不存在的路径必须失败（不许静默成功）
    r = use("defrag", "/s10/never-existed")
    check(r.returncode != 0,
          "defrag 不存在的路径：必须 rc≠0（负对照：不静默成功）", r.stdout[-220:])

    # 10.9 包 70-G 的 AC-70.11 **生产接线**：偏移的实测面真的是 50 的日志公开读接口
    #      （`stfs_journal_head_read` + `stfs_journal_entry_read` 读父条目 `child_cluster`），
    #      且"旧区何时释放"由 70-G 的实测判据决定；三个负对照都必须红。
    r = use("defrag-journal")
    print("    " + (r.stdout or "").replace("\n", "\n    ").rstrip()[-700:])
    check(r.returncode == 0 and line_has(r.stdout, "defrag_journal_result:", "OK"),
          "defrag-journal：rc=0 且 OK（日志区搬家 A→B 真的完成）", r.stdout[-260:])
    check(line_has(r.stdout, "journal_measure(50):", "child_cluster=")
          and line_has(r.stdout, "entry_read(P, slot)", "rc=0 (OK)"),
          "defrag-journal：偏移由 50 公开读面逐槽读回（真凭据，不是自述）")
    check(line_has(r.stdout, "defrag_wired:", "probe_calls=1")
          and line_has(r.stdout, "defrag_wired:", "measured=1")
          and line_has(r.stdout, "defrag_wired:", "seq=(1,2)")
          and line_has(r.stdout, "defrag_wired:", "released=1"),
          "defrag-journal：70-G 实测成立 ⇒ 落 seq 1→2 并释放旧区")
    check(line_has(r.stdout, "defrag_journal_observe:", "free=1")
          and line_has(r.stdout, "defrag_journal_observe:", "used=1"),
          "defrag-journal：旧区 A 全回到空闲、新区 B 在用（唯一权威 = 70 分配器）")
    check(line_has(r.stdout, "defrag_journal_consistent:", "ok=1"),
          "defrag-journal：state_consistent 判据在工具侧真的被调用且 ok=1")
    # ★负对照③：拔掉探针 ⇒ NOT_WIRED，且旧区**一个簇都不放**
    r = use("defrag-journal", "--no-probe")
    check(r.returncode != 0
          and line_has(r.stdout, "defrag_journal_result:", "REFUSED-AS-DESIGNED")
          and line_has(r.stdout, "defrag_wired:", "rc=15")
          and line_has(r.stdout, "defrag_journal_observe:", "free=0"),
          "defrag-journal --no-probe：NOT_WIRED 且旧区一个簇都不放、rc≠0（负对照）",
          r.stdout[-300:])
    # ★负对照④：谎报目标簇 ⇒ 实测不符 ⇒ OFFSET_MISMATCH，且旧区**一个簇都不放**
    r = use("defrag-journal", "--lie-offset")
    check(r.returncode != 0 and line_has(r.stdout, "defrag_wired:", "rc=16")
          and line_has(r.stdout, "defrag_wired:", "matches=0")
          and line_has(r.stdout, "defrag_journal_observe:", "free=0"),
          "defrag-journal --lie-offset：OFFSET_MISMATCH(rc=16) 且旧区不放（负对照）",
          r.stdout[-300:])
    # ★负对照⑤：逐点中断在"偏移已更新、旧区未释放" ⇒ 必须自洽且如实非 0 退出
    r = use("defrag-journal", "--stop-after-offset")
    check(r.returncode != 0 and line_has(r.stdout, "defrag_wired:", "interrupted=1")
          and line_has(r.stdout, "defrag_wired:", "seq=(1,0)")
          and line_has(r.stdout, "defrag_journal_observe:", "free=0")
          and line_has(r.stdout, "defrag_journal_consistent:", "ok=1"),
          "defrag-journal --stop-after-offset：偏移已更新、旧区未释放且自洽 ok=1（负对照）",
          r.stdout[-300:])

    print(f"\n==== stfs_use 设备承载模式端到端：通过 {PASS} 项，失败 {FAIL} 项 ====")
    print(f"（介质与产物保留在 {WORK}）")

    # ★B6：导出**本场景自身**的读侧期望（并可选留存介质）。
    #   两个开关都不给 ⇒ 本块整体跳过（既有 67 步闸门路径行为逐字不变）。
    if a.emit_expect or a.keep_medium:
        # ★ 读侧期望的**零写基准**：必须是本块读操作**之前**的快照（见块末复算）。
        pre_reads = sha256(img)
        exp: dict = {
            "generated_by": "tools/use_e2e.py",
            "shape": "superfloppy" if NO_MBR else "mbr",
            "geometry": {"start_lba": START_LBA, "part_sectors": PART_SECTORS,
                         "disk_sectors": DISK_SECTORS, "cluster": CLUSTER, "label": LABEL,
                         "table": ("none" if NO_MBR else "mbr")},
            "checks_passed": PASS, "checks_failed": FAIL,
            "ls": {}, "stat": {}, "content": {},
            "crc32c_written": crc_written if isinstance(crc_written, str) else None,
        }
        g = re.search(r"geometry:\s*cluster=(\d+)\s+clusters=(\d+)\s+payload=(\d+)",
                      d0.stdout or "")
        if g:
            exp["geometry"].update({"cluster": int(g.group(1)), "clusters": int(g.group(2)),
                                    "payload": int(g.group(3))})
        for _d in ("/", "/d", "/c", "/lim", "/cap", "/s10"):
            exp["ls"][_d] = parse_ls(use("ls", _d).stdout)
        for _pth in ("/d/f", "/c/g", "/lim/i1992", "/lim/c1993",
                     "/lim/b2001", "/lim/b4096", "/lim/b100000"):
            _sv = kv(use("stat", _pth).stdout)
            exp["stat"][_pth] = {k: _sv.get(k) for k in
                                 ("size", "alloc", "file_id", "link_count",
                                  "created_ns", "modified_ns")}
        # 内容真值取自**盘上**：不给 `--seed`（`--seed` 只驱动客户端对模式的自我校验，
        # 与"盘上是什么"无关；旧写法还让 /d/f 在被 rm 后仍当期望 ⇒ 一条恒假的期望）。
        for _pth in ("/c/g", "/lim/i1992", "/lim/b100000"):
            _out = WORK / ("expect" + _pth.replace("/", "_") + ".bin")
            _rr = use("get", _pth, "--out", str(_out))
            exp["content"][_pth] = {
                "len": _out.stat().st_size if _out.exists() else None,
                "sha256": sha256(_out) if _out.exists() else None,
                "client_rc": _rr.returncode,
                "get_ok": "get_result: OK" in (_rr.stdout or ""),
            }
        # ★ 零写判据：**本块读操作前后**复算介质 SHA-256（读操作若写过盘，这里必露）。
        _post = sha256(img)
        exp["medium"] = {"bytes": img.stat().st_size, "sha256": _post,
                         "sha256_before_reads": pre_reads,
                         "readonly_sha_unchanged": _post == pre_reads}
        if a.emit_expect:
            Path(a.emit_expect).write_text(json.dumps(exp, indent=2, ensure_ascii=False),
                                           encoding="utf-8")
            print(f"\n[emit-expect] 读侧期望 JSON -> {a.emit_expect}"
                  f"（{len(exp['ls'])} 个目录 / {len(exp['stat'])} 条 stat / "
                  f"{len(exp['content'])} 份内容哈希；全部来自本场景自身的读操作）")
        if a.keep_medium:
            Path(a.keep_medium).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(img, a.keep_medium)
            print(f"[keep-medium] 场景介质副本 -> {a.keep_medium}"
                  f"（sha256={sha256(Path(a.keep_medium))[:16]}…）")

    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
